/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* Wi-Fi Aware (NAN) discovery and pairing for the UDP client example.
 *
 * All NAN protocol handling — service discovery, bootstrap negotiation, pairing
 * and datapath resolution — lives here. example_wifi_aware_connect() runs the
 * whole flow synchronously on the caller's task (e.g. app_main) and returns the
 * resolved peer endpoint, so the transport layer (udp_client.c) never touches
 * the Wi-Fi Aware API and no discovery/resolve helper tasks are needed.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_err.h"
#include "esp_check.h"
#include "wifi_aware.h"
#include "example_wifi_aware.h"

static const char *TAG = "wa_service";

#define EXAMPLE_WA_DISCOVERY_TIMEOUT_S   10
#define EXAMPLE_WA_PAIRING_MARGIN_MS     15000

#if CONFIG_EXAMPLE_WA_COMPAT_ANDROID
#define EXAMPLE_WA_COMPAT_MODE WA_COMPAT_ANDROID
#elif CONFIG_EXAMPLE_WA_COMPAT_IOS
#define EXAMPLE_WA_COMPAT_MODE WA_COMPAT_IOS
#else
#define EXAMPLE_WA_COMPAT_MODE WA_COMPAT_DEFAULT
#endif

/* Android peers do not support NAN pairing: even with pairing support compiled
 * in, Android compat mode must use passphrase-secured NDP — a PIN-pairing
 * credential would fail PMKID validation at NDP setup. */
#if CONFIG_ESP_WIFI_NAN_PAIRING && !CONFIG_EXAMPLE_WA_COMPAT_ANDROID
#define EXAMPLE_PAIRING_FLOW_ENABLED 1
#else
#define EXAMPLE_PAIRING_FLOW_ENABLED 0
#endif

/* Instance name of the matched peer */
static char s_discovered_instance[64] = {0};

/* Bootstrap method negotiated from the peer's svc_match advertisement. */
static wa_bootstrap_method_t s_selected_method = WA_BOOTSTRAP_NONE;

/* Given once the peer is ready to resolve (discovery matched with pairing
 * disabled, or pairing confirmed) or once the attempt has failed. The blocking
 * example_wifi_aware_connect() waits on it; s_connect_status carries the result
 * the event handlers latch before signalling. */
static SemaphoreHandle_t s_connect_sem = NULL;
static volatile esp_err_t s_connect_status = ESP_FAIL;

/* True once wifi_aware_init() has succeeded, so example_wifi_aware_stop() can be
 * called idempotently (both the connect loop and the BOOT button may call it). */
static bool s_wa_running = false;

/* Latch the connect result and wake a blocked example_wifi_aware_connect(). Safe
 * to call from event-handler context: it only signals a semaphore. */
static void signal_connect_result(esp_err_t status)
{
    s_connect_status = status;
    if (s_connect_sem != NULL) {
        xSemaphoreGive(s_connect_sem);
    }
}

#if EXAMPLE_PAIRING_FLOW_ENABLED
/* true when discovery reports the peer is already paired (NIRA verified). */
static bool s_already_paired = false;

static uint32_t s_pairing_pin;

static void init_pairing_pin(void)
{
    s_pairing_pin = CONFIG_EXAMPLE_NAN_PAIRING_PIN;
    ESP_LOGI(TAG, "Using pairing PIN: %06lu (must match publisher)",
             (unsigned long)s_pairing_pin);
}

/* Bootstrap handshake finished: kick off the actual pairing exchange. */
static void bootstrap_completed_event_handler(void *arg, esp_event_base_t event_base,
                                                   int32_t event_id, void *event_data)
{
    wa_event_bootstrap_complete_t *evt = (wa_event_bootstrap_complete_t *)event_data;
    ESP_LOGI(TAG, "Bootstrap complete: peer=" MACSTR " status=%d method=0x%x reason=%d",
             MAC2STR(evt->peer_nmi), evt->status, evt->bootstrap_method, evt->reason_code);

    if (evt->status != WA_PAIRING_STATUS_ACCEPTED) {
        ESP_LOGW(TAG, "Bootstrap rejected by " MACSTR, MAC2STR(evt->peer_nmi));
        signal_connect_result(ESP_FAIL);
        return;
    }

    ESP_LOGI(TAG, "Starting pairing with " MACSTR, MAC2STR(evt->peer_nmi));
    union pairing_cred_t cred = { .pincode = s_pairing_pin };
    esp_err_t err = wifi_aware_pairing_start(&cred);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start pairing: %s", esp_err_to_name(err));
        signal_connect_result(err);
    }
    /* Success: wait for WIFI_EVENT_NAN_PAIRING_CONFIRM to signal the result. */
}

static esp_err_t start_pairing_with_peer(void)
{
    if (s_already_paired) {
        ESP_LOGI(TAG, "Peer already paired; skipping bootstrap and starting PASN verify");
        esp_err_t ret = wifi_aware_bootstrap_request(s_discovered_instance, WA_BOOTSTRAP_PINCODE);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to seed PASN verify context: %s", esp_err_to_name(ret));
            return ret;
        }
        union pairing_cred_t cred = { .pincode = s_pairing_pin };
        ret = wifi_aware_pairing_start(&cred);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start PASN verify pairing: %s", esp_err_to_name(ret));
        }
        return ret;
    }

    if (s_selected_method == WA_BOOTSTRAP_NONE) {
        ESP_LOGE(TAG, "Peer did not advertise a compatible pairing bootstrap method");
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Initiating pairing bootstrapping with %s (method=%d)",
             s_discovered_instance, s_selected_method);
    esp_err_t ret = wifi_aware_bootstrap_request(s_discovered_instance, s_selected_method);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Pairing bootstrap request sent");
    } else {
        ESP_LOGE(TAG, "Failed to request pairing: %s", esp_err_to_name(ret));
    }
    return ret;
}

/* Pairing confirmed: unblock example_wifi_aware_connect() so it resolves the
 * datapath on the caller's task. */
static void pairing_confirm_handler(void *arg, esp_event_base_t event_base,
                                        int32_t event_id, void *event_data)
{
    wifi_event_nan_pairing_complete_t *evt = (wifi_event_nan_pairing_complete_t *)event_data;

    if (evt->status != WA_PAIRING_STATUS_ACCEPTED) {
        ESP_LOGW(TAG, "Pairing rejected by " MACSTR " (reason=%d)",
                 MAC2STR(evt->peer_nmi), evt->reason_code);
        signal_connect_result(ESP_FAIL);
        return;
    }

    ESP_LOGI(TAG, "Pairing complete with " MACSTR ", ready to resolve datapath", MAC2STR(evt->peer_nmi));
    signal_connect_result(ESP_OK);
}
#endif /* EXAMPLE_PAIRING_FLOW_ENABLED */

/* Invoked from the Wi-Fi event loop for each matched peer. Latches the peer's
 * identity and negotiated method, then either kicks off (non-blocking) pairing
 * or, with pairing disabled, signals example_wifi_aware_connect() to resolve the
 * datapath. Nothing here blocks. */
static void wifi_aware_discovery_callback(wa_matched_peer_t *records)
{
    ESP_LOGI(TAG, "Service discovery completed");

    if (records == NULL) {
        ESP_LOGI(TAG, "No services discovered");
    } else {
        wa_matched_peer_t *current = records;

        int count = 0;
        while (current != NULL) {
            count++;
            ESP_LOGI(TAG, "--- Discovered Service #%d ---", count);
            if (current->instance_name) {
                ESP_LOGI(TAG, "  Instance Name: %s", current->instance_name);
            }
#if EXAMPLE_PAIRING_FLOW_ENABLED
            ESP_LOGI(TAG, "  Vendor: %s, Model: %s, PairingName: %s",
                     current->pairing_info.vendor_name,
                     current->pairing_info.model_name,
                     current->pairing_info.pairing_name);
#endif
            current = current->next;
        }
        ESP_LOGI(TAG, "Total services discovered: %d", count);

        /* Store the first discovered instance name. If the peer did not
         * advertise an instance name, fall back to its pairingName —
         * the stack resolves either form. */
        const char *name = records->instance_name;
#if EXAMPLE_PAIRING_FLOW_ENABLED
        if ((name == NULL || name[0] == '\0') && records->pairing_info.pairing_name[0] != '\0') {
            name = records->pairing_info.pairing_name;
        }
#endif
        if (name != NULL && name[0] != '\0') {
            strncpy(s_discovered_instance, name, sizeof(s_discovered_instance) - 1);
            s_discovered_instance[sizeof(s_discovered_instance) - 1] = '\0';
        }

        s_selected_method = records->selected_method;
#if EXAMPLE_PAIRING_FLOW_ENABLED
        s_already_paired = records->already_paired;
#endif
    }

    bool have_peer = (s_discovered_instance[0] != '\0');
#if EXAMPLE_PAIRING_FLOW_ENABLED
    have_peer = have_peer || s_already_paired;
#endif
    if (!have_peer) {
        ESP_LOGE(TAG, "No service instance found");
        signal_connect_result(ESP_ERR_NOT_FOUND);
        return;
    }

#if EXAMPLE_PAIRING_FLOW_ENABLED
    if (s_discovered_instance[0] != '\0') {
        ESP_LOGI(TAG, "Matched service: %s", s_discovered_instance);
    }
    esp_err_t perr = start_pairing_with_peer();
    if (perr != ESP_OK) {
        signal_connect_result(perr);
    }
#else
    ESP_LOGI(TAG, "Service matched, ready to resolve: %s", s_discovered_instance);
    signal_connect_result(ESP_OK);
#endif
}

esp_err_t example_wifi_aware_connect(ip6_addr_t *out_addr, uint16_t *out_port,
                                     uint32_t *out_netif_index, bool erase)
{
    /* Self-clean: a previous session may still be initialised (a failed connect
     * or a datapath that just dropped), so tear it down and re-init NAN fresh.
     * Idempotent, so the first call is a no-op. */
    example_wifi_aware_stop();

#if WA_PAIRING_SUPPORTED
    const bool erase_old = erase;
#else
    (void)erase;
#endif
    const wa_init_config_t wa_cfg = {
        .trigger = WA_TRIGGER_NONE,
        .hostname = NULL,
        .compat_mode = EXAMPLE_WA_COMPAT_MODE,
#if WA_PAIRING_SUPPORTED
        .erase_old_creds = erase_old,
#ifdef CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
        .use_nvs_for_caching = true,
#else
        .use_nvs_for_caching = false,
#endif
#endif
    };
    ESP_RETURN_ON_ERROR(wifi_aware_init(&wa_cfg), TAG, "Failed to initialize Wi-Fi Aware");
    s_wa_running = true;

    esp_wifi_set_country_code("IN", false);

    if (s_connect_sem == NULL) {
        s_connect_sem = xSemaphoreCreateBinary();
        if (s_connect_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create connect semaphore");
            return ESP_ERR_NO_MEM;
        }
    }

#if EXAMPLE_PAIRING_FLOW_ENABLED
    init_pairing_pin();
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_BOOTSTRAP_COMPLETED,
                                               &bootstrap_completed_event_handler,
                                               NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                               WIFI_EVENT_NAN_PAIRING_CONFIRM,
                                               &pairing_confirm_handler,
                                               NULL));
#endif

    /* Reset latched discovery state and drop any stale signal for a fresh
     * (re-)discovery. */
    s_discovered_instance[0] = '\0';
    s_selected_method = WA_BOOTSTRAP_NONE;
#if EXAMPLE_PAIRING_FLOW_ENABLED
    s_already_paired = false;
#endif
    xSemaphoreTake(s_connect_sem, 0);
    s_connect_status = ESP_FAIL;

    ESP_LOGI(TAG, "Starting service discovery for _%s._udp", CONFIG_EXAMPLE_SERVICE_TYPE);
    const wa_service_info_t svc_desc = {
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
    };
    const wa_match_cfg_t match = {
        .timeout = EXAMPLE_WA_DISCOVERY_TIMEOUT_S,
        .callback = wifi_aware_discovery_callback,
        .stop_on_first_match = true,
    };
#if CONFIG_ESP_WIFI_NAN_SECURITY
    wa_dp_security_cfg_t security = {
#if EXAMPLE_PAIRING_FLOW_ENABLED
        .mode = WA_SEC_PIN_PAIRING,
        .pairing = {
            .caching_enabled = true,
        },
#else
        .mode = WA_SEC_PWD,
        .pwd = {
            .password = CONFIG_EXAMPLE_NAN_PASSPHRASE,
        },
#endif
    };
    ESP_RETURN_ON_ERROR(wifi_aware_service_discover(&svc_desc, &security, &match),
                        TAG, "Failed to start service discovery");
#else
    ESP_RETURN_ON_ERROR(wifi_aware_service_discover(&svc_desc, NULL, &match),
                        TAG, "Failed to start service discovery");
#endif

    /* Discovery/pairing run asynchronously via the event handlers above; block
     * here (this is a normal task, not the event loop) until they signal the
     * peer is ready to resolve or the attempt has failed. The wait is bounded
     * so the client gives up instead of hanging forever when no publisher
     * responds. */
    const TickType_t connect_wait_ticks =
        pdMS_TO_TICKS((EXAMPLE_WA_DISCOVERY_TIMEOUT_S * 1000) + EXAMPLE_WA_PAIRING_MARGIN_MS);
    if (xSemaphoreTake(s_connect_sem, connect_wait_ticks) != pdTRUE) {
        ESP_LOGE(TAG, "Discovery/pairing timed out after %u s + %u ms",
                 EXAMPLE_WA_DISCOVERY_TIMEOUT_S, EXAMPLE_WA_PAIRING_MARGIN_MS);
        return ESP_ERR_TIMEOUT;
    }
    if (s_connect_status != ESP_OK) {
        ESP_LOGE(TAG, "Discovery/pairing failed: %s", esp_err_to_name(s_connect_status));
        return s_connect_status;
    }

    ip6_addr_t ip6addr;
    uint16_t port = 0;
    esp_err_t ret = wifi_aware_request_connection(s_discovered_instance, &ip6addr, &port);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to resolve service: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "Datapath established, peer service port %u", port);

    esp_netif_t *nan_netif = esp_netif_get_handle_from_ifkey(WA_NETIF_KEY);
    if (nan_netif != NULL && out_netif_index != NULL) {
        *out_netif_index = esp_netif_get_netif_impl_index(nan_netif);
    }
    if (out_addr != NULL) {
        *out_addr = ip6addr;
    }
    if (out_port != NULL) {
        *out_port = port;
    }
    return ESP_OK;
}

esp_err_t example_wifi_aware_stop(void)
{
    /* Idempotent: the connect loop and the BOOT button may both request a stop
     * around the same re-pair. */
    if (!s_wa_running) {
        return ESP_OK;
    }
    s_wa_running = false;

    const wa_service_info_t svc_desc = {
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
    };
    esp_err_t ret = wifi_aware_stop_discovery(&svc_desc);
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to stop service discovery: %s", esp_err_to_name(ret));
    }

    esp_err_t deinit_ret = wifi_aware_deinit();
    if (deinit_ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi_aware_deinit failed: %s", esp_err_to_name(deinit_ret));
    }

    return ret;
}

/* Guarded by the raw pairing config (not EXAMPLE_PAIRING_FLOW_ENABLED): pair_button.c
 * links against this whenever pairing is compiled in, including Android-compat
 * builds, where the button still restarts the service (nothing to re-pair). */
#if CONFIG_ESP_WIFI_NAN_PAIRING
void example_wifi_aware_request_pairing(void)
{
    /* Unblock a connect that may be mid-flight, then drop NAN. Tearing down the
     * datapath makes the running socket error out so the app's connect loop
     * calls example_wifi_aware_connect() again and re-establishes (re-pairing if
     * requested).
     *
     * signal_connect_result() only reaches the discovery/pairing wait
     * (s_connect_sem). Once pairing is confirmed, app_main may be blocked inside
     * wifi_aware_request_connection() on wa_sd's internal NDP-confirm semaphore,
     * which that signal does not reach. The 5 s timeout in
     * wifi_aware_request_connection() unblocks it (on a semaphore that
     * wa_sd_cleanup_resources() now leaves alive), so the connect loop retries. */
    signal_connect_result(ESP_ERR_INVALID_STATE);
    example_wifi_aware_stop();
}
#endif
