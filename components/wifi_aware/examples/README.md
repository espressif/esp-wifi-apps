# Wi-Fi Aware (NAN) UDP Examples

These examples demonstrate the [`wifi_aware`](../) component:
zero-configuration service discovery and data exchange over Wi-Fi Aware (NAN -
Neighbor Awareness Networking), without an access point or router. Communication
uses IPv6 link-local addresses over a NAN datapath.

## Examples

| Example | Role | Description |
| --- | --- | --- |
| [`udp_server`](udp_server/README.md) | Publisher (Advertiser) | Advertises a NAN service (`ESP-Demo` / UDP), then runs a UDP server that echoes back each datagram it receives (prefixed with `OK: `). |
| [`udp_client`](udp_client/README.md) | Subscriber (Discoverer) | Discovers the advertised service, resolves the peer's IPv6 address + port, then periodically sends a UDP message and reads the reply. |
| [`iperf_server`](iperf_server/README.md) | Publisher (Advertiser) | Advertises `ESP-iperf` (TCP by default) and runs an iperf server on port `5001`. |

Build, flash, and peer-platform config live in each example README.

## Run locally via pytest automation

`pytest_udp_wifi_aware.py` is a hardware-in-the-loop test built on
[`pytest-embedded`](https://docs.espressif.com/projects/pytest-embedded/). It
runs **both** examples at once on **two boards of the same target** wired up to
the same host: `dut[0]` flashes `udp_server`, `dut[1]` flashes `udp_client`, and
the test asserts a UDP round trip for each of the three build configs
(`pairing`, `password`, `default` / open) from the device logs. Pairing
and password firmware exist only on IDF >= 6.1.

Prerequisites: two boards of the same target (ESP32-S2 in CI) connected
to the host, and the ESP-IDF environment exported (`. $IDF_PATH/export.sh`).
IDF v6+ firmware needs **pytest-embedded 2.8+** (and its esptool 5.x dep):
pytest-embedded 1.x + esptool 4.x reject hyphenated `--before default-reset`
in `flasher_args.json`.

```bash
# 1. From the repo root, install the test dependencies.
python -m pip install -r components/wifi_aware/examples/requirements.txt

# 2. Build both examples for your target. idf-build-apps writes
#    build_<target>_{pairing,password,default} on IDF >= 6.1; older
#    IDFs only emit default (pairing/password overlays are no-ops there).
pip install idf-build-apps
idf-build-apps build -p components/wifi_aware/examples --recursive --target esp32s2

# 3. Run the test (from the repo root). Do not pass --build-dir; the suite
#    parametrizes it. conftest.py sets --count 2, bench ports when present,
#    and --erase-all when not passed. --target must match the build.
#    When the session ends, both DUTs are erased so leftover NAN firmware
#    does not keep advertising (CI does the same in after_script).
pytest -s components/wifi_aware/examples/pytest_udp_wifi_aware.py \
  --target esp32s2
```
