/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include <stdbool.h>

/* Set up the BOOT button used for the re-pair flow:
 *   single press -> restart the Wi-Fi Aware service (keep credentials)
 *   long press   -> erase cached pairing credentials and re-pair
 *
 * Only built and used when EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE is enabled,
 * since erasing cached credentials is meaningless without persistent storage. */
void pair_button_init(void);

/* Consume (read and clear) a pending re-pair-with-erase request raised by a
 * long press of the BOOT button. The connect loop calls this before each
 * example_wifi_aware_connect() and passes the result as the erase argument, so
 * the erase intent lives with the button rather than the protocol layer.
 *
 * Returns true if the next connect should erase cached pairing credentials. */
bool pair_button_consume_erase_request(void);
