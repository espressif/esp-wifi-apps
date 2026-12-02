/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

typedef void (*pair_button_pre_restart_cb_t)(void);

/* Set up the BOOT button: single press restarts the service, long press erases
 * cached credentials and re-pairs. Only built with persistent storage enabled.
 * pre_restart_cb is called before Wi-Fi Aware is torn down. */
void pair_button_init(pair_button_pre_restart_cb_t pre_restart_cb);
