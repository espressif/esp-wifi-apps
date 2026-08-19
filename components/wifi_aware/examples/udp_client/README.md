# Wi-Fi Aware UDP Client Example

| Supported Targets | ESP32 | ESP32-C5 | ESP32-C61 | ESP32-S2 | ESP32-S31 |
| ----------------- | ----- | -------- | --------- | -------- | --------- |

Subscriber side of the [`wifi_aware`](../../) UDP demo. This example discovers the
`ESP-Demo` / `_esp-demo._udp` service advertised by `udp_server`, resolves the peer's IPv6
link-local address + port, then periodically sends a UDP message and reads the echoed reply.
A plain `idf.py build` is **open NAN**; PIN-code bootstrap + pairing is the
`sdkconfig.ci.pairing` / HIL config, not the default. All NAN protocol handling lives in
`example_wifi_aware.c`; `udp_client.c` only does the UDP socket work.

The subscriber is the *initiator*: it drives the datapath request, and bootstrap / pairing
when that security mode is on. The matched peer is carried through the entire lifecycle as
one opaque `wa_peer_handle_t` — discovery callback → (optional pairing or PASN verify) →
`wifi_aware_connect()` — and no names are used to address it.

See [`../README.md`](../README.md) for how this example pairs with `udp_server`, and the
[`wifi_aware` README](../../README.md) for the component API.

## Flow

```mermaid
sequenceDiagram
    autonumber
    participant App as app_main (udp_client)
    participant WA as example_wifi_aware_connect
    participant EV as WA_EVENT handlers
    participant Pub as Publisher (udp_server)
    participant UDP as udp_client_run

    App->>App: nvs_flash_init / esp_netif_init / event_loop
    App->>App: esp_wifi_init()
    App->>App: pair_button_init() (optional)

    loop connect / rediscover loop
        App->>WA: example_wifi_aware_connect(&addr, &port, &netif_index, erase)
        WA->>WA: wifi_aware_init(trigger=WA_TRIGGER_NONE)
        WA->>WA: register WA_EVENT_BOOTSTRAP_COMPLETED / _PAIRING_CONFIRMED
        WA->>WA: register WA_EVENT_PEER_LOST / _DATAPATH_DISCONNECTED
        WA->>Pub: wifi_aware_discover(&sub_cfg, &session)
        Pub-->>EV: discovery callback(session, peer, info)
        Note over EV: latch peer handle, never block here

        alt PIN-pairing security enabled
            EV->>EV: wifi_aware_peer_get_info(peer, &info)
            alt info.already_paired (NIRA-recognised)
                EV->>Pub: wifi_aware_pairing_verify(peer)
            else first encounter
                EV->>Pub: wifi_aware_pairing_bootstrap_request(peer, info.selected_method)
                Pub-->>EV: WA_EVENT_BOOTSTRAP_COMPLETED (peer, accepted)
                EV->>Pub: wifi_aware_pairing_start(peer, &cred)
            end
            Pub-->>EV: WA_EVENT_PAIRING_CONFIRMED (peer, status)
        end

        EV-->>WA: xSemaphoreGive(connect_sem) — hand off to the caller task
        WA->>Pub: wifi_aware_connect(peer, 0, &endpoint)
        Pub-->>WA: wa_endpoint_t: addr + port + netif + netif_index
        WA-->>App: ESP_OK, peer endpoint

        App->>UDP: udp_client_run(addr, port, netif_index)
        loop every 2 s
            UDP->>Pub: sendto() — "Message from ESP32"
            Pub-->>UDP: recvfrom() — "OK: Message from ESP32"
        end
        Note over App: on socket error: rediscover & reconnect
    end
```

## API used

| Call / event | Role in this example |
| --- | --- |
| `wifi_aware_discover(&cfg, &session)` | Starts the subscribe session. `wa_subscribe_cfg_t::callback` is the only way matches are delivered. |
| discovery callback | Receives `(session, peer, info)`. Runs on the Wi-Fi event-loop task, so it only latches the handle and starts non-blocking work. |
| `wifi_aware_peer_get_info(peer, &info)` | Re-reads the peer's attributes at decision time instead of caching a snapshot, so `already_paired` and `selected_method` are current. |
| `wifi_aware_pairing_bootstrap_request(peer, method)` | First encounter. Fails with `ESP_ERR_INVALID_STATE` for an already-paired peer. |
| `wifi_aware_pairing_start(peer, &cred)` | Runs after `WA_EVENT_BOOTSTRAP_COMPLETED` with the PIN in a `wa_pairing_cred_t`. |
| `wifi_aware_pairing_verify(peer)` | Re-authentication path for a peer recognised via NIRA — skips bootstrap entirely. |
| `wifi_aware_connect(peer, timeout, &endpoint)` | Brings up the NDP and returns the resolved `wa_endpoint_t`. Use `endpoint.netif_index` as `sin6_scope_id`. |
| `WA_EVENT_PEER_LOST` / `WA_EVENT_DATAPATH_DISCONNECTED` | Handle invalidation and datapath loss, reported directly rather than inferred. |

> [!WARNING]
> `wifi_aware_connect()` blocks on the NDP confirm, which is dispatched by the same event loop that
> runs the discovery callback and the `WA_EVENT` handlers. Calling it from event context therefore
> guarantees a timeout. This example latches the handle in the callback, signals a binary semaphore,
> and connects from the caller's task; `wifi_aware_connect_async()` is the alternative if you would
> rather stay event-driven and wait for `WA_EVENT_DATAPATH_CONNECTED`.

## Build and flash

```bash
idf.py set-target esp32s2
idf.py build flash monitor
```

Run together with [`udp_server`](../udp_server/) on a second board of the same target.
