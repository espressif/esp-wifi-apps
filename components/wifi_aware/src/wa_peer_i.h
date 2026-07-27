/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal peer-record pool for Wi-Fi Aware.
 *
 * Peers live in a fixed pool of wa_peer_rec_t slots addressed by a
 * generation-validated integer handle: handle = (gen << 8) | (slot + 1).
 * Freeing a slot bumps its generation, so a stale handle never aliases a
 * newer peer — lookup simply fails. Handle 0 (WA_PEER_NONE) is never valid.
 *
 * All records are deduplicated by NMI through wa_peer_upsert_by_nmi(), the
 * single allocation entry point for the service-match, bootstrap-indication
 * and already-paired-rematch paths.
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

/* Documented public length limit (see wifi_aware.h: instance_name) */
#define WA_INSTANCE_NAME_MAX_LEN    63

#ifdef CONFIG_WA_MAX_PEERS
#define WA_MAX_PEERS CONFIG_WA_MAX_PEERS
#else
#define WA_MAX_PEERS 8
#endif

/* Opaque peer handle (becomes public API in the header rewrite). */
typedef uint32_t wa_peer_handle_t;
#define WA_PEER_NONE ((wa_peer_handle_t)0)

#if WA_PAIRING_SUPPORTED
/* Per-peer pairing progress (replaces the former device-global pending slot). */
typedef enum {
    WA_PAIR_IDLE = 0,
    WA_PAIR_BOOTSTRAP_SENT,     /* initiator: bootstrap request sent */
    WA_PAIR_BOOTSTRAP_RCVD,     /* responder: bootstrap indication received */
    WA_PAIR_IN_PROGRESS,        /* PASN exchange running */
    WA_PAIR_DONE,               /* pairing/verification confirmed */
} wa_pairing_state_t;
#endif

typedef struct wa_peer_rec {
    bool in_use;                /* slot occupied */
    uint32_t gen;               /* monotonic per-slot counter; bumped on alloc, survives free */

    /* Public bridge view handed to the legacy discovery callback. Chained
     * newest-first across in-use records; instance_name points into the
     * fixed buffer below (NULL when the peer advertised none). */
    wa_matched_peer_t pub;

    /* Identity */
    uint8_t nmi[ETH_ALEN];
    uint8_t publish_id;
    uint8_t subscribe_id;

    /* Discovery data */
    char instance_name[WA_INSTANCE_NAME_MAX_LEN + 1];
    char service_name[ESP_WIFI_MAX_SVC_NAME_LEN];

#if WA_PAIRING_SUPPORTED
    /* Per-peer pairing state */
    wa_pairing_state_t pairing_state;
    uint8_t pairing_role;       /* enum nan_pairing_role */
    uint8_t peer_svc_id;        /* peer's instance id from the bootstrap event */
    uint8_t own_svc_id;         /* our instance id from the bootstrap event */
    uint16_t pending_method;    /* WIFI_NAN_BOOTSTRAP_* bit in flight */
#endif

    /* Connection (NDP) state */
    uint8_t ndp_id;
    ip6_addr_t ipv6_addr;
    uint16_t port;
    char hostname[64];
    bool ndpe_support;
    bool srv_received;
    bool connected;

    /* Per-peer datapath-confirm signalling for wifi_aware_request_connection().
     * Created lazily, then owned by the slot for its lifetime (never deleted on
     * free/reuse) so a blocked waiter can never see its semaphore vanish. */
    SemaphoreHandle_t connect_sem;
    volatile int connect_status;
} wa_peer_rec_t;

/* Handle math */
wa_peer_handle_t wa_peer_handle(const wa_peer_rec_t *rec);
wa_peer_rec_t *wa_peer_lookup(wa_peer_handle_t handle);

/* Allocation / dedup. Returns the existing record for this NMI or a fresh
 * zeroed one (identity fields set, gen assigned, pub view linked at the head
 * of the bridge chain). NULL when the pool is exhausted and nothing is
 * evictable (all peers connected or mid-pairing). */
wa_peer_rec_t *wa_peer_upsert_by_nmi(const uint8_t nmi[ETH_ALEN]);

/* Lookups */
wa_peer_rec_t *wa_peer_find_by_nmi(const uint8_t nmi[ETH_ALEN]);
/* Legacy bridge: instance name, then pairingName, then (pairing builds) the
 * sole already-paired peer. Removed with the name-keyed public API. */
wa_peer_rec_t *wa_peer_find_by_name(const char *name);

/* Refresh the bridge view of a record after its fields changed
 * (instance_name pointer, chain position stays). */
void wa_peer_sync_pub(wa_peer_rec_t *rec);

/* Freeing. wa_peer_free() unlinks the pub view and bumps gen. */
void wa_peer_free(wa_peer_rec_t *rec);
void wa_peer_free_by_subscribe_id(uint8_t subscribe_id);
void wa_peer_pool_reset(void);

/* Iterate in-use records: start with idx = 0; returns NULL at the end. */
wa_peer_rec_t *wa_peer_iter(int *idx);
