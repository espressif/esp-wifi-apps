/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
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

/* Whether wifi_aware_init() created s_nan_netif (vs. adopting one the
 * application made): only a netif we created is ours to destroy. */
static bool s_created_netif = false;

/* Mirror of the version gate in wifi_aware_init(): builds on IDF < 6.0 start
 * NAN with esp_wifi_nan_start() and must stop it with esp_wifi_nan_stop();
 * newer builds pair esp_wifi_nan_sync_start() with esp_wifi_nan_sync_stop(). */
static esp_err_t wa_nan_stop(void)
{
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    return esp_wifi_nan_stop();
#else
    return esp_wifi_nan_sync_stop();
#endif
}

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

    /* Compatibility mode comes from the Kconfig choice WIFI_AWARE_COMPAT_MODE.
     * Resolved here, applied after NAN start below. */
#if WA_COMPAT_MODE_SUPPORTED
#if defined(CONFIG_WIFI_AWARE_COMPAT_ANDROID)
    const nan_compatibility_mode_t nan_compat = NAN_COMPATIBILITY_MODE_ANDROID;
#elif defined(CONFIG_WIFI_AWARE_COMPAT_IOS)
    const nan_compatibility_mode_t nan_compat = NAN_COMPATIBILITY_MODE_IOS;
#else
    const nan_compatibility_mode_t nan_compat = NAN_COMPATIBILITY_MODE_DEFAULT;
#endif
#endif

    /* Reuse an existing NAN netif if the application already created one */
    s_created_netif = false;
    s_nan_netif = esp_netif_get_handle_from_ifkey(WA_NETIF_KEY);
    if (s_nan_netif == NULL) {
        s_nan_netif = esp_netif_create_default_wifi_nan();
        if (s_nan_netif == NULL) {
            ESP_LOGE(TAG, "Failed to create default WiFi NAN netif");
            return ESP_FAIL;
        }
        s_created_netif = true;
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
            /* group_mgmt_prot protects Beacons and multicast SDFs with BIP. It
             * is a device-wide driver setting, not per-service: enabling it
             * also makes every published service require a group cipher
             * (GTKSA). Android peers support no group ciphers and could not
             * connect to such a service, so leave it off in Android compat
             * mode. */
            nan_cfg.group_mgmt_prot = !WA_ANDROID_COMPAT;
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
            if (s_created_netif) {
                esp_netif_destroy(s_nan_netif);
            }
            s_nan_netif = NULL;
            return ret;
        }
    }


#if WA_COMPAT_MODE_SUPPORTED
    /* This must happen after NAN start: starting NAN resets the driver's
     * parameter block, which would erase a mode set any earlier. And it must
     * happen before the first publish/subscribe, so every frame goes out
     * with the compatibility mode already applied. */
    esp_err_t compat_ret = esp_nan_set_compatibility_mode_internal(nan_compat);
    if (compat_ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set compatibility mode %d: %s", nan_compat, esp_err_to_name(compat_ret));
        /* Roll back: NAN is on the air but no handlers are registered — a
         * failed init must not leave the radio running or the netif behind. */
        wa_nan_stop();
        if (s_created_netif) {
            esp_netif_destroy(s_nan_netif);
        }
        s_nan_netif = NULL;
        return compat_ret;
    }
    ESP_LOGI(TAG, "Compatibility mode set: %d", nan_compat);
#endif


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

    /* Serialise against the session APIs: without this, the cleanup below
     * could wipe session state while another task is inside a service call
     * (e.g. a button task tearing down during a main-task connect). */
    wa_sd_api_lock();

#if WA_PAIRING_SUPPORTED
    wa_pairing_unregister_nan_callbacks();
#endif

    /* Unregister event handlers and free discovery resources (in wa_sd.c) */
    wa_sd_unregister_nan_handlers();
    wa_sd_cleanup_resources();

    /* Stop NAN according to mode used at init */
    esp_err_t ret = wa_nan_stop();
#if 0 /* USD stop path — disabled for now */
#ifdef CONFIG_ESP_WIFI_NAN_USD_ENABLE
    ret = esp_wifi_nan_usd_stop();
#endif
#endif /* USD disabled */
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to stop NAN: %s", esp_err_to_name(ret));
    }

    /* Destroy the NAN netif — but only if this component created it; one the
     * application made (and may still hold) is left in place. */
    if (s_nan_netif != NULL) {
        if (s_created_netif) {
            esp_netif_destroy(s_nan_netif);
        } else {
            ESP_LOGD(TAG, "Leaving application-created NAN netif in place");
        }
        s_nan_netif = NULL;
    }
    s_created_netif = false;

    wa_sd_api_unlock();

    ESP_LOGI(TAG, "Wi-Fi Aware service deinitialized successfully");

    return ESP_OK;
}
