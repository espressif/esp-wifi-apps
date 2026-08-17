# Wi-Fi Aware UDP Server Example

| Supported Targets | ESP32 | ESP32-C5 | ESP32-C61 | ESP32-S2 | ESP32-S31 |
| ----------------- | ----- | -------- | --------- | -------- | --------- |

Publisher side of the [`wifi_aware`](../../) UDP demo. This example advertises a
NAN service (`ESP-Demo` / `_esp-demo._udp` by default) and runs a UDP server that echoes back each
datagram it receives, prefixed with `OK: `. The transport and NAN protocol handling are kept in
`example_wifi_aware.c`; `udp_server.c` only does the UDP socket work.

The publisher is the *responder* in every exchange: the subscriber drives bootstrap, pairing and
the datapath request, and this example only answers. Each incoming peer arrives as an opaque
`wa_peer_handle_t` on the event that reports it, and that handle is the only thing the pairing
calls need — no instance names are used to address a peer.

See [`../README.md`](../README.md) for how this example pairs with `udp_client`, and the
[`wifi_aware` README](../../README.md) for the component API.

## Flow

```mermaid
sequenceDiagram
    autonumber
    participant App as app_main (udp_server)
    participant WA as example_wifi_aware
    participant Peer as Subscriber (udp_client)
    participant UDP as udp_server_task

    App->>App: nvs_flash_init / esp_netif_init / event_loop
    App->>App: register IP_EVENT_GOT_IP6 handler
    App->>App: esp_wifi_init()
    App->>WA: example_wifi_aware_start(erase=false)
    WA->>WA: wifi_aware_init(trigger=WA_TRIGGER_NONE)
    WA->>WA: register WA_EVENT_DATAPATH_CONNECTED / _DISCONNECTED / PEER_LOST
    WA->>WA: register WA_EVENT_BOOTSTRAP_INDICATION / _PAIRING_CONFIRMED
    WA->>WA: wifi_aware_advertise(&pub_cfg, &session)
    Note over WA,Peer: Service advertised over NAN

    alt PIN-pairing security enabled
        Peer-->>WA: bootstrap request from subscriber
        WA->>WA: WA_EVENT_BOOTSTRAP_INDICATION (peer, method)
        WA->>WA: reject unless method == WA_BOOTSTRAP_PINCODE
        WA->>WA: init_pairing_pin() — log 6-digit PIN
        WA->>Peer: wifi_aware_pairing_bootstrap_response(peer, true)
        WA->>WA: wifi_aware_pairing_set_credentials(peer, &cred)
        Note over WA,Peer: peer drives the PASN exchange
        WA->>WA: WA_EVENT_PAIRING_CONFIRMED (peer, status)
    end

    Note over WA,Peer: NAN datapath brought up by subscriber (auto-accepted)
    WA->>WA: WA_EVENT_DATAPATH_CONNECTED (peer, inbound=true)
    WA-->>App: IP_EVENT_GOT_IP6 on NAN netif
    App->>UDP: xTaskCreate(udp_server_task)
    loop echo loop
        Peer->>UDP: recvfrom() — "Message from ESP32"
        UDP->>Peer: sendto() — "OK: Message from ESP32"
    end
    opt subscriber leaves
        WA->>WA: WA_EVENT_DATAPATH_DISCONNECTED (peer, reason)
        WA->>WA: WA_EVENT_PEER_LOST (peer handle invalidated)
    end
```

## API used

| Call / event | Role in this example |
| --- | --- |
| `wifi_aware_advertise(&cfg, &session)` | Publishes the service; `wa_publish_cfg_t` carries the port, TTL, security and pairing TXT info, and returns the session handle used by `wifi_aware_advertise_stop()`. |
| `WA_EVENT_BOOTSTRAP_INDICATION` | Incoming pairing request. Carries `peer` and the negotiated `method`. |
| `wifi_aware_pairing_bootstrap_response(peer, accept)` | Accepts or rejects that request. Rejecting explicitly matters — silence leaves the initiator waiting for its own timeout. |
| `wifi_aware_pairing_set_credentials(peer, &cred)` | Arms the PIN the peer must match. Sends nothing on the air; it only prepares the PASN responder. |
| `WA_EVENT_PAIRING_CONFIRMED` | Pairing outcome. Fires for both roles and is the only place a failed PASN exchange is visible. |
| `WA_EVENT_DATAPATH_CONNECTED` | A client attached. `inbound` is true here; `endpoint.port` is 0 on this side because no SRV record flows publisher-ward, so learn the client's port from `recvfrom()`. |
| `WA_EVENT_DATAPATH_DISCONNECTED` / `WA_EVENT_PEER_LOST` | Client left, and its handle went stale — no need to infer either from socket errors. |

> [!NOTE]
> The socket still takes its scope id from `IP_EVENT_GOT_IP6`, not from the datapath event. The
> server binds and listens rather than connecting out, and it must ignore `GOT_IP6` from other
> interfaces — match on `esp_netif_get_handle_from_ifkey(WA_NETIF_KEY)`, since the lwIP impl name
> (`na1`, `na2`, …) changes across a NAN deinit/init cycle.

## Build and flash

ESP-to-ESP (the default, also used by CI). On IDF 6 `idf.py` auto-selects
the `default` preset; that preset must not pin `SDKCONFIG` or `binaryDir`,
or `idf-build-apps` (`-B build_<target>_<config>`) looks for a missing
`build/default/sdkconfig`. IDF 5.x ignores the preset file:

```bash
idf.py set-target esp32s2
idf.py build flash monitor
```

On ESP-IDF 6.0 and later, CMake presets select a peer-platform overlay.
`ios` and `android` each use their own build directory and `sdkconfig`.
iOS requires IDF >= 6.1 with NAN pairing; Android compatibility works on any
supported release (driver-level tweaks apply from v6.1).

```bash
idf.py --preset ios set-target esp32s2 build flash monitor
idf.py --preset android set-target esp32s2 build flash monitor
idf.py --preset default set-target esp32s2 build flash monitor
```

`menuconfig` must use the same `--preset`, or it will edit a different `sdkconfig`.

| Preset | Extra defaults | Peer |
| --- | --- | --- |
| `default` | `sdkconfig.defaults` | ESP (open NAN) |
| `ios` | + `sdkconfig.defaults.ios` | iPhone / iPad (`CONFIG_WIFI_AWARE_COMPATIBILITY_IOS`) |
| `android` | + `sdkconfig.defaults.android` | Android (`CONFIG_WIFI_AWARE_COMPATIBILITY_ANDROID`) |

Run together with [`udp_client`](../udp_client/) on a second board of the same target (ESP-to-ESP). For a phone, this example is the publisher; the peer app is the subscriber.
