# Wi-Fi Aware (NAN) UDP Examples

These examples demonstrate the [`wifi_aware`](../) component:
zero-configuration service discovery and data exchange over Wi-Fi Aware (NAN -
Neighbor Awareness Networking), without an access point or router. Communication
uses IPv6 link-local addresses over a secured NAN datapath.

## Examples

| Example | Role | Description |
| --- | --- | --- |
| [`udp_server`](udp_server/README.md) | Publisher | Advertises a NAN service (`ESP-Demo` / UDP), then runs a UDP server that echoes back each datagram it receives (prefixed with `OK: `). |
| [`udp_client`](udp_client/README.md) | Subscriber | Discovers the advertised service, performs PIN-code pairing, resolves the peer's IPv6 address + port, then periodically sends a UDP message and reads the reply. |

### How they interact

1. The server advertises the `ESP-Demo` service and listens on a UDP port (default `3333`).
2. The client discovers the service, runs the PIN-code bootstrap + pairing exchange,
   and brings up the secured NAN datapath.
3. The client sends `"Message from ESP32 "`; the server echoes it back as `"OK: ..."`.

Both examples default to a **static pairing PIN of `0`**, so they pair out of the
box with no manual PIN entry. The PIN is configurable via `idf.py menuconfig`
(*Example Configuration*).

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
the test asserts the full pairing + UDP round trip from the device logs.

Prerequisites: two boards of the same target (e.g. two ESP32-S2) connected to
the host, and the ESP-IDF environment exported (`. $IDF_PATH/export.sh`).

```bash
# 1. From the repo root, install the test dependencies.
python -m pip install -r components/wifi_aware/examples/requirements.txt

# 2. Build both examples for your target. idf-build-apps writes each one to
#    build_<target>_default, which is what the test flashes.
pip install idf-build-apps
idf-build-apps build -p components/wifi_aware/examples --recursive --target esp32s2

# 3. Run the test (from the repo root). conftest.py sets --count 2, bench ports
#    (/dev/esp-s2-dut0|/dev/esp-s2-dut1), and --erase-all when not passed.
pytest -s components/wifi_aware/examples/pytest_udp_wifi_aware.py \
  --target esp32s2 \
  --build-dir build_esp32s2_default
```
