/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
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

static const char *TAG = "wa_peer";

static wa_peer_rec_t s_peers[WA_MAX_PEERS];
static uint32_t s_seen_tick = 0;    /* upsert counter for oldest-first eviction */

/* Pool mutations happen on the Wi-Fi event task; app tasks only read records
 * or free them through the stop paths. A single spinlock keeps slot
 * alloc/free consistent between the two. */
static portMUX_TYPE s_pool_lock = portMUX_INITIALIZER_UNLOCKED;

wa_peer_handle_t wa_peer_handle(const wa_peer_rec_t *rec)
{
    if (rec == NULL || !rec->in_use) {
        return WA_PEER_NONE;
    }
    uint32_t slot = (uint32_t)(rec - s_peers);
    return (rec->gen << 8) | (slot + 1);
}

wa_peer_rec_t *wa_peer_lookup(wa_peer_handle_t handle)
{
    uint32_t slot = (handle & 0xFF);
    uint32_t gen = handle >> 8;
    if (slot == 0 || slot > WA_MAX_PEERS) {
        return NULL;
    }
    wa_peer_rec_t *rec = &s_peers[slot - 1];
    if (!rec->in_use || rec->gen != gen) {
        return NULL;    /* freed, or slot reused for a newer peer */
    }
    return rec;
}

wa_peer_rec_t *wa_peer_find_by_nmi(const uint8_t nmi[ETH_ALEN])
{
    if (nmi == NULL) {
        return NULL;
    }
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (s_peers[i].in_use && memcmp(s_peers[i].nmi, nmi, ETH_ALEN) == 0) {
            return &s_peers[i];
        }
    }
    return NULL;
}

/* Caller holds s_pool_lock. Free slot, else evict the oldest peer with no
 * datapath and no pairing in flight. Returns NULL when nothing is
 * reclaimable. */
static wa_peer_rec_t *pool_alloc_locked(void)
{
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (!s_peers[i].in_use) {
            return &s_peers[i];
        }
    }

    wa_peer_rec_t *oldest = NULL;
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        wa_peer_rec_t *rec = &s_peers[i];
        bool busy = rec->connected || rec->ndp_id != 0;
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
        oldest->in_use = false;
    }
    return oldest;
}

wa_peer_rec_t *wa_peer_upsert_by_nmi(const uint8_t nmi[ETH_ALEN])
{
    if (nmi == NULL) {
        return NULL;
    }

    portENTER_CRITICAL(&s_pool_lock);
    wa_peer_rec_t *rec = wa_peer_find_by_nmi(nmi);
    if (rec != NULL) {
        rec->last_seen = ++s_seen_tick;
        portEXIT_CRITICAL(&s_pool_lock);
        return rec;
    }

    rec = pool_alloc_locked();
    if (rec == NULL) {
        portEXIT_CRITICAL(&s_pool_lock);
        ESP_LOGE(TAG, "Peer pool exhausted (%d peers, all busy)", WA_MAX_PEERS);
        return NULL;
    }

    /* Slot-lifetime state survives the reset */
    uint32_t gen = rec->gen + 1;
    SemaphoreHandle_t sem = rec->connect_sem;
    memset(rec, 0, sizeof(*rec));
    rec->gen = gen;
    rec->connect_sem = sem;
    rec->connect_status = -1;
    rec->in_use = true;
    rec->last_seen = ++s_seen_tick;
    memcpy(rec->nmi, nmi, ETH_ALEN);
    portEXIT_CRITICAL(&s_pool_lock);

    ESP_LOGD(TAG, "New peer record "MACSTR" (handle 0x%08lx)",
             MAC2STR(nmi), (unsigned long)wa_peer_handle(rec));
    return rec;
}

void wa_peer_fill_info(const wa_peer_rec_t *rec, wa_peer_info_t *out)
{
    memset(out, 0, sizeof(*out));
    strncpy(out->instance_name, rec->instance_name, sizeof(out->instance_name) - 1);
    strncpy(out->service_name, rec->service_name, sizeof(out->service_name) - 1);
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
