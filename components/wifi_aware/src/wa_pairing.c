/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "wifi_aware.h"
#include "wa_sd_i.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "esp_nan.h"
#include "apps_private/wifi_apps_private.h"

/* This file is compiled only when CONFIG_ESP_WIFI_NAN_PAIRING is enabled
 * (gated in CMakeLists.txt), so no in-file feature guard is needed. */

/* The public header defines its own pairing constants so applications never
 * need the driver's private headers; keep them in lockstep here, where the
 * private header is visible. */
_Static_assert(WA_PAIRING_PIN_MIN == NAN_PAIRING_PINCODE_MIN &&
               WA_PAIRING_PIN_MAX == NAN_PAIRING_PINCODE_MAX,
               "WA_PAIRING_PIN_MIN/MAX must match the driver's PIN range");
_Static_assert((int)WA_PAIRING_STATUS_ACCEPTED == (int)WIFI_NAN_PAIRING_STATUS_ACCEPTED &&
               (int)WA_PAIRING_STATUS_REJECTED == (int)WIFI_NAN_PAIRING_STATUS_REJECTED &&
               (int)WA_PAIRING_STATUS_COMEBACK == (int)WIFI_NAN_PAIRING_STATUS_COMEBACK,
               "wa_pairing_status_t must mirror the driver's status values");

static const char *TAG = "wa_pairing";

wa_bootstrap_method_t wa_select_bootstrap_method(wa_security_mode_t mode,
                                                 uint8_t pairing_setup, uint16_t peer_methods)
{
    bool pairing_wanted = (mode == WA_SEC_PIN_PAIRING ||
                           mode == WA_SEC_BOTH_PWD_PIN_PAIRING);

    if (!pairing_wanted || !pairing_setup || peer_methods == 0) {
        return WA_BOOTSTRAP_NONE;
    }

    /* PIN: peer must advertise PIN_CODE_DISPLAY so we can supply it via keypad. */
    if (peer_methods & WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY) {
        return WA_BOOTSTRAP_PINCODE;
    }

    ESP_LOGW(TAG, "Peer methods 0x%x not compatible with security mode %d",
             peer_methods, mode);
    return WA_BOOTSTRAP_NONE;
}

/* Start the PASN exchange for @p rec. The caller already validated the
 * record, but a concurrent session stop or eviction can free the slot (and
 * hand it to a new peer) at any moment — so this checks @p handle again
 * around the driver call. */
static esp_err_t wa_start_nan_pairing(wa_peer_handle_t handle, wa_peer_rec_t *rec,
                                      uint8_t role, const wa_pairing_cred_t *cred,
                                      bool verify)
{
    ESP_LOGI(TAG, "Starting NAN pairing with "MACSTR" as %s (instance=%s, pairing_name=%s, pincode=%06lu, verify=%d)",
             MAC2STR(rec->nmi),
             role == NAN_PAIRING_ROLE_INITIATOR ? "INITIATOR" : "RESPONDER",
             rec->instance_name[0] ? rec->instance_name : "(none)",
             rec->pairing_info.pairing_name[0] ? rec->pairing_info.pairing_name : "(none)",
             cred != NULL ? (unsigned long)cred->pincode : 0UL, verify);

    wifi_nan_pairing_config_t cfg = {0};

    wa_peer_lock();
    if (wa_peer_lookup(handle) != rec) {
        wa_peer_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    cfg.peer_svc_id = rec->peer_svc_id;
    memcpy(cfg.peer_nmi, rec->nmi, ETH_ALEN);
    /* Set WA_PAIR_IN_PROGRESS before the driver call: the pool's eviction
     * skips records whose pairing state is neither WA_PAIR_IDLE nor
     * WA_PAIR_DONE, so the record survives while the call is in flight.
     * Reverted on failure below. */
    rec->pairing_state = WA_PAIR_IN_PROGRESS;
    wa_peer_unlock();

    cfg.self_role = role;
    cfg.pairing_verification = verify ? 1 : 0;
    if (cred != NULL) {
        cfg.cred.pincode = cred->pincode;
    }

    esp_err_t ret = esp_wifi_nan_pairing_start(&cfg);
    if (ret != ESP_OK) {
        wa_peer_lock();
        if (wa_peer_lookup(handle) == rec) {
            rec->pairing_state = WA_PAIR_IDLE;
        }
        wa_peer_unlock();
    }
    return ret;
}

esp_err_t wifi_aware_pairing_bootstrap_request(wa_peer_handle_t peer, wa_bootstrap_method_t method)
{
    /* Map wa_bootstrap_method_t to NAN bootstrap method bits */
    uint16_t selected_method;
    switch (method) {
    case WA_BOOTSTRAP_PINCODE:
        selected_method = WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD;
        break;
    default:
        ESP_LOGE(TAG, "Unsupported bootstrap method: %d", method);
        return ESP_ERR_NOT_SUPPORTED;
    }

    wifi_nan_pairing_bootstrap_req_t req = {0};

    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    if (rec->already_paired) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Peer is already paired; use wifi_aware_pairing_verify()");
        return ESP_ERR_INVALID_STATE;
    }
    if (rec->pairing_state != WA_PAIR_IDLE && rec->pairing_state != WA_PAIR_DONE) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Pairing exchange with this peer already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    /* The bootstrap events carry only service ids, so record the peer's now:
     * the initiator's peer is the publisher, so peer_svc_id is its publish
     * id. own_svc_id stays as wa_peer_upsert() set it — it is half of the
     * (own_svc_id, NMI) lookup key. */
    rec->pairing_role = NAN_PAIRING_ROLE_INITIATOR;
    rec->peer_svc_id = rec->publish_id;
    /* WA_PAIR_BOOTSTRAP_SENT set before the request keeps the record safe
     * from eviction during the driver call; reverted to WA_PAIR_IDLE if the
     * request fails. */
    rec->pairing_state = WA_PAIR_BOOTSTRAP_SENT;

    req.inst_id = rec->own_svc_id;
    req.peer_inst_id = rec->publish_id;
    memcpy(req.peer_mac, rec->nmi, ETH_ALEN);
    wa_peer_unlock();

    req.selected_method = selected_method;
    req.status = WIFI_NAN_PAIRING_STATUS_ACCEPTED;

    ESP_LOGI(TAG, "Sending bootstrap request: peer="MACSTR", pub_id=%u, method=0x%x",
             MAC2STR(req.peer_mac), req.peer_inst_id, selected_method);

    esp_err_t ret = esp_wifi_nan_bootstrap_request(&req);
    if (ret != ESP_OK) {
        wa_peer_lock();
        if (wa_peer_lookup(peer) == rec) {
            rec->pairing_state = WA_PAIR_IDLE;
        }
        wa_peer_unlock();
    }
    return ret;
}

esp_err_t wifi_aware_pairing_bootstrap_response(wa_peer_handle_t peer, bool accept)
{
    /* Responder (publisher) echoes PIN_CODE_DISPLAY as matched method
     * when initiator selected PIN_CODE_KEYPAD */
    wifi_nan_pairing_bootstrapping_resp_t resp = {0};

    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    if (rec->pairing_state != WA_PAIR_BOOTSTRAP_RCVD) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "No pending bootstrap indication from this peer");
        return ESP_ERR_INVALID_STATE;
    }
    resp.inst_id = rec->own_svc_id;
    resp.peer_inst_id = rec->peer_svc_id;
    memcpy(resp.peer_mac, rec->nmi, ETH_ALEN);
    wa_peer_unlock();

    ESP_LOGI(TAG, "Sending bootstrap response: %s", accept ? "ACCEPT" : "REJECT");

    resp.status = accept ? WIFI_NAN_PAIRING_STATUS_ACCEPTED
                         : WIFI_NAN_PAIRING_STATUS_REJECTED;
    if (accept) {
        resp.matched_method = WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY;
    }

    esp_err_t ret = esp_wifi_nan_bootstrap_response(&resp);
    if (!accept && ret == ESP_OK) {
        wa_peer_lock();
        if (wa_peer_lookup(peer) == rec) {
            rec->pairing_state = WA_PAIR_IDLE;
        }
        wa_peer_unlock();
    }
    return ret;
}

esp_err_t wifi_aware_pairing_start(wa_peer_handle_t peer, const wa_pairing_cred_t *cred)
{
    if (cred == NULL) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    if (rec->pairing_role != NAN_PAIRING_ROLE_INITIATOR ||
        rec->pairing_state != WA_PAIR_BOOTSTRAP_SENT) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "No completed bootstrap exchange with this peer");
        return ESP_ERR_INVALID_STATE;
    }
    wa_peer_unlock();

    return wa_start_nan_pairing(peer, rec, NAN_PAIRING_ROLE_INITIATOR, cred, false);
}

esp_err_t wifi_aware_pairing_set_credentials(wa_peer_handle_t peer, const wa_pairing_cred_t *cred)
{
    if (cred == NULL) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }
    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    if (rec->pairing_role != NAN_PAIRING_ROLE_RESPONDER ||
        rec->pairing_state != WA_PAIR_BOOTSTRAP_RCVD) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "No pending bootstrap indication from this peer");
        return ESP_ERR_INVALID_STATE;
    }
    bool verify = rec->already_paired;
    wa_peer_unlock();

    return wa_start_nan_pairing(peer, rec, NAN_PAIRING_ROLE_RESPONDER, cred, verify);
}

esp_err_t wifi_aware_pairing_verify(wa_peer_handle_t peer)
{
    wa_peer_lock();
    wa_peer_rec_t *rec = wa_peer_lookup(peer);
    if (rec == NULL) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Unknown peer handle 0x%08lx", (unsigned long)peer);
        return ESP_ERR_NOT_FOUND;
    }
    if (!rec->already_paired) {
        wa_peer_unlock();
        ESP_LOGE(TAG, "Peer is not already paired; run the bootstrap + pairing flow");
        return ESP_ERR_INVALID_STATE;
    }
    if (rec->pairing_state != WA_PAIR_IDLE && rec->pairing_state != WA_PAIR_DONE) {
        /* Covers a running PASN exchange and an in-flight bootstrap
         * (request sent or indication received): starting a verify now
         * would overwrite that exchange's role and peer_svc_id. */
        wa_peer_unlock();
        ESP_LOGE(TAG, "Bootstrap or pairing exchange with this peer already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    /* Verification uses the cached NPK: no bootstrap exchange, no
     * credential. Set the same fields the bootstrap-request path sets — we
     * initiate, the peer is the publisher, so peer_svc_id is its publish
     * id. */
    rec->pairing_role = NAN_PAIRING_ROLE_INITIATOR;
    rec->peer_svc_id = rec->publish_id;
    wa_peer_unlock();

    wa_pairing_cred_t cred = {0};
    return wa_start_nan_pairing(peer, rec, NAN_PAIRING_ROLE_INITIATOR, &cred, true);
}

static void wa_bootstrap_cb(const wifi_nan_bootstrap_event_t *evt)
{
    if (evt == NULL) {
        return;
    }

    if (evt->type == WIFI_NAN_NPBA_TYPE_REQUEST) {
        /* wa_sd_advertise_pairable() is false when the matched publish
         * session was not advertised with a pairing security mode. The Apple
         * Wi-Fi Aware guidelines say such a publisher must not accept new
         * pairing, so reject here without notifying the application. */
        if (!wa_sd_advertise_pairable(evt->own_svc_id)) {
            ESP_LOGW(TAG, "Rejecting bootstrap request from "MACSTR": pairing window closed",
                     MAC2STR(evt->peer_nmi));
            wifi_nan_pairing_bootstrapping_resp_t resp = {0};
            resp.inst_id = evt->own_svc_id;
            resp.peer_inst_id = evt->peer_svc_id;
            memcpy(resp.peer_mac, evt->peer_nmi, ETH_ALEN);
            resp.status = WIFI_NAN_PAIRING_STATUS_REJECTED;
            esp_wifi_nan_bootstrap_response(&resp);
            return;
        }

        /* Responder side: track the exchange on a peer record (created here if
         * this publisher never saw the peer before). */
        wa_peer_rec_t *rec = wa_peer_upsert(evt->own_svc_id, evt->peer_nmi);
        if (rec == NULL) {
            ESP_LOGE(TAG, "No peer slot for bootstrap request from "MACSTR", rejecting",
                     MAC2STR(evt->peer_nmi));
            wifi_nan_pairing_bootstrapping_resp_t resp = {0};
            resp.inst_id = evt->own_svc_id;
            resp.peer_inst_id = evt->peer_svc_id;
            memcpy(resp.peer_mac, evt->peer_nmi, ETH_ALEN);
            resp.status = WIFI_NAN_PAIRING_STATUS_REJECTED;
            esp_wifi_nan_bootstrap_response(&resp);
            return;
        }
        wa_peer_lock();
        rec->pairing_role = NAN_PAIRING_ROLE_RESPONDER;
        rec->pairing_state = WA_PAIR_BOOTSTRAP_RCVD;
        rec->peer_svc_id = evt->peer_svc_id;
        wa_peer_unlock();

        wa_event_bootstrap_indication_t ind = {0};
        ind.peer = wa_peer_handle(rec);
        ind.method = (evt->methods & WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD)
                         ? WA_BOOTSTRAP_PINCODE : WA_BOOTSTRAP_NONE;

        wa_post_event(WA_EVENT_BOOTSTRAP_INDICATION, &ind, sizeof(ind));
        return;
    }

    if (evt->type == WIFI_NAN_NPBA_TYPE_RESPONSE) {
        /* Initiator side: bootstrap exchange finished. */
        wa_peer_rec_t *rec = wa_peer_find(evt->own_svc_id, evt->peer_nmi);
        if (rec == NULL && evt->status == WIFI_NAN_PAIRING_STATUS_ACCEPTED) {
            /* No record found: eviction spares records in
             * WA_PAIR_BOOTSTRAP_SENT, but a session stop frees them
             * regardless of pairing state, so the record can be gone by the
             * time the response arrives. Recreate it so the event carries a
             * handle the app can pass to wifi_aware_pairing_start(). */
            rec = wa_peer_upsert(evt->own_svc_id, evt->peer_nmi);
            if (rec != NULL) {
                wa_peer_lock();
                rec->pairing_role = NAN_PAIRING_ROLE_INITIATOR;
                rec->pairing_state = WA_PAIR_BOOTSTRAP_SENT;
                rec->peer_svc_id = evt->peer_svc_id;
                /* Initiator side: the peer is the publisher, so its instance
                 * id doubles as the publish id the NDP request is built from. */
                rec->publish_id = evt->peer_svc_id;
                rec->subscribe_id = evt->own_svc_id;
                wa_peer_unlock();
                ESP_LOGI(TAG, "Re-seeded peer record for completed bootstrap with "MACSTR,
                         MAC2STR(evt->peer_nmi));
            }
        }

        wa_event_bootstrap_complete_t out = {0};
        out.peer = (rec != NULL) ? wa_peer_handle(rec) : WA_PEER_NONE;
        out.status = (wa_pairing_status_t)evt->status;
        out.reason_code = evt->reason_code;
        /* The response carries the responder's matched method (display side) */
        out.method = (evt->methods & (WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD |
                                      WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY))
                         ? WA_BOOTSTRAP_PINCODE : WA_BOOTSTRAP_NONE;

        if (rec != NULL && evt->status != WIFI_NAN_PAIRING_STATUS_ACCEPTED) {
            wa_peer_lock();
            rec->pairing_state = WA_PAIR_IDLE;
            wa_peer_unlock();
        }

        wa_post_event(WA_EVENT_BOOTSTRAP_COMPLETED, &out, sizeof(out));
    }
}

/* Component-owned pairing-confirm handler: track per-peer completion and
 * re-post as WA_EVENT_PAIRING_CONFIRMED with the peer handle. */
static void wa_pairing_confirm_handler(void *arg, esp_event_base_t event_base,
                                       int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }
    wifi_event_nan_pairing_complete_t *evt = (wifi_event_nan_pairing_complete_t *)event_data;

    /* The confirm event only tells us which device, not which service, and
     * pairing is a device-level exchange. If some record for this device has
     * a pairing exchange in flight, the confirm belongs to it. If none does,
     * this is the driver's automatic responder-side verification: on success,
     * credit a record the driver recognized via NIRA; on failure, touch
     * nothing — a record that took part in no exchange must not be reset. */
    wa_peer_handle_t handle = WA_PEER_NONE;
    wa_peer_lock();
    wa_peer_rec_t *rec = NULL;
    wa_peer_rec_t *recognized = NULL;
    int it = 0;
    for (wa_peer_rec_t *r = wa_peer_iter(&it); r != NULL; r = wa_peer_iter(&it)) {
        if (memcmp(r->nmi, evt->peer_nmi, ETH_ALEN) != 0) {
            continue;
        }
        if (r->pairing_state != WA_PAIR_IDLE && r->pairing_state != WA_PAIR_DONE) {
            rec = r;
            break;
        }
        if (recognized == NULL && r->already_paired) {
            recognized = r;
        }
    }
    if (rec == NULL && evt->status == 0) {
        rec = recognized;
    }
    if (rec != NULL) {
        if (evt->status == 0) {
            rec->pairing_state = WA_PAIR_DONE;
            rec->already_paired = true;
        } else {
            rec->pairing_state = WA_PAIR_IDLE;
        }
        handle = wa_peer_handle(rec);
    }
    wa_peer_unlock();

    if (handle == WA_PEER_NONE) {
        if (evt->status != 0) {
            ESP_LOGD(TAG, "Pairing failure for unknown peer "MACSTR", ignoring",
                     MAC2STR(evt->peer_nmi));
            return;
        }
        /* Responder-side PASN verification is handled entirely inside the
         * driver (Auth1 + NIRA against the cached NPK) with no bootstrap or
         * app call first, so a returning peer may have no record yet. Seed
         * one so the application still gets a usable handle. */
        rec = wa_peer_upsert(0, evt->peer_nmi);
        if (rec == NULL) {
            ESP_LOGE(TAG, "No peer slot for pairing confirm from "MACSTR,
                     MAC2STR(evt->peer_nmi));
            return;
        }
        wa_peer_lock();
        if (rec->in_use && memcmp(rec->nmi, evt->peer_nmi, ETH_ALEN) == 0) {
            rec->pairing_state = WA_PAIR_DONE;
            rec->already_paired = true;
            handle = wa_peer_handle(rec);
        }
        wa_peer_unlock();
        if (handle == WA_PEER_NONE) {
            return;
        }
        ESP_LOGI(TAG, "Seeded peer record for driver-verified peer "MACSTR,
                 MAC2STR(evt->peer_nmi));
    }

    if (evt->status == 0) {
        ESP_LOGI(TAG, "Pairing confirmed with "MACSTR, MAC2STR(evt->peer_nmi));
    } else {
        ESP_LOGW(TAG, "Pairing failed with "MACSTR" (status=%u, reason=%u)",
                 MAC2STR(evt->peer_nmi), evt->status, evt->reason_code);
    }

    wa_event_pairing_confirmed_t out = {0};
    out.peer = handle;
    out.status = evt->status;
    out.reason_code = evt->reason_code;
    wa_post_event(WA_EVENT_PAIRING_CONFIRMED, &out, sizeof(out));
}

void wa_pairing_register_nan_callbacks(void)
{
    ESP_ERROR_CHECK(esp_nan_app_set_bootstrap_cb(wa_bootstrap_cb));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_NAN_PAIRING_CONFIRM,
                                               &wa_pairing_confirm_handler, NULL));
}

void wa_pairing_unregister_nan_callbacks(void)
{
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_NAN_PAIRING_CONFIRM,
                                 &wa_pairing_confirm_handler);
    esp_nan_app_set_bootstrap_cb(NULL);
}
