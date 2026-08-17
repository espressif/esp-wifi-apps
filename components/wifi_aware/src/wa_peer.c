/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Fixed-pool peer records with generation-validated handles.
 * See wa_peer_i.h for the design notes.
 */

#include <string.h>
#include "wa_peer_i.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_event.h"

static const char *TAG = "wa_peer";

static wa_peer_rec_t s_peers[WA_MAX_PEERS];
static uint32_t s_seen_tick = 0;    /* upsert counter for oldest-first eviction */

/* Pool mutations happen on the Wi-Fi event task; app tasks only read records
 * or free them through the stop paths. A single spinlock keeps slot
 * alloc/free consistent between the two. */
static portMUX_TYPE s_pool_lock = portMUX_INITIALIZER_UNLOCKED;

void wa_peer_lock(void)
{
    portENTER_CRITICAL(&s_pool_lock);
}

void wa_peer_unlock(void)
{
    portEXIT_CRITICAL(&s_pool_lock);
}

wa_peer_handle_t wa_peer_handle(const wa_peer_rec_t *rec)
{
    if (rec == NULL || !rec->in_use) {
        return WA_PEER_NONE;
    }
    uint32_t slot = (uint32_t)(rec - s_peers);
    return ((rec->gen & WA_HANDLE_GEN_MASK) << 8) | (slot + 1);
}

wa_peer_rec_t *wa_peer_lookup(wa_peer_handle_t handle)
{
    uint32_t slot = (handle & 0xFF);
    uint32_t gen = handle >> 8;
    if (slot == 0 || slot > WA_MAX_PEERS) {
        return NULL;
    }
    wa_peer_rec_t *rec = &s_peers[slot - 1];
    if (!rec->in_use || (rec->gen & WA_HANDLE_GEN_MASK) != gen) {
        return NULL;    /* freed, or slot reused for a newer peer */
    }
    return rec;
}

/* Every lookup must skip records with in_use == false. Keeping the loop in
 * this one function means no individual lookup can forget that check. */
typedef bool (*pool_pred_t)(const wa_peer_rec_t *rec, const void *key);

static wa_peer_rec_t *pool_find(pool_pred_t pred, const void *key)
{
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (s_peers[i].in_use && pred(&s_peers[i], key)) {
            return &s_peers[i];
        }
    }
    return NULL;
}

struct pool_key {
    uint8_t id;                 /* own_svc_id or ndp_id, per predicate */
    const uint8_t *nmi;
};

static bool match_svc_nmi(const wa_peer_rec_t *rec, const void *key)
{
    const struct pool_key *k = key;
    return rec->own_svc_id == k->id && memcmp(rec->nmi, k->nmi, ETH_ALEN) == 0;
}

static bool match_ndp_nmi(const wa_peer_rec_t *rec, const void *key)
{
    const struct pool_key *k = key;
    return rec->ndp_id == k->id && memcmp(rec->nmi, k->nmi, ETH_ALEN) == 0;
}

static bool match_pending_nmi(const wa_peer_rec_t *rec, const void *key)
{
    return rec->connect_pending && memcmp(rec->nmi, key, ETH_ALEN) == 0;
}

wa_peer_rec_t *wa_peer_find(uint8_t own_svc_id, const uint8_t nmi[ETH_ALEN])
{
    if (nmi == NULL) {
        return NULL;
    }
    struct pool_key key = { .id = own_svc_id, .nmi = nmi };
    return pool_find(match_svc_nmi, &key);
}

wa_peer_rec_t *wa_peer_find_by_ndp(uint8_t ndp_id, const uint8_t nmi[ETH_ALEN])
{
    if (ndp_id == 0 || nmi == NULL) {
        return NULL;
    }
    struct pool_key key = { .id = ndp_id, .nmi = nmi };
    return pool_find(match_ndp_nmi, &key);
}

wa_peer_rec_t *wa_peer_find_pending_by_nmi(const uint8_t nmi[ETH_ALEN])
{
    if (nmi == NULL) {
        return NULL;
    }
    return pool_find(match_pending_nmi, nmi);
}

/* Caller holds s_pool_lock. Returns a slot with in_use == false if one
 * exists; otherwise evicts the least recently seen (lowest last_seen) peer
 * that has no datapath and no pairing in flight. Returns NULL when every
 * slot is busy. *evicted_out is set to the evicted peer's (now stale) handle
 * so the caller can post WA_EVENT_PEER_LOST outside the critical section. */
static wa_peer_rec_t *pool_alloc_locked(wa_peer_handle_t *evicted_out)
{
    *evicted_out = WA_PEER_NONE;
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (!s_peers[i].in_use) {
            return &s_peers[i];
        }
    }

    wa_peer_rec_t *oldest = NULL;
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        wa_peer_rec_t *rec = &s_peers[i];
        bool busy = rec->connected || rec->ndp_id != 0 || rec->connect_pending;
#if WA_PAIRING_SUPPORTED
        busy = busy || (rec->pairing_state != WA_PAIR_IDLE &&
                        rec->pairing_state != WA_PAIR_DONE);
#endif
        if (busy) {
            continue;
        }
        if (oldest == NULL || (int32_t)(rec->last_seen - oldest->last_seen) < 0) {
            oldest = rec;
        }
    }
    if (oldest != NULL) {
        *evicted_out = wa_peer_handle(oldest);
        oldest->in_use = false;
    }
    return oldest;
}

wa_peer_rec_t *wa_peer_upsert(uint8_t own_svc_id, const uint8_t nmi[ETH_ALEN])
{
    if (nmi == NULL) {
        return NULL;
    }

    wa_peer_handle_t evicted = WA_PEER_NONE;
    portENTER_CRITICAL(&s_pool_lock);
    wa_peer_rec_t *rec = wa_peer_find(own_svc_id, nmi);
    if (rec != NULL) {
        rec->last_seen = ++s_seen_tick;
        portEXIT_CRITICAL(&s_pool_lock);
        return rec;
    }

    rec = pool_alloc_locked(&evicted);
    if (rec == NULL) {
        portEXIT_CRITICAL(&s_pool_lock);
        ESP_LOGE(TAG, "Peer pool exhausted (%d peers, all busy)", WA_MAX_PEERS);
        return NULL;
    }

    /* Wipe the slot for its new occupant, but keep what must outlive any
     * single peer: the generation counter (stale-handle detection) and the
     * connect semaphore (a waiter may still be blocked on it). */
    uint32_t gen = rec->gen + 1;
    SemaphoreHandle_t sem = rec->connect_sem;
    memset(rec, 0, sizeof(*rec));
    rec->gen = gen;
    rec->connect_sem = sem;
    rec->connect_status = -1;
    rec->in_use = true;
    rec->last_seen = ++s_seen_tick;
    rec->own_svc_id = own_svc_id;
    memcpy(rec->nmi, nmi, ETH_ALEN);
    portEXIT_CRITICAL(&s_pool_lock);

    if (evicted != WA_PEER_NONE) {
        ESP_LOGW(TAG, "Peer pool full: evicted oldest idle peer (handle 0x%08lx)",
                 (unsigned long)evicted);
        wa_event_peer_lost_t lost = { .peer = evicted };
        wa_post_event(WA_EVENT_PEER_LOST, &lost, sizeof(lost));
    }

    ESP_LOGD(TAG, "New peer record "MACSTR" (handle 0x%08lx)",
             MAC2STR(nmi), (unsigned long)wa_peer_handle(rec));
    return rec;
}

void wa_peer_fill_info(const wa_peer_rec_t *rec, wa_peer_info_t *out)
{
    memset(out, 0, sizeof(*out));
    strncpy(out->instance_name, rec->instance_name, sizeof(out->instance_name) - 1);
    strncpy(out->service_name, rec->service_name, sizeof(out->service_name) - 1);
    strncpy(out->service_subtype, rec->service_subtype, sizeof(out->service_subtype) - 1);
    out->pairing_info = rec->pairing_info;
    out->already_paired = rec->already_paired;
#if WA_PAIRING_SUPPORTED
    out->paired = (rec->pairing_state == WA_PAIR_DONE);
#endif
    out->connected = rec->connected;
    out->pairing_setup_enabled = rec->pairing_setup_enabled;
    out->caching_enabled = rec->caching_enabled;
    out->selected_method = rec->selected_method;
    out->mode = rec->mode;
    memcpy(out->nmi, rec->nmi, ETH_ALEN);
}

void wa_peer_free(wa_peer_rec_t *rec)
{
    if (rec == NULL || !rec->in_use) {
        return;
    }
    portENTER_CRITICAL(&s_pool_lock);
    rec->in_use = false;
    rec->connect_status = -1;
    portEXIT_CRITICAL(&s_pool_lock);

    /* Fail-fast any connect blocked on this peer (e.g. session stopped while
     * a datapath request was in flight). */
    if (rec->connect_sem != NULL) {
        xSemaphoreGive(rec->connect_sem);
    }
}

bool wa_peer_free_matching(wa_peer_rec_t *rec, wa_peer_handle_t handle)
{
    if (rec == NULL || handle == WA_PEER_NONE) {
        return false;
    }
    portENTER_CRITICAL(&s_pool_lock);
    if (!rec->in_use || wa_peer_handle(rec) != handle) {
        portEXIT_CRITICAL(&s_pool_lock);
        return false;
    }
    rec->in_use = false;
    rec->connect_status = -1;
    portEXIT_CRITICAL(&s_pool_lock);

    if (rec->connect_sem != NULL) {
        xSemaphoreGive(rec->connect_sem);
    }
    return true;
}

void wa_peer_pool_reset(void)
{
    portENTER_CRITICAL(&s_pool_lock);
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        uint32_t gen = s_peers[i].gen;
        SemaphoreHandle_t sem = s_peers[i].connect_sem;
        memset(&s_peers[i], 0, sizeof(s_peers[i]));
        s_peers[i].gen = gen;   /* handles from before deinit stay dead after re-init */
        s_peers[i].connect_sem = sem;
    }
    portEXIT_CRITICAL(&s_pool_lock);
}

wa_peer_rec_t *wa_peer_iter(int *idx)
{
    if (idx == NULL) {
        return NULL;
    }
    while (*idx < WA_MAX_PEERS) {
        wa_peer_rec_t *rec = &s_peers[(*idx)++];
        if (rec->in_use) {
            return rec;
        }
    }
    return NULL;
}
