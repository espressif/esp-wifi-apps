/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file wifi_aware.h
 * @brief Wi-Fi Aware (NAN) Network Service Discovery API
 *
 * Provides service advertisement, discovery, and NAN datapath connection
 * without requiring an access point. Compatible with DNS-SD style TXT records.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_event.h"
#include "esp_nan.h"
#include "esp_netif_types.h"
#include "lwip/inet.h"

/* esp_netif ifkey of the default NAN interface. Stable across deinit/init,
 * so look the netif up by this key rather than by its impl name. */
#define WA_NETIF_KEY        "WIFI_NAN_DEF"

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
#define WA_NDPE_SUPPORT     1
#else
#define WA_NDPE_SUPPORT     0
#endif

/* Device-global NAN group management protection (IGTKSA/BIGTKSA) — the
 * wifi_nan_sync_config_t::group_mgmt_prot field is on release/v6.1
 * (backported at v6.1-beta1-334). */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
#define WA_GROUP_MGMT_PROT_SUPPORTED  1
#else
#define WA_GROUP_MGMT_PROT_SUPPORTED  0
#endif

#ifdef CONFIG_ESP_WIFI_NAN_SECURITY
#define WA_SECURE_NDP_SUPPORTED  1
#else
#define WA_SECURE_NDP_SUPPORTED  0
#endif

/* Android peers do not support NAN pairing: Android compat mode
 * (CONFIG_WIFI_AWARE_COMPAT_ANDROID) compiles pairing out even when
 * CONFIG_ESP_WIFI_NAN_PAIRING is enabled, and datapaths use
 * passphrase-secured NDP instead. */
#if defined(CONFIG_ESP_WIFI_NAN_PAIRING) && !defined(CONFIG_WIFI_AWARE_COMPAT_ANDROID)
#define WA_PAIRING_SUPPORTED     1
#else
#define WA_PAIRING_SUPPORTED     0
#endif

/* Peer-platform compatibility mode (esp_nan_set_compatibility_mode_internal)
 * is on release/v6.1 and requires NAN synchronised discovery. The mode is a
 * component-wide build-time choice: CONFIG_WIFI_AWARE_COMPAT_MODE. */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0) && defined(CONFIG_ESP_WIFI_NAN_SYNC_ENABLE)
#define WA_COMPAT_MODE_SUPPORTED 1
#else
#define WA_COMPAT_MODE_SUPPORTED 0
#endif

#if !WA_COMPAT_MODE_SUPPORTED && (defined(CONFIG_WIFI_AWARE_COMPAT_IOS) || defined(CONFIG_WIFI_AWARE_COMPAT_ANDROID))
#error "CONFIG_WIFI_AWARE_COMPAT_IOS/ANDROID require IDF >= v6.1 with CONFIG_ESP_WIFI_NAN_SYNC_ENABLE"
#endif

/**
 * @brief Transport protocol for service discovery
 */
typedef enum {
    WA_PROTO_TCP = 0,   /**< TCP protocol */
    WA_PROTO_UDP,       /**< UDP protocol */
} wa_proto_t;

/**
 * @brief External trigger that brings up Wi-Fi Aware
 *
 * Reserved for future out-of-band activation mechanisms (e.g. BLE-triggered NAN).
 * Currently only WA_TRIGGER_NONE is supported, meaning the stack is brought up
 * directly by wifi_aware_init() with no external trigger.
 */
typedef enum {
    WA_TRIGGER_NONE = 0,    /**< No external trigger; stack is started by wifi_aware_init() */
} wa_trigger_t;

/**
 * @brief Wi-Fi Aware init configuration
 *
 * The peer-platform compatibility mode is not part of this config: it is the
 * component-wide Kconfig choice CONFIG_WIFI_AWARE_COMPAT_MODE.
 */
typedef struct {
    wa_trigger_t trigger;   /**< External trigger source (currently WA_TRIGGER_NONE only) */
    char *hostname;         /**< Device hostname (SRV target). Must be unique per device. Required for advertising. */
#if WA_PAIRING_SUPPORTED
    bool use_nvs_for_caching; /**< Persist peer NIK/NPK to NVS across reboots (wifi_nan_sync_config_t) */
    bool erase_old_creds;   /**< If true, erase saved NAN pairing credentials before starting NAN sync. */
#endif
} wa_init_config_t;

#if WA_PAIRING_SUPPORTED
/**
 * @brief Identifying info about a pairing peer (advertised and parsed from TXT records)
 *
 * Each field is a NUL-terminated string, max 15 chars (buffer size 16).
 */
typedef struct {
    char vendor_name[16];   /**< Vendor identifier (max 15 chars) */
    char model_name[16];    /**< Model identifier (max 15 chars) */
    char pairing_name[16];  /**< Pairing-specific alias used to refer to the peer (max 15 chars) */
} wa_pairing_info_t;

/** @brief Wi-Fi Aware component event base (bootstrap pairing lifecycle). */
ESP_EVENT_DECLARE_BASE(WA_EVENT);

typedef enum {
    WA_EVENT_BOOTSTRAP_INDICATION,   /**< NAN pairing bootstrap request from a peer */
    WA_EVENT_BOOTSTRAP_COMPLETED,    /**< NAN pairing bootstrap completed */
} wa_event_id_t;

typedef struct {
    uint8_t peer_svc_id;        /**< Peer's service instance id */
    uint8_t own_svc_id;         /**< Own service instance id */
    uint8_t peer_nmi[6];        /**< Peer's NAN Management Interface MAC */
    uint16_t selected_method;   /**< Bootstrapping method selected by initiator (one WIFI_NAN_BOOTSTRAP_* bit) */
} wa_event_bootstrap_indication_t;

/**
 * @brief Argument for WA_EVENT_BOOTSTRAP_COMPLETED
 */
typedef struct {
    uint8_t status;
    uint8_t reason_code;
    uint8_t peer_nmi[6];
    uint16_t bootstrap_method;
    wa_pairing_info_t pairing_info;
    uint16_t ssi_len;
    uint8_t ssi[];
} wa_event_bootstrap_complete_t;
#endif /* WA_PAIRING_SUPPORTED */

/**
 * @brief Service descriptor (service type + optional subtype + transport)
 *
 * Identifies a DNS-SD style service. Used by discovery and embedded in
 * advertisement configs.
 */
typedef struct {
    const char *service_type;   /**< Service type, max 15 chars, case-insensitive. Provide without leading underscore;
                                     the stack prepends it. Recommended to use a name from the IANA service name
                                     registry (e.g., "http"). */
    const char *service_subtype;/**< Optional subtype label, max 15 chars, case-insensitive. Provide without leading
                                     underscore; the stack prepends it. NULL if unused. */
    wa_proto_t proto;           /**< Transport protocol (WA_PROTO_TCP or WA_PROTO_UDP) */
} wa_service_info_t;

/**
 * @brief Service advertisement configuration (PTR / discovery)
 */
typedef struct {
    const char *instance_name;  /**< User-friendly instance name, max 63 chars; spaces and punctuation allowed.
                                     Must be unique within this service type and is used to refer to this
                                     service instance (e.g., "My Printer"). */
    const char *service_type;   /**< Service type, max 15 chars, case-insensitive. Provide without leading underscore;
                                     the stack prepends it. Recommended to use a name from the IANA service name
                                     registry (e.g., "http"). */
    const char *service_subtype;/**< Optional subtype label, max 15 chars, case-insensitive. Provide without leading
                                     underscore; the stack prepends it. Can be used to further identify or filter
                                     services within a service type (e.g., "printer"). NULL if unused. */
    wa_proto_t proto;           /**< Transport protocol (WA_PROTO_TCP or WA_PROTO_UDP) */
#if WA_PAIRING_SUPPORTED
    const wa_pairing_info_t *pairing_info;  /**< Optional pairing identification info; NULL if unused */
#endif
} wa_service_cfg_t;

/**
 * @brief NAN datapath security mode
 */
typedef enum {
    WA_SEC_OPEN,                /**< No security (open datapath) */
    WA_SEC_PWD,                 /**< Passphrase-based authentication */
    WA_SEC_PIN_PAIRING,         /**< PIN-code bootstrapped pairing */
    WA_SEC_BOTH_PWD_PIN_PAIRING,/**< Simultaneous Passphrase-based security and PIN-code based Pairing */
} wa_security_mode_t;

/**
 * @brief Bootstrap method for pairing
 *
 * Defined unconditionally so it can be referenced by the public wa_matched_peer_t
 * regardless of whether pairing is enabled in this build.
 */
typedef enum {
    WA_BOOTSTRAP_NONE = 0,  /**< No compatible bootstrap method was negotiated with the peer */
    WA_BOOTSTRAP_PINCODE,   /**< 6-digit PIN code (peer displays, we type it via keypad) */
} wa_bootstrap_method_t;

/**
 * @brief Public view of a matched peer (discovery callback only sees this)
 *
 * Contains instance name and parsed TXT key/value pairs; internal NAN state
 * is in wa_peer_record_t.
 */
typedef struct wa_matched_peer {
    char *instance_name;                    /**< Instance name (e.g., "My Printer") */
    wa_security_mode_t mode;                /**< Security mode for the NAN datapath */
    wa_bootstrap_method_t selected_method;  /**< Pairing bootstrap method negotiated with this peer (WA_BOOTSTRAP_NONE if pairing is disabled or no compatible method) */
#if WA_PAIRING_SUPPORTED
    wa_pairing_info_t pairing_info;         /**< Vendor / model / pairing names advertised by the peer (empty strings if not advertised) */
    bool already_paired;                    /**< true when peer NIRA was verified (skip bootstrap, use PASN verify) */
#endif
    struct wa_matched_peer *next;           /**< Next (older) node in list (NULL at tail) */
    struct wa_matched_peer *prev;           /**< Previous (newer) node in list (NULL at head) */
} wa_matched_peer_t;

/**
 * @brief Callback invoked when a peer is discovered (live mode)
 *
 * Called once per service match, as soon as the peer is discovered, with the
 * most recently matched peer — the head of the discovered-peers list. Traverse
 * ->next to reach earlier peers. Do not free the records; the list stays valid
 * until the discovery is stopped (wifi_aware_stop_discovery / wifi_aware_deinit).
 *
 * Runs in the Wi-Fi event-loop task: do not block or call blocking wifi_aware_*
 * APIs (e.g. wifi_aware_request_connection()) here; defer that work to your own task.
 *
 * @param peer Most recently matched peer (wa_matched_peer_t, list head).
 */
typedef void (*wa_discovery_callback_t)(wa_matched_peer_t *peer);

/**
 * @brief Service discovery match configuration
 */
typedef struct {
    uint32_t timeout;                  /**< Discovery window in seconds. 0 means no timeout:
                                            discovery runs until wifi_aware_stop_discovery() */
    wa_discovery_callback_t callback;  /**< Callback invoked live for each newly matched peer */
    bool stop_on_first_match;          /**< If true, the callback is invoked only for the first
                                            matched peer; subsequent matches are ignored */
} wa_match_cfg_t;

#if WA_PAIRING_SUPPORTED
/**
 * @brief Local role in a NAN pairing exchange
 */
typedef enum {
    WA_PAIRING_ROLE_INITIATOR = 0,
    WA_PAIRING_ROLE_RESPONDER = 1,
} wa_pairing_role_t;
#endif

#if WA_SECURE_NDP_SUPPORTED
/**
 * @brief Password-based security configuration
 */
typedef struct {
    char password[64];             /**< Passphrase (NULL-terminated, min 8, max 63 characters) */
} wa_password_cfg_t;
#endif /* WA_SECURE_NDP_SUPPORTED */

#if WA_PAIRING_SUPPORTED
union pairing_cred_t {
    uint32_t pincode;       /**< 6-digit PIN in range of NAN_PAIRING_PINCODE_MIN to NAN_PAIRING_PINCODE_MAX */
};

typedef enum {
    WA_PAIRING_STATUS_ACCEPTED = 0,   /**< Bootstrapping request accepted */
    WA_PAIRING_STATUS_REJECTED = 1,   /**< Bootstrapping request rejected */
    WA_PAIRING_STATUS_COMEBACK = 2,   /**< Comeback - responder needs more time */
} wa_pairing_status_t;

/**
 * @brief PIN-code pairing security configuration
 */
typedef struct {
    bool caching_enabled;           /**< Cache pairing keys for faster reconnection */
} wa_pin_pairing_cfg_t;
#endif /* WA_PAIRING_SUPPORTED */

/**
 * @brief NAN datapath security configuration
 *
 * Choose mode and fill the corresponding field (pwd and/or pairing).
 */
typedef struct {
    wa_security_mode_t mode;        /**< Security mode for the NAN datapath */
#if WA_SECURE_NDP_SUPPORTED
    wa_password_cfg_t pwd;          /**< Password config; valid when mode is WA_SEC_PWD or WA_SEC_BOTH_PWD_PIN_PAIRING */
#endif
#if WA_PAIRING_SUPPORTED
    wa_pin_pairing_cfg_t pairing;  /**< Pairing config; valid when mode is WA_SEC_PIN_PAIRING or WA_SEC_BOTH_PWD_PIN_PAIRING */
#endif
} wa_dp_security_cfg_t;

/**
 * @brief Initialize Wi-Fi Aware service discovery
 *
 * @param config Init configuration (trigger, hostname). Can be NULL for defaults (WA_TRIGGER_NONE, NULL hostname).
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_init(const wa_init_config_t *config);

/**
 * @brief Deinitialize Wi-Fi Aware service discovery
 *
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_deinit(void);

#if WA_PAIRING_SUPPORTED
/**
 * @brief Send a pairing bootstrap request to a discovered peer
 *
 * Initiates the bootstrap exchange only; pairing itself is not started here.
 * If the peer was matched with already_paired set (NIRA verified), bootstrap
 * is skipped and pairing context is seeded so the caller can invoke
 * wifi_aware_pairing_start() for PASN verification instead.
 *
 * @param device_name Identifier from discovery — either the peer's instance name
 *                    or its pairingName TXT entry (resolved internally)
 * @param method Bootstrap method to use (e.g. WA_BOOTSTRAP_PINCODE)
 * @return ESP_OK on success
 */
esp_err_t wifi_aware_bootstrap_request(const char *device_name, wa_bootstrap_method_t method);

/**
 * @brief Respond to an incoming pairing bootstrap request
 *
 * Sends only the bootstrap response (accept/reject) to the peer identified by
 * the matched instance name. Call after WA_EVENT_BOOTSTRAP_INDICATION;
 * the pending bootstrap context is populated automatically by wifi_aware_init().
 *
 * @param instance_name Instance name of the peer that issued the bootstrap request
 * @param accept true to accept the bootstrap request, false to reject
 * @return ESP_OK on success
 */
esp_err_t wifi_aware_bootstrap_response(const char *instance_name, bool accept);

/**
 * @brief Set pairing credentials and initialize PASN responder state
 *
 * Publisher (responder) only. Call from the BOOTSTRAP_INDICATION handler
 * after wifi_aware_bootstrap_response(). Initializes the PASN responder with
 * the supplied credential (e.g. PIN).
 *
 * @param cred Pairing credential (e.g. PIN in range
 *             NAN_PAIRING_PINCODE_MIN..NAN_PAIRING_PINCODE_MAX).
 * @return ESP_OK on success
 */
esp_err_t wifi_aware_set_credentials(union pairing_cred_t *cred);

/**
 * @brief Start the NAN pairing exchange as bootstrap initiator (subscriber)
 *
 * Call after a successful bootstrap exchange from the WA_EVENT_BOOTSTRAP_COMPLETED
 * handler, or after wifi_aware_bootstrap_request() when the peer was already
 * paired (PASN verify). The peer identity is taken from the cached bootstrap
 * context; the caller supplies the shared credential (e.g. PIN).
 *
 * @param cred Pairing credential to use for this exchange (e.g. PIN in range
 *             NAN_PAIRING_PINCODE_MIN..NAN_PAIRING_PINCODE_MAX).
 * @return ESP_OK on success
 */
esp_err_t wifi_aware_pairing_start(union pairing_cred_t *cred);
#endif

/**
 * @brief Discover services matching a descriptor
 *
 * When the callback is invoked, the discoverer may request pairing (if the peer uses secure NDP)
 * and then call wifi_aware_request_connection() to establish a datapath.
 *
 * @param desc Service descriptor (service_type, optional service_subtype, proto)
 * @param security Datapath security requirements (NULL for open only)
 * @param match Match configuration (timeout, callback, stop_on_first_match)
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_service_discover(const wa_service_info_t *desc, const wa_dp_security_cfg_t *security,
                                      const wa_match_cfg_t *match);

/**
 * @brief Stop an active service discovery
 *
 * Resolves the subscribe instance from the descriptor and stops it: any
 * datapaths established for this service are torn down, the discovered peer
 * records are freed (the linked list is cleared), and the NAN subscribe
 * service is cancelled.
 *
 * @param desc Service descriptor used to start discovery (service_type, proto)
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if no matching discovery is active
 */
esp_err_t wifi_aware_stop_discovery(const wa_service_info_t *desc);

/**
 * @brief Request a NAN datapath connection to a discovered service
 *
 * Initiates a NAN datapath request to the peer that published the given
 * instance and blocks until an IPv6 link is established (10 s timeout).
 *
 * @param[in]  device_name Identifier from discovery — either the peer's instance
 *                         name or its pairingName TXT entry (resolved internally)
 * @param[out] ip6_addr    Peer IPv6 link-local address (can be NULL)
 * @param[out] port        Peer service port number (can be NULL)
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if device unknown,
 *         ESP_ERR_TIMEOUT if IPv6 link not established in time
 */
esp_err_t wifi_aware_request_connection(const char *device_name, ip6_addr_t *ip6_addr, uint16_t *port);

/**
 * @brief Terminate an active NAN datapath connection to a peer
 *
 * Ends the NDP previously established via wifi_aware_request_connection() for
 * the given device. The peer record is kept (discovery remains valid) but the
 * active datapath state is cleared.
 *
 * @param[in] device_name Identifier from discovery — either the peer's instance
 *                        name or its pairingName TXT entry (resolved internally)
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if device_name is NULL,
 *         ESP_ERR_NOT_FOUND if device unknown, ESP_ERR_INVALID_STATE if no
 *         active NDP exists for this peer
 */
esp_err_t wifi_aware_terminate_connection(const char *device_name);

/**
 * @brief Advertise a service over NAN
 * @param service_cfg Service configuration (instance name, type, proto, TXT records)
 * @param port Service port number for the NAN datapath
 * @param security Datapath security configuration (NULL for open datapath)
 * @param timeout Advertisement timeout in seconds (0 = no timeout)
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_service_advertise(wa_service_cfg_t *service_cfg, uint16_t port,
                                       wa_dp_security_cfg_t *security, uint32_t timeout);

/**
 * @brief Stop advertising a service
 *
 * Resolves the publish instance from the descriptor (matched by service_type,
 * proto and instance_name) and stops it: any datapaths established for this
 * service are torn down and the NAN publish service is cancelled.
 *
 * @param service_cfg Service configuration used to start advertising
 *                    (instance_name, service_type, proto)
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if no matching advertisement is active
 */
esp_err_t wifi_aware_stop_advertise(const wa_service_cfg_t *service_cfg);

#ifdef __cplusplus
}
#endif
