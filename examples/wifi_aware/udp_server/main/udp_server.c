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
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "wifi_aware.h"

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include <lwip/netdb.h>

#define PORT CONFIG_EXAMPLE_PORT

static const char *TAG = "udp_server";

#if CONFIG_ESP_WIFI_NAN_PAIRING
static uint32_t s_pairing_pin;

#if CONFIG_EXAMPLE_NAN_PAIRING_PIN_DYNAMIC
static uint32_t generate_pairing_pin(void)
{
    uint32_t pin;

    esp_fill_random(&pin, sizeof(pin));
    return pin % (NAN_PAIRING_PINCODE_MAX + 1);
}
#endif

static void print_pairing_pin_banner(void)
{
    ESP_LOGI(TAG, "************************************************");
    ESP_LOGI(TAG, "*                                              *");
    ESP_LOGI(TAG, "*   Pairing PIN: %06lu                         *",
             (unsigned long)s_pairing_pin);
    ESP_LOGI(TAG, "*   Enter this PIN on the subscriber           *");
    ESP_LOGI(TAG, "*                                              *");
    ESP_LOGI(TAG, "************************************************");
}

static void init_pairing_pin(void)
{
#if CONFIG_EXAMPLE_NAN_PAIRING_PIN_STATIC
    s_pairing_pin = CONFIG_EXAMPLE_NAN_PAIRING_PIN;
#else
    s_pairing_pin = generate_pairing_pin();
#endif
    print_pairing_pin_banner();
}

static void nan_bootstrap_indication_event_handler(void *arg, esp_event_base_t event_base,
                                                   int32_t event_id, void *event_data)
{
    wa_event_bootstrap_indication_t *evt = (wa_event_bootstrap_indication_t *)event_data;
    ESP_LOGI(TAG, "Pairing request from " MACSTR " method=0x%x pub_id=%d",
             MAC2STR(evt->peer_nmi), evt->selected_method, evt->own_svc_id);

    if (!(evt->selected_method & WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD)) {
        ESP_LOGW(TAG, "Unsupported bootstrap method: 0x%x", evt->selected_method);
        return;
    }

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
#endif

static void udp_server_task(void *pvParameters);

static bool find_nan_netif(esp_netif_t *netif, void *ctx)
{
    char name[10];
    if (netif == NULL || esp_netif_get_netif_impl_name(netif, name) != ESP_OK) {
        return false;
    }
    return strcmp("na1", name) == 0;
}

/* Start the UDP server once an IPv6 address has been assigned over the NDP
 * datapath. GOT_IP6 can fire more than once, so guard against starting the
 * task multiple times. */
static void got_ip6_handler(void *arg, esp_event_base_t event_base,
                            int32_t event_id, void *event_data)
{
    static bool s_server_started = false;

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

        /* Resolve the NAN interface index once; replies go to the peer's
         * link-local address, which lwip can only route with the matching
         * scope/zone set on the destination sockaddr. */
        uint32_t nan_scope_id = 0;
        esp_netif_t *nan_netif = esp_netif_find_if(find_nan_netif, NULL);
        if (nan_netif != NULL) {
            nan_scope_id = esp_netif_get_netif_impl_index(nan_netif);
        }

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

            /* Reply with an "OK: " prefix so the client recognizes the ack.
             * Pin the reply to the NAN interface so the link-local destination
             * resolves to the peer's NDI. */
            source_addr.sin6_scope_id = nan_scope_id;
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
            shutdown(sock, 0);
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

    /* Build hostname and initialize Wi-Fi Aware with it, then start advertising */
    uint8_t mac[6];
    char *hostname;

    esp_read_mac(mac, ESP_MAC_BASE);
    if (-1 == asprintf(&hostname, "ESP-SRV-%02X%02X%02X", mac[3], mac[4], mac[5])) {
        abort();
    }

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

    const wa_init_config_t wa_cfg = { .trigger = WA_TRIGGER_NONE, .hostname = hostname };
    ESP_ERROR_CHECK(wifi_aware_init(&wa_cfg));
#if CONFIG_ESP_WIFI_NAN_PAIRING
    init_pairing_pin();
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_BOOTSTRAP_INDICATION,
                                               &nan_bootstrap_indication_event_handler,
                                               NULL));
#endif
    ESP_LOGI(TAG, "Starting Wi-Fi Aware advertisement: hostname=%s, port=%d", hostname, PORT);
#if CONFIG_ESP_WIFI_NAN_PAIRING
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
#if CONFIG_ESP_WIFI_NAN_PAIRING
        .pairing_info = &pinfo,
#endif
    };
    esp_wifi_set_country_code("01", false);
#if CONFIG_ESP_WIFI_NAN_SECURITY
    wa_dp_security_cfg_t security = {
#if CONFIG_ESP_WIFI_NAN_PAIRING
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
    ESP_ERROR_CHECK(wifi_aware_service_advertise(&svc_cfg, PORT, &security, 0));
#else
    ESP_ERROR_CHECK(wifi_aware_service_advertise(&svc_cfg, PORT, NULL, 0));
#endif
    free(hostname);
}

