/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file wifi_aware.h
 * @brief Wi-Fi Aware (NAN) service discovery, pairing and datapath API
 *
 * Provides service advertisement, discovery, NAN pairing and datapath
 * connections without requiring an access point.
 *
 * ## Identity model
 *
 * Peers are referenced by an opaque ::wa_peer_handle_t that is valid for one
 * *encounter*: from the moment the peer is discovered (or sends a bootstrap
 * request) until it is lost. WA_EVENT_PEER_LOST announces every invalidation
 * (session stop, or an idle peer being dropped because the component's peer
 * table is full) except wifi_aware_deinit(), which invalidates all handles
 * without per-peer events. The same handle is used across the whole
 * lifecycle: discovery -> pairing -> connection -> teardown. Handles are
 * never persistent: after the peer
 * rotates its randomized MAC or either side restarts, rediscovery yields a
 * NEW handle. For peers supporting NPK/NIK caching, the durable identity is
 * the cached pairing credential; such peers are re-identified on rediscovery
 * via the NAN Identity Resolution Attribute and flagged already_paired in
 * ::wa_peer_info_t — reconnect with wifi_aware_pairing_verify() followed by
 * wifi_aware_connect(). Names (instance name, pairingName) are read-only
 * attributes, never lookup keys.
 *
 * Publish/subscribe instances are likewise referenced by an opaque
 * ::wa_session_handle_t returned from wifi_aware_advertise() /
 * wifi_aware_discover().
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

/* NAN pairing support follows the esp-idf driver option
 * CONFIG_ESP_WIFI_NAN_PAIRING. Whether a session actually uses pairing is
 * the application's per-session choice via wa_dp_security_cfg_t::mode —
 * sessions without a pairing mode advertise no pairing capability and
 * reject inbound bootstrap requests. */
#ifdef CONFIG_ESP_WIFI_NAN_PAIRING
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
 * @brief Opaque handle to a discovered/pairing/connected peer
 *
 * Valid for one encounter (see the identity model in the file header). A
 * stale handle is safe to use: every API returns ESP_ERR_NOT_FOUND for it.
 *
 * @note Handles are per session. If two of our sessions match the same
 *       physical device (say it publishes two services and we subscribe to
 *       both), each session gets its own handle for it, and each handle
 *       connects to its own service on that device. Pairing credentials
 *       belong to the device as a whole — pair once and every handle's
 *       datapath can use the cached keys — but pairing *status* is tracked
 *       per handle: pairing through one handle does not mark the other as
 *       already_paired, and wifi_aware_pairing_verify() accepts a handle
 *       only after that handle's own session has rediscovered the device
 *       (which is when the driver recognizes it via NIRA).
 */
typedef uint32_t wa_peer_handle_t;
#define WA_PEER_NONE    ((wa_peer_handle_t)0)   /**< Never a valid handle */

/** @brief Opaque handle to one advertise (publish) or discover (subscribe) instance */
typedef uint32_t wa_session_handle_t;
#define WA_SESSION_NONE ((wa_session_handle_t)0)   /**< Never a valid handle */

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
 * All fields exist in every build (no config-dependent layout); the pairing
 * fields are ignored when pairing is compiled out (see WA_PAIRING_SUPPORTED).
 * The peer-platform compatibility mode is not part of this config: it is the
 * component-wide Kconfig choice CONFIG_WIFI_AWARE_COMPAT_MODE.
 */
typedef struct {
    wa_trigger_t trigger;   /**< External trigger source (currently WA_TRIGGER_NONE only) */
    const char *hostname;   /**< Device hostname: the DNS-SD SRV target ("which device"),
                                 device-level and shared by all advertised services. Must be
                                 unique per device. Required for advertising. Sent in the SRV
                                 response only in Android compat mode; other modes keep it
                                 local (nameless-SSI rule) — peers resolve the address from
                                 the datapath's IPv6 TLV, not from this name. Stored by
                                 reference: must stay valid until wifi_aware_deinit(). */
    bool use_nvs_for_caching; /**< Persist peer NIK/NPK to NVS across reboots (pairing builds only) */
    bool erase_old_creds;   /**< Erase saved NAN pairing credentials before starting (pairing builds only) */
} wa_init_config_t;

/**
 * @brief Identifying info about a pairing peer (advertised and parsed from TXT records)
 *
 * Each field is a NUL-terminated string, max 15 chars (buffer size 16).
 * Defined in every build; empty strings when pairing is disabled or the peer
 * advertised nothing.
 */
typedef struct {
    char vendor_name[16];   /**< Vendor identifier (max 15 chars) */
    char model_name[16];    /**< Model identifier (max 15 chars) */
    char pairing_name[16];  /**< Pairing-specific alias used to refer to the peer (max 15 chars) */
} wa_pairing_info_t;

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
 */
typedef enum {
    WA_BOOTSTRAP_NONE = 0,  /**< No compatible bootstrap method was negotiated with the peer */
    WA_BOOTSTRAP_PINCODE,   /**< Numeric PIN code, up to 6 digits (peer displays, we type it
                                 via keypad). Some Android peers may use 4-digit PINs. */
} wa_bootstrap_method_t;

#if WA_SECURE_NDP_SUPPORTED
/**
 * @brief Password-based security configuration
 */
typedef struct {
    char password[64];             /**< Passphrase (NULL-terminated, min 8, max 63 characters) */
} wa_password_cfg_t;
#endif /* WA_SECURE_NDP_SUPPORTED */

/**
 * @brief Result of a pairing bootstrap exchange
 *
 * Defined in every build (WA_EVENT payloads have no config-dependent layout).
 */
typedef enum {
    WA_PAIRING_STATUS_ACCEPTED = 0,   /**< Bootstrapping request accepted */
    WA_PAIRING_STATUS_REJECTED = 1,   /**< Bootstrapping request rejected */
    WA_PAIRING_STATUS_COMEBACK = 2,   /**< Comeback - responder needs more time */
} wa_pairing_status_t;

#if WA_PAIRING_SUPPORTED
/** Valid range for a pairing PIN (up to 6 digits, leading zeros allowed —
 *  4-digit Android-style PINs are within range) */
#define WA_PAIRING_PIN_MIN  0
#define WA_PAIRING_PIN_MAX  999999

/** @brief Pairing credential */
typedef union {
    uint32_t pincode;       /**< Numeric PIN in range WA_PAIRING_PIN_MIN..WA_PAIRING_PIN_MAX */
} wa_pairing_cred_t;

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
 * @brief Read-only snapshot of a peer's attributes
 *
 * Names and flags are data about the peer, never lookup keys. Obtain via
 * wifi_aware_peer_get_info() or the discovery callback.
 */
typedef struct {
    char instance_name[64];     /**< Peer's advertised instance name; "" if none. ESP peers
                                     advertise it only in Android compat mode; Apple publishers
                                     and Default/iOS-mode ESP peers send nameless SSI. */
    char service_name[32];      /**< DNS-SD service name this peer matched (e.g. "_http._tcp") */
    char service_subtype[16];   /**< Peer's advertised DNS-SD subtype label (no underscore);
                                     "" if none. Informational: matching is by service
                                     type/proto only — filter on this in the application if
                                     needed. */
    wa_pairing_info_t pairing_info; /**< vendorName / modelName / pairingName TXT entries; empty if absent */
    bool already_paired;        /**< Cached-credential verification is possible for this peer:
                                     set when the peer was recognized via NIRA on this encounter,
                                     and also right after a successful fresh pairing. When set,
                                     bootstrap is refused — use wifi_aware_pairing_verify() for
                                     re-authentication. To branch "returning peer vs new peer" at
                                     discovery time, test it before starting any pairing. */
    bool paired;                /**< Pairing or verification completed during this encounter */
    bool connected;             /**< NDP to this peer is up */
    bool pairing_setup_enabled; /**< Peer currently accepts new pairing (DCEA Pairing Setup bit) */
    bool caching_enabled;       /**< Peer supports NPK/NIK caching (DCEA bit): identity survives
                                     MAC rotation via pairing verification */
    wa_bootstrap_method_t selected_method;  /**< Bootstrap method negotiated with this peer */
    wa_security_mode_t mode;    /**< Local security mode of the session that matched this peer */
    uint8_t nmi[6];             /**< Peer's NAN Management Interface MAC. Informational only:
                                     randomized by the peer, not a durable identity */
} wa_peer_info_t;

/**
 * @brief Resolved endpoint of a connected peer (output of wifi_aware_connect())
 */
typedef struct {
    ip6_addr_t addr;            /**< Peer IPv6 link-local address */
    uint16_t port;              /**< Peer service port; 0 when the peer conveyed none.
                                     Inbound datapaths never carry one (no SRV record
                                     flows publisher-ward); outbound, a foreign peer
                                     may omit it from both the SRV follow-up and the
                                     NDP-response SSI — the datapath is still usable
                                     if the port is known out of band. */
    esp_netif_t *netif;         /**< NAN network interface. Valid only until
                                     wifi_aware_deinit(), which destroys the
                                     interface (unless the application created
                                     it before wifi_aware_init()) */
    uint8_t netif_index;        /**< lwIP netif index — use as sin6_scope_id */
} wa_endpoint_t;

/** @brief Wi-Fi Aware component event base */
ESP_EVENT_DECLARE_BASE(WA_EVENT);

/**
 * WA_EVENT handlers run on the default event loop task — the same task that
 * dispatches the NAN driver events this component depends on. Never call
 * blocking wifi_aware_* APIs (wifi_aware_connect() in particular) from a
 * WA_EVENT handler: the NDP confirm could then never be dispatched and the
 * call would always time out. Copy the handle and defer to your own task.
 */
typedef enum {
    WA_EVENT_PEER_LOST,             /**< Peer handle invalidated: its session stopped, or the
                                         idle peer was dropped to make room in the full peer
                                         table */
    WA_EVENT_BOOTSTRAP_INDICATION,  /**< NAN pairing bootstrap request from a peer (responder side) */
    WA_EVENT_BOOTSTRAP_COMPLETED,   /**< NAN pairing bootstrap completed (initiator side) */
    WA_EVENT_PAIRING_CONFIRMED,     /**< NAN pairing or verification finished (both roles) */
    WA_EVENT_DATAPATH_CONNECTED,    /**< NDP up and endpoint resolved (both roles) */
    WA_EVENT_DATAPATH_DISCONNECTED, /**< NDP terminated, or an outbound datapath request was
                                         rejected by the peer */
    WA_EVENT_SESSION_STOPPED,       /**< Advertise/discover session ended (stop call) */
} wa_event_id_t;

/** @brief Argument for WA_EVENT_PEER_LOST */
typedef struct {
    wa_peer_handle_t peer;      /**< Handle that is no longer valid */
} wa_event_peer_lost_t;

/** @brief Argument for WA_EVENT_BOOTSTRAP_INDICATION */
typedef struct {
    wa_peer_handle_t peer;      /**< Peer requesting pairing bootstrap */
    wa_bootstrap_method_t method;   /**< Bootstrap method selected by the initiator */
} wa_event_bootstrap_indication_t;

/** @brief Argument for WA_EVENT_BOOTSTRAP_COMPLETED */
typedef struct {
    wa_peer_handle_t peer;      /**< Peer the bootstrap exchange ran with */
    wa_pairing_status_t status; /**< Outcome of the exchange */
    uint8_t reason_code;        /**< Failure reason when rejected */
    wa_bootstrap_method_t method;   /**< Bootstrap method that was used */
} wa_event_bootstrap_complete_t;

/** @brief Argument for WA_EVENT_PAIRING_CONFIRMED */
typedef struct {
    wa_peer_handle_t peer;      /**< Peer the pairing/verification ran with */
    uint8_t status;             /**< 0 = success, 1 = failed */
    uint8_t reason_code;        /**< Failure reason when failed */
} wa_event_pairing_confirmed_t;

/** @brief Argument for WA_EVENT_DATAPATH_CONNECTED */
typedef struct {
    wa_peer_handle_t peer;      /**< Connected peer */
    wa_endpoint_t endpoint;     /**< Resolved peer endpoint. For an inbound datapath the peer's
                                     port is unknown (no SRV record flows publisher-ward):
                                     endpoint.port is 0 — learn the client's port from the first
                                     received packet (recvfrom) instead. */
    bool inbound;               /**< true when the peer initiated the datapath (publisher side) */
} wa_event_datapath_connected_t;

/** @brief Argument for WA_EVENT_DATAPATH_DISCONNECTED */
typedef struct {
    wa_peer_handle_t peer;      /**< Peer whose datapath ended */
    uint8_t reason;             /**< Termination reason from the NAN stack */
} wa_event_datapath_disconnected_t;

/** @brief Argument for WA_EVENT_SESSION_STOPPED */
typedef struct {
    wa_session_handle_t session;    /**< Session that ended */
} wa_event_session_stopped_t;

/**
 * @brief Discovery callback, invoked once per newly matched peer
 *
 * Runs in the Wi-Fi event-loop task: do not block or call blocking
 * wifi_aware_* APIs (e.g. wifi_aware_connect()) here; copy the handle and
 * defer work to your own task. @p info points to a snapshot that is only
 * valid during the call — the handle stays valid until WA_EVENT_PEER_LOST.
 *
 * @param session  Discover session that produced the match
 * @param peer     Handle of the matched peer
 * @param info     Snapshot of the peer's attributes (valid only during the call)
 * @param user_ctx User pointer from wa_subscribe_cfg_t
 */
typedef void (*wa_discovery_cb_t)(wa_session_handle_t session, wa_peer_handle_t peer,
                                  const wa_peer_info_t *info, void *user_ctx);

/**
 * @brief Service advertisement (publish) configuration
 *
 * How service matching works, for this struct and wa_subscribe_cfg_t:
 * service_type and proto are joined into the DNS-SD service name
 * "_<service_type>._<proto>" (e.g. "_ESP-Demo._udp"); the driver hashes the
 * lowercased name (first 6 bytes of SHA-256, Wi-Fi Aware spec §5.1.5) into
 * the NAN Service ID, and on-air discovery matches on that 6-byte ID alone.
 * So matching is case-insensitive, includes the protocol (it is part of the
 * hashed string), and never involves instance_name, service_subtype, or
 * anything else carried in the SSI — those are informational attributes an
 * application reads after the match.
 */
typedef struct {
    const char *instance_name;  /**< Instance identity, max 63 chars. Advertised in the SSI only
                                     in Android compat mode, where the peer application lists
                                     matched services; Default and iOS modes keep it local
                                     (Apple Wi-Fi Aware guideline: nameless SSI). */
    const char *service_type;   /**< Service type, max 15 chars, case-insensitive, without leading
                                     underscore (the stack prepends it). Prefer IANA service names. */
    const char *service_subtype;/**< Optional subtype label, max 15 chars; NULL if unused.
                                     Advertised (RFC 6763 "_<subtype>._sub." form in the SSI
                                     service name) only in Android compat mode. Never part of
                                     NAN matching — subscribers match by type/proto and see the
                                     subtype as wa_peer_info_t::service_subtype. */
    wa_proto_t proto;           /**< Transport protocol (WA_PROTO_TCP or WA_PROTO_UDP) */
    uint16_t port;              /**< DNS-SD SRV record data, NOT part of the NAN publish itself:
                                     the transport port peers should connect to (must be non-zero).
                                     Never sent in publish SDFs; it is delivered to a peer during
                                     datapath setup (NDP-response SSI, or Follow-up for legacy
                                     peers) and surfaces there as wa_endpoint_t::port. */
    uint32_t ttl_sec;           /**< Advertisement lifetime in seconds; 0 = no limit. Meant to
                                     bound the on-air publish activity (NAN publish TTL), but
                                     NOT YET IMPLEMENTED: the driver ignores the TTL in
                                     synchronized (NAN-sync) discovery, so the publish runs
                                     until wifi_aware_advertise_stop() regardless of this
                                     value. The session handle is unaffected either way. */
    const wa_dp_security_cfg_t *security;   /**< Datapath security; NULL for open */
    const wa_pairing_info_t *pairing_info;  /**< Pairing identity for the TXT record; NULL if unused.
                                                 Ignored when pairing is disabled. A session whose
                                                 security config enables pairing
                                                 (wa_dp_security_cfg_t::mode WA_SEC_PIN_PAIRING or
                                                 WA_SEC_BOTH_PWD_PIN_PAIRING) carries this device
                                                 info in its SSI and sets DCEA Pairing Setup = 1 for
                                                 its whole lifetime; other sessions advertise
                                                 neither and reject incoming bootstrap requests
                                                 without notifying the application. */
} wa_publish_cfg_t;

/**
 * @brief Service discovery (subscribe) configuration
 */
typedef struct {
    const char *service_type;   /**< Service type to look for, max 15 chars, without leading underscore */
    const char *service_subtype;/**< Optional subtype label; NULL if unused. NOT used for
                                     matching (matching is by service_type/proto only) —
                                     filter matches in the application via
                                     wa_peer_info_t::service_subtype instead. */
    wa_proto_t proto;           /**< Transport protocol (WA_PROTO_TCP or WA_PROTO_UDP) */
    uint32_t ttl_sec;           /**< Discovery window in seconds; 0 = no limit. Meant to
                                     bound the on-air subscribe activity (NAN subscribe TTL),
                                     but NOT YET IMPLEMENTED: the driver ignores the TTL in
                                     synchronized (NAN-sync) discovery, so the subscribe runs
                                     until wifi_aware_discover_stop() regardless of this
                                     value. The session handle is unaffected either way. */
    bool stop_on_first_match;   /**< Deliver the callback only for the first matched peer */
    wa_discovery_cb_t callback; /**< Invoked live for each newly matched peer */
    void *user_ctx;             /**< Passed through to the callback */
    const wa_dp_security_cfg_t *security;   /**< Datapath security requirements; NULL for open */
} wa_subscribe_cfg_t;

/**
 * @brief Initialize Wi-Fi Aware
 *
 * @param config Init configuration. Can be NULL for defaults (WA_TRIGGER_NONE, no hostname).
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_init(const wa_init_config_t *config);

/**
 * @brief Deinitialize Wi-Fi Aware
 *
 * Stops all sessions, tears down datapaths, invalidates all handles.
 *
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_deinit(void);

/**
 * @brief Advertise a service over NAN
 *
 * Hostname is taken from the wifi_aware_init() config.
 *
 * @param[in]  cfg         Advertisement configuration
 * @param[out] out_session Handle of the new advertise session (can be NULL)
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_advertise(const wa_publish_cfg_t *cfg, wa_session_handle_t *out_session);

/**
 * @brief Stop an advertise session
 *
 * Tears down datapaths established for this service and cancels the NAN
 * publish. Peers owned by the session are freed (WA_EVENT_PEER_LOST).
 *
 * @param session Handle returned by wifi_aware_advertise()
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle
 */
esp_err_t wifi_aware_advertise_stop(wa_session_handle_t session);

/**
 * @brief Discover services matching a descriptor
 *
 * Matched peers are delivered to wa_subscribe_cfg_t::callback (required —
 * the only match-delivery mechanism) as opaque handles; use the handle for
 * pairing and connection. Everything after the match (pairing progress,
 * datapath lifecycle, peer loss) arrives as WA_EVENT notifications.
 *
 * @param[in]  cfg         Discovery configuration
 * @param[out] out_session Handle of the new discover session (can be NULL)
 * @return ESP_OK on success, error code otherwise
 */
esp_err_t wifi_aware_discover(const wa_subscribe_cfg_t *cfg, wa_session_handle_t *out_session);

/**
 * @brief Stop a discover session
 *
 * Tears down datapaths established with this session's peers, frees the
 * peers (WA_EVENT_PEER_LOST) and cancels the NAN subscribe.
 *
 * @param session Handle returned by wifi_aware_discover()
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle
 */
esp_err_t wifi_aware_discover_stop(wa_session_handle_t session);

/**
 * @brief Get a read-only snapshot of a peer's attributes
 *
 * @param[in]  peer Peer handle
 * @param[out] out  Filled with the peer's current attributes
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle
 */
esp_err_t wifi_aware_peer_get_info(wa_peer_handle_t peer, wa_peer_info_t *out);

#if WA_PAIRING_SUPPORTED
/**
 * @brief Send a pairing bootstrap request to a discovered peer (initiator)
 *
 * Initiates the bootstrap exchange only; pairing itself starts with
 * wifi_aware_pairing_start() after WA_EVENT_BOOTSTRAP_COMPLETED.
 * Fails with ESP_ERR_INVALID_STATE for an already_paired peer — use
 * wifi_aware_pairing_verify() instead.
 *
 * @param peer   Peer to bootstrap with
 * @param method Bootstrap method to use (e.g. WA_BOOTSTRAP_PINCODE)
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle
 */
esp_err_t wifi_aware_pairing_bootstrap_request(wa_peer_handle_t peer, wa_bootstrap_method_t method);

/**
 * @brief Respond to an incoming pairing bootstrap request (responder)
 *
 * Call from the WA_EVENT_BOOTSTRAP_INDICATION handler with the peer handle
 * carried by the event.
 *
 * @param[in] peer   Peer that sent the bootstrap request
 * @param[in] accept true to accept, false to reject
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle,
 *         ESP_ERR_INVALID_STATE if this peer has no pending bootstrap
 *         indication
 */
esp_err_t wifi_aware_pairing_bootstrap_response(wa_peer_handle_t peer, bool accept);

/**
 * @brief Start the NAN pairing exchange as initiator
 *
 * Call after WA_EVENT_BOOTSTRAP_COMPLETED for this peer. Completion is
 * signalled by WA_EVENT_PAIRING_CONFIRMED.
 *
 * @param[in] peer Peer to pair with
 * @param[in] cred Pairing credential (e.g. the PIN displayed by the peer)
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for a NULL credential,
 *         ESP_ERR_NOT_FOUND for a stale handle, ESP_ERR_INVALID_STATE if no
 *         completed bootstrap exchange exists for this peer
 */
esp_err_t wifi_aware_pairing_start(wa_peer_handle_t peer, const wa_pairing_cred_t *cred);

/**
 * @brief Set the pairing credential for a peer and start the PASN responder
 *
 * Nothing is transmitted by this call: it only stores the credential the
 * peer must match in the PASN exchange it is about to start. Call from the
 * WA_EVENT_BOOTSTRAP_INDICATION handler after
 * wifi_aware_pairing_bootstrap_response(peer, true). Completion is signalled
 * by WA_EVENT_PAIRING_CONFIRMED.
 *
 * @param[in] peer Peer being paired with
 * @param[in] cred Pairing credential (e.g. our displayed PIN)
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for a NULL credential,
 *         ESP_ERR_NOT_FOUND for a stale handle, ESP_ERR_INVALID_STATE if no
 *         accepted bootstrap indication is pending for this peer
 */
esp_err_t wifi_aware_pairing_set_credentials(wa_peer_handle_t peer, const wa_pairing_cred_t *cred);

/**
 * @brief Re-authenticate an already-paired peer via PASN pairing verification
 *
 * Valid only for peers with already_paired set (NIRA resolved against a
 * cached NIK). Uses the cached NPK; no bootstrap and no credential exchange.
 * Completion is signalled by WA_EVENT_PAIRING_CONFIRMED.
 *
 * Note: wifi_aware_pairing_bootstrap_request() rejects a peer that is
 * already paired; for such peers call this function instead. (Earlier
 * component versions ran this verification implicitly inside the bootstrap
 * request.)
 *
 * @param[in] peer Already-paired peer
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle,
 *         ESP_ERR_INVALID_STATE if the peer is not already_paired or a
 *         pairing exchange is already in progress
 */
esp_err_t wifi_aware_pairing_verify(wa_peer_handle_t peer);
#endif /* WA_PAIRING_SUPPORTED */

/**
 * @brief Establish a NAN datapath to a peer and block until it is usable
 *
 * Blocking: never call from a WA_EVENT handler or the discovery callback —
 * the NDP confirm is dispatched on that same event-loop task, so the call
 * would always time out. Defer to your own task instead.
 *
 * @param[in]  peer       Peer to connect to (subscriber side: a discovered peer)
 * @param[in]  timeout_ms Datapath-confirm timeout; 0 = default (10 s). On
 *                        ESP-IDF without CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES
 *                        an additional wait (up to 5 s) for the NAN IPv6
 *                        link-local may follow a successful confirm.
 * @param[out] out        Resolved endpoint (can be NULL). A successful return
 *                        with out->port == 0 means the datapath is up but the
 *                        peer never conveyed a service port (see
 *                        wa_endpoint_t::port); treat it as an error unless the
 *                        port is known out of band.
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle,
 *         ESP_ERR_TIMEOUT if the datapath did not come up in time,
 *         ESP_FAIL if the peer rejected the datapath request
 */
esp_err_t wifi_aware_connect(wa_peer_handle_t peer, uint32_t timeout_ms, wa_endpoint_t *out);

/**
 * @brief Request a NAN datapath to a peer without blocking
 *
 * Returns once the datapath request is sent. Completion is signalled by
 * WA_EVENT_DATAPATH_CONNECTED (or WA_EVENT_DATAPATH_DISCONNECTED on
 * rejection).
 *
 * @param peer Peer to connect to
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle
 */
esp_err_t wifi_aware_connect_async(wa_peer_handle_t peer);

/**
 * @brief Tear down the NAN datapath to a peer
 *
 * @param peer Connected peer
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND for a stale handle,
 *         ESP_ERR_INVALID_STATE if no datapath is up
 */
esp_err_t wifi_aware_disconnect(wa_peer_handle_t peer);

#ifdef __cplusplus
}
#endif
