# Wi-Fi Aware (NAN) UDP Examples

These examples demonstrate the [`wifi_aware`](../) component:
zero-configuration service discovery and data exchange over Wi-Fi Aware (NAN -
Neighbor Awareness Networking), without an access point or router. Communication
uses IPv6 link-local addresses over a NAN datapath.

## Examples

| Example | Role | Description |
| --- | --- | --- |
| [`udp_server`](udp_server/README.md) | Publisher | Advertises a NAN service (`ESP-Demo` / UDP), then runs a UDP server that echoes back each datagram it receives (prefixed with `OK: `). |
| [`udp_client`](udp_client/README.md) | Subscriber | Discovers the advertised service, resolves the peer's IPv6 address + port, then periodically sends a UDP message and reads the reply. |

### How they interact

1. The server advertises the `ESP-Demo` service with `wifi_aware_advertise()` and listens
   on a UDP port (default `3333`).
2. The client discovers it with `wifi_aware_discover()` and brings up the NAN datapath
   with `wifi_aware_connect()`.
3. The client sends `"Message from ESP32 "`; the server echoes it back as `"OK: ..."`.

Both sides address each other through an opaque `wa_peer_handle_t` handed out by the
component — in the discovery callback on the client, and on datapath / pairing events
on the server. The handle is valid for one encounter and is used unchanged across
connection and teardown. See the [component README](../README.md#identity-model).

`sdkconfig.defaults` is **open NAN** (no passphrase, no pairing). That is what a
plain `idf.py build` and the HIL pytest flash. PIN pairing and passphrase
security are opt-in: `udp_server` has `idf.py --preset ios` / `--preset android`
for phone interop. When pairing is on, both examples default to a **static PIN
of `0`**.

### Peer compatibility mode

The examples follow the component-wide `CONFIG_WIFI_AWARE_COMPATIBILITY_MODE`
Kconfig choice. **iOS** requires ESP-IDF v6.1 with NAN pairing
(`CONFIG_ESP_WIFI_NAN_PAIRING`); the build stops with an `#error` otherwise.
**Android** can be selected on any supported release: component-level behaviors
always apply, and the driver-level compatibility knob is used from v6.1.
Android mode defaults pairing off (`CONFIG_EXAMPLE_WA_PAIRING`) because most
Android peers do not support it; datapaths then use passphrase-secured NDP.

### Supported targets

Any SoC with Wi-Fi NAN support: ESP32-S2, ESP32, ESP32-C5, ESP32-C61.
(Targets without `SOC_WIFI_NAN_SUPPORT` are skipped, see `.build-test-rules.yml`.)

## Building and flashing a single example

```bash
cd udp_server          # or udp_client
idf.py set-target esp32s2
idf.py build flash monitor
```

## Run locally via pytest automation

`pytest_udp_wifi_aware.py` is a hardware-in-the-loop test built on
[`pytest-embedded`](https://docs.espressif.com/projects/pytest-embedded/). It
runs **both** examples at once on **two boards of the same target** wired up to
the same host: `dut[0]` flashes `udp_server`, `dut[1]` flashes `udp_client`, and
the test asserts a UDP round trip for each of the three build configs
(`pairing`, `password`, `default` / open) from the device logs.

Prerequisites: two boards of the same target (ESP32) connected
to the host, and the ESP-IDF environment exported (`. $IDF_PATH/export.sh`).
IDF v6+ firmware needs **pytest-embedded 2.8+** (and its esptool 5.x dep):
pytest-embedded 1.x + esptool 4.x reject hyphenated `--before default-reset`
in `flasher_args.json`.

```bash
# 1. From the repo root, install the test dependencies.
python -m pip install -r components/wifi_aware/examples/requirements.txt

# 2. Build both examples for your target. idf-build-apps writes
#    build_<target>_{pairing,password,default} for each app.
pip install idf-build-apps
idf-build-apps build -p components/wifi_aware/examples --recursive --target esp32

# 3. Run the test (from the repo root). Do not pass --build-dir; the suite
#    parametrizes it. conftest.py sets --count 2, bench ports when present,
#    and --erase-all when not passed. --target must match the build.
pytest -s components/wifi_aware/examples/pytest_udp_wifi_aware.py \
  --target esp32
```
