/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* Wi-Fi Aware (NAN) advertisement and pairing for the UDP server example.
 * Keeps all NAN protocol handling out of udp_server.c. */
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

#if CONFIG_EXAMPLE_WA_COMPAT_ANDROID
#define EXAMPLE_WA_COMPAT_MODE WA_COMPAT_ANDROID
#elif CONFIG_EXAMPLE_WA_COMPAT_IOS
#define EXAMPLE_WA_COMPAT_MODE WA_COMPAT_IOS
#else
#define EXAMPLE_WA_COMPAT_MODE WA_COMPAT_DEFAULT
#endif

/* Android peers do not support NAN pairing: even with pairing support compiled
 * in, Android compat mode must advertise passphrase-secured NDP — a PIN-pairing
 * credential would reject the peer's PMKID at NDP setup. */
#if CONFIG_ESP_WIFI_NAN_PAIRING && !CONFIG_EXAMPLE_WA_COMPAT_ANDROID
#define EXAMPLE_PAIRING_FLOW_ENABLED 1
#else
#define EXAMPLE_PAIRING_FLOW_ENABLED 0
#endif

#if EXAMPLE_PAIRING_FLOW_ENABLED
static uint32_t s_pairing_pin;

static void init_pairing_pin(void)
{
#if CONFIG_EXAMPLE_NAN_PAIRING_PIN_STATIC
    s_pairing_pin = CONFIG_EXAMPLE_NAN_PAIRING_PIN;
#else
    esp_fill_random(&s_pairing_pin, sizeof(s_pairing_pin));
    s_pairing_pin %= (NAN_PAIRING_PINCODE_MAX + 1);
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
 * PIN credential so the subsequent PASN exchange can complete. */
static void bootstrap_indication_event_handler(void *arg, esp_event_base_t event_base,
                                                    int32_t event_id, void *event_data)
{
    wa_event_bootstrap_indication_t *evt = (wa_event_bootstrap_indication_t *)event_data;
    ESP_LOGI(TAG, "Pairing request from " MACSTR " method=0x%x pub_id=%d",
             MAC2STR(evt->peer_nmi), evt->selected_method, evt->own_svc_id);

    if (!(evt->selected_method & WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD)) {
        ESP_LOGW(TAG, "Unsupported bootstrap method: 0x%x", evt->selected_method);
        return;
    }

    init_pairing_pin();
    esp_err_t err = wifi_aware_bootstrap_response(NULL, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send bootstrap response: %s", esp_err_to_name(err));
        return;
    }

    union pairing_cred_t cred = { .pincode = s_pairing_pin };
    err = wifi_aware_set_credentials(&cred);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set pairing credentials: %s", esp_err_to_name(err));
    }
}
#endif /* EXAMPLE_PAIRING_FLOW_ENABLED */

esp_err_t example_wifi_aware_start(bool erase_previous_pairing)
{
    const wa_init_config_t wa_cfg = {
        .trigger = WA_TRIGGER_NONE,
        .hostname = s_hostname,
        .compat_mode = EXAMPLE_WA_COMPAT_MODE,
#if WA_PAIRING_SUPPORTED
        .erase_old_creds = erase_previous_pairing,
#ifdef CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
        .use_nvs_for_caching = true,
#else
        .use_nvs_for_caching = false,
#endif
#endif
    };
    ESP_RETURN_ON_ERROR(wifi_aware_init(&wa_cfg), TAG, "Failed to initialize Wi-Fi Aware");

    ESP_LOGI(TAG, "Starting Wi-Fi Aware advertisement: %s", CONFIG_EXAMPLE_INSTANCE_NAME);

#if EXAMPLE_PAIRING_FLOW_ENABLED
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_BOOTSTRAP_INDICATION,
                                               &bootstrap_indication_event_handler,
                                               NULL));
    static wa_pairing_info_t pinfo = {
        .vendor_name = "Espressif",
        .model_name = CONFIG_IDF_TARGET,
    };
    strlcpy(pinfo.pairing_name, CONFIG_EXAMPLE_PAIRING_NAME, sizeof(pinfo.pairing_name));
#endif
    wa_service_cfg_t svc_cfg = {
        .instance_name = CONFIG_EXAMPLE_INSTANCE_NAME,
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
#if EXAMPLE_PAIRING_FLOW_ENABLED
        .pairing_info = &pinfo,
#endif
    };
    esp_wifi_set_country_code("IN", false);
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
    return wifi_aware_service_advertise(&svc_cfg, CONFIG_EXAMPLE_PORT, &security, 0);
#else
    return wifi_aware_service_advertise(&svc_cfg, CONFIG_EXAMPLE_PORT, NULL, 0);
#endif
}

esp_err_t example_wifi_aware_stop(void)
{
    const wa_service_cfg_t svc_cfg = {
        .instance_name = CONFIG_EXAMPLE_INSTANCE_NAME,
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
    };
    esp_err_t ret = wifi_aware_stop_advertise(&svc_cfg);
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to stop service advertisement: %s", esp_err_to_name(ret));
    }

    /* Tear down Wi-Fi Aware so a later start() re-inits NAN from a clean state. */
    esp_err_t deinit_ret = wifi_aware_deinit();
    if (deinit_ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi_aware_deinit failed: %s", esp_err_to_name(deinit_ret));
    }

    return ret;
}
