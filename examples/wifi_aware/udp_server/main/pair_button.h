#pragma once

/* Set up the BOOT button: single press restarts the service, long press erases
 * cached credentials and re-pairs. Only built with persistent storage enabled. */
void pair_button_init(void);
