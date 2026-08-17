# AGENTS.md — orientation for AI agents working on this repo

Read this before touching code. It covers what the repo is, how the `wifi_aware`
component is put together, and the handful of mistakes that have already cost
this project a bug fix each. Everything here is stated from the code as it is
today; when in doubt, the header and the sources win over this file.

## Repository

`esp-wifi-apps` holds Wi-Fi middleware components for ESP-IDF, published to the
[ESP Component Registry](https://components.espressif.com/). Development happens
on Espressif's self-hosted GitLab; the GitHub repo is a mirror and also runs the
tag-triggered registry upload (`.github/workflows/publish_component.yml`).

```
components/wifi_aware/        the only component today
  include/wifi_aware.h        the entire public API — start here
  src/                        implementation (private, PRIV_INCLUDE_DIRS)
  Kconfig                     compat-mode choice, pairing option, peer-pool size
  idf_component.yml           manifest; declares idf >= 5.2
  examples/udp_server/        publisher: advertises, responds, echoes UDP
    CMakePresets.json         human --preset ios / android / default (IDF 6+)
    sdkconfig.defaults        open NAN (idf.py / human default)
    sdkconfig.defaults.ios    iOS overlay (preset only, not CI)
    sdkconfig.defaults.android
    sdkconfig.ci              open NAN (idf-build-apps config "default")
    sdkconfig.ci.pairing      PIN pairing
    sdkconfig.ci.password     passphrase NDP
  examples/udp_client/        subscriber: discovers, optionally pairs, connects
    sdkconfig.defaults        open NAN
    sdkconfig.ci / .pairing / .password
  examples/pytest_udp_*.py    two-board HIL, parametrized over those three configs
.gitlab/ci/                   pre-check, build, host-tests, target-tests
```

Use conventional commits (`feat`, `fix`, `docs`, `refactor`, `cleanup`, `test`),
reference GitLab issues as `#<number>`, and keep merge requests small.

## The component in one page

`wifi_aware` wraps ESP-IDF's NAN driver into a DNS-SD-shaped API: advertise or
discover a service, optionally pair, then get an IPv6 link-local datapath. No AP,
no DHCP, no internet.

| File | Responsibility |
| --- | --- |
| `include/wifi_aware.h` | Public API, event set, all config structs. Heavily commented — read it first, it is the design document. |
| `src/wa_sd.c` | The core. Publish/subscribe, SSI/TXT/SRV encoding, follow-ups, NDP setup and confirm, GOT_IP6 handling, event posting. |
| `src/wa_peer.c` | Fixed-pool peer records and handle allocation/validation. |
| `src/wa_pairing.c` | Bootstrap negotiation, PASN pairing and verification. Only compiled when `CONFIG_WIFI_AWARE_PAIRING` is set. |
| `src/wa_init.c` | `wifi_aware_init()`/`deinit()`, NAN start/stop, netif ownership. |
| `src/wa_sd_i.h`, `src/wa_peer_i.h` | Internal shared state and the peer-pool design notes. |

### Identity model

Everything is addressed by two opaque handles, never by name:

- `wa_peer_handle_t` — one peer for one *encounter*, for one **local session**.
  Encoded as `(generation << 8) | (slot + 1)`, with generation masked by
  `WA_HANDLE_GEN_MASK` (24 bits; wraps). Pool size is
  `CONFIG_WIFI_AWARE_MAX_PEERS` (default 8, `_Static_assert` ≤ 255) in
  `wa_peer_i.h`. Allocating a slot bumps its generation, so a stale handle can
  never alias a newer peer — lookups return `ESP_ERR_NOT_FOUND`. `WA_PEER_NONE`
  (0) is never valid.
- `wa_session_handle_t` — one advertise or discover instance, returned by
  `wifi_aware_advertise()` / `wifi_aware_discover()`.

Records are keyed by **`(own_svc_id, NMI)`** and created only through
`wa_peer_upsert()`. One physical device matched by two of our sessions gets two
records and two handles. Session stop frees peers by matching `own_svc_id`.
Driver events that carry no service id must **not** create records: resolve
through `wa_peer_find_by_ndp` (id **and** NMI — NDP ids can collide across
peers) or the NMI helpers. NDP confirm never upserts; if it cannot find a
record, tear the datapath down rather than leaking an untrackable NDP.

Under pool pressure the oldest *idle* record is evicted (`WA_EVENT_PEER_LOST`).
A busy slot (datapath or pairing in flight) is not evicted; if every slot is
busy, upsert fails. Names (`instance_name`, `pairingName`) are read-only
attributes in `wa_peer_info_t`. The only durable identity is the cached NPK/NIK
of a previously paired peer, re-recognised via NIRA and surfaced as
`already_paired`.

### Sequence flow

```mermaid
sequenceDiagram
    autonumber
    participant S as Subscriber (initiator)
    participant P as Publisher (responder)

    S->>S: esp_wifi_init() then wifi_aware_init(cfg)
    P->>P: esp_wifi_init() then wifi_aware_init(cfg with hostname)
    P->>P: wifi_aware_advertise(&pub_cfg, &session)
    S->>S: wifi_aware_discover(&sub_cfg, &session)

    P-->>S: service match
    S->>S: discovery callback(session, peer, info)

    alt info.already_paired (recognised via NIRA)
        S->>P: wifi_aware_pairing_verify(peer)
    else first encounter
        S->>P: wifi_aware_pairing_bootstrap_request(peer, method)
        P->>P: WA_EVENT_BOOTSTRAP_INDICATION (peer, method)
        P->>S: wifi_aware_pairing_bootstrap_response(peer, true)
        P->>P: wifi_aware_pairing_set_credentials(peer, &cred)
        S->>S: WA_EVENT_BOOTSTRAP_COMPLETED (peer)
        S->>P: wifi_aware_pairing_start(peer, &cred)
    end
    Note over S,P: PASN exchange
    S->>S: WA_EVENT_PAIRING_CONFIRMED
    P->>P: WA_EVENT_PAIRING_CONFIRMED

    S->>P: wifi_aware_connect(peer, timeout, &endpoint)
    Note over S,P: NDP request / confirm, datapath up
    P->>P: WA_EVENT_DATAPATH_CONNECTED (inbound=true, port=0)
    S->>S: endpoint = addr + port + netif + netif_index

    S->>P: UDP/TCP over IPv6 link-local
    S->>P: wifi_aware_disconnect(peer)
    P->>P: WA_EVENT_DATAPATH_DISCONNECTED
```

All seven `WA_EVENT` ids arrive on the **default event loop** with fixed-size
payloads that lead with the relevant handle.

## Rules that break things when ignored

Each of these is a bug that was actually hit and fixed here. Treat them as
constraints, not suggestions.

### 1. Never block in event context

`WA_EVENT` handlers and the discovery callback run on the same event-loop task
that dispatches the NAN driver events this component waits for. Calling
`wifi_aware_connect()` from a handler means the NDP confirm can never be
dispatched, so the call always times out. Copy the handle, signal your own task,
connect from there — or use `wifi_aware_connect_async()`. Both examples show the
pattern, and the rule is repeated at the top of the event enum in the header.

### 2. GOT_IP6 has three separate traps

- **Look the NAN netif up by ifkey, not by name.** Use
  `esp_netif_get_handle_from_ifkey(WA_NETIF_KEY)` (`"WIFI_NAN_DEF"`). The lwIP impl
  name goes `na1` → `na2` after a deinit/init cycle, and matching on it silently
  breaks on the second run. Applications must also ignore `GOT_IP6` from other
  interfaces.
- **Do not delete the GOT_IP6 semaphore on cleanup.** A connect attempt can still
  be blocked on `s_got_ip6_sem` when a teardown runs (the BOOT-button re-pair does
  exactly this), so deleting it frees the semaphore under a live waiter. The
  cleanup path drains the stale token and keeps the lazily-created semaphore for
  the next init.
- **On ESP-IDF 6.0 and older the wait is mandatory.** Without
  `CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES`, link-local IPv6 is generated *after*
  the NDP confirm, so `wifi_aware_connect()` waits up to 5 s for `GOT_IP6` before
  returning; skipping it hands the app an interface that is not ready and the
  socket calls fail. Newer IDF pins static ND6 entries instead and the wait is
  compiled out.

Also relevant: `wifi_aware_init()` adopts an existing NAN netif
(`esp_netif_get_handle_from_ifkey(WA_NETIF_KEY)`) rather than creating a second
one, which is what stopped a re-init assert. Note the asymmetry — `wifi_aware_deinit()`
calls `esp_netif_destroy()` unconditionally, so an application-created netif is
destroyed by a component it only lent the interface to.

### 3. Semaphore waits must be re-validated after every wake

The per-peer `connect_sem` lives in a pooled record. A token leaked by a previous
occupant of that slot can wake a waiter before *its own* confirm has run, so
`wifi_aware_connect()` loops: after each take it re-checks under the pool lock
that `wa_peer_lookup(peer)` still returns the same record, and re-waits the
remaining time while the status is still pending. Never treat a semaphore wake as
proof that the awaited thing happened, and never dereference the record without
re-validating the handle — the peer may have been freed while you waited.

### 4. Know which lock you are under

Pool mutations happen on the Wi-Fi event task; application tasks only read records
or free them through the stop paths. A single spinlock (`wa_peer_lock()` /
`wa_peer_unlock()`, a `portMUX_TYPE`) keeps slot alloc/free consistent between the
two. It is a critical section: do not post events, log heavily, or call driver
APIs while holding it. Fields that readers take the lock for must also be
*written* under it — an unlocked write is a real race on multicore targets, not a
theoretical one. Do not rewrite `own_svc_id` after allocation: it is the pool key.

### 5. Latch the peer handle from events, not only discovery

`udp_client` used to store `s_peer` at the discovery callback and never update
it. Bootstrap re-seed after pool churn posts a **new** handle on
`WA_EVENT_BOOTSTRAP_COMPLETED` / `WA_EVENT_PAIRING_CONFIRMED`. Pairing succeeds
on that handle; `wifi_aware_connect(s_peer)` on the stale discovery latch returns
`ESP_ERR_NOT_FOUND`. Refresh the latch from every pairing event. The re-seeded
record must also get `publish_id` / `subscribe_id` from the event (initiator:
peer's instance id is the publisher) or the NDP request goes out with
`pub_id=0` after pairing succeeded.

### 6. Unregister example WA_EVENT handlers on stop

Registering on every `example_wifi_aware_start` / `_connect` without unregister
leaves dangling handlers across deinit and prints `handler already registered,
overwriting` on BOOT re-pair. Mirror every `esp_event_handler_register` with
`esp_event_handler_unregister` in the stop path.

### 7. Answer bootstrap even when the pool is full

A closed pairing window already sends an explicit reject. Slot exhaustion used
to drop the request silently, so the initiator waited until its own timeout.
Send the same rejected bootstrap response when upsert fails.

### 8. WFA SSI header length is a wire constant

Use `WA_WFA_SSI_HDR_LEN` (4), not `sizeof(wifi_nan_wfa_ssi_t)`. That struct is
4 bytes on IDF v6.x and 8 on v5.x; using `sizeof` as the on-air header length
makes firmware built on different IDF versions unable to parse each other's
service info.

### 9. ESP-IDF version gating is load-bearing

| Feature | Gate | Availability |
| --- | --- | --- |
| Baseline component | `idf_component.yml` | >= 5.2 |
| NDPE support | `WA_NDPE_SUPPORT` | >= 6.1 |
| Group management protection | `WA_GROUP_MGMT_PROT_SUPPORTED` | >= 6.1 |
| iOS / Android compat mode | `WA_COMPAT_MODE_SUPPORTED` | >= 6.1 **and** `CONFIG_ESP_WIFI_NAN_SYNC_ENABLE` |
| Static ND6 entries (skips the GOT_IP6 wait) | `CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES` | >= 6.1 |
| Secured NDP | `WA_SECURE_NDP_SUPPORTED` | `CONFIG_ESP_WIFI_NAN_SECURITY` |
| Pairing | `WA_PAIRING_SUPPORTED` | `CONFIG_WIFI_AWARE_PAIRING` (depends on `CONFIG_ESP_WIFI_NAN_PAIRING`; default n under Android compat, can be enabled) |

Two consequences worth internalising:

- `Kconfig` does `select LWIP_ND6_SUPPORT_STATIC_ENTRIES`, but that symbol does
  not exist before 6.1, where the select silently no-ops. That is *why* the legacy
  GOT_IP6 path still compiles in on older IDF, and why unknown-symbol warnings are
  whitelisted in `.idf_build_apps.toml`.
- Pairing is compiled only when `CONFIG_WIFI_AWARE_PAIRING` is set
  (`CMakeLists.txt` drops `wa_pairing.c` otherwise). Android compat defaults that
  option off (passphrase NDP) but does not compile pairing out forever — some
  Android peers (e.g. Galaxy S25) can opt in. Code guarded by
  `WA_PAIRING_SUPPORTED` must have a passphrase or open fallback; the examples do.

### 10. CI does not cover the newest code paths

`.gitlab/ci/build.yml` builds against IDF v5.2 through v6.0 — the `build:idf-v6.1`
job is commented out pending a stable image. Everything gated on >= 6.1 (compat
modes, NDPE, group management protection, static ND6) is therefore **never
compiled in CI**. Build locally against 6.1 before claiming such a change works.

HIL (`target-tests.yml`) is **esp32s2-only** and parametrizes pairing / password /
default (open) as `build_<target>_<config>`. Do not pass `--build-dir`.
iOS/Android overlays are human `idf.py --preset` profiles on `udp_server` only,
not CI. Expect strings follow `dut.app.sdkconfig` (`WIFI_AWARE_PAIRING`, no
`CONFIG_` prefix — that is how `sdkconfig.json` is keyed). IDF versions that
ignore the pairing Kconfig still match the open-path logs, so the
pairing/password cases on v6.0 artifacts run as open.

Target tests need two boards of the same target on one host and do not run on
every merge request. Assume a code change is untested on hardware unless you ran
it yourself:

```bash
# build both examples for a target (emits pairing, password, default)
pip install idf-build-apps
idf-build-apps build -p components/wifi_aware/examples --recursive --target esp32s2

# two-board round trip (from the repo root); do not pass --build-dir
pytest -s components/wifi_aware/examples/pytest_udp_wifi_aware.py \
  --target esp32s2
```

The pytest asserts on **log strings emitted by the component and the examples**
(`Service matched, ready to resolve` or `Pairing complete, ready to resolve datapath`,
`Socket bound, port …`, and friends). Password and open share the non-pairing
client log. Renaming or removing a log line is an API change as far as this test
is concerned — grep `pytest_udp_wifi_aware.py` before editing any `ESP_LOG` text.

## Conventions for changes

- Public API changes go in `include/wifi_aware.h` with doc comments. The header is
  the contract; the component README and the example READMEs restate it by hand,
  so update them in the same change. Bootstrap APIs are
  `wifi_aware_pairing_bootstrap_request` / `_response` (NAN spec frame names).
- Every new event needs a fixed-size payload struct leading with its handle.
- Prefer returning `ESP_ERR_NOT_FOUND` for stale handles over asserting; stale
  handles are a normal condition, not a caller bug.
- Keep `README.md` diagrams in sync with the examples they describe — the mermaid
  charts in `examples/*/README.md` name the actual functions the code calls.
- The `udp_server` CMake preset named `default` must not set `SDKCONFIG` or
  `binaryDir`. IDF 6 auto-selects that preset whenever `CMakePresets.json`
  exists, and pinning `./build/default/sdkconfig` makes `idf-build-apps`
  (`-B build_<target>_<config>`) fail with a missing file. Isolate paths
  only on the explicit `ios` / `android` presets.
