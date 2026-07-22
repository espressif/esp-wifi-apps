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

esp_err_t wifi_aware_bootstrap_response(const char *instance_name, bool accept)
{
    if (!s_pending_pairing.valid ||
        s_pending_pairing.self_role != NAN_PAIRING_ROLE_RESPONDER) {
        ESP_LOGE(TAG, "No pending bootstrap indication to respond to");
        return ESP_ERR_INVALID_STATE;
    }

    /* instance_name is reserved for future multi-service responders; the
     * current cache holds at most one pending indication. */
    (void)instance_name;

    ESP_LOGI(TAG, "Sending bootstrap response: %s", accept ? "ACCEPT" : "REJECT");

    /* Responder (publisher) echoes PIN_CODE_DISPLAY as matched method
     * when initiator selected PIN_CODE_KEYPAD */
    wifi_nan_pairing_bootstrapping_resp_t resp = {0};
    resp.inst_id = s_pending_pairing.own_svc_id;
    resp.peer_inst_id = s_pending_pairing.peer_svc_id;
    memcpy(resp.peer_mac, s_pending_pairing.peer_nmi, 6);
    resp.status = accept ? WIFI_NAN_PAIRING_STATUS_ACCEPTED
                         : WIFI_NAN_PAIRING_STATUS_REJECTED;
    if (accept) {
        resp.matched_method = WIFI_NAN_BOOTSTRAP_PIN_CODE_DISPLAY;
    }

    return esp_wifi_nan_bootstrap_response(&resp);
}

static void wa_seed_pending_pairing_initiator(const wa_peer_record_t *peer, uint16_t selected_method)
{
    s_pending_pairing.valid = true;
    s_pending_pairing.self_role = NAN_PAIRING_ROLE_INITIATOR;
    s_pending_pairing.peer_svc_id = peer->publish_id;
    s_pending_pairing.own_svc_id = peer->subscribe_id;
    memcpy(s_pending_pairing.peer_nmi, peer->nmi_addr, 6);
    s_pending_pairing.selected_method = selected_method;
}

static esp_err_t wa_start_nan_pairing(uint8_t role, union pairing_cred_t *cred)
{
    wa_sd_lock_peers();
    wa_peer_record_t *peer = wa_sd_find_peer_by_nmi(s_pending_pairing.peer_nmi);
    bool pairing_verification = (peer != NULL && peer->already_paired);
    wa_sd_unlock_peers();

    ESP_LOGI(TAG, "Starting NAN pairing as %s (pincode=%06lu, verify=%d)",
             role == NAN_PAIRING_ROLE_INITIATOR ? "INITIATOR" : "RESPONDER",
             (unsigned long)cred->pincode, pairing_verification);

    wifi_nan_pairing_config_t cfg = {0};
    cfg.peer_svc_id = s_pending_pairing.peer_svc_id;
    memcpy(cfg.peer_nmi, s_pending_pairing.peer_nmi, 6);
    cfg.self_role = role;
    cfg.pairing_verification = pairing_verification ? 1 : 0;
    cfg.cred.pincode = cred->pincode;

    esp_err_t ret = esp_wifi_nan_pairing_start(&cfg);

    s_pending_pairing.valid = false;
    return ret;
}

esp_err_t wifi_aware_bootstrap_request(const char *device_name, wa_bootstrap_method_t method)
{
    if (!device_name) {
        ESP_LOGE(TAG, "device_name must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    /* Resolve by instance name or pairingName */
    wa_sd_lock_peers();
    wa_peer_record_t *current = wa_sd_find_peer_by_name(device_name);
    if (!current) {
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Device '%s' not found in discovery records", device_name);
        return ESP_ERR_NOT_FOUND;
    }

#if WA_PAIRING_SUPPORTED
    if (current->already_paired) {
        ESP_LOGI(TAG, "Peer '%s' already paired — seeding PASN verify context (skip bootstrap)",
                 device_name);

        wa_seed_pending_pairing_initiator(current, 0);
        wa_sd_unlock_peers();
        return ESP_OK;
    }
#endif

    /* Map wa_bootstrap_method_t to NAN bootstrap method bits */
    uint16_t selected_method;
    switch (method) {
    case WA_BOOTSTRAP_PINCODE:
        selected_method = WIFI_NAN_BOOTSTRAP_PIN_CODE_KEYPAD;
        break;
    default:
        wa_sd_unlock_peers();
        ESP_LOGE(TAG, "Unsupported bootstrap method: %d", method);
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Sending bootstrap request: device=%s, pub_id=%u, method=0x%x",
             device_name, current->publish_id, selected_method);

    wa_seed_pending_pairing_initiator(current, selected_method);

    wifi_nan_pairing_bootstrap_req_t req = {0};
    req.inst_id = current->subscribe_id;
    req.peer_inst_id = current->publish_id;
    memcpy(req.peer_mac, current->nmi_addr, 6);
    req.selected_method = selected_method;
    req.status = WIFI_NAN_PAIRING_STATUS_ACCEPTED;
    wa_sd_unlock_peers();

    esp_err_t ret = esp_wifi_nan_bootstrap_request(&req);
    if (ret != ESP_OK) {
        s_pending_pairing.valid = false;
    }
    return ret;
}

esp_err_t wifi_aware_set_credentials(union pairing_cred_t *cred)
{
    if (!cred) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_pending_pairing.valid ||
        s_pending_pairing.self_role != NAN_PAIRING_ROLE_RESPONDER) {
        ESP_LOGE(TAG, "No pending bootstrap context for responder credentials");
        return ESP_ERR_INVALID_STATE;
    }

    return wa_start_nan_pairing(NAN_PAIRING_ROLE_RESPONDER, cred);
}

esp_err_t wifi_aware_pairing_start(union pairing_cred_t *cred)
{
    if (!cred) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_pending_pairing.valid ||
        s_pending_pairing.self_role != NAN_PAIRING_ROLE_INITIATOR) {
        ESP_LOGE(TAG, "No pending bootstrap context for initiator pairing");
        return ESP_ERR_INVALID_STATE;
    }

    return wa_start_nan_pairing(NAN_PAIRING_ROLE_INITIATOR, cred);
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
        s_pending_pairing.valid = true;
        s_pending_pairing.self_role = NAN_PAIRING_ROLE_RESPONDER;
        s_pending_pairing.peer_svc_id = evt->peer_svc_id;
        s_pending_pairing.own_svc_id = evt->own_svc_id;
        memcpy(s_pending_pairing.peer_nmi, evt->peer_nmi, ETH_ALEN);
        s_pending_pairing.selected_method = evt->methods;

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

void wa_pairing_register_nan_callbacks(void)
{
    ESP_ERROR_CHECK(esp_nan_app_set_bootstrap_cb(wa_bootstrap_cb));
}

void wa_pairing_unregister_nan_callbacks(void)
{
    esp_nan_app_set_bootstrap_cb(NULL);
    memset(&s_pending_pairing, 0, sizeof(s_pending_pairing));
}
