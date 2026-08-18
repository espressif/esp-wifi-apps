/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal header for Wi-Fi Aware (wa_init.c and wa_sd.c).
 * Shared state and wa_sd_* helpers.
 * Not for use by application code.
 */

#pragma once

#include "wifi_aware.h"
#include "esp_nan.h"
#include "apps_private/wifi_apps_private.h"
#include "esp_netif_types.h"
#include "lwip/inet.h"
#include "wa_peer_i.h"

/* The oldest supported major is v5.3. */
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 3, 0)
#error "wifi_aware supports ESP-IDF v5.3.4 and newer (v5.2 and older are not supported)"
#endif

/* The whole discovery mechanism rides on the driver's extended-SSI support
 * (ssi/ssi_len in the publish/subscribe configs and the match/receive/NDP
 * events). It was backported to the maintained v5.x release branches
 * (v5.3.4, v5.4.2; v5.5+ always has it) and this macro arrived with it, so
 * detect the feature instead of comparing patch versions. */
#ifndef ESP_WIFI_MAX_SVC_SSI_LEN
#error "wifi_aware requires the NAN extended-SSI driver support (ESP-IDF v5.3.4+, v5.4.2+, or any v5.5/v6.x release)"
#endif

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

/* Shared state (defined in wa_init.c, used in wa_sd.c) */
extern esp_netif_t *s_nan_netif;

/* Component-wide peer-platform compatibility (Kconfig choice) */
#ifdef CONFIG_WIFI_AWARE_COMPATIBILITY_ANDROID
#define WA_ANDROID_COMPATIBILITY 1
#else
#define WA_ANDROID_COMPATIBILITY 0
#endif

/* Called from wifi_aware_init() after NAN is started */
void wa_sd_register_nan_handlers(void);

/* Called from wifi_aware_deinit() before NAN is stopped */
void wa_sd_unregister_nan_handlers(void);

/* Called from wifi_aware_deinit() to free records and clear state in wa_sd */
void wa_sd_cleanup_resources(void);

/* The mutex serialising the session APIs (advertise/discover/stop), exported
 * so wifi_aware_deinit() can hold it across teardown — otherwise a deinit
 * could wipe session state while another task is inside wa_service_stop(). */
void wa_sd_api_lock(void);
void wa_sd_api_unlock(void);

#if WA_PAIRING_SUPPORTED
void wa_pairing_register_nan_callbacks(void);
void wa_pairing_unregister_nan_callbacks(void);

/* True when the advertise session owning own_svc_id was published with a
 * pairing security mode (it accepts new pairing). Ids that resolve no
 * advertise session return true: subscriber-side exchanges have no publish
 * session to check and must never be blocked. Defined in wa_sd.c. */
bool wa_sd_advertise_pairable(uint8_t own_svc_id);

/**
 * @brief Pick a pairing bootstrap method compatible with our security config
 *
 * Defined in wa_pairing.c (pairing-only). Checks the peer's advertised
 * bootstrapping methods bitmap (from the svc_match event) against our security
 * mode. We act as the keypad / initiator, so the peer must advertise the
 * matching "display" side.
 *
 * @param mode          Our security mode for this service
 * @param pairing_setup Whether the peer advertised pairing setup
 * @param peer_methods  Peer's advertised bootstrapping methods bitmap
 * @return WA_BOOTSTRAP_* value to use, or WA_BOOTSTRAP_NONE if none compatible
 */
wa_bootstrap_method_t wa_select_bootstrap_method(wa_security_mode_t mode,
                                                 uint8_t pairing_setup, uint16_t peer_methods);
#endif

/* Peer records live in the fixed pool declared in wa_peer_i.h (wa_peer_rec_t,
 * wa_peer_upsert / wa_peer_find_* / wa_peer_free_*). */
