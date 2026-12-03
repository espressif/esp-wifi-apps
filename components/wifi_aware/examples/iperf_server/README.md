| Supported Targets | ESP32 | ESP32-C5 | ESP32-C61 | ESP32-S2 | ESP32-S31 |
| ----------------- | ----- | -------- | --------- | -------- | --------- |

# Wi-Fi Aware iperf Server Example

Publisher for Wi-Fi Aware iperf tests. It advertises `ESP-iperf` and, once the
NAN datapath has an IPv6 address, runs an iperf server. The default is TCP on port `5001`
for 30 seconds. Connect to it from a Wi-Fi Aware peer that runs an iperf client.

Service discovery and datapath security live in `example_wifi_aware.c`. The iperf socket
is in `iperf_server.c`. Security presets match [`udp_server`](../udp_server/README.md):
open by default, `idf.py --preset android` for a passphrase datapath, and
`idf.py --preset ios` for PIN pairing.

`espressif/iperf` is fetched from the component registry.

A normal `idf.py build` also loads `sdkconfig.defaults.<target>` (buffer and BA-window sizes
aligned with the IDF Wi-Fi iperf example). The Android preset also applies the target-specific
defaults listed in `SDKCONFIG_DEFAULTS`.

```bash
idf.py set-target esp32c5 build flash monitor
```
