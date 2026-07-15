/* Wi-Fi Aware service layer for the UDP server example.
 *
 * Encapsulates the Wi-Fi Aware advertise/pairing lifecycle so the transport
 * (UDP socket) code in udp_server.c stays free of NAN protocol details.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

extern char *s_hostname;

/* Start (or restart) Wi-Fi Aware service advertisement and pairing.
 *
 * Pass true to erase any cached NAN pairing credentials before starting NAN
 * sync (used by the BOOT long-press re-pair flow). */
esp_err_t example_wifi_aware_start(bool erase_previous_pairing);

/* Stop the active advertisement and tear down Wi-Fi Aware. */
esp_err_t example_wifi_aware_stop(void);
