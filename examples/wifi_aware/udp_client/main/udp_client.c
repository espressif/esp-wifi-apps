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
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "wifi_aware.h"
#include "esp_wifi.h"

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include <lwip/netdb.h>
#include "lwip/inet.h"

static const char *TAG = "udp_client";
static const char *payload = "Message from ESP32 ";

static ip_addr_t s_dest_addr;
static uint16_t s_dest_port;

/* Semaphore to signal discovery completion */
static SemaphoreHandle_t s_discovery_done_sem = NULL;

/* First discovered Peer */
wa_matched_peer_t *s_first_peer;

/* Store discovered instance name globally */
static char s_discovered_instance[64] = {0};

/* Bootstrap method negotiated from the peer's svc_match advertisement */
static wa_bootstrap_method_t s_selected_method = WA_BOOTSTRAP_NONE;

#if CONFIG_ESP_WIFI_NAN_PAIRING
/* true when discovery reports peer is already paired (NIRA verified) */
static bool s_already_paired = false;
#endif

static void udp_client_task(void *pvParameters);

#if CONFIG_ESP_WIFI_NAN_PAIRING
static uint32_t s_pairing_pin;

static void init_pairing_pin(void)
{
    s_pairing_pin = CONFIG_EXAMPLE_NAN_PAIRING_PIN;
    ESP_LOGI(TAG, "Using pairing PIN: %06lu (must match publisher)",
             (unsigned long)s_pairing_pin);
}

static void nan_bootstrap_completed_event_handler(void *arg, esp_event_base_t event_base,
                                                  int32_t event_id, void *event_data)
{
    wa_event_bootstrap_complete_t *evt = (wa_event_bootstrap_complete_t *)event_data;
    ESP_LOGI(TAG, "Bootstrap complete: peer=" MACSTR " status=%d method=0x%x reason=%d",
             MAC2STR(evt->peer_nmi), evt->status, evt->bootstrap_method, evt->reason_code);

    if (evt->status != WA_PAIRING_STATUS_ACCEPTED) {
        ESP_LOGW(TAG, "Bootstrap rejected by " MACSTR, MAC2STR(evt->peer_nmi));
        return;
    }

    ESP_LOGI(TAG, "Starting pairing with " MACSTR, MAC2STR(evt->peer_nmi));
    union pairing_cred_t cred = { .pincode = s_pairing_pin };
    esp_err_t err = wifi_aware_pairing_start(&cred);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start pairing: %s", esp_err_to_name(err));
    }
}

static esp_err_t start_pairing_with_peer(void)
{
#if CONFIG_ESP_WIFI_NAN_PAIRING
    /* NIRA verified on rematch (e.g. after re-subscribe with NVS cached credentials).
     * Skip bootstrap exchange; seed PASN verify context and pair directly. */
    if (s_already_paired) {
        ESP_LOGI(TAG, "Peer already paired; skipping bootstrap and starting PASN verify");
        esp_err_t ret = wifi_aware_bootstrap_request(s_discovered_instance, WA_BOOTSTRAP_PINCODE);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to seed PASN verify context: %s", esp_err_to_name(ret));
            return ret;
        }
        union pairing_cred_t cred = { .pincode = s_pairing_pin };
        ret = wifi_aware_pairing_start(&cred);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start PASN verify pairing: %s", esp_err_to_name(ret));
        }
        return ret;
    }
#endif

    if (s_selected_method == WA_BOOTSTRAP_NONE) {
        ESP_LOGE(TAG, "Peer did not advertise a compatible pairing bootstrap method");
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Initiating pairing bootstrapping with %s (method=%d)",
             s_discovered_instance, s_selected_method);
    esp_err_t ret = wifi_aware_bootstrap_request(s_discovered_instance, s_selected_method);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Pairing bootstrap request sent");
    } else {
        ESP_LOGE(TAG, "Failed to request pairing: %s", esp_err_to_name(ret));
    }
    return ret;
}

/* Resolve the service and start the client on a dedicated task.
 *
 * wifi_aware_request_connection() blocks until the NDP datapath confirms.
 * That confirm — and the GOT_IP6 event it waits on — are dispatched on the
 * default event loop task, so this work must NOT run in an event handler:
 * blocking the loop would stall the very events it is waiting for. */
static void resolve_and_connect_task(void *pvParameters)
{
    ip6_addr_t ip6addr;
    esp_err_t ret = wifi_aware_request_connection(s_discovered_instance, &ip6addr, &s_dest_port);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to resolve service: %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
        return;
    }

    ip_addr_copy_from_ip6(s_dest_addr, ip6addr);
    ESP_LOGI(TAG, "Service resolved successfully:");
    ESP_LOGI(TAG, "  IPv6 Address: %s", ipaddr_ntoa(&s_dest_addr));
    ESP_LOGI(TAG, "  Port: %u", s_dest_port);

    xTaskCreate(udp_client_task, "udp_client", 4096, NULL, 5, NULL);
    vTaskDelete(NULL);
}

static void nan_pairing_confirm_handler(void *arg, esp_event_base_t event_base,
                                        int32_t event_id, void *event_data)
{
    wifi_event_nan_pairing_complete_t *evt = (wifi_event_nan_pairing_complete_t *)event_data;

    if (evt->status != WA_PAIRING_STATUS_ACCEPTED) {
        ESP_LOGW(TAG, "Pairing rejected by " MACSTR " (reason=%d)",
                 MAC2STR(evt->peer_nmi), evt->reason_code);
        return;
    }

    ESP_LOGI(TAG, "Pairing complete with " MACSTR ", requesting datapath", MAC2STR(evt->peer_nmi));

    /* Defer the blocking datapath request off the event loop task. */
    xTaskCreate(resolve_and_connect_task, "wa_resolve", 4096, NULL, 5, NULL);
}
#endif

/**
 * @brief Callback function for service discovery completion
 */
static void wifi_aware_discovery_callback(wa_matched_peer_t *records)
{
    ESP_LOGI(TAG, "Service discovery completed");

    if (records == NULL) {
        ESP_LOGI(TAG, "No services discovered");
    } else {
        /* Iterate through the linked list and print discovered services */
        wa_matched_peer_t *current = records;
        if (!s_first_peer)
            s_first_peer = current;

        int count = 0;

        while (current != NULL) {
            count++;
            ESP_LOGI(TAG, "--- Discovered Service #%d ---", count);

            if (current->instance_name) {
                ESP_LOGI(TAG, "  Instance Name: %s", current->instance_name);
            }

#if CONFIG_ESP_WIFI_NAN_PAIRING
            ESP_LOGI(TAG, "  Vendor: %s, Model: %s, PairingName: %s",
                     current->pairing_info.vendor_name,
                     current->pairing_info.model_name,
                     current->pairing_info.pairing_name);
#endif

            current = current->next;
        }

        ESP_LOGI(TAG, "Total services discovered: %d", count);

        /* Store the first discovered instance name globally. If the peer did
         * not advertise an instance name, fall back to its pairingName —
         * wa_sd_find_peer_by_name() resolves either form. */
        const char *name = records->instance_name;
#if CONFIG_ESP_WIFI_NAN_PAIRING
        if ((name == NULL || name[0] == '\0') && records->pairing_info.pairing_name[0] != '\0') {
            name = records->pairing_info.pairing_name;
        }
#endif
        if (name != NULL && name[0] != '\0') {
            strncpy(s_discovered_instance, name, sizeof(s_discovered_instance) - 1);
            s_discovered_instance[sizeof(s_discovered_instance) - 1] = '\0';
        }

        /* Latch the bootstrap method negotiated for the first peer */
        s_selected_method = records->selected_method;
#if CONFIG_ESP_WIFI_NAN_PAIRING
        s_already_paired = records->already_paired;
#endif
    }

    /* Signal completion to main task */
    if (s_discovery_done_sem != NULL) {
        xSemaphoreGive(s_discovery_done_sem);
    }
}

static bool find_nan_netif(esp_netif_t *netif, void *ctx)
{
    char name[10];
    if (esp_netif_get_netif_impl_name(netif, name) != ESP_OK || netif == NULL) {
        return false;
    }
    return strcmp("na1", name) == 0;
}

static void udp_client_task(void *pvParameters)
{
    char rx_buffer[128];
    char addr_str[INET6_ADDRSTRLEN];
    struct sockaddr_in6 dest_addr = {0};

    /* Destination is fixed for the life of the task, so build it once. */
    memcpy(&dest_addr.sin6_addr, &s_dest_addr.u_addr.ip6, sizeof(dest_addr.sin6_addr));
    dest_addr.sin6_family = AF_INET6;
    dest_addr.sin6_port = htons(s_dest_port);

    char iface_name[10];
    esp_netif_t *netif = esp_netif_find_if(find_nan_netif, iface_name);
    if (netif != NULL) {
        dest_addr.sin6_scope_id = esp_netif_get_netif_impl_index(netif);
        ESP_LOGI(TAG, "NAN interface index: %" PRIu32, dest_addr.sin6_scope_id);
    }

    inet_ntop(AF_INET6, &dest_addr.sin6_addr, addr_str, sizeof(addr_str));

    /* Outer loop only runs again if the socket hits an error and needs to be
     * rebuilt; on the happy path we keep reusing the same socket. */
    while (1) {
        int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_IPV6);
        if (sock < 0) {
            ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
            break;
        }

        struct timeval timeout = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        ESP_LOGI(TAG, "Socket created, sending to [%s]:%d", addr_str, s_dest_port);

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

        /* Only reached on a send/receive error: rebuild the socket. */
        ESP_LOGW(TAG, "Socket error, restarting connection...");
        shutdown(sock, 0);
        close(sock);
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    }

    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Create semaphore for discovery completion */
    s_discovery_done_sem = xSemaphoreCreateBinary();
    if (s_discovery_done_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create discovery semaphore");
        return;
    }

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));

    esp_wifi_set_country_code("IN", false);

    /* Initialize NSD and start service discovery */
    const wa_init_config_t wa_cfg = { .trigger = WA_TRIGGER_NONE, .hostname = NULL };
    ESP_ERROR_CHECK(wifi_aware_init(&wa_cfg));
#if CONFIG_ESP_WIFI_NAN_PAIRING
    init_pairing_pin();
    ESP_ERROR_CHECK(esp_event_handler_register(WA_EVENT,
                                               WA_EVENT_BOOTSTRAP_COMPLETED,
                                               &nan_bootstrap_completed_event_handler,
                                               NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
                                               WIFI_EVENT_NAN_PAIRING_CONFIRM,
                                               &nan_pairing_confirm_handler,
                                               NULL));
#endif
    ESP_LOGI(TAG, "Starting service discovery for _%s._udp", CONFIG_EXAMPLE_SERVICE_TYPE);
    const wa_service_info_t svc_desc = {
        .service_type = CONFIG_EXAMPLE_SERVICE_TYPE,
        .service_subtype = NULL,
        .proto = WA_PROTO_UDP,
    };
    const wa_match_cfg_t match = {
        .timeout = 10,
        .callback = wifi_aware_discovery_callback,
        .stop_on_first_match = true,
    };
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
    ESP_ERROR_CHECK(wifi_aware_service_discover(&svc_desc, &security, &match));
#else
    ESP_ERROR_CHECK(wifi_aware_service_discover(&svc_desc, NULL, &match));
#endif

    ESP_LOGI(TAG, "Waiting for service discovery to complete...");
    if (xSemaphoreTake(s_discovery_done_sem, portMAX_DELAY) == pdTRUE) {
        if (s_discovered_instance[0] != '\0') {
#if CONFIG_ESP_WIFI_NAN_PAIRING
            ESP_LOGI(TAG, "Matched service: %s", s_discovered_instance);
            start_pairing_with_peer();
#else
            ESP_LOGI(TAG, "Resolving service: %s", s_discovered_instance);
            ip6_addr_t ip6addr;
            esp_err_t ret = wifi_aware_request_connection(s_discovered_instance, &ip6addr, &s_dest_port);
            if (ret == ESP_OK) {
                ip_addr_copy_from_ip6(s_dest_addr, ip6addr);
                ESP_LOGI(TAG, "Service resolved successfully:");
                ESP_LOGI(TAG, "  IPv6 Address: %s", ipaddr_ntoa(&s_dest_addr));
                ESP_LOGI(TAG, "  Port: %u", s_dest_port);
                vTaskDelay(5000 / portTICK_PERIOD_MS);
                xTaskCreate(udp_client_task, "udp_client", 4096, NULL, 5, NULL);
            } else {
                ESP_LOGE(TAG, "Failed to resolve service: %s", esp_err_to_name(ret));
            }
#endif
        } else {
            ESP_LOGE(TAG, "No service instance found");
        }
    }
}
