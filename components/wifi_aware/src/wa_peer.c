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

/* Head of the newest-first chain of public bridge views (wa_peer_rec_t::pub).
 * The legacy discovery callback receives this chain; it is relinked on every
 * insert/free so the ->next / ->prev walk always covers exactly the in-use
 * records. */
static wa_matched_peer_t *s_pub_head = NULL;

/* Pool mutations happen on the Wi-Fi event task; app tasks only read records
 * or free them through the stop paths. A single spinlock keeps slot
 * alloc/free and chain relinking consistent between the two. */
static portMUX_TYPE s_pool_lock = portMUX_INITIALIZER_UNLOCKED;

static inline wa_peer_rec_t *rec_from_pub(wa_matched_peer_t *pub)
{
    return (wa_peer_rec_t *)((char *)pub - offsetof(wa_peer_rec_t, pub));
}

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

static void pub_unlink(wa_peer_rec_t *rec)
{
    wa_matched_peer_t *pub = &rec->pub;
    if (pub->prev != NULL) {
        pub->prev->next = pub->next;
    } else if (s_pub_head == pub) {
        s_pub_head = pub->next;
    }
    if (pub->next != NULL) {
        pub->next->prev = pub->prev;
    }
    pub->next = NULL;
    pub->prev = NULL;
}

static void pub_push_head(wa_peer_rec_t *rec)
{
    wa_matched_peer_t *pub = &rec->pub;
    pub->prev = NULL;
    pub->next = s_pub_head;
    if (s_pub_head != NULL) {
        s_pub_head->prev = pub;
    }
    s_pub_head = pub;
}

void wa_peer_sync_pub(wa_peer_rec_t *rec)
{
    rec->pub.instance_name = (rec->instance_name[0] != '\0') ? rec->instance_name : NULL;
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

wa_peer_rec_t *wa_peer_find_by_name(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        wa_peer_rec_t *rec = &s_peers[i];
        if (!rec->in_use) {
            continue;
        }
        if (rec->instance_name[0] != '\0' && strcmp(rec->instance_name, name) == 0) {
            return rec;
        }
#if WA_PAIRING_SUPPORTED
        if (rec->pub.pairing_info.pairing_name[0] != '\0' &&
            strcmp(rec->pub.pairing_info.pairing_name, name) == 0) {
            return rec;
        }
#endif
    }

#if WA_PAIRING_SUPPORTED
    /* Rematch stubs carry NMI/ids only; the app may still pass a cached
     * instance name from the first discovery — accept the sole already-paired
     * peer. (Goes away with the name-keyed public API.) */
    wa_peer_rec_t *only = NULL;
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (!s_peers[i].in_use) {
            continue;
        }
        if (only != NULL) {
            return NULL;    /* more than one peer: ambiguous, no fallback */
        }
        only = &s_peers[i];
    }
    if (only != NULL && only->pub.already_paired) {
        ESP_LOGI(TAG, "Resolved '%s' to sole already-paired peer", name);
        return only;
    }
#endif
    return NULL;
}

/* Caller holds s_pool_lock. Free slot, else evict the oldest peer with no
 * datapath and no pairing in flight (chain tail is oldest). Returns NULL when
 * nothing is reclaimable. */
static wa_peer_rec_t *pool_alloc_locked(void)
{
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (!s_peers[i].in_use) {
            return &s_peers[i];
        }
    }

    wa_matched_peer_t *tail = s_pub_head;
    while (tail != NULL && tail->next != NULL) {
        tail = tail->next;
    }
    for (wa_matched_peer_t *p = tail; p != NULL; p = p->prev) {
        wa_peer_rec_t *rec = rec_from_pub(p);
        bool busy = rec->connected || rec->ndp_id != 0;
#if WA_PAIRING_SUPPORTED
        busy = busy || (rec->pairing_state != WA_PAIR_IDLE &&
                        rec->pairing_state != WA_PAIR_DONE);
#endif
        if (!busy) {
            pub_unlink(rec);
            rec->in_use = false;
            return rec;
        }
    }
    return NULL;
}

wa_peer_rec_t *wa_peer_upsert_by_nmi(const uint8_t nmi[ETH_ALEN])
{
    if (nmi == NULL) {
        return NULL;
    }

    portENTER_CRITICAL(&s_pool_lock);
    wa_peer_rec_t *rec = wa_peer_find_by_nmi(nmi);
    if (rec != NULL) {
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
    memcpy(rec->nmi, nmi, ETH_ALEN);
    pub_push_head(rec);
    portEXIT_CRITICAL(&s_pool_lock);

    ESP_LOGD(TAG, "New peer record "MACSTR" (handle 0x%08lx)",
             MAC2STR(nmi), (unsigned long)wa_peer_handle(rec));
    return rec;
}

void wa_peer_free(wa_peer_rec_t *rec)
{
    if (rec == NULL || !rec->in_use) {
        return;
    }
    portENTER_CRITICAL(&s_pool_lock);
    pub_unlink(rec);
    rec->in_use = false;
    rec->connect_status = -1;
    portEXIT_CRITICAL(&s_pool_lock);

    /* Fail-fast any connect blocked on this peer (e.g. service stopped while a
     * datapath request was in flight). */
    if (rec->connect_sem != NULL) {
        xSemaphoreGive(rec->connect_sem);
    }
}

void wa_peer_free_by_subscribe_id(uint8_t subscribe_id)
{
    for (int i = 0; i < WA_MAX_PEERS; i++) {
        if (s_peers[i].in_use && s_peers[i].subscribe_id == subscribe_id) {
            wa_peer_free(&s_peers[i]);
        }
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
    s_pub_head = NULL;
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
