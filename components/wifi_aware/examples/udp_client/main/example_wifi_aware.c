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
 *
 * The matched peer is carried through the whole lifecycle as an opaque
 * wa_peer_handle_t: discovery callback -> bootstrap -> pairing (or PASN
 * verify) -> wifi_aware_connect(). No names are used to address the peer.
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

/* CONFIG_EXAMPLE_WA_PAIRING selects this example's datapath security flow:
 * PIN-code NAN pairing when enabled, passphrase otherwise. It defaults off
 * in Android compat mode — most Android peers cannot complete a secured NDP
 * against pairing-derived keys. */
#ifdef CONFIG_EXAMPLE_WA_PAIRING
#define EXAMPLE_PAIRING_FLOW_ENABLED 1
#else
#define EXAMPLE_PAIRING_FLOW_ENABLED 0
#endif

/* Handle of the matched peer — the single identifier used across discovery,
 * pairing and connection. */
static wa_peer_handle_t s_peer = WA_PEER_NONE;

/* Handle of the running discover session (for stop). */
static wa_session_handle_t s_session = WA_SESSION_NONE;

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
    ESP_LOGI(TAG, "Bootstrap complete: peer=0x%08lx status=%d method=%d reason=%d",
             (unsigned long)evt->peer, evt->status, evt->method, evt->reason_code);

    if (evt->status != WA_PAIRING_STATUS_ACCEPTED) {
        ESP_LOGW(TAG, "Bootstrap rejected by peer");
        signal_connect_result(ESP_FAIL);
        return;
    }

    wa_peer_info_t info;
    if (wifi_aware_peer_get_info(evt->peer, &info) == ESP_OK) {
        ESP_LOGI(TAG, "Starting pairing with "MACSTR" (pairing_name=%s)",
                 MAC2STR(info.nmi),
                 info.pairing_info.pairing_name[0] ? info.pairing_info.pairing_name
                                                   : "(none)");
    } else {
        ESP_LOGI(TAG, "Starting pairing");
    }
    /* The peer record latched at discovery may have been freed (session stop
     * racing the exchange) and recreated when the bootstrap response arrived.
     * The event carries the current handle, so update the latch. */
    s_peer = evt->peer;
    wa_pairing_cred_t cred = { .pincode = s_pairing_pin };
    esp_err_t err = wifi_aware_pairing_start(evt->peer, &cred);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start pairing: %s", esp_err_to_name(err));
        signal_connect_result(err);
    }
    /* Success: wait for WA_EVENT_PAIRING_CONFIRMED to signal the result. */
}

/* Start the pairing flow appropriate for this peer. The handle is the only
 * input: the peer's current attributes (already_paired, negotiated bootstrap
 * method) are fetched fresh via wifi_aware_peer_get_info() at decision time
 * rather than carried around as stale snapshots. */
static esp_err_t start_pairing_with_peer(wa_peer_handle_t peer)
{
    wa_peer_info_t info;
    esp_err_t ret = wifi_aware_peer_get_info(peer, &info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Peer handle 0x%08lx no longer valid: %s",
                 (unsigned long)peer, esp_err_to_name(ret));
        return ret;
    }

    if (info.already_paired) {
        ESP_LOGI(TAG, "Peer already paired; skipping bootstrap and starting PASN verify");
        ret = wifi_aware_pairing_verify(peer);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start PASN verification: %s", esp_err_to_name(ret));
        }
        return ret;
    }

    if (info.selected_method == WA_BOOTSTRAP_NONE) {
        ESP_LOGE(TAG, "Peer did not advertise a compatible pairing bootstrap method");
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Initiating pairing bootstrapping (method=%d)", info.selected_method);
    ret = wifi_aware_pairing_bootstrap_request(peer, info.selected_method);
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
    wa_event_pairing_confirmed_t *evt = (wa_event_pairing_confirmed_t *)event_data;

    if (evt->status != 0) {
        ESP_LOGW(TAG, "Pairing rejected by peer (reason=%d)", evt->reason_code);
        signal_connect_result(ESP_FAIL);
        return;
    }

    ESP_LOGI(TAG, "Pairing complete, ready to resolve datapath");
    s_peer = evt->peer;
    signal_connect_result(ESP_OK);
}
#endif /* EXAMPLE_PAIRING_FLOW_ENABLED */

/* Peer lifecycle visibility: the component announces handle invalidation and
 * datapath loss as events — no need to infer them from socket errors. */
static void peer_lifecycle_handler(void *arg, esp_event_base_t event_base,
                                   int32_t event_id, void *event_data)
{
    if (event_id == WA_EVENT_PEER_LOST) {
        wa_event_peer_lost_t *evt = (wa_event_peer_lost_t *)event_data;
        ESP_LOGI(TAG, "Peer handle 0x%08lx invalidated", (unsigned long)evt->peer);
    } else if (event_id == WA_EVENT_DATAPATH_DISCONNECTED) {
        wa_event_datapath_disconnected_t *evt = (wa_event_datapath_disconnected_t *)event_data;
        ESP_LOGI(TAG, "Datapath to peer 0x%08lx ended (reason=%u)",
                 (unsigned long)evt->peer, evt->reason);
    }
}

/* Invoked from the Wi-Fi event loop for each matched peer. Latches the peer's
 * handle, then either kicks off (non-blocking) pairing or, with pairing
 * disabled, signals example_wifi_aware_connect() to resolve the datapath.
 * Nothing here blocks. */
static void wifi_aware_discovery_callback(wa_session_handle_t session, wa_peer_handle_t peer,
                                          const wa_peer_info_t *info, void *user_ctx)
{
    ESP_LOGI(TAG, "Matched peer 0x%08lx:", (unsigned long)peer);
    if (info->instance_name[0] != '\0') {
        ESP_LOGI(TAG, "  Instance Name: %s", info->instance_name);
    }
#if EXAMPLE_PAIRING_FLOW_ENABLED
    /* Device info (TXT) is only on the air while the publisher is in pairing
     * mode — Apple's guidelines couple its presence to the DCEA Pairing Setup
     * bit, so the fields are empty whenever the bit is clear. */
    if (info->pairing_setup_enabled) {
        ESP_LOGI(TAG, "  Vendor: %s, Model: %s, PairingName: %s",
                 info->pairing_info.vendor_name,
                 info->pairing_info.model_name,
                 info->pairing_info.pairing_name);
    }
    ESP_LOGI(TAG, "  Peer capabilities: pairing_setup=%d caching=%d already_paired=%d",
             info->pairing_setup_enabled, info->caching_enabled, info->already_paired);
#endif

    s_peer = peer;

#if EXAMPLE_PAIRING_FLOW_ENABLED
    esp_err_t perr = start_pairing_with_peer(peer);
    if (perr != ESP_OK) {
        signal_connect_result(perr);
    }
#else
    ESP_LOGI(TAG, "Service matched, ready to resolve");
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

#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
    const bool erase_old = erase;
#else
    const bool erase_old = false;
    (void)erase;
#endif
    const wa_init_config_t wa_cfg = {
        .trigger = WA_TRIGGER_NONE,
        .hostname = NULL,
        .erase_old_creds = erase_old,
#ifdef CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
        .use_nvs_for_caching = true,
#else
        .use_nvs_for_caching = false,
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
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_PAIRING_CONFIRMED,
                                               &pairing_confirm_handler,
                                               NULL));
#endif
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT, WA_EVENT_PEER_LOST,
                                               &peer_lifecycle_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT, WA_EVENT_DATAPATH_DISCONNECTED,
                                               &peer_lifecycle_handler, NULL));

    /* Reset the latched peer and drop any stale signal for a fresh
     * (re-)discovery. */
    s_peer = WA_PEER_NONE;
    xSemaphoreTake(s_connect_sem, 0);
    s_connect_status = ESP_FAIL;

    ESP_LOGI(TAG, "Starting service discovery for _%s._udp", CONFIG_EXAMPLE_SERVICE_TYPE);
#if CONFIG_ESP_WIFI_NAN_SECURITY
    const wa_dp_security_cfg_t security = {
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
#endif
    const wa_subscribe_cfg_t sub_cfg = {
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
        .ttl_sec = 10,
        .stop_on_first_match = true,
        .callback = wifi_aware_discovery_callback,
        .user_ctx = NULL,
#if CONFIG_ESP_WIFI_NAN_SECURITY
        .security = &security,
#else
        .security = NULL,
#endif
    };
    ESP_RETURN_ON_ERROR(wifi_aware_discover(&sub_cfg, &s_session),
                        TAG, "Failed to start service discovery");

    /* Discovery/pairing run asynchronously via the event handlers above; block
     * here (this is a normal task, not the event loop) until they signal the
     * peer is ready to resolve or the attempt has failed. Wait with a
     * timeout: if no publisher appears or pairing stalls, return an error so
     * the caller's connect loop can retry instead of blocking forever. */
    if (xSemaphoreTake(s_connect_sem, pdMS_TO_TICKS(60000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out waiting for discovery/pairing");
        return ESP_ERR_TIMEOUT;
    }
    if (s_connect_status != ESP_OK) {
        ESP_LOGE(TAG, "Discovery/pairing failed: %s", esp_err_to_name(s_connect_status));
        return s_connect_status;
    }

    wa_endpoint_t ep;
    esp_err_t ret = wifi_aware_connect(s_peer, 0, &ep);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to resolve service: %s", esp_err_to_name(ret));
        return ret;
    }
    if (ep.port == 0) {
        /* Datapath is up but the peer never conveyed its service port (no SRV
         * follow-up, no port in the NDP-response SSI). This example has no
         * out-of-band port knowledge, so treat it as a failure rather than
         * sending datagrams to port 0. */
        ESP_LOGE(TAG, "Peer conveyed no service port; disconnecting");
        wifi_aware_disconnect(s_peer);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "Datapath established, peer service port %u", ep.port);

    if (out_addr != NULL) {
        *out_addr = ep.addr;
    }
    if (out_port != NULL) {
        *out_port = ep.port;
    }
    if (out_netif_index != NULL) {
        *out_netif_index = ep.netif_index;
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

    esp_err_t ret = wifi_aware_discover_stop(s_session);
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to stop service discovery: %s", esp_err_to_name(ret));
    }
    s_session = WA_SESSION_NONE;
    s_peer = WA_PEER_NONE;

    esp_err_t deinit_ret = wifi_aware_deinit();
    if (deinit_ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi_aware_deinit failed: %s", esp_err_to_name(deinit_ret));
    }

    esp_event_handler_unregister(WA_EVENT, WA_EVENT_DATAPATH_DISCONNECTED,
                                 &peer_lifecycle_handler);
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_PEER_LOST, &peer_lifecycle_handler);
#if EXAMPLE_PAIRING_FLOW_ENABLED
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_PAIRING_CONFIRMED,
                                 &pairing_confirm_handler);
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_BOOTSTRAP_COMPLETED,
                                 &bootstrap_completed_event_handler);
#endif

    return ret;
}

/* Guarded by CONFIG_ESP_WIFI_NAN_PAIRING, matching the declaration guard in
 * example_wifi_aware.h. The only caller is pair_button.c, compiled only when
 * CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE is enabled. */
#if CONFIG_ESP_WIFI_NAN_PAIRING
void example_wifi_aware_request_pairing(void)
{
    /* Unblock a connect that may be mid-flight, then drop NAN. Tearing down the
     * datapath makes the running socket error out so the app's connect loop
     * calls example_wifi_aware_connect() again and re-establishes (re-pairing
     * when the button latched an erase request — the loop consumes it via
     * pair_button_consume_erase_request()). */
    signal_connect_result(ESP_ERR_INVALID_STATE);
    example_wifi_aware_stop();
}
#endif
