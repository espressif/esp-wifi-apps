/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* Wi-Fi Aware service layer for the UDP client example.
 *
 * Encapsulates the Wi-Fi Aware discovery/pairing/datapath lifecycle so the
 * transport (UDP socket) code in udp_client.c stays free of NAN protocol
 * details. example_wifi_aware_connect() drives the whole flow synchronously and
 * returns the resolved peer endpoint to the caller.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lwip/inet.h"

/* Run Wi-Fi Aware discovery and (when enabled) pairing, establish the datapath
 * to the matched peer, and block until it is resolved. On success the peer's
 * IPv6 link-local address, service port and the NAN interface index (for
 * sin6_scope_id) are returned via the out-params, any of which may be NULL.
 *
 * Must be called from a normal task (e.g. app_main), never an event handler,
 * because it blocks on the datapath confirm. Tears down any previous session
 * on entry, so it can be called in a loop to reconnect without a manual stop.
 *
 * erase is true to erase cached pairing credentials before starting (a long
 * BOOT press re-pair); ignored when NAN pairing or persistent storage is not
 * built in. */
esp_err_t example_wifi_aware_connect(ip6_addr_t *out_addr, uint16_t *out_port,
                                     uint32_t *out_netif_index, bool erase);

/* Stop the active discovery and tear down Wi-Fi Aware. Idempotent. */
esp_err_t example_wifi_aware_stop(void);

#if CONFIG_ESP_WIFI_NAN_PAIRING
/* Request a service restart from outside the connect loop (e.g. the BOOT
 * button): drops the current datapath so the caller's connect loop re-runs
 * example_wifi_aware_connect(). The erase intent (long-press re-pair) is owned
 * by the button module and read via pair_button_consume_erase_request(). */
void example_wifi_aware_request_pairing(void);
#endif
