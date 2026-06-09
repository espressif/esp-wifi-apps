# ESP-NSD

Wi-Fi Aware (NAN) based Network Service Discovery component for ESP-IDF.

## Components

### wifi_aware

Wi-Fi Aware enables service discovery over Wi-Fi Aware (NAN - Neighbor Awareness Networking) without requiring an access point or internet connection.

## Examples

- [udp_server](../../examples/wifi_aware/udp_server/) - UDP server that advertises itself via Wi-Fi Aware
- [udp_client](../../examples/wifi_aware/udp_client/) - UDP client that discovers and connects to Wi-Fi Aware services
- [restful_server](../../examples/restful_server/) - RESTful HTTP server with Wi-Fi Aware and optional web provisioning/dashboard UIs

## Features

- **Zero-configuration networking**: Discover services without WiFi AP or router
- **IPv6 Link-Local**: Uses IPv6 link-local addresses for communication
- **DNS-SD compatible**: Service discovery follows DNS-SD patterns
- **Interoperable**: Works with other Wi-Fi Aware devices

## Supported Targets

- ESP32-S2
- ESP32
- ESP32-C5
- ESP32-C61

(Requires SOC with Wi-Fi NAN support)

## How to Use

### As ESP-IDF Component

Add the component dependency to your project's `main/idf_component.yml`:

```yaml
dependencies:
  espressif/wifi_aware:
    version: "^0.1"
```

Or clone this repository and add the `components` directory to your `EXTRA_COMPONENT_DIRS`.

### Building Examples

```bash
cd examples/wifi_aware/udp_server
idf.py set-target esp32
idf.py build
idf.py flash monitor
```

## API Usage

### Server (Advertising)

```c
#include "wifi_aware.h"

// Initialize Wi-Fi Aware
wa_init_config_t config = { .mode = WA_MODE_SYNC, .hostname = NULL };
wifi_aware_init(&config);

// Start advertising a service (hostname from init config)
wa_service_cfg_t svc = {
    .instance_name = "My Service",
    .service_type = "MyService",
    .proto = WA_PROTO_UDP,
    .txt = NULL,
    .num_txt = 0,
};
wifi_aware_service_advertise(&svc, 3333, NULL, 0);  // port=3333, no security, no timeout
```

### Client (Discovery)

```c
#include "esp_wifi.h"
#include "wifi_aware.h"

void discovery_callback(wa_matched_peer_t *records) {
    // Handle discovered services
}

// Wi-Fi is owned by the application: initialize it before wifi_aware_init()
wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
esp_wifi_init(&wifi_cfg);

// Initialize Wi-Fi Aware
wa_init_config_t config = { .trigger = WA_TRIGGER_NONE, .hostname = NULL };
wifi_aware_init(&config);

// Discover services
wa_service_info_t desc = { .service_type = "MyService", .proto = WA_PROTO_UDP };
wa_match_cfg_t match = {
    .timeout = 10,  // seconds
    .callback = discovery_callback,
    .stop_on_first_match = true,  // invoke the callback as soon as one peer matches
};
wifi_aware_service_discover(&desc, NULL, &match);

// Resolve a discovered service
ip6_addr_t addr;
uint16_t port;
wifi_aware_request_connection("My Service", &addr, &port);
```

## Requirements

- ESP-IDF >= 5.2
- Wi-Fi NAN enabled (`CONFIG_ESP_WIFI_NAN_SYNC_ENABLE=y`)
- IPv6 enabled (`CONFIG_LWIP_IPV6=y`)
