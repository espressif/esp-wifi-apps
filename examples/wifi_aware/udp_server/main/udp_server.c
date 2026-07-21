/* BSD Socket API Example - UDP Server with NSD

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <string.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "example_wifi_aware.h"
#include "wifi_aware.h"
#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
#include "pair_button.h"
#endif

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include <lwip/netdb.h>

#define PORT CONFIG_EXAMPLE_PORT

char *s_hostname;
static const char *TAG = "udp_server";

static void udp_server_task(void *pvParameters);

/* NAN interface index, taken from the GOT_IP6 event's netif. Replies go to the
 * peer's link-local address, which lwip can only route with the matching
 * scope/zone (sin6_scope_id) set on the destination sockaddr. Sourcing it from
 * the event avoids a Wi-Fi Aware netif lookup for the scope id; the handler
 * below still validates the event's netif is the NAN interface. */
static uint32_t s_dest_scope_id;

/* Start the UDP server once an IPv6 address has been assigned over the NDP
 * datapath. GOT_IP6 can fire more than once, so guard against starting the
 * task multiple times. */
static void got_ip6_handler(void *arg, esp_event_base_t event_base,
                            int32_t event_id, void *event_data)
{
    static bool s_server_started = false;

    ip_event_got_ip6_t *event = (ip_event_got_ip6_t *)event_data;

    /* GOT_IP6 fires for every netif; only act on the NAN datapath interface so
     * an address from another interface (e.g. Wi-Fi STA) neither starts the
     * server nor captures the wrong scope id. */
    if (event->esp_netif != esp_netif_get_handle_from_ifkey(WA_NETIF_KEY)) {
        return;
    }

    s_dest_scope_id = esp_netif_get_netif_impl_index(event->esp_netif);

    if (s_server_started) {
        return;
    }
    s_server_started = true;

    ESP_LOGI(TAG, "Got IPv6 address, starting UDP server");
    xTaskCreate(udp_server_task, "udp_server", 4096, NULL, 5, NULL);
}

static void udp_server_task(void *pvParameters)
{
    char rx_buffer[128];
    char tx_buffer[132];
    char addr_str[INET6_ADDRSTRLEN];
    struct sockaddr_in6 dest_addr;

    while (1) {
        bzero(&dest_addr, sizeof(dest_addr));
        dest_addr.sin6_family = AF_INET6;
        dest_addr.sin6_port = htons(PORT);

        int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_IPV6);
        if (sock < 0) {
            ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
            break;
        }
        ESP_LOGI(TAG, "Socket created");

        struct timeval timeout = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        int err = bind(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        if (err < 0) {
            ESP_LOGE(TAG, "Socket unable to bind: errno %d", errno);
        }
        ESP_LOGI(TAG, "Socket bound, port %d", PORT);

        struct sockaddr_in6 source_addr;
        socklen_t socklen = sizeof(source_addr);

        while (1) {
            ESP_LOGI(TAG, "Waiting for data");
            int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0,
                               (struct sockaddr *)&source_addr, &socklen);
            if (len < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    ESP_LOGD(TAG, "recvfrom timeout (waiting for client connection)");
                    continue;
                }
                ESP_LOGE(TAG, "recvfrom failed: errno %d", errno);
                break;
            }

            inet6_ntoa_r(source_addr.sin6_addr, addr_str, sizeof(addr_str));
            rx_buffer[len] = '\0';
            ESP_LOGI(TAG, "Received %d bytes from %s:", len, addr_str);
            ESP_LOGI(TAG, "%s", rx_buffer);

            /* Reply with an "OK: " */
            source_addr.sin6_scope_id = s_dest_scope_id;
            int tx_len = snprintf(tx_buffer, sizeof(tx_buffer), "OK: %s", rx_buffer);
            err = sendto(sock, tx_buffer, tx_len, 0,
                         (struct sockaddr *)&source_addr, sizeof(source_addr));
            if (err < 0) {
                ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
                break;
            }
        }

        if (sock != -1) {
            ESP_LOGE(TAG, "Shutting down socket and restarting...");
            shutdown(sock, SHUT_RDWR);
            close(sock);
        }
    }
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_GOT_IP6,
                                               &got_ip6_handler, NULL));

    /* Build a unique hostname from the base MAC (SRV target for advertising). */
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BASE);
    if (-1 == asprintf(&s_hostname, "ESP-HOST-%02X%02X%02X", mac[3], mac[4], mac[5])) {
        abort();
    }

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

#if CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE
    pair_button_init();
#endif
    ESP_LOGI(TAG, "Starting Wi-Fi Aware advertisement: %s", CONFIG_EXAMPLE_INSTANCE_NAME);
    ESP_ERROR_CHECK(example_wifi_aware_start(false));
}
