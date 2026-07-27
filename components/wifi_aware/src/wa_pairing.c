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

/* Find the single peer whose pairing exchange is in the given role+state.
 * The legacy public API carries no peer argument, so these calls are
 * unambiguous only while one exchange per role is pending; with several,
 * the caller must identify the peer (handle-based API). */
static wa_peer_rec_t *find_sole_pending_peer(uint8_t role, wa_pairing_state_t state)
{
    wa_peer_rec_t *found = NULL;
    int it = 0;
    for (wa_peer_rec_t *rec = wa_peer_iter(&it); rec != NULL; rec = wa_peer_iter(&it)) {
        if (rec->pairing_role != role || rec->pairing_state != state) {
            continue;
        }
        if (found != NULL) {
            ESP_LOGE(TAG, "Multiple peers with pending pairing; identify the peer explicitly");
            return NULL;
        }
        found = rec;
    }
    return found;
}

esp_err_t wifi_aware_bootstrap_response(const char *instance_name, bool accept)
{
    /* Resolve the peer awaiting our response: by name when given, else the
     * sole pending responder-side exchange. */
    wa_peer_rec_t *peer = NULL;
    if (instance_name != NULL && instance_name[0] != '\0') {
        peer = wa_peer_find_by_name(instance_name);
    }
    if (peer == NULL) {
        peer = find_sole_pending_peer(NAN_PAIRING_ROLE_RESPONDER, WA_PAIR_BOOTSTRAP_RCVD);
    }
    if (peer == NULL || peer->pairing_state != WA_PAIR_BOOTSTRAP_RCVD) {
        ESP_LOGE(TAG, "No pending bootstrap indication to respond to");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Sending bootstrap response: %s", accept ? "ACCEPT" : "REJECT");

    /* Responder (publisher) echoes PIN_CODE_DISPLAY as matched method
     * when initiator selected PIN_CODE_KEYPAD */
    wifi_nan_pairing_bootstrapping_resp_t resp = {0};
    resp.inst_id = peer->own_svc_id;
    resp.peer_inst_id = peer->peer_svc_id;
    memcpy(resp.peer_mac, peer->nmi, ETH_ALEN);
    resp.status = accept ? WIFI_NAN_PAIRING_STATUS_ACCEPTED
                         : WIFI_NAN_PAIRING_STATUS_REJECTED;
    if (accept) {
        resp.matched_method = WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY;
    }

    esp_err_t ret = esp_wifi_nan_bootstrap_response(&resp);
    if (!accept && ret == ESP_OK) {
        peer->pairing_state = WA_PAIR_IDLE;
    }
    return ret;
}

static esp_err_t wa_start_nan_pairing(wa_peer_rec_t *peer, uint8_t role, union pairing_cred_t *cred)
{
    bool pairing_verification = peer->pub.already_paired;

    ESP_LOGI(TAG, "Starting NAN pairing as %s (pincode=%06lu, verify=%d)",
             role == NAN_PAIRING_ROLE_INITIATOR ? "INITIATOR" : "RESPONDER",
             (unsigned long)cred->pincode, pairing_verification);

    wifi_nan_pairing_config_t cfg = {0};
    cfg.peer_svc_id = peer->peer_svc_id;
    memcpy(cfg.peer_nmi, peer->nmi, ETH_ALEN);
    cfg.self_role = role;
    cfg.pairing_verification = pairing_verification ? 1 : 0;
    cfg.cred.pincode = cred->pincode;

    esp_err_t ret = esp_wifi_nan_pairing_start(&cfg);
    peer->pairing_state = (ret == ESP_OK) ? WA_PAIR_IN_PROGRESS : WA_PAIR_IDLE;
    return ret;
}

esp_err_t wifi_aware_bootstrap_request(const char *device_name, wa_bootstrap_method_t method)
{
    if (!device_name) {
        ESP_LOGE(TAG, "device_name must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    /* Resolve by instance name or pairingName */
    wa_peer_rec_t *peer = wa_peer_find_by_name(device_name);
    if (!peer) {
        ESP_LOGE(TAG, "Device '%s' not found in discovery records", device_name);
        return ESP_ERR_NOT_FOUND;
    }

    if (peer->pairing_state == WA_PAIR_IN_PROGRESS) {
        ESP_LOGE(TAG, "Pairing with this peer already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    /* The bootstrap event only carries service ids, so seed them from the
     * discovery record now (initiator: our subscribe id, peer's publish id). */
    peer->pairing_role = NAN_PAIRING_ROLE_INITIATOR;
    peer->own_svc_id = peer->subscribe_id;
    peer->peer_svc_id = peer->publish_id;

    if (peer->pub.already_paired) {
        ESP_LOGI(TAG, "Peer '%s' already paired — PASN verify will be used (skip bootstrap)",
                 device_name);
        peer->pending_method = 0;
        peer->pairing_state = WA_PAIR_BOOTSTRAP_SENT;   /* ready for pairing_start */
        return ESP_OK;
    }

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

    ESP_LOGI(TAG, "Sending bootstrap request: device=%s, pub_id=%u, method=0x%x",
             device_name, peer->publish_id, selected_method);

    peer->pending_method = selected_method;

    wifi_nan_pairing_bootstrap_req_t req = {0};
    req.inst_id = peer->subscribe_id;
    req.peer_inst_id = peer->publish_id;
    memcpy(req.peer_mac, peer->nmi, ETH_ALEN);
    req.selected_method = selected_method;
    req.status = WIFI_NAN_PAIRING_STATUS_ACCEPTED;

    esp_err_t ret = esp_wifi_nan_bootstrap_request(&req);
    peer->pairing_state = (ret == ESP_OK) ? WA_PAIR_BOOTSTRAP_SENT : WA_PAIR_IDLE;
    return ret;
}

esp_err_t wifi_aware_set_credentials(union pairing_cred_t *cred)
{
    if (!cred) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    wa_peer_rec_t *peer = find_sole_pending_peer(NAN_PAIRING_ROLE_RESPONDER,
                                                 WA_PAIR_BOOTSTRAP_RCVD);
    if (peer == NULL) {
        ESP_LOGE(TAG, "No pending bootstrap context for responder credentials");
        return ESP_ERR_INVALID_STATE;
    }

    return wa_start_nan_pairing(peer, NAN_PAIRING_ROLE_RESPONDER, cred);
}

esp_err_t wifi_aware_pairing_start(union pairing_cred_t *cred)
{
    if (!cred) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    wa_peer_rec_t *peer = find_sole_pending_peer(NAN_PAIRING_ROLE_INITIATOR,
                                                 WA_PAIR_BOOTSTRAP_SENT);
    if (peer == NULL) {
        ESP_LOGE(TAG, "No pending bootstrap context for initiator pairing");
        return ESP_ERR_INVALID_STATE;
    }

    return wa_start_nan_pairing(peer, NAN_PAIRING_ROLE_INITIATOR, cred);
}

ESP_EVENT_DEFINE_BASE(WA_EVENT);

static void wa_post_bootstrap_complete_event(const wifi_nan_bootstrap_event_t *evt)
{
    wa_event_bootstrap_complete_t out = {0};

    out.status = evt->status;
    out.reason_code = evt->reason_code;
    memcpy(out.peer_nmi, evt->peer_nmi, ETH_ALEN);
    out.bootstrap_method = evt->methods;
    out.ssi_len = 0;

    esp_event_post(WA_EVENT, WA_EVENT_BOOTSTRAP_COMPLETED, &out, sizeof(out), portMAX_DELAY);
}

static void wa_bootstrap_cb(const wifi_nan_bootstrap_event_t *evt)
{
    if (evt == NULL) {
        return;
    }

    if (evt->type == WIFI_NAN_NPBA_TYPE_REQUEST) {
        /* Responder side: track the exchange on a peer record (created here if
         * this publisher never saw the peer before). */
        wa_peer_rec_t *peer = wa_peer_upsert_by_nmi(evt->peer_nmi);
        if (peer == NULL) {
            ESP_LOGE(TAG, "No peer slot for bootstrap request from "MACSTR,
                     MAC2STR(evt->peer_nmi));
            return;
        }
        peer->pairing_role = NAN_PAIRING_ROLE_RESPONDER;
        peer->pairing_state = WA_PAIR_BOOTSTRAP_RCVD;
        peer->peer_svc_id = evt->peer_svc_id;
        peer->own_svc_id = evt->own_svc_id;
        peer->pending_method = evt->methods;

        wa_event_bootstrap_indication_t ind = {0};
        ind.peer_svc_id = evt->peer_svc_id;
        ind.own_svc_id = evt->own_svc_id;
        memcpy(ind.peer_nmi, evt->peer_nmi, ETH_ALEN);
        ind.selected_method = evt->methods;

        esp_event_post(WA_EVENT, WA_EVENT_BOOTSTRAP_INDICATION, &ind, sizeof(ind), portMAX_DELAY);
        return;
    }

    if (evt->type == WIFI_NAN_NPBA_TYPE_RESPONSE) {
        wa_post_bootstrap_complete_event(evt);
    }
}

/* Component-owned pairing-confirm handler: track per-peer completion.
 * (Apps currently still register for the raw WIFI_EVENT themselves; the
 * unified WA_EVENT for this arrives with the handle-based API.) */
static void wa_pairing_confirm_handler(void *arg, esp_event_base_t event_base,
                                       int32_t event_id, void *event_data)
{
    if (event_data == NULL) {
        return;
    }
    wifi_event_nan_pairing_complete_t *evt = (wifi_event_nan_pairing_complete_t *)event_data;

    wa_peer_rec_t *peer = wa_peer_find_by_nmi(evt->peer_nmi);
    if (peer == NULL) {
        ESP_LOGD(TAG, "Pairing confirm for unknown peer "MACSTR, MAC2STR(evt->peer_nmi));
        return;
    }

    if (evt->status == 0) {
        peer->pairing_state = WA_PAIR_DONE;
        peer->pub.already_paired = true;
        ESP_LOGI(TAG, "Pairing confirmed with "MACSTR, MAC2STR(evt->peer_nmi));
    } else {
        peer->pairing_state = WA_PAIR_IDLE;
        ESP_LOGW(TAG, "Pairing failed with "MACSTR" (status=%u, reason=%u)",
                 MAC2STR(evt->peer_nmi), evt->status, evt->reason_code);
    }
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
