/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "wa_sd_i.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_wifi.h"
#include "esp_nan.h"
#include "esp_wifi_default.h"

static const char *TAG = "wifi_aware";

/* Init config and NAN netif (shared with wa_sd.c via wa_sd_i.h) */
const char *s_config_hostname = NULL;
esp_netif_t *s_nan_netif = NULL;

#if WA_PAIRING_SUPPORTED
wa_pending_pairing_t s_pending_pairing;
#endif

esp_err_t wifi_aware_init(const wa_init_config_t *config)
{
    wa_trigger_t trigger = WA_TRIGGER_NONE;
#if WA_PAIRING_SUPPORTED
    bool erase_old_creds = false;
#endif

    if (config != NULL) {
        s_config_hostname = config->hostname;
        trigger = config->trigger;
#if WA_PAIRING_SUPPORTED
        erase_old_creds = config->erase_old_creds;
#endif
    } else {
        s_config_hostname = NULL;
    }

    /* Sanity check the trigger value (only WA_TRIGGER_NONE is supported today) */
    if (trigger != WA_TRIGGER_NONE) {
        ESP_LOGE(TAG, "Unsupported trigger %d (only WA_TRIGGER_NONE supported)", trigger);
        return ESP_ERR_INVALID_ARG;
    }

    /* Wi-Fi must be initialized by the application before calling this */
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGE(TAG, "Wi-Fi not initialized; call esp_wifi_init() before wifi_aware_init()");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Initializing Wi-Fi Aware service");

    /* Reuse an existing NAN netif if the application already created one */
    s_nan_netif = esp_netif_get_handle_from_ifkey(WA_NETIF_KEY);
    if (s_nan_netif == NULL) {
        s_nan_netif = esp_netif_create_default_wifi_nan();
        if (s_nan_netif == NULL) {
            ESP_LOGE(TAG, "Failed to create default WiFi NAN netif");
            return ESP_FAIL;
        }
    }

    /* With no external trigger, bring up NAN directly here */
    if (trigger == WA_TRIGGER_NONE) {
        esp_err_t ret;
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
        wifi_nan_config_t nan_cfg = WIFI_NAN_CONFIG_DEFAULT();
        ret = esp_wifi_nan_start(&nan_cfg);
#else
        {
            wifi_nan_sync_config_t nan_cfg = WIFI_NAN_SYNC_CONFIG_DEFAULT();
#if WA_PAIRING_SUPPORTED
            nan_cfg.use_nvs_for_caching = (config != NULL) ? config->use_nvs_for_caching : false;
            nan_cfg.reset_current_nvs_creds = erase_old_creds;
#endif
#if WA_GROUP_MGMT_PROT_SUPPORTED && WA_SECURE_NDP_SUPPORTED
            nan_cfg.group_mgmt_prot = true;   /* device-global IGTKSA/BIGTKSA (Beacon + multicast-SDF BIP) */
#endif
            ret = esp_wifi_nan_sync_start(&nan_cfg);
        }
#if 0 /* USD (Unsynchronised Service Discovery) path — disabled for now */
#ifdef CONFIG_ESP_WIFI_NAN_USD_ENABLE
        ret = esp_wifi_nan_usd_start();
#else
        ESP_LOGE(TAG, "USD mode not supported (CONFIG_ESP_WIFI_NAN_USD_ENABLE not set)");
        ret = ESP_ERR_NOT_SUPPORTED;
#endif
#endif /* USD disabled */
#endif
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start NAN: %s", esp_err_to_name(ret));
            return ret;
        }
    }

    /* Register event handlers (implemented in wa_sd.c) */
    wa_sd_register_nan_handlers();

#if WA_PAIRING_SUPPORTED
    wa_pairing_register_nan_callbacks();
#endif

    ESP_LOGI(TAG, "Wi-Fi Aware service initialized successfully");

    return ESP_OK;
}

esp_err_t wifi_aware_deinit(void)
{
    ESP_LOGI(TAG, "Deinitializing Wi-Fi Aware service");

#if WA_PAIRING_SUPPORTED
    wa_pairing_unregister_nan_callbacks();
#endif

    /* Unregister event handlers and free discovery resources (in wa_sd.c) */
    wa_sd_unregister_nan_handlers();
    wa_sd_cleanup_resources();

    /* Stop NAN according to mode used at init */
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    esp_err_t ret = esp_wifi_nan_stop();
#else
    esp_err_t ret = esp_wifi_nan_sync_stop();
#if 0 /* USD stop path — disabled for now */
#ifdef CONFIG_ESP_WIFI_NAN_USD_ENABLE
    ret = esp_wifi_nan_usd_stop();
#endif
#endif /* USD disabled */
#endif
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to stop NAN: %s", esp_err_to_name(ret));
    }

    /* Destroy NAN netif */
    if (s_nan_netif != NULL) {
        esp_netif_destroy(s_nan_netif);
        s_nan_netif = NULL;
    }

    ESP_LOGI(TAG, "Wi-Fi Aware service deinitialized successfully");

    return ESP_OK;
}
