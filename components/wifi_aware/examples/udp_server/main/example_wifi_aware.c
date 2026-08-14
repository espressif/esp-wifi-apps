/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* Wi-Fi Aware (NAN) advertisement and pairing for the UDP server example.
 *
 * All NAN protocol handling — service advertisement, PIN generation and
 * bootstrap/pairing responses — lives here. The transport layer
 * (udp_server.c) never touches the Wi-Fi Aware API directly.
 *
 * Peers are referenced by the opaque wa_peer_handle_t carried in WA_EVENT
 * payloads. Datapath lifecycle is logged from WA_EVENT_DATAPATH_CONNECTED /
 * _DISCONNECTED; the UDP task itself still starts from IP_EVENT_GOT_IP6
 * (udp_server.c), which delivers the link-local address the socket binds to.
 */
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_err.h"
#include "esp_check.h"
#include "wifi_aware.h"
#include "example_wifi_aware.h"

static const char *TAG = "wa_service";

/* The pairing flow is compiled when the component has pairing support
 * (WA_PAIRING_SUPPORTED, from CONFIG_WIFI_AWARE_PAIRING — off by default in
 * Android compat mode). A peer that does not support NAN pairing cannot
 * complete a secured NDP against pairing-derived keys, so without pairing
 * the example secures the datapath with a passphrase instead. */
#define EXAMPLE_PAIRING_FLOW_ENABLED WA_PAIRING_SUPPORTED

/* Handle of the running advertise session (for stop). */
static wa_session_handle_t s_session = WA_SESSION_NONE;

/* True once wifi_aware_init() has succeeded, so example_wifi_aware_stop() can
 * be called idempotently (mirrors the client's guard). */
static bool s_wa_running = false;

#if EXAMPLE_PAIRING_FLOW_ENABLED
static uint32_t s_pairing_pin;

static void init_pairing_pin(void)
{
#if CONFIG_EXAMPLE_NAN_PAIRING_PIN_STATIC
    s_pairing_pin = CONFIG_EXAMPLE_NAN_PAIRING_PIN;
#else
    esp_fill_random(&s_pairing_pin, sizeof(s_pairing_pin));
    s_pairing_pin %= (WA_PAIRING_PIN_MAX + 1);
#endif
    ESP_LOGI(TAG, "************************************************");
    ESP_LOGI(TAG, "*                                              *");
    ESP_LOGI(TAG, "*   Pairing PIN: %06lu                         *",
             (unsigned long)s_pairing_pin);
    ESP_LOGI(TAG, "*   Enter this PIN on the subscriber           *");
    ESP_LOGI(TAG, "*                                              *");
    ESP_LOGI(TAG, "************************************************");
}

/* Incoming pairing request from a subscriber: accept the bootstrap and arm the
 * PIN credential so the subsequent PASN exchange can complete. evt->peer
 * identifies this exchange in every later call: pass it to
 * wifi_aware_pairing_bootstrap_response() and
 * wifi_aware_pairing_set_credentials(). */
static void bootstrap_indication_event_handler(void *arg, esp_event_base_t event_base,
                                                    int32_t event_id, void *event_data)
{
    wa_event_bootstrap_indication_t *evt = (wa_event_bootstrap_indication_t *)event_data;
    ESP_LOGI(TAG, "Pairing request from peer 0x%08lx method=%d",
             (unsigned long)evt->peer, evt->method);

    if (evt->method != WA_BOOTSTRAP_PINCODE) {
        /* Reject explicitly: silently ignoring would leave the initiator
         * waiting for a response until its own timeout. */
        ESP_LOGW(TAG, "Unsupported bootstrap method: %d, rejecting", evt->method);
        wifi_aware_pairing_bootstrap_response(evt->peer, false);
        return;
    }

    init_pairing_pin();
    esp_err_t err = wifi_aware_pairing_bootstrap_response(evt->peer, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send bootstrap response: %s", esp_err_to_name(err));
        return;
    }

    wa_pairing_cred_t cred = { .pincode = s_pairing_pin };
    err = wifi_aware_pairing_set_credentials(evt->peer, &cred);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to arm pairing credentials: %s", esp_err_to_name(err));
    }
}

/* Pairing outcome on the responder: the event fires for both roles, and
 * without this a failed PASN exchange is invisible in the server log. */
static void pairing_confirm_event_handler(void *arg, esp_event_base_t event_base,
                                          int32_t event_id, void *event_data)
{
    wa_event_pairing_confirmed_t *evt = (wa_event_pairing_confirmed_t *)event_data;
    if (evt->status == 0) {
        ESP_LOGI(TAG, "Pairing confirmed (peer=0x%08lx)", (unsigned long)evt->peer);
    } else {
        ESP_LOGW(TAG, "Pairing failed (peer=0x%08lx, reason=%d)",
                 (unsigned long)evt->peer, evt->reason_code);
    }
}
#endif /* EXAMPLE_PAIRING_FLOW_ENABLED */

/* Datapath lifecycle: the publisher now sees clients connect and disconnect
 * directly instead of inferring it from IP events / socket errors. */
static void datapath_event_handler(void *arg, esp_event_base_t event_base,
                                   int32_t event_id, void *event_data)
{
    if (event_id == WA_EVENT_DATAPATH_CONNECTED) {
        wa_event_datapath_connected_t *evt = (wa_event_datapath_connected_t *)event_data;
        ESP_LOGI(TAG, "Client connected (peer=0x%08lx, %s)",
                 (unsigned long)evt->peer, evt->inbound ? "inbound" : "outbound");
    } else if (event_id == WA_EVENT_DATAPATH_DISCONNECTED) {
        wa_event_datapath_disconnected_t *evt = (wa_event_datapath_disconnected_t *)event_data;
        ESP_LOGI(TAG, "Client disconnected (peer=0x%08lx, reason=%u)",
                 (unsigned long)evt->peer, evt->reason);
    } else if (event_id == WA_EVENT_PEER_LOST) {
        wa_event_peer_lost_t *evt = (wa_event_peer_lost_t *)event_data;
        ESP_LOGI(TAG, "Peer handle 0x%08lx invalidated", (unsigned long)evt->peer);
    }
}

esp_err_t example_wifi_aware_start(bool erase_previous_pairing)
{
#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
    const bool erase_old = erase_previous_pairing;
#else
    const bool erase_old = false;
    (void)erase_previous_pairing;
#endif
    const wa_init_config_t wa_cfg = {
        .trigger = WA_TRIGGER_NONE,
        .hostname = s_hostname,
        .erase_old_creds = erase_old,
#ifdef CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
        .use_nvs_for_caching = true,
#else
        .use_nvs_for_caching = false,
#endif
    };
    ESP_RETURN_ON_ERROR(wifi_aware_init(&wa_cfg), TAG, "Failed to initialize Wi-Fi Aware");
    s_wa_running = true;

    ESP_LOGI(TAG, "Starting Wi-Fi Aware advertisement: %s", CONFIG_EXAMPLE_INSTANCE_NAME);

    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT, WA_EVENT_DATAPATH_CONNECTED,
                                               &datapath_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT, WA_EVENT_DATAPATH_DISCONNECTED,
                                               &datapath_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT, WA_EVENT_PEER_LOST,
                                               &datapath_event_handler, NULL));

#if EXAMPLE_PAIRING_FLOW_ENABLED
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_BOOTSTRAP_INDICATION,
                                               &bootstrap_indication_event_handler,
                                               NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_PAIRING_CONFIRMED,
                                               &pairing_confirm_event_handler,
                                               NULL));
    static wa_pairing_info_t pinfo = {
        .vendor_name = "Espressif",
        .model_name = CONFIG_IDF_TARGET,
    };
    strlcpy(pinfo.pairing_name, CONFIG_EXAMPLE_PAIRING_NAME, sizeof(pinfo.pairing_name));
#endif
    esp_wifi_set_country_code("IN", false);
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
    const wa_publish_cfg_t pub_cfg = {
        .instance_name = CONFIG_EXAMPLE_INSTANCE_NAME,
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
        .port = CONFIG_EXAMPLE_PORT,
        .ttl_sec = 0,
#if CONFIG_ESP_WIFI_NAN_SECURITY
        .security = &security,
#else
        .security = NULL,
#endif
#if EXAMPLE_PAIRING_FLOW_ENABLED
        .pairing_info = &pinfo,
#else
        .pairing_info = NULL,
#endif
    };
    return wifi_aware_advertise(&pub_cfg, &s_session);
}

esp_err_t example_wifi_aware_stop(void)
{
    if (!s_wa_running) {
        return ESP_OK;
    }
    s_wa_running = false;

    esp_err_t ret = wifi_aware_advertise_stop(s_session);
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to stop service advertisement: %s", esp_err_to_name(ret));
    }
    s_session = WA_SESSION_NONE;

    /* Tear down Wi-Fi Aware itself so a subsequent example_wifi_aware_start()
     * re-initialises NAN from a clean state. Keeps all NAN lifecycle handling
     * inside the service layer. */
    esp_err_t deinit_ret = wifi_aware_deinit();
    if (deinit_ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi_aware_deinit failed: %s", esp_err_to_name(deinit_ret));
    }

#if EXAMPLE_PAIRING_FLOW_ENABLED
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_PAIRING_CONFIRMED,
                                 &pairing_confirm_event_handler);
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_BOOTSTRAP_INDICATION,
                                 &bootstrap_indication_event_handler);
#endif
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_PEER_LOST, &datapath_event_handler);
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_DATAPATH_DISCONNECTED, &datapath_event_handler);
    esp_event_handler_unregister(WA_EVENT, WA_EVENT_DATAPATH_CONNECTED, &datapath_event_handler);

    return ret;
}
