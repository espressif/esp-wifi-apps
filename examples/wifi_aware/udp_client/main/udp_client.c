/* BSD Socket API Example - UDP Client with NSD

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "example_wifi_aware.h"
#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
#include "pair_button.h"
#endif

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include <lwip/netdb.h>
#include "lwip/inet.h"

static const char *TAG = "udp_client";
static const char *payload = "Message from ESP32 ";

static void udp_client_run(const ip6_addr_t *addr, uint16_t port, uint32_t scope_id)
{
    char rx_buffer[128];
    char addr_str[INET6_ADDRSTRLEN];
    struct sockaddr_in6 dest_addr = {0};

    memcpy(&dest_addr.sin6_addr, addr->addr, sizeof(dest_addr.sin6_addr));
    dest_addr.sin6_family = AF_INET6;
    dest_addr.sin6_port = htons(port);
    dest_addr.sin6_scope_id = scope_id;
    ESP_LOGI(TAG, "NAN interface index: %" PRIu32, scope_id);

    inet_ntop(AF_INET6, &dest_addr.sin6_addr, addr_str, sizeof(addr_str));

    int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_IPV6);
    if (sock < 0) {
        ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
        return;
    }

    struct timeval timeout = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    ESP_LOGI(TAG, "Socket created, sending to [%s]:%d", addr_str, port);

    /* Send/receive on the same socket, once per interval. */
    while (1) {
        int err = sendto(sock, payload, strlen(payload), 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        if (err < 0) {
            ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
            break;
        }
        ESP_LOGI(TAG, "Message sent");

        struct sockaddr_in6 source_addr;
        socklen_t socklen = sizeof(source_addr);
        int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr *)&source_addr, &socklen);
        if (len < 0) {
            ESP_LOGE(TAG, "recvfrom failed: errno %d", errno);
            break;
        }

        rx_buffer[len] = 0; // Null-terminate whatever we received and treat like a string
        ESP_LOGI(TAG, "Received %d bytes from %s:", len, addr_str);
        ESP_LOGI(TAG, "%s", rx_buffer);
        if (strncmp(rx_buffer, "OK: ", 4) == 0) {
            ESP_LOGI(TAG, "Received expected ack from server");
        }

        /* Wait before the next transmission on this same socket. */
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    }

    ESP_LOGW(TAG, "Socket error, closing socket");
    shutdown(sock, SHUT_RDWR);
    close(sock);
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
    pair_button_init();
#endif

    /* Connect/run/reconnect loop: discover a peer, run the socket until the
     * datapath drops, then rediscover and reconnect. */
    while (1) {
        ip6_addr_t peer_addr;
        uint16_t peer_port = 0;
        uint32_t netif_index = 0;

#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
        /* A long BOOT press asks for a re-pair with erased credentials; the
         * button owns that intent, the connect loop just consumes it. */
        const bool erase = pair_button_consume_erase_request();
#else
        const bool erase = false;
#endif

        ESP_LOGI(TAG, "Starting Wi-Fi Aware discovery");
        esp_err_t err = example_wifi_aware_connect(&peer_addr, &peer_port, &netif_index, erase);
        if (err == ESP_OK) {
            udp_client_run(&peer_addr, peer_port, netif_index);
        } else {
            ESP_LOGE(TAG, "Wi-Fi Aware connect failed: %s", esp_err_to_name(err));
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
