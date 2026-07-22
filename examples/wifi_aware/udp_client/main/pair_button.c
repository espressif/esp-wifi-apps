/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* BOOT button handling for the re-pair flow.
 *
 * Kept separate from both the UDP transport and the Wi-Fi Aware protocol code:
 * it only calls into the example_wifi_aware.h API. Compiled only when
 * EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE is enabled, since erasing cached
 * credentials is meaningless without persistent storage.
 */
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
static TaskHandle_t s_pairing_task = NULL;

/* Erase intent raised by a long press and consumed by the connect loop via
 * pair_button_consume_erase_request(). Set from the button/pairing task and
 * read+cleared by app_main, so it is a single-producer/single-consumer flag. */
static volatile bool s_pending_erase = false;

bool pair_button_consume_erase_request(void)
{
    bool erase = s_pending_erase;
    s_pending_erase = false;
    return erase;
}

/* Request a re-pair on a dedicated task.
 *
 * iot_button invokes its callbacks from the esp_timer task. Tearing down NAN
 * (example_wifi_aware_request_pairing -> wifi_aware_deinit) there would block
 * that high-priority task and deadlock the event/timer processing NAN depends
 * on, so the work is deferred to a normal task. pvParameters carries the
 * erase-credentials flag. */
static void service_pairing_task(void *pvParameters)
{
    bool erase_previous_pairing = (bool)(intptr_t)pvParameters;

    /* Latch the erase intent for the connect loop to consume on its next
     * iteration, then drop the current datapath; app_main's connect loop
     * re-establishes it (re-pairing when erase is requested). Keeps NAN calls
     * off the button code beyond this single request. */
    s_pending_erase = erase_previous_pairing;
    example_wifi_aware_request_pairing();

    s_pairing_task = NULL;
    vTaskDelete(NULL);
}

static void schedule_pairing(bool erase_previous_pairing)
{
    if (s_pairing_task != NULL) {
        ESP_LOGW(TAG, "Pairing already in progress, ignoring button");
        return;
    }
    if (xTaskCreate(service_pairing_task, "wa_pairing", 4096,
                    (void *)(intptr_t)erase_previous_pairing, 5,
                    &s_pairing_task) != pdPASS) {
        s_pairing_task = NULL;
        ESP_LOGE(TAG, "Failed to create pairing task");
    }
}

static void button_single_click_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "BOOT: single click -> restart service (keep creds)");
    schedule_pairing(false);
}

static void button_long_press_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "BOOT: long press -> re-pair");
    schedule_pairing(true);
}

void pair_button_init(void)
{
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
