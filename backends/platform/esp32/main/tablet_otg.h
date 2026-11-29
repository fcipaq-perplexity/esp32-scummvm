/*
 * USB storage mode ("Enable OTG" in the on-board menu): stops ScummVM and exposes the SD card as a
 * USB mass storage device on the high-speed USB port (TinyUSB MSC, next to the CDC console).
 * Exposing the card while ScummVM runs is not possible: the PC and ScummVM would both write the
 * FAT file system. The mode ends with a restart (tablet_otg_leave). Needs CONFIG_TINYUSB_MSC_ENABLED.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

bool tablet_otg_available(void);

/* Saves the settings, stops ScummVM and audio, exposes the SD card. Does not return to ScummVM. */
esp_err_t tablet_otg_enter(void);

/* Restarts the board (the PC may have changed the file system under ScummVM) */
void tablet_otg_leave(void);

#ifdef __cplusplus
}
#endif
