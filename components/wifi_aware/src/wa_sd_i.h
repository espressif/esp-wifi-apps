/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal header for Wi-Fi Aware (wa_init.c and wa_sd.c).
 * Shared state and wa_sd_* helpers; wa_peer_record_t for discovery.
 * Not for use by application code.
 */

#pragma once

#include "wifi_aware.h"
#include "esp_nan.h"
#include "apps_private/wifi_apps_private.h"
#include "esp_netif_types.h"
#include "lwip/inet.h"

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

/* Shared state (defined in wa_init.c, used in wa_sd.c) */
extern esp_netif_t *s_nan_netif;
extern const char *s_config_hostname;

/* Component-wide peer-platform compatibility (Kconfig choice) */
#ifdef CONFIG_WIFI_AWARE_COMPAT_ANDROID
#define WA_ANDROID_COMPAT 1
#else
#define WA_ANDROID_COMPAT 0
#endif

/* Serialize access to the peer-record list (app APIs vs Wi-Fi event handlers).
 * Do not call blocking Wi-Fi APIs while holding this lock. */
void wa_sd_lock_peers(void);
void wa_sd_unlock_peers(void);

/* Called from wifi_aware_init() after NAN is started */
void wa_sd_register_nan_handlers(void);

/* Called from wifi_aware_deinit() before NAN is stopped */
void wa_sd_unregister_nan_handlers(void);

/* Called from wifi_aware_deinit() to free records and clear state in wa_sd */
void wa_sd_cleanup_resources(void);

#if WA_PAIRING_SUPPORTED
void wa_pairing_register_nan_callbacks(void);
void wa_pairing_unregister_nan_callbacks(void);

typedef struct {
    bool valid;
    enum nan_pairing_role self_role;
    uint8_t peer_svc_id;
    uint8_t own_svc_id;
    uint8_t peer_nmi[ETH_ALEN];
    uint16_t selected_method;
} wa_pending_pairing_t;

extern wa_pending_pairing_t s_pending_pairing;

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

/**
 * @brief Internal peer record (full NAN/discovery state)
 *
 * Layout: the leading public fields match wa_matched_peer_t so that
 * (wa_matched_peer_t *)wa_peer_record_ptr is valid for the discovery callback.
 */
typedef struct wa_peer_record {
    /* Public-facing fields — MUST match the layout of wa_matched_peer_t exactly */
    char *instance_name;
    wa_security_mode_t mode;                /* Peer's security mode */
    wa_bootstrap_method_t selected_method;  /* Pairing bootstrap method to use with this peer */
#if WA_PAIRING_SUPPORTED
    wa_pairing_info_t pairing_info;         /* Vendor / model / pairing names */
    bool already_paired;                    /* NIRA verified - skip bootstrap, use PASN verify */
#endif
    struct wa_peer_record *next;            /* Next (older) node in list */
    struct wa_peer_record *prev;            /* Previous (newer) node in list */

    /* Internal-only fields */
    char *service_name;           /* Service name (e.g., "_http._tcp") */
    uint8_t publish_id;
    uint8_t subscribe_id;
    uint8_t ndp_id;
    uint8_t nmi_addr[ETH_ALEN];
    uint8_t ndi_addr[ETH_ALEN];   /* Peer's NDI; valid when ndp_id != 0 */
    ip6_addr_t ipv6_addr;
    uint16_t port;
    char hostname[64];
    bool ndpe_support;
    bool srv_received;
} wa_peer_record_t;

#if WA_PAIRING_SUPPORTED
/* Find a peer record by NMI (used by wa_pairing.c). Caller must hold wa_sd_lock_peers(). */
wa_peer_record_t *wa_sd_find_peer_by_nmi(const uint8_t peer_nmi[ETH_ALEN]);
#endif

/* Find a peer record by instance name (used by wa_pairing.c). Caller must hold wa_sd_lock_peers(). */
wa_peer_record_t *wa_sd_find_peer_by_name(const char *instance_name);
