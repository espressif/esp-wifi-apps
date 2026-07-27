# wifi_aware

Wi-Fi Aware (NAN — Neighbor Awareness Networking) service discovery, pairing
and datapath component for ESP-IDF. Discover nearby services, pair securely,
and exchange data over an IPv6 link — without an access point or internet
connection.

## Identity model

Everything is keyed by two opaque handles:

- `wa_peer_handle_t` — one discovered/pairing/connected peer, valid for one
  *encounter*: from discovery (or an incoming bootstrap request) until
  `WA_EVENT_PEER_LOST`, session stop, or deinit. The same handle is used
  across the whole lifecycle: discovery → pairing → connection → teardown.
  Handles are never persisted; after the peer rotates its randomized MAC or
  either side restarts, rediscovery yields a new handle.
- `wa_session_handle_t` — one advertise (publish) or discover (subscribe)
  instance, returned by `wifi_aware_advertise()` / `wifi_aware_discover()`
  and used to stop it.

Durable identity exists only for peers that support NPK/NIK caching: after
pairing once, such a peer is re-identified on any later encounter via the NAN
Identity Resolution Attribute (NIRA) and delivered with `already_paired`
set — reconnect with `wifi_aware_pairing_verify()` + `wifi_aware_connect()`,
no names involved. Names (`instance_name`, `pairingName`) are read-only
attributes in `wa_peer_info_t`, never lookup keys.

## Lifecycle

```
subscriber (initiator)                      publisher (responder)
----------------------                      ---------------------
wifi_aware_init()                           wifi_aware_init()
wifi_aware_discover(cfg, &session)          wifi_aware_advertise(cfg, &session)
  -> discovery callback(peer, info)
     first time:                              WA_EVENT_BOOTSTRAP_INDICATION(peer)
       pairing_bootstrap_request(peer)          pairing_bootstrap_respond(peer, true)
       WA_EVENT_BOOTSTRAP_COMPLETED(peer)       pairing_respond(peer, &cred)
       pairing_start(peer, &cred)
     already_paired:
       pairing_verify(peer)
     WA_EVENT_PAIRING_CONFIRMED(peer)         WA_EVENT_PAIRING_CONFIRMED(peer)
wifi_aware_connect(peer, 0, &endpoint)        WA_EVENT_DATAPATH_CONNECTED(peer, endpoint)
  ... UDP/TCP via endpoint ...                ... serve on advertised port ...
wifi_aware_disconnect(peer)                   WA_EVENT_DATAPATH_DISCONNECTED(peer)
wifi_aware_discover_stop(session)           wifi_aware_advertise_stop(session)
wifi_aware_deinit()                         wifi_aware_deinit()
```

All events arrive on the default event loop under the `WA_EVENT` base with
fixed-size payloads that lead with the relevant handle.

## Examples

- [udp_server](examples/udp_server/) — advertises a UDP echo
  service, responds to pairing, serves clients
- [udp_client](examples/udp_client/) — discovers, pairs
  (or verifies), connects and exchanges UDP datagrams

## Features

- **Zero-configuration networking**: no AP, no router, no internet
- **Opaque peer handles**: one identifier across discovery, pairing,
  connection and teardown; stale handles fail safely
- **NAN pairing**: PIN-code bootstrap, PASN pairing, NPK/NIK caching with
  NVS persistence and PASN verification for instant re-authentication
- **DNS-SD compatible**: service type / instance / TXT / SRV semantics over
  the NAN Generic Service Protocol
- **IPv6 link-local datapath**: resolved endpoint (address, port, netif)
  returned from `wifi_aware_connect()`
- **Peer-platform compatibility modes**: Android and iOS peers, selected
  component-wide via the `CONFIG_WIFI_AWARE_COMPAT_MODE` Kconfig choice
  (menuconfig → Wi-Fi Aware Configuration). Android peers do not support NAN
  pairing, so Android mode compiles pairing out and datapaths use
  passphrase-secured NDP instead

## Supported Targets

ESP32, ESP32-S2, ESP32-C5, ESP32-C61 (requires SoC with Wi-Fi NAN support).

## How to Use

Wi-Fi is owned by the application: call `esp_wifi_init()` before
`wifi_aware_init()`.

### Publisher

```c
#include "wifi_aware.h"

const wa_init_config_t init_cfg = {
    .hostname = "my-device",
    .use_nvs_for_caching = true,
};
wifi_aware_init(&init_cfg);

const wa_dp_security_cfg_t security = {
    .mode = WA_SEC_PIN_PAIRING,
    .pairing = { .caching_enabled = true },
};
const wa_publish_cfg_t pub_cfg = {
    .instance_name = "My Service",     /* local identity; not sent in the SSI */
    .service_type  = "myservice",
    .proto         = WA_PROTO_UDP,
    .port          = 3333,             /* SRV data, delivered at datapath setup */
    .security      = &security,
};
wa_session_handle_t session;
wifi_aware_advertise(&pub_cfg, &session);

/* WA_EVENT_BOOTSTRAP_INDICATION -> wifi_aware_pairing_bootstrap_respond(peer, true)
 *                                + wifi_aware_pairing_respond(peer, &cred);
 * WA_EVENT_DATAPATH_CONNECTED   -> client is connected. */
```

### Subscriber

```c
#include "wifi_aware.h"

static void on_match(wa_session_handle_t session, wa_peer_handle_t peer,
                     const wa_peer_info_t *info, void *user_ctx)
{
    /* copy the handle; defer blocking work to your own task */
}

const wa_subscribe_cfg_t sub_cfg = {
    .service_type = "myservice",
    .proto        = WA_PROTO_UDP,
    .timeout_sec  = 10,
    .stop_on_first_match = true,
    .callback     = on_match,
};
wa_session_handle_t session;
wifi_aware_discover(&sub_cfg, &session);

/* First encounter: bootstrap + pairing_start; already_paired: pairing_verify.
 * After WA_EVENT_PAIRING_CONFIRMED: */
wa_endpoint_t ep;
wifi_aware_connect(peer, 0, &ep);
/* sendto(ep.addr, ep.port) with sin6_scope_id = ep.netif_index */
```

## Requirements

- ESP-IDF >= 6.0 (compatibility modes and group management protection need
  >= 6.1)
- Wi-Fi NAN enabled (`CONFIG_ESP_WIFI_NAN_SYNC_ENABLE=y`)
- IPv6 enabled (`CONFIG_LWIP_IPV6=y`)
- Pairing: `CONFIG_ESP_WIFI_NAN_PAIRING=y`; secured NDP:
  `CONFIG_ESP_WIFI_NAN_SECURITY=y`
