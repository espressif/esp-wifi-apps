/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "wifi_aware.h"
#include "wa_sd_i.h"
#include "esp_log.h"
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

esp_err_t wifi_aware_bootstrap_request(const char *device_name, wa_bootstrap_method_t method)
{
    if (!device_name) {
        ESP_LOGE(TAG, "device_name must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    /* Resolve by instance name or pairingName */
    wa_peer_record_t *current = wa_sd_find_peer_by_name(device_name);
    if (!current) {
        ESP_LOGE(TAG, "Device '%s' not found in discovery records", device_name);
        return ESP_ERR_NOT_FOUND;
    }

#if WA_PAIRING_SUPPORTED
    if (current->already_paired) {
        ESP_LOGI(TAG, "Peer '%s' already paired — seeding PASN verify context (skip bootstrap)",
                 device_name);

        s_pending_pairing.valid = true;
        s_pending_pairing.self_role = NAN_PAIRING_ROLE_INITIATOR;
        s_pending_pairing.peer_svc_id = current->publish_id;
        s_pending_pairing.own_svc_id = current->subscribe_id;
        memcpy(s_pending_pairing.peer_nmi, current->nmi_addr, 6);
        s_pending_pairing.selected_method = 0;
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
        ESP_LOGE(TAG, "Unsupported bootstrap method: %d", method);
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Sending bootstrap request: device=%s, pub_id=%u, method=0x%x",
             device_name, current->publish_id, selected_method);

    wifi_nan_pairing_bootstrap_req_t req = {0};
    req.inst_id = current->subscribe_id;
    req.peer_inst_id = current->publish_id;
    memcpy(req.peer_mac, current->nmi_addr, 6);
    req.selected_method = selected_method;
    req.status = WIFI_NAN_PAIRING_STATUS_ACCEPTED;

    return esp_wifi_nan_bootstrap_request(&req);
}

esp_err_t wifi_aware_pairing_start(union pairing_cred_t *cred)
{
    if (!cred) {
        ESP_LOGE(TAG, "Credentials must not be NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_pending_pairing.valid) {
        ESP_LOGE(TAG, "No cached bootstrap context to start pairing");
        return ESP_ERR_INVALID_STATE;
    }

#if WA_PAIRING_SUPPORTED
    wa_peer_record_t *peer = wa_sd_find_peer_by_nmi(s_pending_pairing.peer_nmi);
    bool pairing_verification = (peer != NULL && peer->already_paired);

    ESP_LOGI(TAG, "Starting NAN pairing as %s (pincode=%06lu, verify=%d)",
             s_pending_pairing.self_role == NAN_PAIRING_ROLE_INITIATOR ? "INITIATOR" : "RESPONDER",
             (unsigned long)cred->pincode, pairing_verification);
#else
    ESP_LOGI(TAG, "Starting NAN pairing as %s (pincode=%06lu)",
             s_pending_pairing.self_role == NAN_PAIRING_ROLE_INITIATOR ? "INITIATOR" : "RESPONDER",
             (unsigned long)cred->pincode);
#endif

    wifi_nan_pairing_config_t cfg = {0};
    cfg.peer_svc_id = s_pending_pairing.peer_svc_id;
    memcpy(cfg.peer_nmi, s_pending_pairing.peer_nmi, 6);
    cfg.self_role = s_pending_pairing.self_role;
#if WA_PAIRING_SUPPORTED
    cfg.pairing_verification = pairing_verification ? 1 : 0;
#endif
    cfg.cred.pincode = cred->pincode;

    esp_err_t ret = esp_wifi_nan_pairing_start(&cfg);

    /* One-shot: clear context regardless of outcome so a stale entry can't
     * be reused by a later call. */
    s_pending_pairing.valid = false;

    return ret;
}
