# ESP Wi-Fi Apps

[![License](https://img.shields.io/badge/License-Apache--2.0-blue)](LICENSE)
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-%3E%3D5.3.4-blue)](https://github.com/espressif/esp-idf)
[![Component Registry](https://img.shields.io/badge/ESP%20Component%20Registry-wifi__aware-orange)](https://components.espressif.com/)

Wi-Fi middleware applications and reusable components for [ESP-IDF](https://github.com/espressif/esp-idf).
Components are published to the [ESP Component Registry](https://components.espressif.com/) and can be added
to any ESP-IDF project via `idf_component.yml`.

## Components

Each component ships its own README with a detailed description, API usage, and protocol-flow diagrams.
The matrix below summarizes what each component does and where it runs.

| Component | Brief description | ESP-IDF | Supported targets | Details |
| --- | --- | :---: | --- | :---: |
| [`wifi_aware`](components/wifi_aware/) | Wi-Fi Aware (NAN) zero-configuration service discovery and secured datapath exchange over IPv6 link-local, with DNS-SD compatible service records and optional PIN-code pairing. Peers and publish/subscribe sessions are addressed by opaque handles, and the whole lifecycle is reported on one `WA_EVENT` base. | `>=5.3.4` | ESP32, ESP32-S2, ESP32-C5, ESP32-C61, ESP32-S31 | [README](components/wifi_aware/README.md) |

> Targets require `SOC_WIFI_NAN_SUPPORT` to support this component.

## Examples

| Example | Component | Role | Path |
| --- | --- | --- | --- |
| UDP echo server | `wifi_aware` | Publisher — advertises a NAN service and echoes UDP datagrams | [`components/wifi_aware/examples/udp_server`](components/wifi_aware/examples/udp_server/) |
| UDP client | `wifi_aware` | Subscriber — discovers the service, pairs, and exchanges UDP | [`components/wifi_aware/examples/udp_client`](components/wifi_aware/examples/udp_client/) |
| iperf server | `wifi_aware` | Publisher — advertises `ESP-iperf` and runs an iperf server | [`components/wifi_aware/examples/iperf_server`](components/wifi_aware/examples/iperf_server/) |

See each component's README for build/flash instructions and the protocol flow.

## Related Projects

- [ESP-IDF](https://github.com/espressif/esp-idf)
- [ESP Component Registry](https://components.espressif.com/)
- [IDF Component Manager](https://github.com/espressif/idf-component-manager)

## License

This project is released under the license in the [LICENSE](LICENSE) file.
