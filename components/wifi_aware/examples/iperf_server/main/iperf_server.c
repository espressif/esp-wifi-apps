/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include <inttypes.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "example_wifi_aware.h"
#include "wifi_aware.h"
#include "iperf.h"
#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
#include "pair_button.h"
#endif

#define PORT CONFIG_EXAMPLE_PORT
/* A pending TCP accept() or UDP receive cannot be interrupted, so wait a bit
 * longer than the longer of the two iperf socket timeouts. */
#define IPERF_SERVER_STOP_TIMEOUT_MS \
    ((MAX(CONFIG_IPERF_DEF_SOCKET_ACCEPT_TIMEOUT, CONFIG_IPERF_DEF_SOCKET_RX_TIMEOUT) + 5) * 1000)

static const char *TAG = "iperf_server";
static SemaphoreHandle_t s_done_sem;
static SemaphoreHandle_t s_server_stopped_sem;
static volatile bool s_iperf_started;
static volatile bool s_stop_requested;
static volatile iperf_id_t s_iperf_id = -1;
static TaskHandle_t s_iperf_task;

static void iperf_state_handler(iperf_id_t id, iperf_state_data_t *data, void *priv)
{
    SemaphoreHandle_t done_sem = (SemaphoreHandle_t)priv;
    if (data == NULL) {
        return;
    }

    switch (data->state) {
    case IPERF_STARTED:
        ESP_LOGI(TAG, "iperf[%d] started (type=%d)", id, data->traffic_type);
        break;
    case IPERF_RUNNING:
        break;
    case IPERF_STOPPED:
        ESP_LOGI(TAG, "iperf[%d] stopped", id);
        break;
    case IPERF_CLOSED:
        ESP_LOGI(TAG, "iperf[%d] closed", id);
        s_iperf_id = -1;
        if (done_sem != NULL) {
            xSemaphoreGive(done_sem);
        }
        break;
    }
}

static void start_iperf_server(void)
{
    if (s_stop_requested) {
        return;
    }

    esp_ip_addr_t any6 = ESP_IP6ADDR_INIT(0, 0, 0, 0);
#if CONFIG_EXAMPLE_IPERF_PROTO_TCP
    const uint32_t proto = IPERF_FLAG_TCP;
#else
    const uint32_t proto = IPERF_FLAG_UDP;
#endif

    iperf_cfg_t cfg = IPERF_DEFAULT_CONFIG_SERVER(proto, any6);
    cfg.sport = PORT;
    cfg.time = CONFIG_EXAMPLE_IPERF_DURATION_SEC;
    cfg.interval = CONFIG_EXAMPLE_IPERF_INTERVAL_SEC;

    esp_netif_t *nan_netif = esp_netif_get_handle_from_ifkey(WA_NETIF_KEY);
    if (nan_netif != NULL) {
        esp_netif_set_default_netif(nan_netif);
        ESP_LOGI(TAG, "NAN ifindex=%d", esp_netif_get_netif_impl_index(nan_netif));
    }

    if (s_done_sem == NULL) {
        s_done_sem = xSemaphoreCreateBinary();
    }
    if (s_done_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create iperf completion semaphore");
        return;
    }
    xSemaphoreTake(s_done_sem, 0);

    cfg.state_handler = iperf_state_handler;
    cfg.state_handler_priv = s_done_sem;

    ESP_LOGI(TAG, "Starting iperf %s server on port %d for %d s",
#if CONFIG_EXAMPLE_IPERF_PROTO_TCP
             "TCP",
#else
             "UDP",
#endif
             PORT, CONFIG_EXAMPLE_IPERF_DURATION_SEC);

    iperf_id_t id = iperf_start_instance(&cfg);
    if (id < 0) {
        ESP_LOGE(TAG, "Failed to start iperf server");
        return;
    }

    s_iperf_id = id;
    ESP_LOGI(TAG, "iperf server instance id=%d, waiting for a client", id);
    xSemaphoreTake(s_done_sem, portMAX_DELAY);
}

static void iperf_server_task(void *arg)
{
    (void)arg;
    while (!s_stop_requested) {
        start_iperf_server();
        if (s_stop_requested) {
            break;
        }
        ESP_LOGI(TAG, "iperf session finished, opening port %d again", PORT);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    s_iperf_started = false;
    if (s_server_stopped_sem != NULL) {
        xSemaphoreGive(s_server_stopped_sem);
    }
    s_iperf_task = NULL;
    vTaskDelete(NULL);
}

#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
static void stop_iperf_server(void)
{
    iperf_id_t active_id = s_iperf_id;
    s_stop_requested = true;
    if (active_id > 0) {
        iperf_stop_instance(active_id);
    }

    if (s_server_stopped_sem != NULL && s_iperf_task != NULL &&
            s_iperf_task != xTaskGetCurrentTaskHandle()) {
        /* A TCP accept() or UDP receive can remain blocked until its socket
         * timeout after iperf_stop_instance() marks the instance stopped. */
        if (xSemaphoreTake(s_server_stopped_sem,
                           pdMS_TO_TICKS(IPERF_SERVER_STOP_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGW(TAG, "Timed out waiting for iperf server task to stop");
        }
    }
}
#endif

/* Start iperf once the NAN datapath has an IPv6 address. */
static void got_ip6_handler(void *arg, esp_event_base_t event_base,
                            int32_t event_id, void *event_data)
{
    ip_event_got_ip6_t *event = (ip_event_got_ip6_t *)event_data;

    if (event->esp_netif != esp_netif_get_handle_from_ifkey(WA_NETIF_KEY)) {
        return;
    }
    if (s_iperf_started || s_iperf_task != NULL) {
        return;
    }
    s_stop_requested = false;
    if (s_server_stopped_sem != NULL) {
        xSemaphoreTake(s_server_stopped_sem, 0);
    }
    s_iperf_started = true;

    ESP_LOGI(TAG, "Got IPv6 on NAN datapath, starting iperf server");
    if (xTaskCreate(iperf_server_task, "iperf_srv", 4096, NULL, 5,
                    &s_iperf_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create iperf server task");
        s_iperf_task = NULL;
        s_iperf_started = false;
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_GOT_IP6,
                                               &got_ip6_handler, NULL));

    s_server_stopped_sem = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(s_server_stopped_sem != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
    pair_button_init(stop_iperf_server);
#endif
    ESP_LOGI(TAG, "Starting Wi-Fi Aware advertisement: %s", CONFIG_EXAMPLE_INSTANCE_NAME);
    ESP_ERROR_CHECK(example_wifi_aware_start(false));
}
