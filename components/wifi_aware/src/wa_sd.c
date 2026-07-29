/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <string.h>
#include "wifi_aware.h"
#include "wa_sd_i.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

static const char *TAG = "wifi_aware";

/* Protects s_ptr_records_head and per-record NDP fields against races between
 * Wi-Fi event handlers and wifi_aware_* APIs running in app tasks. */
static SemaphoreHandle_t s_peer_lock;

void wa_sd_lock_peers(void)
{
    if (s_peer_lock != NULL) {
        xSemaphoreTakeRecursive(s_peer_lock, portMAX_DELAY);
    }
}

void wa_sd_unlock_peers(void)
{
    if (s_peer_lock != NULL) {
        xSemaphoreGiveRecursive(s_peer_lock);
    }
}

static esp_err_t wa_peer_lock_ensure(void)
{
    if (s_peer_lock != NULL) {
        return ESP_OK;
    }
    s_peer_lock = xSemaphoreCreateRecursiveMutex();
    if (s_peer_lock == NULL) {
        ESP_LOGE(TAG, "Failed to create peer-record lock");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* Documented length limits (see wifi_aware.h) */
#define WA_INSTANCE_NAME_MAX_LEN    63
#define WA_SERVICE_TYPE_MAX_LEN     15
#define WA_SERVICE_SUBTYPE_MAX_LEN  15

static esp_err_t wa_validate_service_type(const char *service_type)
{
    if (service_type == NULL || service_type[0] == '\0') {
        ESP_LOGE(TAG, "service_type must not be NULL or empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (service_type[0] == '_') {
        ESP_LOGE(TAG, "service_type must not include a leading underscore (stack prepends it)");
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(service_type) > WA_SERVICE_TYPE_MAX_LEN) {
        ESP_LOGE(TAG, "service_type exceeds %d chars", WA_SERVICE_TYPE_MAX_LEN);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t wa_validate_service_cfg(const wa_service_cfg_t *cfg)
{
    if (cfg->instance_name == NULL || cfg->instance_name[0] == '\0') {
        ESP_LOGE(TAG, "instance_name must not be NULL or empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(cfg->instance_name) > WA_INSTANCE_NAME_MAX_LEN) {
        ESP_LOGE(TAG, "instance_name exceeds %d chars", WA_INSTANCE_NAME_MAX_LEN);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = wa_validate_service_type(cfg->service_type);
    if (ret != ESP_OK) {
        return ret;
    }
    if (cfg->service_subtype != NULL) {
        if (cfg->service_subtype[0] == '_') {
            ESP_LOGE(TAG, "service_subtype must not include a leading underscore (stack prepends it)");
            return ESP_ERR_INVALID_ARG;
        }
        if (strlen(cfg->service_subtype) > WA_SERVICE_SUBTYPE_MAX_LEN) {
            ESP_LOGE(TAG, "service_subtype exceeds %d chars", WA_SERVICE_SUBTYPE_MAX_LEN);
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

/* GSP Sub-attribute IDs from Wi-Fi Aware Spec Table 145 */
typedef enum {
    GSP_SUBATTR_TRANSPORT_PORT      = 0x00,
    GSP_SUBATTR_TRANSPORT_PROTOCOL  = 0x01,
    GSP_SUBATTR_SERVICE_NAME        = 0x02,
    GSP_SUBATTR_INSTANCE_NAME       = 0x03,
    GSP_SUBATTR_TEXTINFO            = 0x04,
    GSP_SUBATTR_UUID                = 0x05,
    GSP_SUBATTR_BLOB                = 0x06,
    GSP_SUBATTR_VENDOR_SPECIFIC     = 0xDD,
} gsp_subattr_id_t;

/* GSP sub-attribute TLV header: 1-byte ID + 2-byte Length (see add_gsp_subattr).
 * Kept as a single constant so buffer-size math stays in lockstep with the
 * encoder as sub-attributes are added. */
#define GSP_SUBATTR_HDR_LEN     (1 + 2)

/* Head of the PTR records linked list */
static wa_peer_record_t *s_ptr_records_head = NULL;

/*
 * Datapath-confirm signalling for wifi_aware_request_connection().
 *
 * The peer IPv6 address and transport port are populated by the asynchronous
 * NDP-confirm handler, so a connection request blocks on this semaphore until
 * that handler has run. s_ndp_confirm_status carries the peer's NDP result so
 * the caller can tell an accepted datapath from a rejected one.
 */
static SemaphoreHandle_t s_ndp_confirm_sem = NULL;
static volatile int s_ndp_confirm_status = -1;

#ifndef CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
static SemaphoreHandle_t s_got_ip6_sem = NULL;
#endif

/*
 * Per-service context.
 *
 * Captures the parameters passed to wifi_aware_service_advertise() /
 * wifi_aware_service_discover() together with the runtime state of that NAN
 * service instance. One slot per own service; this replaces the previous
 * per-purpose globals (s_security_cfg, s_published_services and the discovery
 * timer state) so that up to ESP_WIFI_NAN_MAX_SVC_SUPPORTED services — in any
 * mix of advertise/discover roles — can be active simultaneously.
 */
typedef enum {
    WA_ROLE_ADVERTISE,
    WA_ROLE_DISCOVER,
} wa_role_t;

/*
 * The NAN stack already tracks publish/subscribe level info: the own service
 * id and its peer records are retrievable by service name via
 * esp_wifi_nan_get_own_svc_info() / esp_wifi_nan_get_peer_records(). So this
 * context deliberately does NOT cache the publish/subscribe id or per-peer
 * datapath state; it only holds the application-level parameters that the
 * stack does not keep (security config, discovery callback, SRV host/port).
 * Each service is keyed by its DNS-SD service name (plus role/instance).
 */
typedef struct {
    bool in_use;
    wa_role_t role;
    wa_dp_security_cfg_t security;  /* Datapath security parameters for this service */

    /* Service identity (used to resolve the service from a descriptor / event) */
    char service_name[ESP_WIFI_MAX_SVC_NAME_LEN];      /* DNS-SD "_type._proto" */
    char instance_name[WA_INSTANCE_NAME_MAX_LEN + 1];  /* Advertise instance name */

    /* Advertise role */
    char hostname[64];              /* SRV target hostname */
    uint16_t port;                  /* Service port */

    /* Discover role */
    wa_discovery_callback_t callback;       /* Live match callback (invoked per match) */
    uint32_t timeout;                       /* Discovery window in seconds (NAN subscribe TTL) */
    bool stop_on_first_match;               /* Deliver callback only for the first match */
    bool first_match_delivered;             /* Whether the first match was already delivered */
} wa_service_ctx_t;

/* Global Wi-Fi Aware context: information about our own NAN services */
typedef struct {
    wa_service_ctx_t services[ESP_WIFI_NAN_MAX_SVC_SUPPORTED];
} wa_context_t;

static wa_context_t s_ctx;

/* Track peers who received SRV record via Follow-up (legacy peers without NDPE support) */
#define MAX_LEGACY_PEERS 8
static uint8_t s_legacy_peers[MAX_LEGACY_PEERS][ETH_ALEN] = {0};
static uint8_t s_num_legacy_peers = 0;

/**
 * @brief Allocate a free service-context slot
 * @return Pointer to a cleared, in-use slot, or NULL if all slots are taken
 */
static wa_service_ctx_t *wa_ctx_alloc(void)
{
    for (int i = 0; i < ESP_WIFI_NAN_MAX_SVC_SUPPORTED; i++) {
        if (!s_ctx.services[i].in_use) {
            memset(&s_ctx.services[i], 0, sizeof(s_ctx.services[i]));
            s_ctx.services[i].in_use = true;
            return &s_ctx.services[i];
        }
    }
    return NULL;
}

/**
 * @brief Find an in-use service context by role and DNS-SD service name
 * @param role          Role to match (advertise/discover)
 * @param service_name  DNS-SD "_type._proto" string
 * @param instance_name Instance name to match (NULL to skip, e.g. for discover)
 * @return Matching context, or NULL
 */
static wa_service_ctx_t *wa_ctx_find_by_name(wa_role_t role, const char *service_name,
                                             const char *instance_name)
{
    for (int i = 0; i < ESP_WIFI_NAN_MAX_SVC_SUPPORTED; i++) {
        wa_service_ctx_t *c = &s_ctx.services[i];
        if (!c->in_use || c->role != role) {
            continue;
        }
        if (strcmp(c->service_name, service_name) != 0) {
            continue;
        }
        if (instance_name != NULL && strcmp(c->instance_name, instance_name) != 0) {
            continue;
        }
        return c;
    }
    return NULL;
}

/**
 * @brief Resolve our service context for an incoming event's own NAN instance id
 *
 * Events carry the numeric publish/subscribe id; we translate it to the service
 * name via esp_wifi_nan_get_own_svc_info() (the stack owns the id<->name
 * mapping) and then match our context by name and role.
 *
 * @param svc_id Own publish/subscribe id from the event (0 never matches)
 * @param role   Expected role for this event
 * @return Matching context, or NULL
 */
static wa_service_ctx_t *wa_ctx_resolve(uint8_t svc_id, wa_role_t role)
{
    if (svc_id == 0) {
        return NULL;
    }
    char svc_name[ESP_WIFI_MAX_SVC_NAME_LEN] = {0};
    uint8_t id = svc_id;        /* search by id */
    int num_peers = 0;
    if (esp_wifi_nan_get_own_svc_info(&id, svc_name, &num_peers) != ESP_OK) {
        return NULL;
    }
    return wa_ctx_find_by_name(role, svc_name, NULL);
}

/**
 * @brief Check if peer received SRV record via Follow-up (legacy peer without NDPE)
 * @param peer_mac Peer's MAC address
 * @return true if peer already received SRV record via Follow-up
 */
static bool is_legacy_peer(const uint8_t *peer_mac)
{
    for (int i = 0; i < s_num_legacy_peers; i++) {
        if (memcmp(s_legacy_peers[i], peer_mac, ETH_ALEN) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Add peer to legacy peers list (received SRV via Follow-up, lacks NDPE support)
 * @param peer_mac Peer's MAC address
 */
static void add_legacy_peer(const uint8_t *peer_mac)
{
    if (is_legacy_peer(peer_mac)) {
        return;  /* Already in list */
    }
    if (s_num_legacy_peers < MAX_LEGACY_PEERS) {
        memcpy(s_legacy_peers[s_num_legacy_peers], peer_mac, ETH_ALEN);
        s_num_legacy_peers++;
        ESP_LOGD(TAG, "Added legacy peer "MACSTR" to list (no NDPE support)", MAC2STR(peer_mac));
    } else {
        ESP_LOGW(TAG, "Legacy peers list full, cannot add "MACSTR, MAC2STR(peer_mac));
    }
}

static int add_ssi_gsp_attr(uint8_t *buf)
{
    wifi_nan_wfa_ssi_t *wfa_ssi = (wifi_nan_wfa_ssi_t *)buf;
    uint8_t oui_wfa[WIFI_OUI_LEN] = {0x50, 0x6F, 0x9A};

    memcpy(wfa_ssi->wfa_oui, oui_wfa, WIFI_OUI_LEN);
    wfa_ssi->proto = WIFI_SVC_PROTO_GENERIC;

    return sizeof(wifi_nan_wfa_ssi_t);
}

/**
 * @brief Helper function to add a TLV sub-attribute to SSI buffer
 *
 * @param buf Buffer to write to
 * @param offset Current offset in buffer
 * @param max_len Maximum buffer length
 * @param sub_attr_id Sub-attribute ID
 * @param value Pointer to value data
 * @param value_len Length of value data
 * @return Number of bytes written, or -1 on error
 */
static int add_gsp_subattr(uint8_t *buf, uint8_t sub_attr_id, const void *payload, uint16_t len)
{
    /* TLV format: 1 byte ID + 2 bytes Length + N bytes Value */
    uint16_t total_len = GSP_SUBATTR_HDR_LEN + len;
    uint8_t *ptr = buf;

    *ptr++ = sub_attr_id;
    *((uint16_t *)ptr) = len;
    ptr += sizeof(uint16_t);
    memcpy(ptr, payload, len);

    return total_len;
}

/**
 * @brief Parse GSP sub-attributes from SSI buffer for PTR query
 *
 * This function parses the TLV-encoded GSP sub-attributes and extracts
 * service name, instance name, and TXT info.
 *
 * @param ssi SSI buffer to parse
 * @param ssi_len Length of SSI buffer
 * @param service_name_out Output pointer to service name (points into ssi buffer)
 * @param service_name_len_out Output length of service name
 * @param instance_name_out Output pointer to instance name (points into ssi buffer)
 * @param instance_name_len_out Output length of instance name
 * @param txt_info_out Output pointer to TXT info (points into ssi buffer)
 * @param txt_info_len_out Output length of TXT info
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t parse_gsp_subattribute_for_ptr_query(const uint8_t *ssi, uint16_t ssi_len,
                                                       const uint8_t **service_name_out, uint16_t *service_name_len_out,
                                                       const uint8_t **instance_name_out, uint16_t *instance_name_len_out,
                                                       const uint8_t **txt_info_out, uint16_t *txt_info_len_out)
{
    if (ssi == NULL || ssi_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Initialize output pointers to NULL */
    if (service_name_out) *service_name_out = NULL;
    if (service_name_len_out) *service_name_len_out = 0;
    if (instance_name_out) *instance_name_out = NULL;
    if (instance_name_len_out) *instance_name_len_out = 0;
    if (txt_info_out) *txt_info_out = NULL;
    if (txt_info_len_out) *txt_info_len_out = 0;

    /* Skip the wifi_nan_wfa_ssi_t header (OUI + proto) */
    uint16_t offset = sizeof(wifi_nan_wfa_ssi_t);
    if (offset > ssi_len) {
        ESP_LOGE(TAG, "SSI buffer too small to contain WFA header");
        return ESP_ERR_INVALID_SIZE;
    }
    while (offset + 3 <= ssi_len) {  /* Need at least 3 bytes for TLV header */
        uint8_t sub_attr_id = ssi[offset];
        uint16_t value_len = ssi[offset + 1] | (ssi[offset + 2] << 8);
        offset += 3;

        /* Check if we have enough data for the value */
        if (offset + value_len > ssi_len) {
            ESP_LOGE(TAG, "Invalid SSI: value length exceeds buffer size");
            return ESP_ERR_INVALID_SIZE;
        }

        const uint8_t *value = &ssi[offset];

        /* Extract the sub-attributes we're interested in */
        switch (sub_attr_id) {
            case GSP_SUBATTR_SERVICE_NAME:
                if (service_name_out) *service_name_out = value;
                if (service_name_len_out) *service_name_len_out = value_len;
                ESP_LOGI(TAG, "Found Service Name (len=%u)", value_len);
                break;

            case GSP_SUBATTR_INSTANCE_NAME:
                if (instance_name_out) *instance_name_out = value;
                if (instance_name_len_out) *instance_name_len_out = value_len;
                ESP_LOGI(TAG, "Found Instance Name (len=%u)", value_len);
                break;

            case GSP_SUBATTR_TEXTINFO:
                if (txt_info_out) *txt_info_out = value;
                if (txt_info_len_out) *txt_info_len_out = value_len;
                ESP_LOGI(TAG, "Found TXT Info (len=%u)", value_len);
                break;

            default:
                ESP_LOGD(TAG, "Skipping sub-attribute ID 0x%02X (len=%u)", sub_attr_id, value_len);
                break;
        }

        offset += value_len;
    }

    return ESP_OK;
}

/**
 * @brief Parse SSI for PTR query and add to linked list
 *
 * This function parses the Service Specific Info from a NAN service match event,
 * extracts the PTR record information, and creates a linked list node to store it.
 *
 * @param nmi Peer's NAN Management Interface MAC address
 * @param ssi Service Specific Info buffer
 * @param ssi_len Length of SSI buffer
 * @param publish_id Peer's NAN publish ID
 * @param subscribe_id Our NAN subscribe ID
 * @param ndpe_support Whether publisher supports NDPE (SSI in NDP frames) - only used in ESP-IDF >= 6.1
 * @return ESP_OK on success, error code otherwise
 */
#if WA_PAIRING_SUPPORTED
/**
 * @brief Copy a TXT value into a fixed-size field, truncating to fit.
 */
static void copy_pairing_field(char *dst, size_t dst_sz, const char *src, size_t src_len)
{
    size_t n = (src_len < dst_sz - 1) ? src_len : dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/**
 * @brief Parse vendorName / modelName / pairingName entries from RFC 6763 TXT info
 *        into a wa_pairing_info_t.
 */
static void parse_pairing_info_from_txt(wa_pairing_info_t *info,
                                        const uint8_t *txt_info_ptr, uint16_t txt_info_len)
{
    if (info == NULL || txt_info_ptr == NULL || txt_info_len == 0) {
        return;
    }

    const uint8_t *p = txt_info_ptr;
    const uint8_t *end = txt_info_ptr + txt_info_len;
    while (p < end) {
        uint8_t entry_len = *p++;
        if (p + entry_len > end) break;

        const uint8_t *eq = memchr(p, '=', entry_len);
        if (eq != NULL) {
            size_t key_len = (size_t)(eq - p);
            const uint8_t *val = eq + 1;
            size_t val_len = (size_t)(entry_len - key_len - 1);

            if (key_len == strlen("vendorName") && memcmp(p, "vendorName", key_len) == 0) {
                copy_pairing_field(info->vendor_name, sizeof(info->vendor_name), (const char *)val, val_len);
            } else if (key_len == strlen("modelName") && memcmp(p, "modelName", key_len) == 0) {
                copy_pairing_field(info->model_name, sizeof(info->model_name), (const char *)val, val_len);
            } else if (key_len == strlen("pairingName") && memcmp(p, "pairingName", key_len) == 0) {
                copy_pairing_field(info->pairing_name, sizeof(info->pairing_name), (const char *)val, val_len);
            }
        }
        p += entry_len;
    }
}
#endif /* WA_PAIRING_SUPPORTED */

#if WA_PAIRING_SUPPORTED
static esp_err_t parse_ssi_for_ptr_query(uint8_t nmi[6], const uint8_t *ssi, uint16_t ssi_len,
                                         uint8_t publish_id, uint8_t subscribe_id, bool ndpe_support,
                                         wa_bootstrap_method_t selected_method, wa_security_mode_t mode,
                                         bool already_paired, wa_peer_record_t **out_record)
#else
static esp_err_t parse_ssi_for_ptr_query(uint8_t nmi[6], const uint8_t *ssi, uint16_t ssi_len,
                                         uint8_t publish_id, uint8_t subscribe_id, bool ndpe_support,
                                         wa_bootstrap_method_t selected_method, wa_security_mode_t mode,
                                         wa_peer_record_t **out_record)
#endif
{
    if (out_record != NULL) {
        *out_record = NULL;
    }

    if (ssi == NULL || ssi_len == 0) {
        ESP_LOGE(TAG, "Invalid SSI data");
        return ESP_ERR_INVALID_ARG;
    }

    /* Parse the GSP sub-attributes */
    const uint8_t *service_name_ptr = NULL;
    uint16_t service_name_len = 0;
    const uint8_t *instance_name_ptr = NULL;
    uint16_t instance_name_len = 0;
    const uint8_t *txt_info_ptr = NULL;
    uint16_t txt_info_len = 0;

    esp_err_t ret = parse_gsp_subattribute_for_ptr_query(
        ssi, ssi_len,
        &service_name_ptr, &service_name_len,
        &instance_name_ptr, &instance_name_len,
        &txt_info_ptr, &txt_info_len
    );

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to parse GSP sub-attributes");
        return ret;
    }

    /* Create a new linked list node */
    wa_peer_record_t *record = calloc(1, sizeof(wa_peer_record_t));
    if (record == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for PTR record");
        return ESP_ERR_NO_MEM;
    }

    /* Allocate and copy service name if present */
    if (service_name_ptr != NULL && service_name_len > 0) {
        record->service_name = malloc(service_name_len + 1);
        if (record->service_name == NULL) {
            free(record);
            ESP_LOGE(TAG, "Failed to allocate memory for service name");
            return ESP_ERR_NO_MEM;
        }
        memcpy(record->service_name, service_name_ptr, service_name_len);
        record->service_name[service_name_len] = '\0';
    }

    /* Allocate and copy instance name if present */
    if (instance_name_ptr != NULL && instance_name_len > 0) {
        record->instance_name = malloc(instance_name_len + 1);
        if (record->instance_name == NULL) {
            free(record->service_name);
            free(record);
            ESP_LOGE(TAG, "Failed to allocate memory for instance name");
            return ESP_ERR_NO_MEM;
        }
        memcpy(record->instance_name, instance_name_ptr, instance_name_len);
        record->instance_name[instance_name_len] = '\0';
    }

#if WA_PAIRING_SUPPORTED
    /* Parse pairing-related TXT entries (vendorName / modelName / pairingName) */
    parse_pairing_info_from_txt(&record->pairing_info, txt_info_ptr, txt_info_len);
#else
    (void)txt_info_ptr;
    (void)txt_info_len;
#endif

    /* Store IDs and flags */
    record->publish_id = publish_id;
    record->subscribe_id = subscribe_id;
    record->ndpe_support = ndpe_support;
    record->srv_received = false;
    record->selected_method = selected_method;
    record->mode = mode;
#if WA_PAIRING_SUPPORTED
    record->already_paired = already_paired;
#endif
    memcpy(record->nmi_addr, nmi, 6);

    /* Add to the head of the doubly linked list */
    wa_sd_lock_peers();
    record->prev = NULL;
    record->next = s_ptr_records_head;
    if (s_ptr_records_head != NULL) {
        s_ptr_records_head->prev = record;
    }
    s_ptr_records_head = record;
    wa_sd_unlock_peers();

#if WA_PAIRING_SUPPORTED
    ESP_LOGI(TAG, "Added PTR record: service=%s, instance=%s, publish_id=%u, subscribe_id=%u, ndpe=%d, already_paired=%d",
             record->service_name ? record->service_name : "NULL",
             record->instance_name ? record->instance_name : "NULL",
             record->publish_id, record->subscribe_id, record->ndpe_support,
             record->already_paired);
#else
    ESP_LOGI(TAG, "Added PTR record: service=%s, instance=%s, publish_id=%u, subscribe_id=%u, ndpe=%d",
             record->service_name ? record->service_name : "NULL",
             record->instance_name ? record->instance_name : "NULL",
             record->publish_id, record->subscribe_id, record->ndpe_support);
#endif

    if (out_record != NULL) {
        *out_record = record;
    }

    return ESP_OK;
}

/**
 * @brief Parse SSI for SRV/AAAA record from NDP confirm event
 *
 * This function parses the Service Specific Info from a NDP confirm event,
 * extracts the SRV record information (port and hostname).
 *
 * @param ssi Service Specific Info buffer
 * @param ssi_len Length of SSI buffer
 * @param port_out Output pointer to store port number
 * @param hostname_out Output buffer to store hostname (caller must allocate)
 * @param hostname_len Maximum length of hostname buffer
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t parse_ssi_for_srv_aaaa(const uint8_t *ssi, uint16_t ssi_len,
                                        uint16_t *port_out, char *hostname_out, size_t hostname_len)
{
    if (ssi == NULL || ssi_len == 0) {
        ESP_LOGE(TAG, "Invalid SSI data");
        return ESP_ERR_INVALID_ARG;
    }

    /* Initialize outputs */
    if (port_out) *port_out = 0;
    if (hostname_out && hostname_len > 0) hostname_out[0] = '\0';

    /* Skip the wifi_nan_wfa_ssi_t header (OUI + proto) */
    uint16_t offset = sizeof(wifi_nan_wfa_ssi_t);
    if (offset > ssi_len) {
        ESP_LOGE(TAG, "SSI buffer too small to contain WFA header");
        return ESP_ERR_INVALID_SIZE;
    }

    bool port_found = false;
    bool hostname_found = false;

    while (offset + 3 <= ssi_len) {  /* Need at least 3 bytes for TLV header */
        uint8_t sub_attr_id = ssi[offset];
        uint16_t value_len = ssi[offset + 1] | (ssi[offset + 2] << 8);
        offset += 3;

        /* Check if we have enough data for the value */
        if (offset + value_len > ssi_len) {
            ESP_LOGE(TAG, "Invalid SSI: value length exceeds buffer size");
            return ESP_ERR_INVALID_SIZE;
        }

        const uint8_t *value = &ssi[offset];

        /* Extract the sub-attributes we're interested in */
        switch (sub_attr_id) {
            case GSP_SUBATTR_TRANSPORT_PORT:
                if (port_out && value_len == 2) {
                    *port_out = value[0] | (value[1] << 8);
                    port_found = true;
                    ESP_LOGI(TAG, "Found Transport Port: %u", *port_out);
                }
                break;

            case GSP_SUBATTR_INSTANCE_NAME:
                if (hostname_out && hostname_len > 0) {
                    size_t copy_len = (value_len < hostname_len - 1) ? value_len : (hostname_len - 1);
                    memcpy(hostname_out, value, copy_len);
                    hostname_out[copy_len] = '\0';
                    hostname_found = true;
                    ESP_LOGI(TAG, "Found Hostname: %s", hostname_out);
                }
                break;

            default:
                ESP_LOGD(TAG, "Skipping sub-attribute ID 0x%02X (len=%u)", sub_attr_id, value_len);
                break;
        }

        offset += value_len;
    }

    if (!port_found || !hostname_found) {
        ESP_LOGW(TAG, "SRV record parsing incomplete: port_found=%d, hostname_found=%d",
                 port_found, hostname_found);
    }

    return ESP_OK;
}

/**
 * @brief Create SSI for PTR record (Publish/Subscribe instance)
 *
 * This creates the Service Specific Info for a PTR response containing:
 * - Service Name (optional, DNS-SD Service Type)
 * - Instance Name (DNS-SD Instance Name)
 * - TextInfo (TXT record fields)
 *
 * @param service_name DNS-SD Service Type (e.g., "_ipp._tcp")
 * @param instance_name DNS-SD Instance Name (e.g., "My Cool Printer")
 * @param txt TXT record buffer (already formatted per RFC 6763)
 * @param txt_len Length of TXT record buffer
 * @param ssi_out Output buffer for SSI (caller must free)
 * @param ssi_len_out Output length of SSI
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t get_ssi_for_ptr_record(const char *service_name, const char *instance_name,
                                        const uint8_t *txt, uint16_t txt_len,
                                        wa_security_mode_t mode,
                                        uint8_t **ssi_out, uint16_t *ssi_len_out)
{
    if (instance_name == NULL || ssi_out == NULL || ssi_len_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Allocate buffer for SSI */
    uint16_t ssi_len = sizeof(wifi_nan_wfa_ssi_t);

    if (mode == WA_SEC_OPEN || mode == WA_SEC_PWD) {
        ssi_len += strlen(service_name) + GSP_SUBATTR_HDR_LEN
                   + strlen(instance_name) + GSP_SUBATTR_HDR_LEN;
    }

    if (txt && txt_len > 0)
        ssi_len += txt_len + GSP_SUBATTR_HDR_LEN;

    uint8_t *ssi = calloc(1, ssi_len);
    if (ssi == NULL) {
        ESP_LOGE(TAG, "Failed to allocate SSI buffer");
        return ESP_ERR_NO_MEM;
    }

    uint8_t *ssi_ptr = ssi;

    ssi_ptr += add_ssi_gsp_attr(ssi_ptr);

    if (mode == WA_SEC_OPEN || mode == WA_SEC_PWD) {
        /* Add Service Name sub-attribute */
        ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_SERVICE_NAME,
                                   service_name, strlen(service_name));

        /* Add Instance Name sub-attribute */
        ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_INSTANCE_NAME,
                                  instance_name, strlen(instance_name));
    }

    /* Add TextInfo sub-attribute if TXT records provided */
    if (txt && txt_len > 0) {
        ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_TEXTINFO,
                                   txt, txt_len);
    }

    *ssi_out = ssi;
    *ssi_len_out = ssi_len;

    ESP_LOGI(TAG, "Created PTR record SSI: service=%s, instance=%s, len=%u",
             service_name ? service_name : "NULL", instance_name, ssi_len);

    return ESP_OK;
}

/**
 * @brief Create SSI for SRV record (Data Path Response)
 *
 * This creates the Service Specific Info for an SRV/AAAA response containing:
 * - Transport Port (port number)
 * - Service Name (DNS-SD service type)
 *
 * @param service_name DNS-SD service name (e.g., "_ipp._tcp")
 * @param port Port number where service is listening
 * @param addr IPv6 address (currently unused, conveyed via NDI/IPv6 Link Local TLV)
 * @param ssi_out Output buffer for SSI (caller must free)
 * @param ssi_len_out Output length of SSI
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t get_ssi_for_srv_record(const char *service_name, uint16_t port,
                                        uint8_t **ssi_out, uint16_t *ssi_len_out)
{
    if (service_name == NULL || ssi_out == NULL || ssi_len_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Allocate buffer for SSI */
    uint16_t ssi_len = sizeof(wifi_nan_wfa_ssi_t)
                       + strlen(service_name) + GSP_SUBATTR_HDR_LEN //Service Name sub-attr
                       + 2 + GSP_SUBATTR_HDR_LEN  //Transport Port sub-attr
                       + 1 + GSP_SUBATTR_HDR_LEN; //Transport Protocol sub-attr
    uint8_t *ssi = calloc(1, ssi_len);
    if (ssi == NULL) {
        ESP_LOGE(TAG, "Failed to allocate SSI buffer");
        return ESP_ERR_NO_MEM;
    }

    uint8_t *ssi_ptr = ssi;

    ssi_ptr += add_ssi_gsp_attr(ssi_ptr);

    /* Add Transport Port sub-attribute */
    ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_TRANSPORT_PORT,
                              &port, sizeof(port));
    uint8_t val = 0x11; //UDP
    ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_TRANSPORT_PROTOCOL,
                               &val, 1);

    /* Add Service Name sub-attribute */
    ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_SERVICE_NAME,
                               service_name, strlen(service_name));

    *ssi_out = ssi;
    *ssi_len_out = ssi_len;

    ESP_LOGI(TAG, "Created SRV record SSI: service_name=%s, port=%u, len=%u",
             service_name, port, ssi_len);

    return ESP_OK;
}

#if WA_PAIRING_SUPPORTED
static wa_peer_record_t *find_ptr_record_by_mac(const uint8_t *peer_mac);
static esp_err_t wa_sd_add_paired_rematch_peer(const uint8_t nmi[6], uint8_t publish_id,
                                              uint8_t subscribe_id, bool ndpe_support,
                                              wa_bootstrap_method_t selected_method,
                                              wa_security_mode_t mode);
#endif

/**
 * @brief Event handler for NAN service match
 *
 * When a service match occurs, stores the PTR record information.
 * If publisher doesn't support NDPE, sends Follow-up with empty GSP to request SRV record.
 */
static void nan_svc_match_event_handler(void *arg, esp_event_base_t event_base,
                                        int32_t event_id, void *event_data)
{
    bool ndpe_support = false;
    if (event_data == NULL) {
        return;
    }

    wifi_event_nan_svc_match_t *evt = (wifi_event_nan_svc_match_t *)event_data;

#if WA_NDPE_SUPPORT
    ndpe_support = evt->ndpe_support;
#endif

    /* Resolve the discover service this match belongs to (by our subscribe id) */
    wa_service_ctx_t *ctx = wa_ctx_resolve(evt->subscribe_id, WA_ROLE_DISCOVER);
    wa_security_mode_t mode = (ctx != NULL) ? ctx->security.mode : WA_SEC_OPEN;

    wa_bootstrap_method_t method = WA_BOOTSTRAP_NONE;
#if WA_PAIRING_SUPPORTED
    /* pairing_setup / bootstrapping_methods exist only in pairing-capable IDF */
    method = wa_select_bootstrap_method(mode, evt->pairing_setup, evt->bootstrapping_methods);
    ESP_LOGI(TAG, "Pairing advertised: setup=%u, peer_methods=0x%x, selected=%d",
             evt->pairing_setup, evt->bootstrapping_methods, method);
#endif

#if WA_PAIRING_SUPPORTED
    ESP_LOGI(TAG, "NAN Service Match: Peer "MACSTR" [Subscribe ID: %d, Publish ID: %d], Datapath %d, NDPE %d, already_paired=%u, selected=%d",
             MAC2STR(evt->pub_if_mac), evt->subscribe_id, evt->publish_id, evt->datapath_reqd,
             ndpe_support, evt->already_paired, method);
#else
    ESP_LOGI(TAG, "NAN Service Match: Peer "MACSTR" [Subscribe ID: %d, Publish ID: %d], Datapath %d, NDPE %d, selected=%d",
             MAC2STR(evt->pub_if_mac), evt->subscribe_id, evt->publish_id, evt->datapath_reqd,
             ndpe_support, method);
#endif

    /* If discovery was configured to stop on the first match, ignore any
     * further matches once the first peer has been delivered to the callback. */
    if (ctx != NULL && ctx->stop_on_first_match && ctx->first_match_delivered) {
        ESP_LOGI(TAG, "stop_on_first_match: ignoring additional peer match");
        return;
    }

    if (evt->ssi_len > 0) {
        ESP_LOGI(TAG, "Service Specific Info:");
        ESP_LOG_BUFFER_HEXDUMP(TAG, evt->ssi, evt->ssi_len, ESP_LOG_INFO);

        /* Parse and store the PTR record information */
        wa_peer_record_t *new_record = NULL;
#if WA_PAIRING_SUPPORTED
        esp_err_t ret = parse_ssi_for_ptr_query(evt->pub_if_mac, evt->ssi, evt->ssi_len,
                                                 evt->publish_id, evt->subscribe_id, ndpe_support,
                                                 method, mode, evt->already_paired, &new_record);
#else
        esp_err_t ret = parse_ssi_for_ptr_query(evt->pub_if_mac, evt->ssi, evt->ssi_len,
                                                 evt->publish_id, evt->subscribe_id, ndpe_support,
                                                 method, mode, &new_record);
#endif
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to parse SSI for PTR query: %s", esp_err_to_name(ret));
            return;
        }

        /*
         * Live discovery: invoke the user callback immediately with the peer
         * just matched (the head of the doubly linked list). The callback may
         * walk ->next to reach peers discovered earlier in this window.
         */
        if (ctx != NULL && ctx->role == WA_ROLE_DISCOVER && ctx->callback != NULL) {
            ctx->first_match_delivered = true;
            ctx->callback((wa_matched_peer_t *)new_record);
        }
    }
#if WA_PAIRING_SUPPORTED
    /* After stop/restart subscribe, an already-paired rematch often has no SSI
     * (no PTR/instance name). Seed a minimal peer record so PASN verify/NDP work. */
    else if (evt->already_paired) {
        esp_err_t ret = wa_sd_add_paired_rematch_peer(evt->pub_if_mac, evt->publish_id,
                                                       evt->subscribe_id, ndpe_support,
                                                       method, mode);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to add already-paired rematch peer: %s", esp_err_to_name(ret));
            return;
        }

        /*
         * Live discovery: deliver the already-paired peer to the callback now,
         * the same way the SSI path does. The record was just added/updated by
         * wa_sd_add_paired_rematch_peer(), so resolve it by MAC to pass it on.
         */
        if (ctx != NULL && ctx->role == WA_ROLE_DISCOVER && ctx->callback != NULL) {
            wa_sd_lock_peers();
            wa_peer_record_t *paired_record = find_ptr_record_by_mac(evt->pub_if_mac);
            ESP_LOGI(TAG, "stop_on_first_match: already-paired peer matched, delivering to callback");
            ctx->first_match_delivered = true;
            /* Callback must not block or call blocking wifi_aware_* APIs. */
            ctx->callback((wa_matched_peer_t *)paired_record);
            wa_sd_unlock_peers();
        }
    }
#endif

    /*
     * If publisher doesn't support NDPE, send Follow-up with empty GSP to request SRV record.
     *
     * Skipped in Android compat mode: follow-up exchanges are unreliable against
     * Android peers, so the datapath is initiated directly after discovery and
     * the SRV record (transport port) is taken from the NDP confirm SSI instead.
     */
    if (s_compat_mode == WA_COMPAT_ANDROID) {
        ESP_LOGI(TAG, "Android compat mode: skipping SRV Follow-up, proceeding directly to NDP");
        return;
    }

    if (!ndpe_support) {
        ESP_LOGI(TAG, "Publisher doesn't support NDPE, sending Follow-up to request SRV record");

        /* Create empty GSP SSI (just WFA OUI + GSP protocol type) */
        uint8_t empty_gsp_ssi[sizeof(wifi_nan_wfa_ssi_t)];
        add_ssi_gsp_attr(empty_gsp_ssi);

        /* Send Follow-up with empty GSP */
        wifi_nan_followup_params_t fup = {0};
        fup.inst_id = evt->subscribe_id;
        fup.peer_inst_id = evt->publish_id;
        memcpy(fup.peer_mac, evt->pub_if_mac, ETH_ALEN);
        fup.ssi = empty_gsp_ssi;
        fup.ssi_len = sizeof(wifi_nan_wfa_ssi_t);

        esp_err_t ret = esp_wifi_nan_send_message(&fup);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send Follow-up for SRV query: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "Sent empty GSP Follow-up to "MACSTR" for SRV record", MAC2STR(evt->pub_if_mac));
        }
    }
}

/**
 * @brief Find PTR record by peer MAC address
 * @param peer_mac Peer's MAC address
 * @return Pointer to wa_peer_record_t or NULL if not found
 */
static wa_peer_record_t *find_ptr_record_by_mac(const uint8_t *peer_mac)
{
    wa_peer_record_t *current = s_ptr_records_head;
    while (current != NULL) {
        if (memcmp(current->nmi_addr, peer_mac, ETH_ALEN) == 0) {
            return current;
        }
        current = current->next;
    }
    return NULL;
}

#if WA_PAIRING_SUPPORTED
/**
 * Re-subscribe service match for an already paired peer may carry no SSI (no PTR
 * in the match frame). Create a minimal peer record so pairing/NDP can proceed.
 */
static esp_err_t wa_sd_add_paired_rematch_peer(const uint8_t nmi[6], uint8_t publish_id,
                                              uint8_t subscribe_id, bool ndpe_support,
                                              wa_bootstrap_method_t selected_method,
                                              wa_security_mode_t mode)
{
    wa_sd_lock_peers();
    wa_peer_record_t *existing = find_ptr_record_by_mac(nmi);

    if (existing) {
        existing->publish_id = publish_id;
        existing->subscribe_id = subscribe_id;
        existing->ndpe_support = ndpe_support;
        existing->selected_method = selected_method;
        existing->mode = mode;
        existing->already_paired = true;
        wa_sd_unlock_peers();
        return ESP_OK;
    }

    wa_peer_record_t *record = calloc(1, sizeof(wa_peer_record_t));
    if (record == NULL) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Failed to allocate memory for already-paired rematch peer");
        return ESP_ERR_NO_MEM;
    }

    record->publish_id = publish_id;
    record->subscribe_id = subscribe_id;
    record->ndpe_support = ndpe_support;
    record->selected_method = selected_method;
    record->mode = mode;
    record->already_paired = true;
    record->srv_received = false;
    memcpy(record->nmi_addr, nmi, 6);

    record->next = s_ptr_records_head;
    s_ptr_records_head = record;
    wa_sd_unlock_peers();

    ESP_LOGI(TAG, "Added already-paired rematch peer: publish_id=%u, subscribe_id=%u",
             publish_id, subscribe_id);
    return ESP_OK;
}
#endif

/**
 * @brief Event handler for NAN receive (follow-up messages)
 * 
 * Handles two scenarios:
 * 1. Publisher side: Receives empty GSP from subscriber → responds with SRV record
 * 2. Subscriber side: Receives SRV record from publisher → stores port/hostname
 */
static void nan_receive_event_handler(void *arg, esp_event_base_t event_base,
                                      int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }

    wifi_event_nan_receive_t *evt = (wifi_event_nan_receive_t *)event_data;
    
    if (evt->ssi_len == 0) {
        ESP_LOGD(TAG, "Received follow-up from Peer "MACSTR" without SSI", MAC2STR(evt->peer_if_mac));
        return;
    }

    ESP_LOGI(TAG, "Received follow-up from Peer "MACSTR" [Our ID: %d, Peer ID: %d], SSI len: %u",
             MAC2STR(evt->peer_if_mac), evt->inst_id, evt->peer_inst_id, evt->ssi_len);
    ESP_LOG_BUFFER_HEXDUMP(TAG, evt->ssi, evt->ssi_len, ESP_LOG_DEBUG);

    /* Check if it's a WFA-defined SSI with Generic Service Protocol */
    if (evt->ssi_len < sizeof(wifi_nan_wfa_ssi_t)) {
        ESP_LOGD(TAG, "Follow-up SSI too short for WFA header");
        return;
    }

    wifi_nan_wfa_ssi_t *wfa_ssi = (wifi_nan_wfa_ssi_t *)evt->ssi;
    uint8_t oui_wfa[WIFI_OUI_LEN] = {0x50, 0x6F, 0x9A};
    
    if (memcmp(wfa_ssi->wfa_oui, oui_wfa, WIFI_OUI_LEN) != 0) {
        ESP_LOGD(TAG, "Follow-up SSI is not WFA-defined, ignoring");
        return;
    }

    if (wfa_ssi->proto != WIFI_SVC_PROTO_GENERIC) {
        ESP_LOGD(TAG, "Follow-up SSI protocol is not GSP (proto=%d), ignoring", wfa_ssi->proto);
        return;
    }

    /* Case 1: Empty GSP (4 bytes) - Subscriber requesting SRV record (we are publisher) */
    if (evt->ssi_len == sizeof(wifi_nan_wfa_ssi_t)) {
        wa_service_ctx_t *pub_info = wa_ctx_resolve(evt->inst_id, WA_ROLE_ADVERTISE);
        if (pub_info == NULL) {
            ESP_LOGD(TAG, "Empty GSP received but no published service for ID=%d", evt->inst_id);
            return;
        }

        ESP_LOGI(TAG, "SRV query received (empty GSP), responding with SRV record (host=%s, port=%u)",
                 pub_info->hostname, pub_info->port);

        /* Create and send SRV record */
        uint8_t *srv_ssi = NULL;
        uint16_t srv_ssi_len = 0;
        esp_err_t ret = get_ssi_for_srv_record(pub_info->service_name, pub_info->port, &srv_ssi, &srv_ssi_len);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create SRV record SSI");
            return;
        }

        wifi_nan_followup_params_t fup_resp = {0};
        fup_resp.inst_id = evt->inst_id;
        fup_resp.peer_inst_id = evt->peer_inst_id;
        memcpy(fup_resp.peer_mac, evt->peer_if_mac, ETH_ALEN);
        fup_resp.ssi = srv_ssi;
        fup_resp.ssi_len = srv_ssi_len;

        ret = esp_wifi_nan_send_message(&fup_resp);
        free(srv_ssi);

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send Follow-up response: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "Sent SRV record via Follow-up to "MACSTR, MAC2STR(evt->peer_if_mac));
            add_legacy_peer(evt->peer_if_mac);
        }
        return;
    }

    /* Case 2: SSI with GSP sub-attributes - SRV record response (we are subscriber) */
    /* Find PTR record for this peer */
    wa_sd_lock_peers();
    wa_peer_record_t *ptr_record = find_ptr_record_by_mac(evt->peer_if_mac);
    if (ptr_record == NULL) {
        wa_sd_unlock_peers();
        ESP_LOGD(TAG, "No PTR record found for peer "MACSTR", ignoring SRV response", MAC2STR(evt->peer_if_mac));
        return;
    }

    /* Parse SRV record (port and hostname) */
    uint16_t port = 0;
    char hostname[64] = {0};
    esp_err_t ret = parse_ssi_for_srv_aaaa(evt->ssi, evt->ssi_len, &port, hostname, sizeof(hostname));
    if (ret != ESP_OK) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Failed to parse SRV record from follow-up: %s", esp_err_to_name(ret));
        return;
    }

    /* Store in PTR record */
    ptr_record->port = port;
    strncpy(ptr_record->hostname, hostname, sizeof(ptr_record->hostname) - 1);
    ptr_record->hostname[sizeof(ptr_record->hostname) - 1] = '\0';
    ptr_record->srv_received = true;

    ESP_LOGI(TAG, "Received SRV record via Follow-up: host=%s, port=%u", ptr_record->hostname, ptr_record->port);
    wa_sd_unlock_peers();
}

/**
 * @brief Event handler for NDP indication (incoming datapath request)
 * 
 * Handles both NDPE-capable clients (SSI in NDP Response) and legacy clients
 * (SRV record already sent via Follow-up, as they can't receive SSI in NDP Response).
 * For backward compatibility, we still include SSI in NDP Response for NDPE-capable peers.
 * 
 * Note: SSI in NDP Response (NDPE) is only supported in ESP-IDF > 6.0.0.
 * For older versions, SRV record is always sent via Follow-up mechanism.
 */
static void nan_ndp_indication_event_handler(void *arg, esp_event_base_t event_base,
                                             int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }

    wifi_event_ndp_indication_t *evt = (wifi_event_ndp_indication_t *)event_data;
    ESP_LOGI(TAG, "NDP Indication: Peer "MACSTR" [NDP ID: %d, Service ID: %d]",
             MAC2STR(evt->peer_nmi), evt->ndp_id, evt->publish_id);

    /* Accept incoming datapath request */
    wifi_nan_datapath_resp_t ndp_resp = {0};
    ndp_resp.accept = true;
    ndp_resp.ndp_id = evt->ndp_id;
    memcpy(ndp_resp.peer_mac, evt->peer_nmi, ETH_ALEN);

#if WA_NDPE_SUPPORT
    /* Get own MAC address to derive IPv6 link-local address */
    uint8_t own_mac[ETH_ALEN];
    esp_err_t ret = esp_wifi_get_mac(WIFI_IF_NAN, own_mac);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get NAN MAC address: %s", esp_err_to_name(ret));
        return;
    }

    /* Find published service info by publish_id */
    wa_service_ctx_t *pub_info = wa_ctx_resolve(evt->publish_id, WA_ROLE_ADVERTISE);

    /* Check if this peer already received SRV record via Follow-up (legacy peer without NDPE) */
    if (is_legacy_peer(evt->peer_nmi)) {
        /* Legacy peer - already has SRV record, don't include SSI */
        ESP_LOGI(TAG, "NDP from legacy peer "MACSTR" - SRV already sent via Follow-up",
                 MAC2STR(evt->peer_nmi));
        ndp_resp.ssi = NULL;
        ndp_resp.ssi_len = 0;
    } else {
        /* ESP client with NDPE support - include SRV record in NDP Response */
        if (pub_info == NULL) {
            ESP_LOGE(TAG, "No published service info for publish_id=%u", evt->publish_id);
            return;
        }
        uint16_t port = pub_info->port;

        uint8_t *ssi = NULL;
        uint16_t ssi_len = 0;
        ret = get_ssi_for_srv_record(pub_info->service_name, port, &ssi, &ssi_len);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create SSI for SRV record");
            return;
        }
        ndp_resp.ssi = ssi;
        ndp_resp.ssi_len = ssi_len;

        ret = esp_wifi_nan_datapath_resp(&ndp_resp);

        /* Free SSI buffer */
        free(ssi);

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to respond to NDP request: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "Accepted NDP from ESP peer "MACSTR" with SRV record (host=%s, port=%u)",
                     MAC2STR(evt->peer_nmi), pub_info->service_name, port);
        }
        return;
    }

    ret = esp_wifi_nan_datapath_resp(&ndp_resp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to respond to NDP request: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Accepted NDP from legacy peer "MACSTR, MAC2STR(evt->peer_nmi));
    }
#else
    /* NDPE not supported, SRV record sent via Follow-up */
    /* Just accept the NDP without SSI (ssi/ssi_len members don't exist in older ESP-IDF) */
    esp_err_t ret = esp_wifi_nan_datapath_resp(&ndp_resp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to respond to NDP request: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Accepted NDP from peer "MACSTR" (NDPE not supported in this ESP-IDF version)",
                 MAC2STR(evt->peer_nmi));
    }
#endif
}

/**
 * @brief Event handler for NDP confirm (datapath established)
 */
static void nan_ndp_confirm_event_handler(void *arg, esp_event_base_t event_base,
                                          int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }

    wifi_event_ndp_confirm_t *evt = (wifi_event_ndp_confirm_t *)event_data;

    /* Find the PTR record by ndp_id */
    wa_sd_lock_peers();
    wa_peer_record_t *current = s_ptr_records_head;
    wa_peer_record_t *found_record = NULL;

    while (current != NULL) {
        if (!memcmp(current->nmi_addr, evt->peer_nmi, 6)) {
            found_record = current;
            break;
        }
        current = current->next;
    }

    if (evt->status == NDP_STATUS_ACCEPTED) {
        ESP_LOGI(TAG, "NDP Confirmed: Peer "MACSTR" [NDP ID: %d]",
                 MAC2STR(evt->peer_ndi), evt->ndp_id);
        ESP_LOGI(TAG, "Datapath established successfully");

        if (found_record != NULL) {
            found_record->ndp_id = evt->ndp_id;
            memcpy(found_record->ndi_addr, evt->peer_ndi, ETH_ALEN);
#if WA_NDPE_SUPPORT
            /* Store IPv6 address from ipv6_identifier (only available with NDPE support) */
            found_record->ipv6_addr.addr[0] = htonl(0xfe800000ul);
            found_record->ipv6_addr.addr[1] = 0;
            memcpy(&found_record->ipv6_addr.addr[2], &evt->ipv6_identifier, sizeof(evt->ipv6_identifier));
            ESP_LOGI(TAG, "Stored IPv6 address: %s", inet6_ntoa(found_record->ipv6_addr));

            /* Check if SRV record was already received via Follow-up */
            if (found_record->srv_received) {
                ESP_LOGI(TAG, "SRV record already received via Follow-up: host=%s, port=%u",
                         found_record->hostname, found_record->port);
            } else if (evt->ssi_len > 0) {
                /* Parse SRV/AAAA record from SSI */
                uint16_t port = 0;
                char hostname[64] = {0};

                ESP_LOGD(TAG, "Parsing SRV record from NDP Confirm SSI:");
                ESP_LOG_BUFFER_HEXDUMP(TAG, evt->ssi, evt->ssi_len, ESP_LOG_DEBUG);

                esp_err_t ret = parse_ssi_for_srv_aaaa(evt->ssi, evt->ssi_len, &port, hostname, sizeof(hostname));
                if (ret == ESP_OK) {
                    found_record->port = port;
                    strncpy(found_record->hostname, hostname, sizeof(found_record->hostname) - 1);
                    found_record->hostname[sizeof(found_record->hostname) - 1] = '\0';
                    found_record->srv_received = true;

                    ESP_LOGI(TAG, "Stored SRV Record from NDP Confirm: host=%s, port=%u",
                             found_record->hostname, found_record->port);
                } else {
                    ESP_LOGE(TAG, "Failed to parse SRV record: %s", esp_err_to_name(ret));
                }
            } else {
                ESP_LOGW(TAG, "No SRV record available (not received via Follow-up or NDP)");
            }
#else
            /* NDPE not supported: ipv6_identifier and ssi not available in NDP confirm event */
            /* Derive IPv6 link-local address from peer's NDI MAC address */
            esp_wifi_nan_get_ipv6_linklocal_from_mac(&found_record->ipv6_addr, evt->peer_ndi);
            ESP_LOGI(TAG, "Derived IPv6 address from peer NDI: %s", inet6_ntoa(found_record->ipv6_addr));

            /* SRV record should have been received via Follow-up */
            if (found_record->srv_received) {
                ESP_LOGI(TAG, "SRV record already received via Follow-up: host=%s, port=%u",
                         found_record->hostname, found_record->port);
            } else {
                ESP_LOGW(TAG, "No SRV record available (Follow-up may not have completed)");
            }
#endif
        } else {
            ESP_LOGW(TAG, "No PTR record found for peer "MACSTR, MAC2STR(evt->peer_nmi));
        }
    } else {
        ESP_LOGW(TAG, "NDP Rejected by peer "MACSTR" [NDP ID: %d]",
                 MAC2STR(evt->peer_ndi), evt->ndp_id);
    }
    wa_sd_unlock_peers();

    /* Wake any pending wifi_aware_request_connection() with the NDP result.
     * The record (peer IPv6 + port) is fully populated at this point. */
    s_ndp_confirm_status = evt->status;
    if (s_ndp_confirm_sem != NULL) {
        xSemaphoreGive(s_ndp_confirm_sem);
    }
}

/**
 * @brief Event handler for NDP terminated
 */
static void nan_ndp_terminated_event_handler(void *arg, esp_event_base_t event_base,
                                             int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }

    wifi_event_ndp_terminated_t *evt = (wifi_event_ndp_terminated_t *)event_data;
    ESP_LOGI(TAG, "NDP Terminated: [NDP ID: %d]", evt->ndp_id);

    wa_sd_lock_peers();
    wa_peer_record_t *current = s_ptr_records_head;
    while (current != NULL) {
        if (current->ndp_id == evt->ndp_id) {
            current->ndp_id = 0;
            memset(current->ndi_addr, 0, ETH_ALEN);
            memset(&current->ipv6_addr, 0, sizeof(current->ipv6_addr));
            current->srv_received = false;
            break;
        }
        current = current->next;
    }
    wa_sd_unlock_peers();
}

/**
 * @brief Event handler for IPv6 address assignment (GOT_IP6)
 */
static void got_ip6_event_handler(void *arg, esp_event_base_t event_base,
                                  int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }

    ip_event_got_ip6_t *evt = (ip_event_got_ip6_t *)event_data;

    /* Check if this is for the NAN interface */
    if (evt->esp_netif == s_nan_netif) {
        /* The NAN netif's link-local IPv6 is a deterministic EUI-64 address
         * assigned when the datapath brings the interface up; log it for
         * visibility. */
        ESP_LOGI(TAG, "Got IPv6 address on NAN interface (index: %d): " IPV6STR,
                 evt->ip_index, IPV62STR(evt->ip6_info.ip));
#ifndef CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
        if (s_got_ip6_sem != NULL) {
            xSemaphoreGive(s_got_ip6_sem);
        }
#endif
    }
}

void wa_sd_register_nan_handlers(void)
{
    ESP_ERROR_CHECK(wa_peer_lock_ensure());

#ifndef CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
    /* Create before registering GOT_IP6: NAN start (during wifi_aware_init)
     * may assign the link-local immediately after handlers are registered. */
    if (s_got_ip6_sem == NULL) {
        s_got_ip6_sem = xSemaphoreCreateBinary();
        if (s_got_ip6_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create GOT_IP6 semaphore");
        }
    } else {
        /* Drop a stale signal from a previous init/session. */
        xSemaphoreTake(s_got_ip6_sem, 0);
    }
#endif

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                     WIFI_EVENT_NAN_SVC_MATCH,
                                     &nan_svc_match_event_handler,
                                     NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                     WIFI_EVENT_NAN_RECEIVE,
                                     &nan_receive_event_handler,
                                     NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                     WIFI_EVENT_NDP_INDICATION,
                                     &nan_ndp_indication_event_handler,
                                     NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                     WIFI_EVENT_NDP_CONFIRM,
                                     &nan_ndp_confirm_event_handler,
                                     NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                     WIFI_EVENT_NDP_TERMINATED,
                                     &nan_ndp_terminated_event_handler,
                                     NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,
                                     IP_EVENT_GOT_IP6,
                                     &got_ip6_event_handler,
                                     NULL));
}

void wa_sd_unregister_nan_handlers(void)
{
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_GOT_IP6, &got_ip6_event_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_NDP_TERMINATED, &nan_ndp_terminated_event_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_NDP_CONFIRM, &nan_ndp_confirm_event_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_NDP_INDICATION, &nan_ndp_indication_event_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_NAN_RECEIVE, &nan_receive_event_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_NAN_SVC_MATCH, &nan_svc_match_event_handler);
}

void wa_sd_cleanup_resources(void)
{
    /* Clear all service contexts */
    memset(&s_ctx, 0, sizeof(s_ctx));

    /* Free PTR records linked list */
    wa_sd_lock_peers();
    wa_peer_record_t *current = s_ptr_records_head;
    while (current != NULL) {
        wa_peer_record_t *next = current->next;
        if (current->service_name) {
            free(current->service_name);
        }
        if (current->instance_name) {
            free(current->instance_name);
        }
        free(current);
        current = next;
    }
    s_ptr_records_head = NULL;
    wa_sd_unlock_peers();

    /* Keep the NDP-confirm and GOT_IP6 semaphores alive across deinit/init.
     * A connect attempt may still be blocked on one of them when the BOOT
     * button triggers teardown; the 5 s timeout in wifi_aware_request_connection()
     * then unblocks it. Deleting the semaphore here would free it under a
     * waiter (use-after-free), so instead just drop any stale signal. The
     * semaphores are lazily created once and drained again at the start of the
     * next attempt, so keeping them costs only a couple of static semaphores. */
    s_ndp_confirm_status = -1;
    if (s_ndp_confirm_sem != NULL) {
        xSemaphoreTake(s_ndp_confirm_sem, 0);
    }

#ifndef CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
    if (s_got_ip6_sem != NULL) {
        xSemaphoreTake(s_got_ip6_sem, 0);
    }
#endif

    /* Clear legacy peers tracking */
    memset(s_legacy_peers, 0, sizeof(s_legacy_peers));
    s_num_legacy_peers = 0;

    if (s_peer_lock != NULL) {
        vSemaphoreDelete(s_peer_lock);
        s_peer_lock = NULL;
    }
}

static const char *wa_proto_str(wa_proto_t proto)
{
    return (proto == WA_PROTO_TCP) ? "_tcp" : "_udp";
}

esp_err_t wifi_aware_service_discover(const wa_service_info_t *desc, const wa_dp_security_cfg_t *security,
                                      const wa_match_cfg_t *match)
{
    if (desc == NULL) {
        ESP_LOGE(TAG, "desc must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (match == NULL) {
        ESP_LOGE(TAG, "match must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t timeout = match->timeout;
    wa_discovery_callback_t callback = match->callback;
#if !WA_SECURE_NDP_SUPPORTED
    if (security != NULL && security->mode != WA_SEC_OPEN) {
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_ENCRYPTED_DATAPATH)");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif
    const char *service_type = desc->service_type;
    wa_proto_t proto = desc->proto;
    const char *proto_str = wa_proto_str(proto);
    ESP_LOGI(TAG, "Discovering services: %s.%s (timeout: %lu s)", service_type, proto_str, timeout);

    {
        esp_err_t v = wa_validate_service_type(service_type);
        if (v != ESP_OK) {
            return v;
        }
        if (desc->service_subtype != NULL) {
            if (desc->service_subtype[0] == '_') {
                ESP_LOGE(TAG, "service_subtype must not include a leading underscore (stack prepends it)");
                return ESP_ERR_INVALID_ARG;
            }
            if (strlen(desc->service_subtype) > WA_SERVICE_SUBTYPE_MAX_LEN) {
                ESP_LOGE(TAG, "service_subtype exceeds %d chars", WA_SERVICE_SUBTYPE_MAX_LEN);
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    /* Configure NAN subscribe parameters */
    wifi_nan_subscribe_cfg_t subscribe_cfg = {
        .type = NAN_SUBSCRIBE_ACTIVE,
        .single_match_event = true,
        .datapath_reqd = 1,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        .ttl = timeout, /* TTL in seconds */
#endif
        .ssi = NULL,
        .ssi_len = 0,
    };
    (void)timeout; /* Suppress unused warning for ESP-IDF <= 6.0.0 */

    /* security_cfg is now a pointer to a discovery params struct that lives on
     * the stack here; esp_wifi_nan_subscribe_service() copies its contents.
     * These types only exist in IDF builds with secure NDP / pairing enabled. */
#if WA_SECURE_NDP_SUPPORTED
    wifi_nan_discovery_security_params_t sec_params = {0};
    /* Advertise group-addressed data (GTK) and management (IGTK/BIGTK) protection
     * for secured NDP so a peer that requires them (e.g. iOS) can negotiate.
     * Actual key exchange is gated on the peer also advertising support in its
     * CSIA. Android peers support neither (gtkCipherSuites=0), so don't
     * advertise them in Android compat mode. */
    if (s_compat_mode != WA_COMPAT_ANDROID) {
        sec_params.group_data_prot = 1;
        sec_params.group_mgmt_prot = 1;
    }
#if WA_PAIRING_SUPPORTED
    wifi_nan_pairing_cfg_t pairing_cfg = {0};
#endif
#endif

    if (security && security->mode != WA_SEC_OPEN) {
#if WA_SECURE_NDP_SUPPORTED
        if (security->mode == WA_SEC_PWD) {
            sec_params.num_credentials = 1;
            /* Fill Shared Key based security paramters */
            sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_SK_128;
            sec_params.creds[0].use_pmk = false;
            strncpy(sec_params.creds[0].passphrase, security->pwd.password,
                    sizeof(sec_params.creds[0].passphrase) - 1);
        }
#if WA_PAIRING_SUPPORTED
        else if (security->mode == WA_SEC_PIN_PAIRING) {
            sec_params.num_credentials = 1;
            /* Fill Public Key based security paramters, no passphrase needed */
            sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_PK_PASN_128;
            sec_params.creds[0].use_pmk = false;
            pairing_cfg.pairing_setup = 1;
            pairing_cfg.npk_nik_caching = security->pairing.caching_enabled ? 1 : 0;
            pairing_cfg.bootstrapping_methods = WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD;
            subscribe_cfg.pairing = &pairing_cfg;

            ESP_LOGI(TAG, "Pairing enabled (mode=%d): setup=1, caching=%d, method=PIN_CODE_KEYPAD",
                     security->mode, pairing_cfg.npk_nik_caching);
        } else if (security->mode == WA_SEC_BOTH_PWD_PIN_PAIRING) {
            sec_params.num_credentials = 2;
            /* Fill Shared Key based security paramters */
            sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_SK_128;
            sec_params.creds[0].use_pmk = false;
            strncpy(sec_params.creds[0].passphrase, security->pwd.password,
                    sizeof(sec_params.creds[0].passphrase) - 1);

            /* Fill Public Key based security paramters */
            sec_params.creds[1].csid = WIFI_NAN_CSID_NCS_PK_PASN_128;
            sec_params.creds[1].use_pmk = false;
            pairing_cfg.pairing_setup = 1;
            pairing_cfg.npk_nik_caching = security->pairing.caching_enabled ? 1 : 0;
            pairing_cfg.bootstrapping_methods = WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD;
            subscribe_cfg.pairing = &pairing_cfg;

            ESP_LOGI(TAG, "Pairing enabled (mode=%d): setup=1, caching=%d, method=PIN_CODE_KEYPAD + Passphrase",
                     security->mode, pairing_cfg.npk_nik_caching);
        } else {
            ESP_LOGE(TAG, "Unsupported security mode %d", security->mode);
            return ESP_ERR_INVALID_ARG;
        }
#else
        else {
            ESP_LOGE(TAG, "Unsupported security mode %d", security->mode);
            return ESP_ERR_INVALID_ARG;
        }
#endif
        subscribe_cfg.security_reqd = 1;
        subscribe_cfg.security_cfg = &sec_params;
#else
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_ENCRYPTED_DATAPATH)");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }

    /* Build DNS-SD service name with a leading underscore (e.g., "_http._tcp") */
    int len = snprintf(subscribe_cfg.service_name, ESP_WIFI_MAX_SVC_NAME_LEN, "_%s.%s", service_type, proto_str);
    if (len < 0 || len >= ESP_WIFI_MAX_SVC_NAME_LEN) {
        ESP_LOGE(TAG, "Service name too long");
        return ESP_ERR_INVALID_ARG;
    }

    /* Allocate a service context for this discover instance */
    wa_service_ctx_t *ctx = wa_ctx_alloc();
    if (ctx == NULL) {
        ESP_LOGE(TAG, "No free service slot (max %d services)", ESP_WIFI_NAN_MAX_SVC_SUPPORTED);
        return ESP_ERR_NO_MEM;
    }
    ctx->role = WA_ROLE_DISCOVER;
    ctx->callback = callback;
    ctx->timeout = timeout;
    ctx->stop_on_first_match = match->stop_on_first_match;
    if (security != NULL) {
        ctx->security = *security;
    }
    strncpy(ctx->service_name, subscribe_cfg.service_name, sizeof(ctx->service_name) - 1);
    ctx->service_name[sizeof(ctx->service_name) - 1] = '\0';

    /* Subscribe to the NAN service */
    uint8_t sub_id = esp_wifi_nan_subscribe_service(&subscribe_cfg);
    if (sub_id == 0) {
        ESP_LOGE(TAG, "Failed to subscribe to NAN service");
        ctx->in_use = false;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "NAN service subscription started successfully (ID: %d, service: %s)", sub_id, subscribe_cfg.service_name);
    if (timeout == 0) {
        /* ttl == 0: no discovery timeout, discovery runs until explicitly stopped */
        ESP_LOGI(TAG, "Live discovery active (no timeout, runs until stopped)%s",
                 ctx->stop_on_first_match ? " (stop on first match)" : "");
    } else {
        ESP_LOGI(TAG, "Live discovery active for %lu s%s", timeout,
                 ctx->stop_on_first_match ? " (stop on first match)" : "");
    }

    return ESP_OK;
}

wa_peer_record_t *wa_sd_find_peer_by_name(const char *name)
{
    if (name == NULL) {
        return NULL;
    }

    wa_peer_record_t *current = s_ptr_records_head;
    while (current != NULL) {
        if (current->instance_name && strcmp(current->instance_name, name) == 0) {
            return current;
        }
#if WA_PAIRING_SUPPORTED
        if (current->pairing_info.pairing_name[0] != '\0' &&
            strcmp(current->pairing_info.pairing_name, name) == 0) {
            return current;
        }
#endif
        current = current->next;
    }

#if WA_PAIRING_SUPPORTED
    /* Rematch stubs have NMI/IDs only; the app may still pass a cached instance
     * name from the first discovery — accept the sole already-paired peer. */
    wa_peer_record_t *only = s_ptr_records_head;
    if (only != NULL && only->next == NULL && only->already_paired) {
        ESP_LOGI(TAG, "Resolved '%s' to sole already-paired peer", name);
        return only;
    }
#endif
    return NULL;
}

#if WA_PAIRING_SUPPORTED
wa_peer_record_t *wa_sd_find_peer_by_nmi(const uint8_t peer_nmi[ETH_ALEN])
{
    if (peer_nmi == NULL) {
        return NULL;
    }

    wa_peer_record_t *current = s_ptr_records_head;
    while (current != NULL) {
        if (!memcmp(current->nmi_addr, peer_nmi, ETH_ALEN)) {
            return current;
        }
        current = current->next;
    }
    return NULL;
}
#endif

esp_err_t wifi_aware_request_connection(const char *device_name, ip6_addr_t *addr, uint16_t *port)
{
    ESP_LOGI(TAG, "Requesting connection: device=%s", device_name);

    if (device_name == NULL) {
        ESP_LOGE(TAG, "Invalid parameters: device_name must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t publish_id = 0;

    wa_sd_lock_peers();
    wa_peer_record_t *found_record = wa_sd_find_peer_by_name(device_name);
    if (found_record == NULL) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Device '%s' not found in discovery records", device_name);
        return ESP_ERR_NOT_FOUND;
    }
    publish_id = found_record->publish_id;
    ESP_LOGI(TAG, "Found service record: instance=%s, publish_id=%u",
             found_record->instance_name, found_record->publish_id);
    wa_sd_unlock_peers();

    /* Signalled by the NDP-confirm handler once the datapath result is known
     * and the peer IPv6/port have been stored in the record. */
    if (s_ndp_confirm_sem == NULL) {
        s_ndp_confirm_sem = xSemaphoreCreateBinary();
        if (s_ndp_confirm_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create NDP-confirm semaphore");
            return ESP_ERR_NO_MEM;
        }
    }
    /* Drop any stale NDP signal from a previous attempt. */
    xSemaphoreTake(s_ndp_confirm_sem, 0);
    s_ndp_confirm_status = -1;

    /* Send NAN datapath request */
    wifi_nan_datapath_req_t ndp_req = {0};
    ndp_req.pub_id = publish_id;
    ndp_req.confirm_required = false;

    int ndp_id = esp_wifi_nan_datapath_req(&ndp_req);
    if (ndp_id <= 0) {
        ESP_LOGE(TAG, "Failed to send NDP request: ndp_id=%d", ndp_id);
        return ESP_FAIL;
    }

    /* Store the ndp_id in the record */
    wa_sd_lock_peers();
    found_record = wa_sd_find_peer_by_name(device_name);
    if (found_record == NULL) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Device '%s' disappeared after NDP request", device_name);
        return ESP_ERR_NOT_FOUND;
    }
    found_record->ndp_id = (uint8_t)ndp_id;
    ESP_LOGI(TAG, "NDP request sent (ndp_id=%u), waiting for datapath confirm...", found_record->ndp_id);
    wa_sd_unlock_peers();

    /*
     * Block until the NDP-confirm handler runs: it establishes the datapath
     * and stores the peer IPv6/port that we return. With static ND6 entries
     * (IDF 6.1+) the NAN interface's own link-local is already valid by this
     * point; without them, wait for GOT_IP6 below.
     */
    if (xSemaphoreTake(s_ndp_confirm_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGW(TAG, "Timeout waiting for datapath confirm");
        return ESP_ERR_TIMEOUT;
    }

    if (s_ndp_confirm_status != NDP_STATUS_ACCEPTED) {
        ESP_LOGE(TAG, "Datapath rejected by peer (status=%d)", s_ndp_confirm_status);
        return ESP_FAIL;
    }

#ifndef CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
    /* Without IPv6 static entries support (currently ESP-IDF 6.0 and older)
     * link-local IPv6 generation (that generates IP_EVENT_GOT_IP6) happens
     * after NDP Confirm. Wait for it before returning so that Datapath can
     * start without socket errors */
    if (s_got_ip6_sem == NULL ||
            xSemaphoreTake(s_got_ip6_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGW(TAG, "Timeout waiting for NAN IPv6 link-local");
        return ESP_ERR_TIMEOUT;
    }
#endif

    ESP_LOGI(TAG, "Datapath ready");

    /* Fill output parameters with resolved service information */
    wa_sd_lock_peers();
    found_record = wa_sd_find_peer_by_name(device_name);
    if (found_record == NULL) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Device '%s' disappeared after datapath confirm", device_name);
        return ESP_ERR_NOT_FOUND;
    }
    if (addr != NULL) {
        memcpy(addr, &found_record->ipv6_addr, sizeof(ip6_addr_t));
    }
    if (port != NULL) {
        *port = found_record->port;
        ESP_LOGI(TAG, "Resolved port: %u", *port);
    }
    wa_sd_unlock_peers();

    return ESP_OK;
}

esp_err_t wifi_aware_terminate_connection(const char *device_name)
{
    if (device_name == NULL) {
        ESP_LOGE(TAG, "Invalid parameters: device_name must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "Terminating connection: device=%s", device_name);

    uint8_t ndp_id = 0;
    uint8_t peer_ndi[ETH_ALEN] = {0};

    /* Snapshot NDP fields under the peer lock; do not hold it across the
     * blocking esp_wifi_nan_datapath_end() call. */
    wa_sd_lock_peers();
    wa_peer_record_t *found_record = wa_sd_find_peer_by_name(device_name);
    if (found_record == NULL) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Device '%s' not found in discovery records", device_name);
        return ESP_ERR_NOT_FOUND;
    }

    if (found_record->ndp_id == 0) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "No active NDP for device '%s'", device_name);
        return ESP_ERR_INVALID_STATE;
    }

    ndp_id = found_record->ndp_id;
    memcpy(peer_ndi, found_record->ndi_addr, ETH_ALEN);
    wa_sd_unlock_peers();

    wifi_nan_datapath_end_req_t end = {0};
    end.ndp_id = ndp_id;
    memcpy(end.peer_mac, peer_ndi, ETH_ALEN);

    esp_err_t ret = esp_wifi_nan_datapath_end(&end);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to end datapath ndp_id=%u: %s", end.ndp_id, esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "Ended datapath ndp_id=%u with peer NDI " MACSTR, end.ndp_id, MAC2STR(end.peer_mac));

    wa_sd_lock_peers();
    found_record = wa_sd_find_peer_by_name(device_name);
    if (found_record != NULL && found_record->ndp_id == ndp_id) {
        found_record->ndp_id = 0;
        memset(found_record->ndi_addr, 0, ETH_ALEN);
        memset(&found_record->ipv6_addr, 0, sizeof(found_record->ipv6_addr));
        found_record->srv_received = false;
    }
    wa_sd_unlock_peers();
    return ESP_OK;
}

esp_err_t wifi_aware_service_advertise(wa_service_cfg_t *service_cfg, uint16_t port,
                                       wa_dp_security_cfg_t *security, uint32_t timeout)
{
    if (service_cfg == NULL) {
        ESP_LOGE(TAG, "Invalid parameters: service_cfg must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    {
        esp_err_t v = wa_validate_service_cfg(service_cfg);
        if (v != ESP_OK) {
            return v;
        }
    }
#if !WA_SECURE_NDP_SUPPORTED
    if (security != NULL && security->mode != WA_SEC_OPEN) {
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_ENCRYPTED_DATAPATH)");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif

    const char *instance_name = service_cfg->instance_name;
    const char *service_type = service_cfg->service_type;
    wa_proto_t proto = service_cfg->proto;

    const char *hostname = s_config_hostname;
    if (hostname == NULL) {
        ESP_LOGE(TAG, "Hostname not configured (wa_init_config_t.hostname is NULL)");
        return ESP_ERR_INVALID_ARG;
    }
    const char *proto_str = wa_proto_str(proto);
    ESP_LOGI(TAG, "Starting advertisement: host=%s, instance=%s, service=%s.%s, port=%u, timeout=%lu s",
             hostname, instance_name, service_type, proto_str, port, timeout);

    /* Configure NAN publish parameters. Android subscribers default to passive
     * subscribe (they never transmit queries), so Android compat mode must
     * broadcast unsolicited publish SDFs in every DW; solicited-only would
     * leave both sides silent. */
    wifi_nan_publish_cfg_t publish_cfg = {
        .type = (s_compat_mode == WA_COMPAT_ANDROID) ? NAN_PUBLISH_UNSOLICITED
                                                     : NAN_PUBLISH_SOLICITED,
        .datapath_reqd = 1,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        .ndp_resp_needed = 1,
        .ttl = timeout, /* TTL in seconds */
#endif
    };
    (void)timeout; /* Suppress unused warning for ESP-IDF <= 6.0.0 */
    /* security_cfg is now a pointer to a discovery params struct that lives on
     * the stack here; esp_wifi_nan_publish_service() copies its contents.
     * These types only exist in IDF builds with secure NDP / pairing enabled. */
#if WA_SECURE_NDP_SUPPORTED
    wifi_nan_discovery_security_params_t sec_params = {0};
    /* Advertise group-addressed data (GTK) and management (IGTK/BIGTK) protection
     * for secured NDP so a peer that requires them (e.g. iOS) can negotiate.
     * Actual key exchange is gated on the peer also advertising support in its
     * CSIA. Android peers support neither (gtkCipherSuites=0), so don't
     * advertise them in Android compat mode. */
    if (s_compat_mode != WA_COMPAT_ANDROID) {
        sec_params.group_data_prot = 1;
        sec_params.group_mgmt_prot = 1;
    }
#if WA_PAIRING_SUPPORTED
    wifi_nan_pairing_cfg_t pairing_cfg = {0};
#endif
#endif

    if (security && security->mode != WA_SEC_OPEN) {
#if WA_SECURE_NDP_SUPPORTED
        if (security->mode == WA_SEC_PWD) {
            sec_params.num_credentials = 1;
            /* Fill Shared Key based security paramters */
            sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_SK_128;
            sec_params.creds[0].use_pmk = false;
            strncpy(sec_params.creds[0].passphrase, security->pwd.password,
                    sizeof(sec_params.creds[0].passphrase) - 1);
        }
#if WA_PAIRING_SUPPORTED
        else if (security->mode == WA_SEC_PIN_PAIRING) {
            sec_params.num_credentials = 1;
            /* Fill Public Key based security paramters, no passphrase needed */
            sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_PK_PASN_128;
            sec_params.creds[0].use_pmk = false;
            pairing_cfg.pairing_setup = 1;
            pairing_cfg.npk_nik_caching = security->pairing.caching_enabled ? 1 : 0;
            pairing_cfg.bootstrapping_methods = WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY;
            publish_cfg.pairing = &pairing_cfg;

            ESP_LOGI(TAG, "Pairing enabled (mode=%d): setup=1, caching=%d, method=PIN_CODE_DISPLAY",
                     security->mode, pairing_cfg.npk_nik_caching);
        } else if (security->mode == WA_SEC_BOTH_PWD_PIN_PAIRING) {
            sec_params.num_credentials = 2;
            /* Fill Shared Key based security paramters */
            sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_SK_128;
            sec_params.creds[0].use_pmk = false;
            strncpy(sec_params.creds[0].passphrase, security->pwd.password,
                    sizeof(sec_params.creds[0].passphrase) - 1);

            /* Fill Public Key based security paramters */
            sec_params.creds[1].csid = WIFI_NAN_CSID_NCS_PK_PASN_128;
            sec_params.creds[1].use_pmk = false;
            pairing_cfg.pairing_setup = 1;
            pairing_cfg.npk_nik_caching = security->pairing.caching_enabled ? 1 : 0;
            pairing_cfg.bootstrapping_methods = WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY;
            publish_cfg.pairing = &pairing_cfg;

            ESP_LOGI(TAG, "Pairing enabled (mode=%d): setup=1, caching=%d, method=PIN_CODE_DISPLAY + Passphrase",
                     security->mode, pairing_cfg.npk_nik_caching);
        } else {
            ESP_LOGE(TAG, "Unsupported security mode %d", security->mode);
            return ESP_ERR_INVALID_ARG;
        }
#else
        else {
            ESP_LOGE(TAG, "Unsupported security mode %d", security->mode);
            return ESP_ERR_INVALID_ARG;
        }
#endif
        publish_cfg.security_reqd = 1;
        publish_cfg.security_cfg = &sec_params;
#else
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_ENCRYPTED_DATAPATH)");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    /* Build DNS-SD service name with a leading underscore (e.g., "_http._tcp") */
    int len = snprintf(publish_cfg.service_name, ESP_WIFI_MAX_SVC_NAME_LEN, "_%s.%s", service_type, proto_str);
    if (len < 0 || len >= ESP_WIFI_MAX_SVC_NAME_LEN) {
        ESP_LOGE(TAG, "Service name too long");
        return ESP_ERR_INVALID_ARG;
    }

    char *service_name = publish_cfg.service_name;

    /* Build RFC 6763 TXT buffer from pairing_info (vendorName / modelName / pairingName) */
    uint8_t *txt_buf = NULL;
    uint16_t txt_buf_len = 0;

#if WA_PAIRING_SUPPORTED
    const wa_pairing_info_t *pinfo = service_cfg->pairing_info;
    if (pinfo != NULL) {
        static const struct { const char *key; size_t off; } pi_keys[] = {
            {"vendorName",  offsetof(wa_pairing_info_t, vendor_name)},
            {"modelName",   offsetof(wa_pairing_info_t, model_name)},
            {"pairingName", offsetof(wa_pairing_info_t, pairing_name)},
        };

        for (size_t i = 0; i < sizeof(pi_keys) / sizeof(pi_keys[0]); i++) {
            const char *val = (const char *)pinfo + pi_keys[i].off;
            if (val[0] != '\0') {
                txt_buf_len += 1 + strlen(pi_keys[i].key) + 1 + strlen(val);
            }
        }

        if (txt_buf_len > 0) {
            txt_buf = calloc(1, txt_buf_len);
            if (txt_buf == NULL) {
                ESP_LOGE(TAG, "Failed to allocate TXT buffer");
                return ESP_ERR_NO_MEM;
            }

            uint16_t offset = 0;
            for (size_t i = 0; i < sizeof(pi_keys) / sizeof(pi_keys[0]); i++) {
                const char *val = (const char *)pinfo + pi_keys[i].off;
                if (val[0] == '\0') continue;
                size_t key_len = strlen(pi_keys[i].key);
                size_t val_len = strlen(val);
                txt_buf[offset++] = (uint8_t)(key_len + 1 + val_len);
                memcpy(&txt_buf[offset], pi_keys[i].key, key_len);
                offset += key_len;
                txt_buf[offset++] = '=';
                memcpy(&txt_buf[offset], val, val_len);
                offset += val_len;
            }
        }
    }
#endif

    /* Create SSI for PTR record using helper function */
    wa_security_mode_t mode = (security != NULL) ? security->mode : WA_SEC_OPEN;
    esp_err_t ret = get_ssi_for_ptr_record(service_name, instance_name, txt_buf, txt_buf_len,
                                           mode, &publish_cfg.ssi, &publish_cfg.ssi_len);

    /* Free TXT buffer as it's no longer needed */
    if (txt_buf != NULL) {
        free(txt_buf);
    }

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create SSI for PTR record");
        return ret;
    }

    /* Publish the NAN service */
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    uint8_t pub_id = esp_wifi_nan_publish_service(&publish_cfg, true /* ndp_resp_needed */);
#else
    uint8_t pub_id = esp_wifi_nan_publish_service(&publish_cfg);
#endif

    if (pub_id == 0) {
        ESP_LOGE(TAG, "Failed to publish NAN service");
        return ESP_FAIL;
    }

    /* Store this advertise service in a context slot. The hostname/port are
     * needed to answer Follow-up SRV queries (legacy peers without NDPE) and to
     * build the SRV record in NDP responses. */
    wa_service_ctx_t *ctx = wa_ctx_alloc();
    if (ctx == NULL) {
        ESP_LOGW(TAG, "No free service slot to store published service info for publish_id=%d", pub_id);
    } else {
        ctx->role = WA_ROLE_ADVERTISE;
        ctx->port = port;
        if (security != NULL) {
            ctx->security = *security;
        }
        strncpy(ctx->hostname, hostname, sizeof(ctx->hostname) - 1);
        ctx->hostname[sizeof(ctx->hostname) - 1] = '\0';
        strncpy(ctx->service_name, service_name, sizeof(ctx->service_name) - 1);
        ctx->service_name[sizeof(ctx->service_name) - 1] = '\0';
        strncpy(ctx->instance_name, instance_name, sizeof(ctx->instance_name) - 1);
        ctx->instance_name[sizeof(ctx->instance_name) - 1] = '\0';
        ESP_LOGI(TAG, "Stored published service info: publish_id=%d, hostname=%s, port=%u",
                 pub_id, hostname, port);
    }

    ESP_LOGI(TAG, "NAN service published successfully (ID: %d, service: %s)", pub_id, service_name);
    return ESP_OK;
}

/**
 * @brief Tear down a service: end active datapaths, cancel the NAN service,
 *        cancel timers, free discovered peer records, and release the slot.
 */
static esp_err_t wa_service_stop(wa_service_ctx_t *ctx)
{
    /* Resolve the own service id and peer count from the stack by service name.
     * (The stack owns the publish/subscribe id and peer records, so we query
     * rather than cache them.) */
    uint8_t svc_id = 0;     /* 0 => search by name */
    int num_peers = 0;
    char svc_name[ESP_WIFI_MAX_SVC_NAME_LEN] = {0};
    strncpy(svc_name, ctx->service_name, sizeof(svc_name) - 1);

    esp_err_t ret = esp_wifi_nan_get_own_svc_info(&svc_id, svc_name, &num_peers);
    if (ret != ESP_OK || svc_id == 0) {
        ESP_LOGW(TAG, "Could not resolve own service '%s': %s", ctx->service_name, esp_err_to_name(ret));
        ctx->in_use = false;
        return (ret != ESP_OK) ? ret : ESP_ERR_NOT_FOUND;
    }

    /* Tear down any active datapaths: enumerate this service's peers and end
     * every peer that has an active NDP. */
    if (num_peers > 0) {
        struct nan_peer_record *peers = calloc(num_peers, sizeof(*peers));
        if (peers != NULL) {
            int n = num_peers;
            if (esp_wifi_nan_get_peer_records(&n, svc_id, peers) == ESP_OK) {
                for (int i = 0; i < n; i++) {
                    if (peers[i].ndp_id == 0) {
                        continue;
                    }
                    wifi_nan_datapath_end_req_t end = {0};
                    end.ndp_id = peers[i].ndp_id;
                    memcpy(end.peer_mac, peers[i].peer_ndi, ETH_ALEN);
                    esp_err_t e = esp_wifi_nan_datapath_end(&end);
                    if (e != ESP_OK) {
                        ESP_LOGW(TAG, "Failed to end datapath ndp_id=%u: %s", end.ndp_id, esp_err_to_name(e));
                    } else {
                        ESP_LOGI(TAG, "Ended datapath ndp_id=%u with "MACSTR, end.ndp_id, MAC2STR(end.peer_mac));
                    }
                }
            }
            free(peers);
        } else {
            ESP_LOGW(TAG, "Failed to allocate %d peer records for teardown", num_peers);
        }
    }

    /* Cancel the NAN publish/subscribe service */
    ret = esp_wifi_nan_cancel_service(svc_id);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to cancel NAN service id=%u: %s", svc_id, esp_err_to_name(ret));
    }

    /* Clear the doubly linked list of peer records this (discover) service
     * collected, fixing up the prev links of any surviving nodes. */
    if (ctx->role == WA_ROLE_DISCOVER) {
        wa_sd_lock_peers();
        wa_peer_record_t **pp = &s_ptr_records_head;
        while (*pp != NULL) {
            wa_peer_record_t *rec = *pp;
            if (rec->subscribe_id == svc_id) {
                *pp = rec->next;
                if (rec->next != NULL) {
                    rec->next->prev = rec->prev;
                }
                free(rec->service_name);
                free(rec->instance_name);
                free(rec);
            } else {
                pp = &rec->next;
            }
        }
        wa_sd_unlock_peers();
    }

    /* Release the slot */
    ctx->in_use = false;
    return ret;
}

esp_err_t wifi_aware_stop_discovery(const wa_service_info_t *desc)
{
    if (desc == NULL) {
        ESP_LOGE(TAG, "desc must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t v = wa_validate_service_type(desc->service_type);
    if (v != ESP_OK) {
        return v;
    }

    char service_name[ESP_WIFI_MAX_SVC_NAME_LEN];
    int len = snprintf(service_name, sizeof(service_name), "_%s.%s",
                       desc->service_type, wa_proto_str(desc->proto));
    if (len < 0 || len >= (int)sizeof(service_name)) {
        ESP_LOGE(TAG, "Service name too long");
        return ESP_ERR_INVALID_ARG;
    }

    wa_service_ctx_t *ctx = wa_ctx_find_by_name(WA_ROLE_DISCOVER, service_name, NULL);
    if (ctx == NULL) {
        ESP_LOGW(TAG, "No active discovery for %s", service_name);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Stopping discovery: %s", service_name);
    return wa_service_stop(ctx);
}

esp_err_t wifi_aware_stop_advertise(const wa_service_cfg_t *service_cfg)
{
    if (service_cfg == NULL) {
        ESP_LOGE(TAG, "service_cfg must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t v = wa_validate_service_cfg(service_cfg);
    if (v != ESP_OK) {
        return v;
    }

    char service_name[ESP_WIFI_MAX_SVC_NAME_LEN];
    int len = snprintf(service_name, sizeof(service_name), "_%s.%s",
                       service_cfg->service_type, wa_proto_str(service_cfg->proto));
    if (len < 0 || len >= (int)sizeof(service_name)) {
        ESP_LOGE(TAG, "Service name too long");
        return ESP_ERR_INVALID_ARG;
    }

    wa_service_ctx_t *ctx = wa_ctx_find_by_name(WA_ROLE_ADVERTISE, service_name,
                                                service_cfg->instance_name);
    if (ctx == NULL) {
        ESP_LOGW(TAG, "No active advertisement for %s instance=%s",
                 service_name, service_cfg->instance_name);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Stopping advertise: %s instance=%s",
             service_name, service_cfg->instance_name);
    return wa_service_stop(ctx);
}
