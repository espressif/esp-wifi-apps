#pragma once

/* Set up the BOOT button used for the re-pair flow:
 *   single press -> restart the Wi-Fi Aware service (keep credentials)
 *   long press   -> erase cached pairing credentials and re-pair
 *
 * Only built and used when EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE is enabled,
 * since erasing cached credentials is meaningless without persistent storage. */
void pair_button_init(void);
