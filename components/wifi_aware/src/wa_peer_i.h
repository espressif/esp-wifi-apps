/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal peer-record pool for Wi-Fi Aware.
 *
 * Peers live in a fixed pool of wa_peer_rec_t slots addressed by the public
 * generation-validated handle: handle = (gen << 8) | (slot + 1). Allocating
 * a slot bumps its generation, so a stale handle never aliases a newer
 * peer — lookup simply fails. Handle 0 (WA_PEER_NONE) is never valid.
 * Only the low 24 bits of the generation fit the handle, so both encode and
 * compare go through WA_HANDLE_GEN_MASK — a counter passing 2^24 wraps
 * instead of invalidating its slot forever.
 *
 * Records are keyed by (own_svc_id, NMI) through wa_peer_upsert(), the single
 * allocation entry point for the service-match, bootstrap-indication, NDP and
 * already-paired-rematch paths: one record per peer PER local session, so a
 * device matched by two of our sessions yields two independent records and
 * handles. Driver events that carry no service id resolve through the
 * wa_peer_find_by_ndp / wa_peer_find_*_by_nmi helpers instead.
 *
 * Not for use by application code.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "wifi_aware.h"
#include "esp_nan.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

/* Documented public length limit (see wa_publish_cfg_t::instance_name) */
#define WA_INSTANCE_NAME_MAX_LEN    63

#define WA_MAX_PEERS CONFIG_WIFI_AWARE_MAX_PEERS
_Static_assert(WA_MAX_PEERS <= 255, "slot + 1 must fit the handle's 8-bit slot field");

/* Generation bits that fit a handle (peer and session handles share the
 * (gen << 8) | (slot + 1) layout). Apply when encoding AND comparing. */
#define WA_HANDLE_GEN_MASK 0x00FFFFFFu

#if WA_PAIRING_SUPPORTED
/* Per-peer pairing progress */
typedef enum {
    WA_PAIR_IDLE = 0,
    WA_PAIR_BOOTSTRAP_SENT,     /* initiator: bootstrap request sent (or verify armed) */
    WA_PAIR_BOOTSTRAP_RCVD,     /* responder: bootstrap indication received */
    WA_PAIR_IN_PROGRESS,        /* PASN exchange running */
    WA_PAIR_DONE,               /* pairing/verification confirmed */
} wa_pairing_state_t;
#endif

typedef struct wa_peer_rec {
    bool in_use;                /* slot occupied */
    uint32_t gen;               /* monotonic per-slot counter; bumped on alloc, survives free */
    uint32_t last_seen;         /* global upsert tick, for oldest-first eviction */

    /* Identity */
    uint8_t nmi[ETH_ALEN];
    uint8_t publish_id;
    uint8_t subscribe_id;
    uint8_t own_svc_id;         /* our publish/subscribe instance id that owns this
                                 * record (stamped on every creation path; session
                                 * stop frees its peers by matching this id) */

    /* Discovery attributes (source of wa_peer_info_t snapshots) */
    char instance_name[WA_INSTANCE_NAME_MAX_LEN + 1];
    char service_name[32];
    char hostname[64];          /* Peer SRV target hostname when its record carried
                                 * one. Internal bookkeeping only — deliberately
                                 * NOT exposed through wa_peer_info_t. */
    wa_pairing_info_t pairing_info;
    wa_security_mode_t mode;
    wa_bootstrap_method_t selected_method;
    bool already_paired;        /* NIRA resolved on this encounter */
    bool pairing_setup_enabled; /* peer DCEA Pairing Setup bit */
    bool caching_enabled;       /* peer DCEA NPK/NIK Caching bit */

#if WA_PAIRING_SUPPORTED
    /* Per-peer pairing state */
    wa_pairing_state_t pairing_state;
    uint8_t pairing_role;       /* enum nan_pairing_role */
    uint8_t peer_svc_id;        /* peer's instance id from the bootstrap event */
#endif

    /* Connection (NDP) state */
    uint8_t ndp_id;
    ip6_addr_t ipv6_addr;
    uint16_t port;
    bool ndpe_support;
    bool srv_received;
    bool connected;
    bool connect_pending;       /* we initiated a datapath request (outbound) */

    /* Per-peer datapath-confirm signalling for wifi_aware_connect().
     * Created lazily, then owned by the slot for its lifetime (never deleted
     * on free/reuse) so a blocked waiter can never see its semaphore vanish. */
    SemaphoreHandle_t connect_sem;
    volatile int connect_status;
} wa_peer_rec_t;

/* Handle math */
wa_peer_handle_t wa_peer_handle(const wa_peer_rec_t *rec);
wa_peer_rec_t *wa_peer_lookup(wa_peer_handle_t handle);

/* Pool spinlock, for lookup-and-mutate sequences on app tasks: a bare
 * wa_peer_lookup() result can be freed and the slot re-generationed at any
 * point after it returns. Take the lock, re-lookup (validates gen exactly),
 * mutate/copy, release. Never call into the driver or block while held. */
void wa_peer_lock(void);
void wa_peer_unlock(void);

/* Allocation / dedup, keyed by (own_svc_id, nmi). Returns the existing record
 * for this key or a fresh zeroed one (identity fields set, gen bumped). NULL
 * when the pool is exhausted and nothing is evictable (all peers connected or
 * mid-pairing). own_svc_id 0 is a valid key for records seeded by events that
 * carry no service id; such orphans die in the no-session sweep. */
wa_peer_rec_t *wa_peer_upsert(uint8_t own_svc_id, const uint8_t nmi[ETH_ALEN]);

wa_peer_rec_t *wa_peer_find(uint8_t own_svc_id, const uint8_t nmi[ETH_ALEN]);

/* Resolution for driver events that carry no service id. Same locking rules
 * as wa_peer_find(): the returned pointer must be re-validated under the pool
 * lock before use. */
wa_peer_rec_t *wa_peer_find_by_ndp(uint8_t ndp_id);
wa_peer_rec_t *wa_peer_find_pending_by_nmi(const uint8_t nmi[ETH_ALEN]);  /* connect_pending set */
wa_peer_rec_t *wa_peer_find_any_by_nmi(const uint8_t nmi[ETH_ALEN]);
#if WA_PAIRING_SUPPORTED
wa_peer_rec_t *wa_peer_find_pairing_by_nmi(const uint8_t nmi[ETH_ALEN]);  /* exchange in flight */
#endif

/* Fill a public snapshot from a record */
void wa_peer_fill_info(const wa_peer_rec_t *rec, wa_peer_info_t *out);

/* Freeing. Posts no events itself — callers decide about WA_EVENT_PEER_LOST. */
void wa_peer_free(wa_peer_rec_t *rec);

/* Free only if `handle` still names this record (checked in the same critical
 * section that frees), so a caller that decided to free based on an earlier
 * locked inspection cannot free a slot that was re-generationed in between.
 * Returns false when the record was already gone. */
bool wa_peer_free_matching(wa_peer_rec_t *rec, wa_peer_handle_t handle);
void wa_peer_pool_reset(void);

/* Iterate in-use records: start with idx = 0; returns NULL at the end. */
wa_peer_rec_t *wa_peer_iter(int *idx);

/* Bounded WA_EVENT post (defined in wa_sd.c): 2 s timeout, drops with a log
 * on a full queue. WA_EVENT targets the default event loop, and most posts
 * are issued from that same loop's task (NAN handler paths) — an unbounded
 * post there deadlocks the loop when the queue is full. Always use this. */
void wa_post_event(int32_t id, const void *data, size_t size);
