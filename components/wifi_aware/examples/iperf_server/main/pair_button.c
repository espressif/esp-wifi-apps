/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* BOOT button handling for the re-pair flow. Only calls example_wifi_aware.h;
 * compiled only when EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE is enabled. */
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "iot_button.h"
#include "button_gpio.h"
#include "example_wifi_aware.h"
#include "pair_button.h"

#if CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2
#define BOOT_BUTTON_GPIO  0
#elif CONFIG_IDF_TARGET_ESP32C5
#define BOOT_BUTTON_GPIO  28
#elif CONFIG_IDF_TARGET_ESP32C61
#define BOOT_BUTTON_GPIO  9
#else
/* Fallback for other targets that use BOOT on GPIO0. */
#define BOOT_BUTTON_GPIO  0
#endif

static const char *TAG = "pair_button";
static TaskHandle_t s_restart_task = NULL;
static pair_button_pre_restart_cb_t s_pre_restart_cb;

/* Restart Wi-Fi Aware on a dedicated task: iot_button callbacks run on the
 * esp_timer task, which NAN start/deinit would deadlock. arg = erase flag. */
static void service_restart_task(void *pvParameters)
{
    bool erase_previous_pairing = (bool)(intptr_t)pvParameters;

    if (s_pre_restart_cb != NULL) {
        s_pre_restart_cb();
    }
    /* stop() also deinitialises Wi-Fi Aware; this task just sequences stop/start. */
    example_wifi_aware_stop();

    esp_err_t err = example_wifi_aware_start(erase_previous_pairing);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "example_wifi_aware_start(%d) failed: %s",
                 erase_previous_pairing, esp_err_to_name(err));
    }

    s_restart_task = NULL;
    vTaskDelete(NULL);
}

static void schedule_restart(bool erase_previous_pairing)
{
    if (s_restart_task != NULL) {
        ESP_LOGW(TAG, "Restart already in progress, ignoring button");
        return;
    }
    if (xTaskCreate(service_restart_task, "wa_restart", 4096,
                    (void *)(intptr_t)erase_previous_pairing, 5,
                    &s_restart_task) != pdPASS) {
        s_restart_task = NULL;
        ESP_LOGE(TAG, "Failed to create restart task");
    }
}

static void button_single_click_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "BOOT: single click -> restart service (keep creds)");
    schedule_restart(false);
}

static void button_long_press_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "BOOT: long press -> re-pair");
    schedule_restart(true);
}

void pair_button_init(pair_button_pre_restart_cb_t pre_restart_cb)
{
    s_pre_restart_cb = pre_restart_cb;
    const button_config_t btn_cfg = {
        .long_press_time  = 3000,
        .short_press_time = 180,
    };
    const button_gpio_config_t gpio_cfg = {
        .gpio_num     = BOOT_BUTTON_GPIO,
        .active_level = 0,
        .disable_pull = false,
    };
    button_handle_t btn = NULL;
    ESP_ERROR_CHECK(iot_button_new_gpio_device(&btn_cfg, &gpio_cfg, &btn));
    ESP_ERROR_CHECK(iot_button_register_cb(btn, BUTTON_SINGLE_CLICK,
                                           NULL, button_single_click_cb, NULL));
    ESP_ERROR_CHECK(iot_button_register_cb(btn, BUTTON_LONG_PRESS_START,
                                           NULL, button_long_press_cb, NULL));
    ESP_LOGI(TAG, "BOOT button ready on GPIO%d (single + long press)", BOOT_BUTTON_GPIO);
}
