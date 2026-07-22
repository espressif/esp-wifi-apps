/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

/* Wi-Fi Aware service layer for the UDP server example. */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

extern char *s_hostname;

/* Start (or restart) Wi-Fi Aware advertisement and pairing.
 * Pass true to erase cached pairing credentials first (BOOT long-press). */
esp_err_t example_wifi_aware_start(bool erase_previous_pairing);

/* Stop the active advertisement and tear down Wi-Fi Aware. */
esp_err_t example_wifi_aware_stop(void);
