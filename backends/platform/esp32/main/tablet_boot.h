/*
 * Second firmware: the partition table has two app slots (ota_0: ScummVM, ota_1: e.g. the
 * esp_extended_screen image). The on-board menu switches the boot slot and restarts.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* True if there is another app slot. name (may be NULL) gets the project name of the image in it,
 * or "" if the slot holds no valid image. */
bool tablet_boot_other(char *name, size_t name_size);

/* Makes the other slot the boot slot (verifies the image first). ESP_OK: restart to boot it. */
esp_err_t tablet_boot_select_other(void);

#ifdef __cplusplus
}
#endif
