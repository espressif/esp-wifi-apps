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

ESP_EVENT_DEFINE_BASE(WA_EVENT);

/* Documented length limit (see wifi_aware.h); WA_SERVICE_SUBTYPE_MAX_LEN
 * lives in wa_peer_i.h beside the peer-record buffer sized by it. */
#define WA_SERVICE_TYPE_MAX_LEN     15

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

static esp_err_t wa_validate_service_subtype(const char *service_subtype)
{
    if (service_subtype == NULL) {
        return ESP_OK;
    }
    if (service_subtype[0] == '_') {
        ESP_LOGE(TAG, "service_subtype must not include a leading underscore (stack prepends it)");
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(service_subtype) > WA_SERVICE_SUBTYPE_MAX_LEN) {
        ESP_LOGE(TAG, "service_subtype exceeds %d chars", WA_SERVICE_SUBTYPE_MAX_LEN);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t wa_validate_publish_cfg(const wa_publish_cfg_t *cfg)
{
    if (cfg->instance_name == NULL || cfg->instance_name[0] == '\0') {
        ESP_LOGE(TAG, "instance_name must not be NULL or empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(cfg->instance_name) > WA_INSTANCE_NAME_MAX_LEN) {
        ESP_LOGE(TAG, "instance_name exceeds %d chars", WA_INSTANCE_NAME_MAX_LEN);
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->port == 0) {
        ESP_LOGE(TAG, "port must not be 0 (it is the advertised SRV transport port)");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->pairing_info != NULL) {
        /* The three fields are documented as NUL-terminated 15-char strings;
         * an unterminated 16-byte fill would run the TXT builder's strlen()
         * into the neighboring fields. */
        if (memchr(cfg->pairing_info->vendor_name, '\0', sizeof(cfg->pairing_info->vendor_name)) == NULL ||
            memchr(cfg->pairing_info->model_name, '\0', sizeof(cfg->pairing_info->model_name)) == NULL ||
            memchr(cfg->pairing_info->pairing_name, '\0', sizeof(cfg->pairing_info->pairing_name)) == NULL) {
            ESP_LOGE(TAG, "pairing_info fields must be NUL-terminated (max 15 chars)");
            return ESP_ERR_INVALID_ARG;
        }
    }
    esp_err_t ret = wa_validate_service_type(cfg->service_type);
    if (ret != ESP_OK) {
        return ret;
    }
    return wa_validate_service_subtype(cfg->service_subtype);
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

/* On-air WFA SSI header: OUI (3 bytes) + protocol id (1 byte). This is a
 * wire-format constant on purpose. It used to be sizeof(wifi_nan_wfa_ssi_t),
 * but that struct's size differs across IDF releases (8 bytes on v5.x due to
 * alignment, 4 on v6.x), so firmware built on different IDF versions wrote
 * and expected headers of different lengths and could not parse each other's
 * service info. The wire format must not depend on a struct layout. */
#define WA_WFA_SSI_HDR_LEN      4
#define WA_WFA_SSI_PROTO_OFFSET 3

/* Datapath-confirm signalling lives per peer record (wa_peer_rec_t::connect_sem):
 * a connection request blocks on its peer's semaphore until the asynchronous
 * NDP-confirm handler has stored that peer's IPv6/port and result, so connects
 * to different peers can run concurrently. */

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
 * Each context holds the application-level parameters the NAN stack does not
 * keep (security config, discovery callback, SRV host/port) plus the driver's
 * publish/subscribe instance id, captured when the service is created. That
 * id — not the DNS-SD name — is the session's identity for event resolution
 * and teardown: names are not unique across sessions (advertise + discover of
 * the same service type, or two instances of one type, are legal), so
 * resolving by name can select the wrong session.
 */
typedef struct {
    bool in_use;
    uint32_t gen;                   /* per-slot counter for session handles; bumped on alloc */
    wa_role_t role;
    wa_dp_security_cfg_t security;  /* Datapath security parameters for this service */

    /* Service identity (used to resolve the service from a descriptor / event) */
    uint8_t svc_id;                 /* Driver publish/subscribe instance id */
    char service_name[ESP_WIFI_MAX_SVC_NAME_LEN];      /* DNS-SD "_type._proto" */
    char instance_name[WA_INSTANCE_NAME_MAX_LEN + 1];  /* Advertise instance name */
    char service_subtype[WA_SERVICE_SUBTYPE_MAX_LEN + 1]; /* Advertise subtype; "" if none */

    /* Advertise role */
    char hostname[64];              /* SRV target hostname */
    uint16_t port;                  /* Service port */
    uint32_t ttl;                   /* Publish TTL in seconds (0 = until stopped) */
    wa_pairing_info_t pairing_info; /* TXT identity while the pairing window is open */
    bool has_pairing_info;
    bool pairing_mode_active;       /* Pairing window open: TXT in SSI + DCEA Pairing Setup=1 */

    /* Discover role */
    wa_discovery_cb_t callback;             /* Live match callback (invoked per match) */
    void *user_ctx;                         /* Opaque pointer passed to the callback */
    uint32_t timeout;                       /* Discovery window in seconds (NAN subscribe TTL) */
    bool stop_on_first_match;               /* Deliver callback only for the first match */
    bool first_match_delivered;             /* Set by nan_svc_match_event_handler() on the first
                                             * callback delivery; with stop_on_first_match it makes
                                             * later matches be ignored */
} wa_service_ctx_t;

/* Global Wi-Fi Aware context: information about our own NAN services */
typedef struct {
    wa_service_ctx_t services[ESP_WIFI_NAN_MAX_SVC_SUPPORTED];
} wa_context_t;

static wa_context_t s_ctx;

/* Guards s_ctx slot claim/release and snapshot reads of callback fields.
 * Mirrors the peer pool's s_pool_lock; never held across driver calls. */
static portMUX_TYPE s_sess_lock = portMUX_INITIALIZER_UNLOCKED;

/* Serializes the session-mutating APIs (advertise/discover/stop) so two
 * stops, or a stop and a new session claiming the same slot, can never
 * interleave. Created on first handler registration and never deleted —
 * a task could still be blocked on it, and deleting a semaphore under a
 * waiter is use-after-free (same reason wa_peer_rec_t::connect_sem lives
 * forever). */
static SemaphoreHandle_t s_api_mutex = NULL;

static void wa_api_lock(void)
{
    if (s_api_mutex != NULL) {
        xSemaphoreTake(s_api_mutex, portMAX_DELAY);
    }
}

static void wa_api_unlock(void)
{
    if (s_api_mutex != NULL) {
        xSemaphoreGive(s_api_mutex);
    }
}

/* Deinit (wa_init.c) serialises against the session APIs with the same
 * mutex, so a teardown can never wipe state under a running service call. */
void wa_sd_api_lock(void)
{
    wa_api_lock();
}

void wa_sd_api_unlock(void)
{
    wa_api_unlock();
}

/* Session handles use the same generation scheme as peer handles:
 * handle = (gen << 8) | (slot + 1); stale handles fail lookup. */
static wa_session_handle_t wa_session_handle_of(const wa_service_ctx_t *ctx)
{
    if (ctx == NULL || !ctx->in_use) {
        return WA_SESSION_NONE;
    }
    uint32_t slot = (uint32_t)(ctx - s_ctx.services);
    return ((ctx->gen & WA_HANDLE_GEN_MASK) << 8) | (slot + 1);
}

static wa_service_ctx_t *wa_session_lookup(wa_session_handle_t handle)
{
    uint32_t slot = (handle & 0xFF);
    uint32_t gen = handle >> 8;
    if (slot == 0 || slot > ESP_WIFI_NAN_MAX_SVC_SUPPORTED) {
        return NULL;
    }
    wa_service_ctx_t *ctx = &s_ctx.services[slot - 1];
    if (!ctx->in_use || (ctx->gen & WA_HANDLE_GEN_MASK) != gen) {
        return NULL;
    }
    return ctx;
}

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
    wa_service_ctx_t *ctx = NULL;
    portENTER_CRITICAL(&s_sess_lock);
    for (int i = 0; i < ESP_WIFI_NAN_MAX_SVC_SUPPORTED; i++) {
        if (!s_ctx.services[i].in_use) {
            uint32_t gen = s_ctx.services[i].gen + 1;
            memset(&s_ctx.services[i], 0, sizeof(s_ctx.services[i]));
            s_ctx.services[i].gen = gen;
            s_ctx.services[i].in_use = true;
            ctx = &s_ctx.services[i];
            break;
        }
    }
    portEXIT_CRITICAL(&s_sess_lock);
    return ctx;
}

/* Release a session slot. gen is left in place so the next wa_ctx_alloc()
 * increments it; handles issued for this occupant then no longer pass
 * wa_session_lookup()'s generation check. */
static void wa_ctx_release(wa_service_ctx_t *ctx)
{
    portENTER_CRITICAL(&s_sess_lock);
    ctx->in_use = false;
    portEXIT_CRITICAL(&s_sess_lock);
}

static esp_err_t wa_service_stop(wa_service_ctx_t *ctx);

/**
 * @brief Resolve our service context for an incoming event's own NAN instance id
 *
 * Matches the publish/subscribe id the driver returned at service creation.
 * The device numbers publish and subscribe instances from one shared range,
 * so svc_id alone should be unique; the role check is defensive.
 *
 * @param svc_id Own publish/subscribe id from the event (0 never matches)
 * @param role   Expected role for this event
 * @return Matching context, or NULL
 */
static wa_service_ctx_t *wa_ctx_resolve(uint8_t svc_id, wa_role_t role)
{
    wa_service_ctx_t *found = NULL;
    if (svc_id == 0) {
        return NULL;
    }
    portENTER_CRITICAL(&s_sess_lock);
    for (int i = 0; i < ESP_WIFI_NAN_MAX_SVC_SUPPORTED; i++) {
        wa_service_ctx_t *c = &s_ctx.services[i];
        if (c->in_use && c->role == role && c->svc_id == svc_id) {
            found = c;
            break;
        }
    }
    portEXIT_CRITICAL(&s_sess_lock);
    return found;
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
    buf[0] = 0x50;      /* WFA OUI */
    buf[1] = 0x6F;
    buf[2] = 0x9A;
    buf[WA_WFA_SSI_PROTO_OFFSET] = WIFI_SVC_PROTO_GENERIC;
    return WA_WFA_SSI_HDR_LEN;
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

    /* Skip the on-air WFA header (OUI + proto) */
    uint16_t offset = WA_WFA_SSI_HDR_LEN;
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

/**
 * @brief Parse a service-match SSI and record the peer in the pool
 *
 * Extracts the PTR record information (instance name, TXT pairing info) from
 * the Service Specific Info of a NAN service match event and stores it on the
 * peer's pool record (upserted by NMI, so a rediscovered peer keeps its slot).
 * The updated record is returned via @p out_record.
 */
#if WA_PAIRING_SUPPORTED
static esp_err_t parse_ssi_for_ptr_query(uint8_t nmi[6], const uint8_t *ssi, uint16_t ssi_len,
                                         uint8_t publish_id, uint8_t subscribe_id, bool ndpe_support,
                                         wa_bootstrap_method_t selected_method, wa_security_mode_t mode,
                                         bool already_paired, wa_peer_rec_t **out_record)
#else
static esp_err_t parse_ssi_for_ptr_query(uint8_t nmi[6], const uint8_t *ssi, uint16_t ssi_len,
                                         uint8_t publish_id, uint8_t subscribe_id, bool ndpe_support,
                                         wa_bootstrap_method_t selected_method, wa_security_mode_t mode,
                                         wa_peer_rec_t **out_record)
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

    wa_peer_rec_t *record = wa_peer_upsert(subscribe_id, nmi);
    if (record == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (service_name_ptr != NULL && service_name_len > 0) {
        /* The peer may advertise the RFC 6763 subtype form
         * "_<subtype>._sub._<type>._<proto>". Split it so service_name always
         * holds the base "_<type>._<proto>" and the subtype lands in its own
         * field for the application to filter on. */
        char full[1 + WA_SERVICE_SUBTYPE_MAX_LEN + 6 + sizeof(record->service_name)];
        size_t n = (service_name_len < sizeof(full) - 1)
                       ? service_name_len : sizeof(full) - 1;
        memcpy(full, service_name_ptr, n);
        full[n] = '\0';

        record->service_subtype[0] = '\0';
        const char *base = full;
        char *sub_marker = strstr(full, "._sub.");
        if (full[0] == '_' && sub_marker != NULL) {
            size_t sub_len = (size_t)(sub_marker - (full + 1));
            if (sub_len > 0 && sub_len <= WA_SERVICE_SUBTYPE_MAX_LEN) {
                memcpy(record->service_subtype, full + 1, sub_len);
                record->service_subtype[sub_len] = '\0';
                base = sub_marker + 6; /* skip "._sub." */
            }
        }
        strncpy(record->service_name, base, sizeof(record->service_name) - 1);
        record->service_name[sizeof(record->service_name) - 1] = '\0';
    }

    if (instance_name_ptr != NULL && instance_name_len > 0) {
        size_t n = (instance_name_len < sizeof(record->instance_name) - 1)
                       ? instance_name_len : sizeof(record->instance_name) - 1;
        memcpy(record->instance_name, instance_name_ptr, n);
        record->instance_name[n] = '\0';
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

    ESP_LOGI(TAG, "Added PTR record: service=%s, instance=%s, publish_id=%u, subscribe_id=%u, ndpe=%d, already_paired=%d",
             record->service_name[0] ? record->service_name : "NULL",
             record->instance_name[0] ? record->instance_name : "NULL",
             record->publish_id, record->subscribe_id, record->ndpe_support,
             record->already_paired);

    if (out_record != NULL) {
        *out_record = record;
    }

    return ESP_OK;
}

/**
 * @brief Parse SSI for the SRV record (transport port, optional hostname)
 *        from an NDP confirm or Follow-up response
 *
 * @param ssi Service Specific Info buffer
 * @param ssi_len Length of SSI buffer
 * @param port_out Output pointer to store port number
 * @param hostname_out Output buffer for the SRV target hostname; left empty
 *                     when the record carries none (our own publishers stopped
 *                     sending it — Apple guideline — but older/foreign peers
 *                     may still include it)
 * @param hostname_len Size of hostname_out
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t parse_ssi_for_srv_aaaa(const uint8_t *ssi, uint16_t ssi_len,
                                        uint16_t *port_out,
                                        char *hostname_out, size_t hostname_len)
{
    if (ssi == NULL || ssi_len == 0) {
        ESP_LOGE(TAG, "Invalid SSI data");
        return ESP_ERR_INVALID_ARG;
    }

    if (port_out) *port_out = 0;
    if (hostname_out && hostname_len > 0) hostname_out[0] = '\0';

    /* Skip the on-air WFA header (OUI + proto) */
    uint16_t offset = WA_WFA_SSI_HDR_LEN;
    if (offset > ssi_len) {
        ESP_LOGE(TAG, "SSI buffer too small to contain WFA header");
        return ESP_ERR_INVALID_SIZE;
    }

    bool port_found = false;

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

        if (sub_attr_id == GSP_SUBATTR_TRANSPORT_PORT) {
            if (port_out && value_len == 2) {
                *port_out = value[0] | (value[1] << 8);
                port_found = true;
                ESP_LOGI(TAG, "Found Transport Port: %u", *port_out);
            }
        } else if (sub_attr_id == GSP_SUBATTR_INSTANCE_NAME) {
            if (hostname_out && hostname_len > 0) {
                size_t copy_len = (value_len < hostname_len - 1) ? value_len : (hostname_len - 1);
                memcpy(hostname_out, value, copy_len);
                hostname_out[copy_len] = '\0';
                ESP_LOGI(TAG, "Found Hostname: %s", hostname_out);
            }
        } else {
            ESP_LOGD(TAG, "Skipping sub-attribute ID 0x%02X (len=%u)", sub_attr_id, value_len);
        }

        offset += value_len;
    }

    if (!port_found) {
        ESP_LOGW(TAG, "SRV record parsing incomplete: no transport port");
    }

    return ESP_OK;
}

/**
 * @brief Create SSI for PTR record (Publish/Subscribe instance)
 *
 * What goes on the air depends on the compatibility mode:
 * - Service Name (DNS-SD service type — not device-identifying) is always
 *   included for GSP interop. When @p service_subtype is given, it is
 *   folded in RFC 6763 form ("_<subtype>._sub._<type>._<proto>"); NAN-level
 *   matching is unaffected (the driver matches on the hashed service name,
 *   not this sub-attribute).
 * - Instance Name and the subtype are included only in Android compat mode,
 *   where the peer application lists matched services and needs a
 *   human-readable identity (callers pass NULL in other modes). Default and
 *   iOS modes follow the Apple Wi-Fi Aware guideline: no device-identifying
 *   information on the air outside an active pairing window.
 * - TextInfo (vendorName/modelName/pairingName) is included only while the
 *   publisher's pairing window is open (caller passes txt accordingly).
 *
 * @param service_name DNS-SD Service Type (e.g., "_ipp._tcp")
 * @param instance_name DNS-SD instance label to advertise; NULL to omit
 * @param service_subtype DNS-SD subtype label (no leading underscore); NULL to omit
 * @param txt TXT record buffer (already formatted per RFC 6763), NULL if none
 * @param txt_len Length of TXT record buffer
 * @param ssi_out Output buffer for SSI (caller must free)
 * @param ssi_len_out Output length of SSI
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t get_ssi_for_ptr_record(const char *service_name,
                                        const char *instance_name,
                                        const char *service_subtype,
                                        const uint8_t *txt, uint16_t txt_len,
                                        uint8_t **ssi_out, uint16_t *ssi_len_out)
{
    if (service_name == NULL || ssi_out == NULL || ssi_len_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* RFC 6763 subtype browse path: "_<subtype>._sub._<type>._<proto>" */
    char subtyped_name[1 + WA_SERVICE_SUBTYPE_MAX_LEN + 6 + ESP_WIFI_MAX_SVC_NAME_LEN];
    const char *ssi_service_name = service_name;
    if (service_subtype != NULL && service_subtype[0] != '\0') {
        int n = snprintf(subtyped_name, sizeof(subtyped_name), "_%s._sub.%s",
                         service_subtype, service_name);
        if (n < 0 || n >= (int)sizeof(subtyped_name)) {
            return ESP_ERR_INVALID_ARG;
        }
        ssi_service_name = subtyped_name;
    }

    /* Allocate buffer for SSI */
    uint16_t ssi_len = WA_WFA_SSI_HDR_LEN
                       + strlen(ssi_service_name) + GSP_SUBATTR_HDR_LEN;

    if (instance_name && instance_name[0] != '\0')
        ssi_len += strlen(instance_name) + GSP_SUBATTR_HDR_LEN;

    if (txt && txt_len > 0)
        ssi_len += txt_len + GSP_SUBATTR_HDR_LEN;

    uint8_t *ssi = calloc(1, ssi_len);
    if (ssi == NULL) {
        ESP_LOGE(TAG, "Failed to allocate SSI buffer");
        return ESP_ERR_NO_MEM;
    }

    uint8_t *ssi_ptr = ssi;

    ssi_ptr += add_ssi_gsp_attr(ssi_ptr);

    ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_SERVICE_NAME,
                               ssi_service_name, strlen(ssi_service_name));

    if (instance_name && instance_name[0] != '\0') {
        ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_INSTANCE_NAME,
                                   instance_name, strlen(instance_name));
    }

    /* Add TextInfo sub-attribute if TXT records provided (pairing window) */
    if (txt && txt_len > 0) {
        ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_TEXTINFO,
                                   txt, txt_len);
    }

    *ssi_out = ssi;
    *ssi_len_out = ssi_len;

    ESP_LOGI(TAG, "Created PTR record SSI: service=%s, instance=%s, txt_len=%u, len=%u",
             ssi_service_name,
             (instance_name && instance_name[0]) ? instance_name : "(none)",
             txt_len, ssi_len);

    return ESP_OK;
}

/**
 * @brief Create SSI for SRV record (Data Path Response)
 *
 * This creates the Service Specific Info for an SRV/AAAA response containing:
 * - Transport Port (port number)
 * - Service Name (DNS-SD service type)
 * - SRV target hostname, when @p hostname is given (Android compat mode only —
 *   callers pass NULL otherwise, matching the nameless-SSI rule for the other
 *   modes). It rides in the Instance Name sub-attribute id, which in the SRV
 *   context names the target host — the same slot our SRV parser reads a
 *   foreign publisher's hostname from.
 *
 * @param service_name DNS-SD service name (e.g., "_ipp._tcp")
 * @param port Port number where service is listening
 * @param hostname SRV target hostname to include; NULL to omit
 * @param ssi_out Output buffer for SSI (caller must free)
 * @param ssi_len_out Output length of SSI
 * @return ESP_OK on success, error code otherwise
 */
static esp_err_t get_ssi_for_srv_record(const char *service_name, uint16_t port,
                                        const char *hostname,
                                        uint8_t **ssi_out, uint16_t *ssi_len_out)
{
    if (service_name == NULL || ssi_out == NULL || ssi_len_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Allocate buffer for SSI */
    uint16_t ssi_len = WA_WFA_SSI_HDR_LEN
                       + strlen(service_name) + GSP_SUBATTR_HDR_LEN //Service Name sub-attr
                       + 2 + GSP_SUBATTR_HDR_LEN  //Transport Port sub-attr
                       + 1 + GSP_SUBATTR_HDR_LEN; //Transport Protocol sub-attr
    if (hostname && hostname[0] != '\0')
        ssi_len += strlen(hostname) + GSP_SUBATTR_HDR_LEN; //Hostname sub-attr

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

    if (hostname && hostname[0] != '\0') {
        ssi_ptr += add_gsp_subattr(ssi_ptr, GSP_SUBATTR_INSTANCE_NAME,
                                   hostname, strlen(hostname));
    }

    *ssi_out = ssi;
    *ssi_len_out = ssi_len;

    ESP_LOGI(TAG, "Created SRV record SSI: service_name=%s, port=%u, host=%s, len=%u",
             service_name, port,
             (hostname && hostname[0]) ? hostname : "(none)", ssi_len);

    return ESP_OK;
}

static esp_err_t wa_sd_add_bare_peer(const uint8_t nmi[6], uint8_t publish_id,
                                     uint8_t subscribe_id, bool ndpe_support,
                                     wa_bootstrap_method_t selected_method,
                                     wa_security_mode_t mode, bool already_paired);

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

    wa_peer_rec_t *matched = NULL;

    if (evt->ssi_len > 0) {
        ESP_LOGI(TAG, "Service Specific Info:");
        ESP_LOG_BUFFER_HEXDUMP(TAG, evt->ssi, evt->ssi_len, ESP_LOG_INFO);

        /* Parse and store the PTR record information */
        wa_peer_rec_t *new_record = NULL;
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
        matched = new_record;
    } else {
        /* Match without any SSI. This is normal: Apple-style publishers send
         * no device info outside their pairing window, and an already-paired
         * peer rematched after a subscribe restart sends none either. Create
         * a minimal peer record anyway — pairing, verify and NDP all work
         * without the names; the name fields just stay empty. */
        bool already_paired = false;
#if WA_PAIRING_SUPPORTED
        already_paired = evt->already_paired;
#endif
        esp_err_t ret = wa_sd_add_bare_peer(evt->pub_if_mac, evt->publish_id,
                                            evt->subscribe_id, ndpe_support,
                                            method, mode, already_paired);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to add bare peer record: %s", esp_err_to_name(ret));
            return;
        }
        matched = wa_peer_find(evt->subscribe_id, evt->pub_if_mac);
    }

    if (matched != NULL) {
        /* Record the peer's DCEA capabilities and remember which service
         * matched it (for wa_peer_info_t snapshots). */
#if WA_PAIRING_SUPPORTED
        matched->pairing_setup_enabled = evt->pairing_setup;
        matched->caching_enabled = evt->npk_nik_caching;
#endif
        if (ctx != NULL && matched->service_name[0] == '\0') {
            strncpy(matched->service_name, ctx->service_name,
                    sizeof(matched->service_name) - 1);
        }

        /* Live discovery: deliver the matched peer to the callback as an
         * opaque handle plus a snapshot of its attributes. Snapshot the
         * callback fields under the session lock — an app task can stop this
         * session (and a new one can reuse the slot) between the resolve
         * above and the call below. */
        wa_discovery_cb_t cb = NULL;
        void *cb_ctx = NULL;
        wa_session_handle_t cb_session = WA_SESSION_NONE;
        if (ctx != NULL) {
            portENTER_CRITICAL(&s_sess_lock);
            if (ctx->in_use && ctx->role == WA_ROLE_DISCOVER && ctx->callback != NULL) {
                cb = ctx->callback;
                cb_ctx = ctx->user_ctx;
                cb_session = wa_session_handle_of(ctx);
                ctx->first_match_delivered = true;
            }
            portEXIT_CRITICAL(&s_sess_lock);
        }
        if (cb != NULL) {
            wa_peer_info_t info;
            wa_peer_fill_info(matched, &info);
            cb(cb_session, wa_peer_handle(matched), &info, cb_ctx);
        }
    }

    /*
     * If publisher doesn't support NDPE, send Follow-up with empty GSP to
     * request the SRV record. This runs in Android compat mode too: NDPE-less
     * Android peers have no other way to convey the transport port (an
     * NDPE-capable peer delivers it in the NDP-confirm SSI instead).
     */
    if (!ndpe_support) {
        ESP_LOGI(TAG, "Publisher doesn't support NDPE, sending Follow-up to request SRV record");

        /* Create empty GSP SSI (just WFA OUI + GSP protocol type) */
        uint8_t empty_gsp_ssi[WA_WFA_SSI_HDR_LEN];
        add_ssi_gsp_attr(empty_gsp_ssi);

        /* Send Follow-up with empty GSP */
        wifi_nan_followup_params_t fup = {0};
        fup.inst_id = evt->subscribe_id;
        fup.peer_inst_id = evt->publish_id;
        memcpy(fup.peer_mac, evt->pub_if_mac, ETH_ALEN);
        fup.ssi = empty_gsp_ssi;
        fup.ssi_len = WA_WFA_SSI_HDR_LEN;

        esp_err_t ret = esp_wifi_nan_send_message(&fup);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send Follow-up for SRV query: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "Sent empty GSP Follow-up to "MACSTR" for SRV record", MAC2STR(evt->pub_if_mac));
        }
    }
}

/**
 * Service match with no SSI: seed a minimal peer record (Apple-style
 * publishers outside their pairing window, or an already-paired rematch after
 * a subscribe restart) so pairing/verify/NDP can proceed.
 */
static esp_err_t wa_sd_add_bare_peer(const uint8_t nmi[6], uint8_t publish_id,
                                     uint8_t subscribe_id, bool ndpe_support,
                                     wa_bootstrap_method_t selected_method,
                                     wa_security_mode_t mode, bool already_paired)
{
    wa_peer_rec_t *record = wa_peer_upsert(subscribe_id, nmi);
    if (record == NULL) {
        ESP_LOGE(TAG, "Failed to allocate bare peer record");
        return ESP_ERR_NO_MEM;
    }

    record->publish_id = publish_id;
    record->subscribe_id = subscribe_id;
    record->ndpe_support = ndpe_support;
    record->selected_method = selected_method;
    record->mode = mode;
    record->already_paired = already_paired;

    ESP_LOGI(TAG, "Added bare peer record: publish_id=%u, subscribe_id=%u, already_paired=%d",
             publish_id, subscribe_id, already_paired);
    return ESP_OK;
}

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
        ESP_LOGD(TAG, "Received follow-up from Peer "MACSTR" without SSI [Our ID: %d, Peer ID: %d]",
                 MAC2STR(evt->peer_if_mac), evt->inst_id, evt->peer_inst_id);
        return;
    }

    ESP_LOGI(TAG, "Received follow-up from Peer "MACSTR" [Our ID: %d, Peer ID: %d], SSI len: %u",
             MAC2STR(evt->peer_if_mac), evt->inst_id, evt->peer_inst_id, evt->ssi_len);
    ESP_LOG_BUFFER_HEXDUMP(TAG, evt->ssi, evt->ssi_len, ESP_LOG_DEBUG);

    /* Check if it's a WFA-defined SSI with Generic Service Protocol */
    if (evt->ssi_len < WA_WFA_SSI_HDR_LEN) {
        ESP_LOGD(TAG, "Follow-up SSI too short for WFA header");
        return;
    }

    const uint8_t oui_wfa[WIFI_OUI_LEN] = {0x50, 0x6F, 0x9A};
    if (memcmp(evt->ssi, oui_wfa, WIFI_OUI_LEN) != 0) {
        ESP_LOGD(TAG, "Follow-up SSI is not WFA-defined (starts %02x:%02x:%02x), ignoring",
                 evt->ssi[0], evt->ssi[1], evt->ssi[2]);
        return;
    }

    if (evt->ssi[WA_WFA_SSI_PROTO_OFFSET] != WIFI_SVC_PROTO_GENERIC) {
        ESP_LOGD(TAG, "Follow-up SSI protocol is not GSP (proto=%d), ignoring",
                 evt->ssi[WA_WFA_SSI_PROTO_OFFSET]);
        return;
    }

    /* Case 1: Empty GSP (4 bytes) - Subscriber requesting SRV record (we are publisher) */
    if (evt->ssi_len == WA_WFA_SSI_HDR_LEN) {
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
        esp_err_t ret = get_ssi_for_srv_record(pub_info->service_name, pub_info->port,
                                               WA_ANDROID_COMPAT ? pub_info->hostname : NULL,
                                               &srv_ssi, &srv_ssi_len);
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
    /* Parse SRV record (port, optional hostname) */
    uint16_t port = 0;
    char hostname[64] = {0};
    esp_err_t ret = parse_ssi_for_srv_aaaa(evt->ssi, evt->ssi_len, &port,
                                           hostname, sizeof(hostname));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to parse SRV record from follow-up: %s", esp_err_to_name(ret));
        return;
    }

    /* Store in this peer's record. Find and write in one critical section:
     * the fields are read under the pool lock by app tasks, and a session
     * stop can free the record at any point around this handler. */
    bool stored = false;
    wa_peer_lock();
    wa_peer_rec_t *ptr_record = wa_peer_find(evt->inst_id, evt->peer_if_mac);
    if (ptr_record != NULL) {
        ptr_record->port = port;
        ptr_record->srv_received = true;
        if (hostname[0] != '\0') {
            strncpy(ptr_record->hostname, hostname, sizeof(ptr_record->hostname) - 1);
            ptr_record->hostname[sizeof(ptr_record->hostname) - 1] = '\0';
        }
        stored = true;
    }
    wa_peer_unlock();

    if (!stored) {
        ESP_LOGD(TAG, "No PTR record found for peer "MACSTR", ignoring SRV response", MAC2STR(evt->peer_if_mac));
        return;
    }
    ESP_LOGI(TAG, "Received SRV record via Follow-up: port=%u", port);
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

    wifi_nan_datapath_resp_t ndp_resp = {0};
    ndp_resp.ndp_id = evt->ndp_id;
    memcpy(ndp_resp.peer_mac, evt->peer_nmi, ETH_ALEN);

    /* Seed (or refresh) the peer record while the event still carries our
     * publish id — the confirm event does not; it resolves this record by the
     * ndp_id stamped after the accept below. Without a record the datapath
     * would be untrackable (the confirm handler creates none), so reject. */
    bool accept = true;
    wa_peer_rec_t *rec = wa_peer_upsert(evt->publish_id, evt->peer_nmi);
    wa_peer_handle_t handle = WA_PEER_NONE;
    if (rec == NULL) {
        ESP_LOGW(TAG, "No peer slot for inbound NDP from "MACSTR", rejecting",
                 MAC2STR(evt->peer_nmi));
        accept = false;
    } else {
        wa_peer_lock();
        handle = wa_peer_handle(rec);
        wa_peer_unlock();
    }

#if WA_NDPE_SUPPORT
    wa_service_ctx_t *pub_info = wa_ctx_resolve(evt->publish_id, WA_ROLE_ADVERTISE);
    bool legacy = is_legacy_peer(evt->peer_nmi);
    uint8_t *ssi = NULL;
    uint16_t ssi_len = 0;

    if (accept && !legacy) {
        /* NDPE-capable peer: deliver the SRV record in the NDP response
         * (a legacy peer already got it via Follow-up). */
        if (pub_info == NULL) {
            ESP_LOGE(TAG, "No published service info for publish_id=%u, rejecting", evt->publish_id);
            accept = false;
        } else if (get_ssi_for_srv_record(pub_info->service_name, pub_info->port,
                                          WA_ANDROID_COMPAT ? pub_info->hostname : NULL,
                                          &ssi, &ssi_len) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create SSI for SRV record, rejecting");
            accept = false;
        } else {
            ndp_resp.ssi = ssi;
            ndp_resp.ssi_len = ssi_len;
        }
    }
#endif

    ndp_resp.accept = accept;
    esp_err_t ret = esp_wifi_nan_datapath_resp(&ndp_resp);
#if WA_NDPE_SUPPORT
    free(ssi);
#endif
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to respond to NDP request: %s", esp_err_to_name(ret));
        return;
    }
    if (!accept) {
        return;
    }

    /* Store the ndp_id only now that the accept has actually been sent. A
     * record with an ndp_id counts as busy (never evicted), so storing it
     * earlier would leave the slot stuck forever if an error path above
     * returned without sending the response. */
    wa_peer_lock();
    if (wa_peer_lookup(handle) == rec) {
        rec->ndp_id = evt->ndp_id;
    }
    wa_peer_unlock();

#if WA_NDPE_SUPPORT
    if (legacy) {
        ESP_LOGI(TAG, "Accepted NDP from legacy peer "MACSTR" (SRV already sent via Follow-up)",
                 MAC2STR(evt->peer_nmi));
    } else {
        ESP_LOGI(TAG, "Accepted NDP from NDPE peer "MACSTR" with SRV record (service=%s, port=%u)",
                 MAC2STR(evt->peer_nmi), pub_info->service_name, pub_info->port);
    }
#else
    ESP_LOGI(TAG, "Accepted NDP from peer "MACSTR" (NDPE not supported in this ESP-IDF version)",
             MAC2STR(evt->peer_nmi));
#endif
}

/**
 * @brief Fill a wa_endpoint_t from an address/port snapshot copied out of a
 *        peer record under the pool lock
 *
 * This calls into esp_netif and so must run unlocked; by then the record may
 * already be freed and reused, which is why it takes the copied values and
 * not the record.
 */
static void wa_fill_endpoint(const ip6_addr_t *addr, uint16_t port, wa_endpoint_t *ep)
{
    memset(ep, 0, sizeof(*ep));
    memcpy(&ep->addr, addr, sizeof(ep->addr));
    ep->port = port;
    ep->netif = s_nan_netif;
    ep->netif_index = (s_nan_netif != NULL)
                          ? (uint8_t)esp_netif_get_netif_impl_index(s_nan_netif) : 0;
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

    /* The confirm event carries no service id: resolve the record by the
     * ndp_id stamped at indication time (inbound), else by the outbound
     * connect in flight to this NMI. Records are created by the indication /
     * match paths, never here. Two concurrent outbound connects to different
     * services of ONE device are indistinguishable here — serialize such
     * connects at the application level. */
    wa_peer_rec_t *found_record;
    wa_peer_handle_t handle = WA_PEER_NONE;
    wa_peer_lock();
    found_record = wa_peer_find_by_ndp(evt->ndp_id, evt->peer_nmi);
    if (found_record == NULL) {
        found_record = wa_peer_find_pending_by_nmi(evt->peer_nmi);
    }
    if (found_record != NULL) {
        handle = wa_peer_handle(found_record);
    }
    wa_peer_unlock();

    /* Work out the results (IPv6 address, SRV port) in local variables first;
     * they are copied into the record under the pool lock further down. That
     * way a wifi_aware_connect() or peer_get_info() reading the record at the
     * same time can never see a half-written value. */
    ip6_addr_t addr = {0};
    bool have_addr = false;
    uint16_t new_port = 0;
    bool have_port = false;
    char new_hostname[64] = {0};

    if (evt->status == NDP_STATUS_ACCEPTED) {
        ESP_LOGI(TAG, "NDP Confirmed: Peer "MACSTR" [NDP ID: %d]",
                 MAC2STR(evt->peer_ndi), evt->ndp_id);
        ESP_LOGI(TAG, "Datapath established successfully");

        if (found_record != NULL) {
#if WA_NDPE_SUPPORT
            /* IPv6 address from ipv6_identifier (only available with NDPE support) */
            addr.addr[0] = htonl(0xfe800000ul);
            addr.addr[1] = 0;
            memcpy(&addr.addr[2], &evt->ipv6_identifier, sizeof(evt->ipv6_identifier));
            have_addr = true;
            ESP_LOGI(TAG, "Stored IPv6 address: %s", inet6_ntoa(addr));

            /* Check if SRV record was already received via Follow-up */
            if (found_record->srv_received) {
                ESP_LOGI(TAG, "SRV record already received via Follow-up: port=%u",
                         found_record->port);
            } else if (evt->ssi_len > 0) {
                /* Parse SRV/AAAA record from SSI */
                ESP_LOGD(TAG, "Parsing SRV record from NDP Confirm SSI:");
                ESP_LOG_BUFFER_HEXDUMP(TAG, evt->ssi, evt->ssi_len, ESP_LOG_DEBUG);

                esp_err_t ret = parse_ssi_for_srv_aaaa(evt->ssi, evt->ssi_len, &new_port,
                                                       new_hostname, sizeof(new_hostname));
                if (ret == ESP_OK) {
                    have_port = true;
                    ESP_LOGI(TAG, "Stored SRV Record from NDP Confirm: port=%u", new_port);
                } else {
                    ESP_LOGE(TAG, "Failed to parse SRV record: %s", esp_err_to_name(ret));
                }
            } else if (found_record->connect_pending) {
                /* Only the connecting side needs the peer's SRV record; an
                 * inbound NDP (we are the publisher) naturally has none. */
                ESP_LOGW(TAG, "No SRV record available (not received via Follow-up or NDP)");
            }
#else
            /* NDPE not supported: ipv6_identifier and ssi not available in NDP confirm event */
            /* Derive IPv6 link-local address from peer's NDI MAC address */
            esp_wifi_nan_get_ipv6_linklocal_from_mac(&addr, evt->peer_ndi);
            have_addr = true;
            ESP_LOGI(TAG, "Derived IPv6 address from peer NDI: %s", inet6_ntoa(addr));

            /* SRV record should have been received via Follow-up */
            if (found_record->srv_received) {
                ESP_LOGI(TAG, "SRV record already received via Follow-up: port=%u",
                         found_record->port);
            } else if (found_record->connect_pending) {
                ESP_LOGW(TAG, "No SRV record available (Follow-up may not have completed)");
            }
#endif
        } else {
            /* Accepted datapath with no record to track it (freed between
             * indication and confirm): the application can never see or
             * disconnect it, so end it instead of leaking a live NDP. */
            ESP_LOGW(TAG, "No record for confirmed NDP %d from "MACSTR", ending datapath",
                     evt->ndp_id, MAC2STR(evt->peer_nmi));
            wifi_nan_datapath_end_req_t end = {0};
            end.ndp_id = evt->ndp_id;
            memcpy(end.peer_mac, evt->peer_nmi, ETH_ALEN);
            esp_wifi_nan_datapath_end(&end);
        }
    } else {
        ESP_LOGW(TAG, "NDP Rejected by peer "MACSTR" [NDP ID: %d]",
                 MAC2STR(evt->peer_ndi), evt->ndp_id);
    }

    /* Publish the result into the record, wake a pending wifi_aware_connect()
     * for THIS peer and post the public datapath event with the peer handle. */
    if (found_record != NULL) {
        bool accepted = (evt->status == NDP_STATUS_ACCEPTED);
        bool outbound = false;
        SemaphoreHandle_t sem = NULL;
        ip6_addr_t peer_addr = {0};
        uint16_t peer_port = 0;

        /* A blocked wifi_aware_connect() on an app task reads these result
         * fields, so write them under the pool lock (semaphore give and event
         * post happen outside it). The lookup re-check covers the gap since
         * we resolved the record above: a session stop may have freed it and
         * a new peer may already own the slot. */
        wa_peer_lock();
        if (wa_peer_lookup(handle) != found_record) {
            wa_peer_unlock();
            return;
        }
        if (have_addr) {
            found_record->ipv6_addr = addr;
        }
        if (have_port) {
            found_record->port = new_port;
            found_record->srv_received = true;
        }
        if (new_hostname[0] != '\0') {
            strncpy(found_record->hostname, new_hostname, sizeof(found_record->hostname) - 1);
            found_record->hostname[sizeof(found_record->hostname) - 1] = '\0';
        }
        outbound = found_record->connect_pending;
        found_record->connect_pending = false;
        /* Store the NDP id only when the datapath actually came up. Keeping
         * the id of a rejected request would have two bad effects: the record
         * would count as busy forever (ndp_id != 0 blocks eviction), and if
         * the driver later reuses that id for another datapath, the
         * terminated handler would match the wrong record. */
        found_record->ndp_id = accepted ? evt->ndp_id : 0;
        found_record->connected = accepted;
        found_record->connect_status = evt->status;
        sem = found_record->connect_sem;
        peer_addr = found_record->ipv6_addr;
        peer_port = found_record->port;
        wa_peer_unlock();

        if (sem != NULL) {
            xSemaphoreGive(sem);
        }

        if (accepted) {
            wa_event_datapath_connected_t out = {0};
            out.peer = handle;
            wa_fill_endpoint(&peer_addr, peer_port, &out.endpoint);
            out.inbound = !outbound;
            wa_post_event(WA_EVENT_DATAPATH_CONNECTED, &out, sizeof(out));
        } else if (outbound) {
            /* The datapath we requested was rejected: complete the async
             * contract (wifi_aware_connect_async() documents rejection as
             * WA_EVENT_DATAPATH_DISCONNECTED). */
            wa_event_datapath_disconnected_t out = {0};
            out.peer = handle;
            out.reason = evt->status;
            wa_post_event(WA_EVENT_DATAPATH_DISCONNECTED, &out, sizeof(out));
        }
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

    /* Clear per-peer connection state for the ended datapath. Match and
     * mutate under the pool lock (the app-side connect/disconnect paths read
     * these fields locked); post outside it. */
    int it = 0;
    for (wa_peer_rec_t *rec = wa_peer_iter(&it); rec != NULL; rec = wa_peer_iter(&it)) {
        wa_peer_handle_t handle = WA_PEER_NONE;

        wa_peer_lock();
        if (rec->in_use && rec->ndp_id != 0 && rec->ndp_id == evt->ndp_id) {
            rec->connected = false;
            rec->ndp_id = 0;
            handle = wa_peer_handle(rec);
        }
        wa_peer_unlock();

        if (handle != WA_PEER_NONE) {
            wa_event_datapath_disconnected_t out = {0};
            out.peer = handle;
            out.reason = evt->reason;
            wa_post_event(WA_EVENT_DATAPATH_DISCONNECTED, &out, sizeof(out));
            break;
        }
    }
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
    /* Created once, never deleted: a mutex that vanished under a blocked
     * taker would be a use-after-free (see wa_peer_rec_t::connect_sem). */
    if (s_api_mutex == NULL) {
        s_api_mutex = xSemaphoreCreateMutex();
        if (s_api_mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create session API mutex");
        }
    }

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
    /* Clear all service contexts, preserving the per-slot generation so
     * session handles from before deinit stay dead after re-init. */
    for (int i = 0; i < ESP_WIFI_NAN_MAX_SVC_SUPPORTED; i++) {
        uint32_t gen = s_ctx.services[i].gen;
        memset(&s_ctx.services[i], 0, sizeof(s_ctx.services[i]));
        s_ctx.services[i].gen = gen;
    }

    wa_peer_pool_reset();

#ifndef CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
    /* Keep the GOT_IP6 semaphore alive across deinit/init: a connect attempt
     * may still be blocked on it when a teardown (e.g. BOOT re-pair) runs,
     * and deleting it here would free it under the waiter. Just drop any
     * stale signal; the next attempt drains it again before waiting. */
    if (s_got_ip6_sem != NULL) {
        xSemaphoreTake(s_got_ip6_sem, 0);
    }
#endif

    /* Clear legacy peers tracking */
    memset(s_legacy_peers, 0, sizeof(s_legacy_peers));
    s_num_legacy_peers = 0;
}

static const char *wa_proto_str(wa_proto_t proto)
{
    return (proto == WA_PROTO_TCP) ? "_tcp" : "_udp";
}

esp_err_t wifi_aware_discover(const wa_subscribe_cfg_t *cfg, wa_session_handle_t *out_session)
{
    if (out_session != NULL) {
        *out_session = WA_SESSION_NONE;
    }
    if (cfg == NULL) {
        ESP_LOGE(TAG, "cfg must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->callback == NULL) {
        /* The callback is the only match-delivery mechanism; a session
         * without one can never report anything. */
        ESP_LOGE(TAG, "cfg->callback must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    const wa_dp_security_cfg_t *security = cfg->security;
    uint32_t timeout = cfg->ttl_sec;
    wa_discovery_cb_t callback = cfg->callback;
#if !WA_SECURE_NDP_SUPPORTED
    if (security != NULL && security->mode != WA_SEC_OPEN) {
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_SECURITY)");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif
    const char *service_type = cfg->service_type;
    wa_proto_t proto = cfg->proto;
    const char *proto_str = wa_proto_str(proto);
    ESP_LOGI(TAG, "Discovering services: %s.%s (timeout: %lu s)", service_type, proto_str, timeout);

    {
        esp_err_t v = wa_validate_service_type(service_type);
        if (v != ESP_OK) {
            return v;
        }
        v = wa_validate_service_subtype(cfg->service_subtype);
        if (v != ESP_OK) {
            return v;
        }
    }

    /* Configure NAN subscribe parameters */
    wifi_nan_subscribe_cfg_t subscribe_cfg = {
        .type = NAN_SUBSCRIBE_ACTIVE,
        .single_match_event = true,
        .datapath_reqd = 1,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        /* TODO: the driver only honors ttl in NAN-USD mode; the NAN-sync
         * discovery engine ignores it, so this subscribe never times out on
         * its own. Pre-existing issue, on every IDF version. Fix by running
         * an esp_timer for ttl_sec that cancels the subscribe, and fix
         * the driver to honor (or reject) ttl in sync mode. */
        .ttl = timeout,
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
    if (!WA_ANDROID_COMPAT) {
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
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_SECURITY)");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }

    /* Build the DNS-SD service name (e.g., "_http._tcp"). The driver hashes
     * the lowercased string into the 6-byte NAN Service ID and matching
     * happens on that ID alone — this string is the entire matching input. */
    int len = snprintf(subscribe_cfg.service_name, ESP_WIFI_MAX_SVC_NAME_LEN, "_%s.%s", service_type, proto_str);
    if (len < 0 || len >= ESP_WIFI_MAX_SVC_NAME_LEN) {
        ESP_LOGE(TAG, "Service name too long");
        return ESP_ERR_INVALID_ARG;
    }

    /* Allocate a service context for this discover instance */
    wa_api_lock();
    wa_service_ctx_t *ctx = wa_ctx_alloc();
    if (ctx == NULL) {
        wa_api_unlock();
        ESP_LOGE(TAG, "No free service slot (max %d services)", ESP_WIFI_NAN_MAX_SVC_SUPPORTED);
        return ESP_ERR_NO_MEM;
    }
    ctx->role = WA_ROLE_DISCOVER;
    ctx->callback = callback;
    ctx->user_ctx = cfg->user_ctx;
    ctx->timeout = timeout;
    ctx->stop_on_first_match = cfg->stop_on_first_match;
    if (security != NULL) {
        ctx->security = *security;
    }
    strncpy(ctx->service_name, subscribe_cfg.service_name, sizeof(ctx->service_name) - 1);
    ctx->service_name[sizeof(ctx->service_name) - 1] = '\0';

    /* Subscribe to the NAN service */
    uint8_t sub_id = esp_wifi_nan_subscribe_service(&subscribe_cfg);
    if (sub_id == 0) {
        ESP_LOGE(TAG, "Failed to subscribe to NAN service");
        wa_ctx_release(ctx);
        wa_api_unlock();
        return ESP_FAIL;
    }
    ctx->svc_id = sub_id;

    if (out_session != NULL) {
        *out_session = wa_session_handle_of(ctx);
    }
    wa_api_unlock();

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

/* Send the NDP request for a peer and mark it outbound-pending. The record
 * can be freed (and its slot given to a new peer) by a concurrent stop or
 * eviction at any moment, so @p rec is checked against @p peer again on both
 * sides of the driver call. */
static esp_err_t wa_send_ndp_request(wa_peer_rec_t *rec, wa_peer_handle_t peer)
{
    wifi_nan_datapath_req_t ndp_req = {0};

    wa_peer_lock();
    if (wa_peer_lookup(peer) != rec) {
        wa_peer_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    ndp_req.pub_id = rec->publish_id;
    /* Each device numbers its own publish instances, so the same publish id
     * can appear on different devices — the MAC is what picks the device. */
    memcpy(ndp_req.peer_mac, rec->nmi, ETH_ALEN);
    rec->connect_pending = true;
    rec->connect_status = -1;
    wa_peer_unlock();

    ndp_req.confirm_required = false;
    int ndp_id = esp_wifi_nan_datapath_req(&ndp_req);

    wa_peer_lock();
    bool valid = (wa_peer_lookup(peer) == rec);
    if (ndp_id <= 0) {
        if (valid) {
            rec->connect_pending = false;
        }
        wa_peer_unlock();
        ESP_LOGE(TAG, "Failed to send NDP request: ndp_id=%d", ndp_id);
        return ESP_FAIL;
    }
    /* The NDP-confirm event often arrives before this call even returns. If
     * it already has (connect_pending cleared), the confirm handler has set
     * ndp_id to its final value — possibly 0 for a rejected request — and we
     * must not overwrite that with the now-outdated id from the request. */
    if (valid && rec->connect_pending) {
        rec->ndp_id = (uint8_t)ndp_id;
    }
    wa_peer_unlock();
    ESP_LOGD(TAG, "NDP request sent (ndp_id=%d)", ndp_id);
    return ESP_OK;
}

esp_err_t wifi_aware_connect(wa_peer_handle_t peer, uint32_t timeout_ms, wa_endpoint_t *out)
{
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    if (timeout_ms == 0) {
        timeout_ms = 10000;
    }

    ESP_LOGI(TAG, "Connecting to peer "MACSTR" (instance=%s, subtype=%s, pairing_name=%s, publish_id=%u)",
             MAC2STR(rec->nmi),
             rec->instance_name[0] ? rec->instance_name : "(none)",
             rec->service_subtype[0] ? rec->service_subtype : "(none)",
             rec->pairing_info.pairing_name[0] ? rec->pairing_info.pairing_name : "(none)",
             rec->publish_id);

    /* Signalled by the NDP-confirm handler once this peer's datapath result
     * is known and its IPv6/port have been stored in the record. Created
     * outside the lock (heap), assigned under it: a concurrent connect to the
     * same peer must not overwrite (and thereby leak + orphan) the winner. */
    if (rec->connect_sem == NULL) {
        SemaphoreHandle_t sem = xSemaphoreCreateBinary();
        if (sem == NULL) {
            ESP_LOGE(TAG, "Failed to create NDP-confirm semaphore");
            return ESP_ERR_NO_MEM;
        }
        wa_peer_lock();
        if (rec->connect_sem == NULL) {
            rec->connect_sem = sem;
            sem = NULL;
        }
        wa_peer_unlock();
        if (sem != NULL) {
            vSemaphoreDelete(sem);  /* another task installed rec->connect_sem first; drop ours */
        }
    }
    /* Drop any stale NDP signal from a previous attempt. */
    xSemaphoreTake(rec->connect_sem, 0);

    esp_err_t ret = wa_send_ndp_request(rec, peer);
    if (ret != ESP_OK) {
        return ret;
    }

    /*
     * Block until the NDP-confirm handler runs: it establishes the datapath
     * and stores the peer IPv6/port that we return. With static ND6 entries
     * (IDF 6.1+) the NAN interface's own link-local is already valid by this
     * point; without them, wait for GOT_IP6 below.
     *
     * Loop: a semaphore token leaked by a previous occupant of this slot
     * (freed mid-connect) can wake us before OUR confirm has run; status is
     * still -1 with the request pending, so re-wait the remaining time.
     */
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    int status;
    for (;;) {
        TickType_t now = xTaskGetTickCount();
        TickType_t remain = ((int32_t)(deadline - now) > 0) ? (deadline - now) : 0;
        if (xSemaphoreTake(rec->connect_sem, remain) != pdTRUE) {
            ESP_LOGW(TAG, "Timeout waiting for datapath confirm");
            /* No confirm ever arrived. Clear the id we stored when sending
             * the request: otherwise this abandoned attempt would keep the
             * record marked busy forever, and if the driver reuses the id
             * later, the terminated handler could match this stale record. */
            wa_peer_lock();
            if (wa_peer_lookup(peer) == rec) {
                rec->connect_pending = false;
                rec->ndp_id = 0;
            }
            wa_peer_unlock();
            return ESP_ERR_TIMEOUT;
        }
        wa_peer_lock();
        bool valid = (wa_peer_lookup(peer) == rec);
        status = rec->connect_status;
        bool pending = rec->connect_pending;
        wa_peer_unlock();
        if (!valid) {
            return ESP_ERR_NOT_FOUND;   /* peer freed while we waited */
        }
        if (status == -1 && pending) {
            continue;                   /* spurious wake, confirm still due */
        }
        break;
    }

    if (status != NDP_STATUS_ACCEPTED) {
        ESP_LOGE(TAG, "Datapath rejected by peer (status=%d)", status);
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

    if (out != NULL) {
        /* Copy the endpoint fields under the lock: the record can be freed
         * and re-used during the IPv6 wait above. */
        ip6_addr_t addr;
        uint16_t port;
        wa_peer_lock();
        if (wa_peer_lookup(peer) != rec) {
            wa_peer_unlock();
            return ESP_ERR_NOT_FOUND;
        }
        addr = rec->ipv6_addr;
        port = rec->port;
        wa_peer_unlock();

        wa_fill_endpoint(&addr, port, out);
        ESP_LOGI(TAG, "Resolved port: %u", out->port);
    }

    return ESP_OK;
}

esp_err_t wifi_aware_connect_async(wa_peer_handle_t peer)
{
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    return wa_send_ndp_request(rec, peer);
}

esp_err_t wifi_aware_disconnect(wa_peer_handle_t peer)
{
    /* Snapshot under the lock: a freed-and-reused slot must not send a
     * datapath-end for some other peer's live NDP. */
    uint8_t ndp_id;
    uint8_t nmi[ETH_ALEN];
    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    ndp_id = rec->ndp_id;
    memcpy(nmi, rec->nmi, ETH_ALEN);
    wa_peer_unlock();

    if (ndp_id == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_nan_datapath_end_req_t end = {0};
    end.ndp_id = ndp_id;
    memcpy(end.peer_mac, nmi, ETH_ALEN);
    esp_err_t ret = esp_wifi_nan_datapath_end(&end);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Ended datapath ndp_id=%u with "MACSTR, end.ndp_id, MAC2STR(end.peer_mac));
    }
    return ret;
}

esp_err_t wifi_aware_peer_get_info(wa_peer_handle_t peer, wa_peer_info_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    wa_peer_fill_info(rec, out);
    wa_peer_unlock();
    return ESP_OK;
}

#if WA_PAIRING_SUPPORTED
/**
 * @brief Build an RFC 6763 TXT buffer from pairing_info
 *        (vendorName / modelName / pairingName). Caller frees *txt_out.
 */
static esp_err_t wa_build_pairing_txt(const wa_pairing_info_t *pinfo,
                                      uint8_t **txt_out, uint16_t *txt_len_out)
{
    static const struct { const char *key; size_t off; } pi_keys[] = {
        {"vendorName",  offsetof(wa_pairing_info_t, vendor_name)},
        {"modelName",   offsetof(wa_pairing_info_t, model_name)},
        {"pairingName", offsetof(wa_pairing_info_t, pairing_name)},
    };

    *txt_out = NULL;
    *txt_len_out = 0;

    uint16_t txt_len = 0;
    for (size_t i = 0; i < sizeof(pi_keys) / sizeof(pi_keys[0]); i++) {
        const char *val = (const char *)pinfo + pi_keys[i].off;
        if (val[0] != '\0') {
            txt_len += 1 + strlen(pi_keys[i].key) + 1 + strlen(val);
        }
    }
    if (txt_len == 0) {
        return ESP_OK;
    }

    uint8_t *txt = calloc(1, txt_len);
    if (txt == NULL) {
        ESP_LOGE(TAG, "Failed to allocate TXT buffer");
        return ESP_ERR_NO_MEM;
    }

    uint16_t offset = 0;
    for (size_t i = 0; i < sizeof(pi_keys) / sizeof(pi_keys[0]); i++) {
        const char *val = (const char *)pinfo + pi_keys[i].off;
        if (val[0] == '\0') continue;
        size_t key_len = strlen(pi_keys[i].key);
        size_t val_len = strlen(val);
        txt[offset++] = (uint8_t)(key_len + 1 + val_len);
        memcpy(&txt[offset], pi_keys[i].key, key_len);
        offset += key_len;
        txt[offset++] = '=';
        memcpy(&txt[offset], val, val_len);
        offset += val_len;
    }

    *txt_out = txt;
    *txt_len_out = txt_len;
    return ESP_OK;
}
#endif /* WA_PAIRING_SUPPORTED */

/**
 * @brief Call esp_wifi_nan_publish_service() using only fields already
 *        stored in ctx
 *
 * Nothing is read from the caller's config, so a later republish (e.g. a
 * future runtime pairing toggle) can reuse it unchanged.
 */
static esp_err_t wa_publish_ctx(wa_service_ctx_t *ctx)
{
    /* Configure NAN publish parameters. Android subscribers default to passive
     * subscribe (they never transmit queries), so Android compat mode must
     * broadcast unsolicited publish SDFs in every DW; solicited-only would
     * leave both sides silent. */
    wifi_nan_publish_cfg_t publish_cfg = {
        .type = WA_ANDROID_COMPAT ? NAN_PUBLISH_UNSOLICITED
                                  : NAN_PUBLISH_SOLICITED,
        .datapath_reqd = 1,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        .ndp_resp_needed = 1,
        /* TODO: the driver only honors ttl in NAN-USD mode; the NAN-sync
         * discovery engine ignores it, so this publish never times out on
         * its own. Pre-existing issue, on every IDF version. Fix by running
         * an esp_timer for ttl_sec that cancels the publish, and fix the
         * driver to honor (or reject) ttl in sync mode. */
        .ttl = ctx->ttl,
#endif
    };
    strncpy(publish_cfg.service_name, ctx->service_name, sizeof(publish_cfg.service_name) - 1);

    /* security_cfg points to a params struct on this stack;
     * esp_wifi_nan_publish_service() copies its contents. */
#if WA_SECURE_NDP_SUPPORTED
    wifi_nan_discovery_security_params_t sec_params = {0};
    /* Advertise group-addressed data (GTK) and management (IGTK/BIGTK) protection
     * for secured NDP so a peer that requires them (e.g. iOS) can negotiate.
     * Actual key exchange is gated on the peer also advertising support in its
     * CSIA. Android peers support neither (gtkCipherSuites=0), so don't
     * advertise them in Android compat mode. */
    if (!WA_ANDROID_COMPAT) {
        sec_params.group_data_prot = 1;
        sec_params.group_mgmt_prot = 1;
    }
#if WA_PAIRING_SUPPORTED
    wifi_nan_pairing_cfg_t pairing_cfg = {0};
#endif
#endif

    const wa_dp_security_cfg_t *security = &ctx->security;
    if (security->mode != WA_SEC_OPEN) {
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
        else if (security->mode == WA_SEC_PIN_PAIRING ||
                 security->mode == WA_SEC_BOTH_PWD_PIN_PAIRING) {
            int cred = 0;
            if (security->mode == WA_SEC_BOTH_PWD_PIN_PAIRING) {
                /* Shared Key based credential alongside pairing */
                sec_params.creds[0].csid = WIFI_NAN_CSID_NCS_SK_128;
                sec_params.creds[0].use_pmk = false;
                strncpy(sec_params.creds[0].passphrase, security->pwd.password,
                        sizeof(sec_params.creds[0].passphrase) - 1);
                cred = 1;
            }
            /* Public Key based credential, no passphrase needed */
            sec_params.creds[cred].csid = WIFI_NAN_CSID_NCS_PK_PASN_128;
            sec_params.creds[cred].use_pmk = false;
            sec_params.num_credentials = cred + 1;

            /* DCEA bits (Apple model): Pairing Setup follows the pairing
             * window; NPK/NIK caching stays on so previously-paired peers can
             * verify even while the window is closed. */
            pairing_cfg.pairing_setup = ctx->pairing_mode_active ? 1 : 0;
            pairing_cfg.npk_nik_caching = security->pairing.caching_enabled ? 1 : 0;
            pairing_cfg.bootstrapping_methods = WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY;
            publish_cfg.pairing = &pairing_cfg;

            ESP_LOGI(TAG, "Pairing (mode=%d): setup=%d, caching=%d, method=PIN_CODE_DISPLAY",
                     security->mode, pairing_cfg.pairing_setup, pairing_cfg.npk_nik_caching);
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
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_SECURITY)");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }

    /* TXT device info (vendorName/modelName/pairingName) goes on the air ONLY
     * while the pairing window is open (Apple Wi-Fi Aware guideline). */
    uint8_t *txt_buf = NULL;
    uint16_t txt_buf_len = 0;
#if WA_PAIRING_SUPPORTED
    if (ctx->has_pairing_info && ctx->pairing_mode_active) {
        esp_err_t ret = wa_build_pairing_txt(&ctx->pairing_info, &txt_buf, &txt_buf_len);
        if (ret != ESP_OK) {
            return ret;
        }
    }
#endif

    /* DNS-SD identity (instance name, subtype) goes on the air only in
     * Android compat mode, where the peer application lists matched services.
     * Default and iOS modes follow the Apple guideline: nameless SSI. */
    esp_err_t ret = get_ssi_for_ptr_record(ctx->service_name,
                                           WA_ANDROID_COMPAT ? ctx->instance_name : NULL,
                                           WA_ANDROID_COMPAT ? ctx->service_subtype : NULL,
                                           txt_buf, txt_buf_len,
                                           &publish_cfg.ssi, &publish_cfg.ssi_len);
    free(txt_buf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create SSI for PTR record");
        return ret;
    }

    /* Publish the NAN service (the stack copies cfg and SSI content) */
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    uint8_t pub_id = esp_wifi_nan_publish_service(&publish_cfg, true /* ndp_resp_needed */);
#else
    uint8_t pub_id = esp_wifi_nan_publish_service(&publish_cfg);
#endif
    free(publish_cfg.ssi);

    if (pub_id == 0) {
        ESP_LOGE(TAG, "Failed to publish NAN service");
        return ESP_FAIL;
    }
    ctx->svc_id = pub_id;

    ESP_LOGI(TAG, "NAN service published successfully (ID: %d, service: %s, port: %u, pairable: %d)",
             pub_id, ctx->service_name, ctx->port, ctx->pairing_mode_active);
    return ESP_OK;
}

esp_err_t wifi_aware_advertise(const wa_publish_cfg_t *cfg, wa_session_handle_t *out_session)
{
    if (out_session != NULL) {
        *out_session = WA_SESSION_NONE;
    }
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Invalid parameters: cfg must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    {
        esp_err_t v = wa_validate_publish_cfg(cfg);
        if (v != ESP_OK) {
            return v;
        }
    }
    const wa_dp_security_cfg_t *security = cfg->security;
    uint16_t port = cfg->port;
    uint32_t timeout = cfg->ttl_sec;
#if !WA_SECURE_NDP_SUPPORTED
    if (security != NULL && security->mode != WA_SEC_OPEN) {
        ESP_LOGE(TAG, "Secure NDP not supported in this build (enable CONFIG_ESP_WIFI_NAN_SECURITY)");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif

    const char *instance_name = cfg->instance_name;
    const char *service_type = cfg->service_type;
    wa_proto_t proto = cfg->proto;

    const char *hostname = s_config_hostname;
    if (hostname == NULL) {
        ESP_LOGE(TAG, "Hostname not configured (wa_init_config_t.hostname is NULL)");
        return ESP_ERR_INVALID_ARG;
    }
    const char *proto_str = wa_proto_str(proto);
    ESP_LOGI(TAG, "Starting advertisement: host=%s, instance=%s, service=%s.%s, port=%u, timeout=%lu s",
             hostname, instance_name, service_type, proto_str, port, timeout);

    /* Fill the context first: the publish parameters are built entirely from
     * it (wa_publish_ctx). */
    wa_api_lock();
    wa_service_ctx_t *ctx = wa_ctx_alloc();
    if (ctx == NULL) {
        wa_api_unlock();
        ESP_LOGE(TAG, "No free service slot (max %d services)", ESP_WIFI_NAN_MAX_SVC_SUPPORTED);
        return ESP_ERR_NO_MEM;
    }
    ctx->role = WA_ROLE_ADVERTISE;
    ctx->port = port;
    ctx->ttl = timeout;
    if (security != NULL) {
        ctx->security = *security;
    }
    strncpy(ctx->hostname, hostname, sizeof(ctx->hostname) - 1);
    strncpy(ctx->instance_name, instance_name, sizeof(ctx->instance_name) - 1);
    if (cfg->service_subtype != NULL) {
        strncpy(ctx->service_subtype, cfg->service_subtype, sizeof(ctx->service_subtype) - 1);
    }
    /* Base DNS-SD service name, the driver's matching input (hashed to the
     * 6-byte NAN Service ID). Deliberately excludes the subtype: subtyped and
     * plain peers must still match; the subtype travels only in the SSI. */
    int len = snprintf(ctx->service_name, sizeof(ctx->service_name), "_%s.%s",
                       service_type, proto_str);
    if (len < 0 || len >= (int)sizeof(ctx->service_name)) {
        ESP_LOGE(TAG, "Service name too long");
        wa_ctx_release(ctx);
        wa_api_unlock();
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->pairing_info != NULL) {
        ctx->pairing_info = *cfg->pairing_info;
        ctx->has_pairing_info = true;
    }
    /* A session published with a pairing security mode accepts pairing for
     * its whole lifetime; other sessions never do. Toggling this at runtime
     * (as Apple's pairing mode does) is not implemented yet. */
    ctx->pairing_mode_active = (ctx->security.mode == WA_SEC_PIN_PAIRING ||
                                ctx->security.mode == WA_SEC_BOTH_PWD_PIN_PAIRING);

    esp_err_t ret = wa_publish_ctx(ctx);
    if (ret != ESP_OK) {
        wa_ctx_release(ctx);
        wa_api_unlock();
        return ret;
    }

    if (out_session != NULL) {
        *out_session = wa_session_handle_of(ctx);
    }
    wa_api_unlock();
    return ESP_OK;
}

#if WA_PAIRING_SUPPORTED
bool wa_sd_advertise_pairable(uint8_t own_svc_id)
{
    wa_service_ctx_t *ctx = wa_ctx_resolve(own_svc_id, WA_ROLE_ADVERTISE);
    /* On subscriber-side exchanges own_svc_id is our subscribe id, so the
     * WA_ROLE_ADVERTISE resolve above finds no session. Treat that as
     * pairable instead of refusing the request. */
    return (ctx == NULL) || ctx->pairing_mode_active;
}
#endif

/* Every WA_EVENT post goes through here (see wa_peer_i.h). Most posts run on
 * the default event loop's own task, so waiting forever on a full queue would
 * deadlock the loop — wait briefly, then drop the event and log it. */
void wa_post_event(int32_t id, const void *data, size_t size)
{
    if (esp_event_post(WA_EVENT, id, (void *)data, size, pdMS_TO_TICKS(2000)) != ESP_OK) {
        ESP_LOGW(TAG, "Dropped WA_EVENT %d (event queue full)", (int)id);
    }
}

/* True while any session slot is claimed. */
static bool wa_any_session_active(void)
{
    bool active = false;
    portENTER_CRITICAL(&s_sess_lock);
    for (int i = 0; i < ESP_WIFI_NAN_MAX_SVC_SUPPORTED; i++) {
        if (s_ctx.services[i].in_use) {
            active = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_sess_lock);
    return active;
}

/**
 * @brief Tear down a service: end active datapaths, cancel the NAN service,
 *        free owned peer records, release the slot and post SESSION_STOPPED.
 *
 * The driver-facing half is best-effort: if the stack no longer knows the
 * service, resolution failure must NOT skip the component-side cleanup
 * (events, peers, slot).
 */
static esp_err_t wa_service_stop(wa_service_ctx_t *ctx)
{
    /* This session's driver service id, captured at publish/subscribe time.
     * Query the stack by id for the live peer count; when the stack no longer
     * knows the service, skip the driver-facing teardown but still run the
     * component-side cleanup below (peers, slot, events). */
    uint8_t svc_id = ctx->svc_id;
    bool in_stack = false;
    int num_peers = 0;
    char svc_name[ESP_WIFI_MAX_SVC_NAME_LEN] = {0};
    esp_err_t ret = ESP_OK;

    if (svc_id != 0) {
        /* esp_wifi_nan_get_own_svc_info() takes its id argument as in/out
         * and may write through it, so pass a copy and keep svc_id intact. */
        uint8_t id = svc_id;
        in_stack = (esp_wifi_nan_get_own_svc_info(&id, svc_name, &num_peers) == ESP_OK);
    }
    if (!in_stack) {
        ESP_LOGD(TAG, "Own service '%s' (id=%u) not in the stack (already gone?)",
                 ctx->service_name, svc_id);
    }

    /* Tear down any active datapaths: enumerate this service's peers and end
     * every peer that has an active NDP. */
    if (in_stack && num_peers > 0) {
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
                    memcpy(end.peer_mac, peers[i].peer_nmi, ETH_ALEN);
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
    if (in_stack) {
        ret = esp_wifi_nan_cancel_service(svc_id);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to cancel NAN service id=%u: %s", svc_id, esp_err_to_name(ret));
        }
    }

    /* Free the peer records this session owns and post WA_EVENT_PEER_LOST
     * for each, so applications know those handles are now invalid. The
     * check and the free are two steps, and the event task can evict a
     * record and give its slot to a new peer in between — which is why the
     * free goes through wa_peer_free_matching(): it frees only if the handle
     * still refers to the same record. */
    int it = 0;
    for (wa_peer_rec_t *rec = wa_peer_iter(&it); rec != NULL; rec = wa_peer_iter(&it)) {
        wa_peer_handle_t handle = WA_PEER_NONE;

        wa_peer_lock();
        if (rec->in_use && svc_id != 0 && rec->own_svc_id == svc_id) {
            handle = wa_peer_handle(rec);
        }
        wa_peer_unlock();

        if (handle != WA_PEER_NONE && wa_peer_free_matching(rec, handle)) {
            wa_event_peer_lost_t lost = { .peer = handle };
            wa_post_event(WA_EVENT_PEER_LOST, &lost, sizeof(lost));
        }
    }

    /* Release the slot and announce the session's end */
    wa_event_session_stopped_t stopped = { .session = wa_session_handle_of(ctx) };
    wa_ctx_release(ctx);
    wa_post_event(WA_EVENT_SESSION_STOPPED, &stopped, sizeof(stopped));

    /* If that was the last session, the records still left in the pool
     * belong to no one (for example peers created by an inbound NDP): free
     * them now, with a WA_EVENT_PEER_LOST each, rather than letting them sit
     * until deinit. Records with a live datapath or a pairing exchange in
     * progress are left alone — those end through disconnect, eviction or
     * deinit later. */
    if (!wa_any_session_active()) {
        it = 0;
        for (wa_peer_rec_t *rec = wa_peer_iter(&it); rec != NULL; rec = wa_peer_iter(&it)) {
            wa_peer_handle_t handle = WA_PEER_NONE;

            wa_peer_lock();
            bool busy = !rec->in_use ||
                        rec->connected || rec->ndp_id != 0 || rec->connect_pending;
#if WA_PAIRING_SUPPORTED
            busy = busy || (rec->pairing_state != WA_PAIR_IDLE &&
                            rec->pairing_state != WA_PAIR_DONE);
#endif
            if (!busy) {
                handle = wa_peer_handle(rec);
            }
            wa_peer_unlock();

            if (handle != WA_PEER_NONE && wa_peer_free_matching(rec, handle)) {
                wa_event_peer_lost_t lost = { .peer = handle };
                wa_post_event(WA_EVENT_PEER_LOST, &lost, sizeof(lost));
            }
        }
    }
    return ret;
}

esp_err_t wifi_aware_discover_stop(wa_session_handle_t session)
{
    wa_api_lock();
    wa_service_ctx_t *ctx = wa_session_lookup(session);
    if (ctx == NULL || ctx->role != WA_ROLE_DISCOVER) {
        wa_api_unlock();
        ESP_LOGW(TAG, "No active discovery for session 0x%08lx", (unsigned long)session);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Stopping discovery: %s", ctx->service_name);
    esp_err_t ret = wa_service_stop(ctx);
    wa_api_unlock();
    return ret;
}

esp_err_t wifi_aware_advertise_stop(wa_session_handle_t session)
{
    wa_api_lock();
    wa_service_ctx_t *ctx = wa_session_lookup(session);
    if (ctx == NULL || ctx->role != WA_ROLE_ADVERTISE) {
        wa_api_unlock();
        ESP_LOGW(TAG, "No active advertisement for session 0x%08lx", (unsigned long)session);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Stopping advertise: %s instance=%s", ctx->service_name, ctx->instance_name);
    esp_err_t ret = wa_service_stop(ctx);
    wa_api_unlock();
    return ret;
}
