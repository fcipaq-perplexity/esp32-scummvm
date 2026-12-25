/*
 * Development link on the second USB CDC-ACM port of the high-speed USB port (board v1.2, which
 * has no USB Serial/JTAG and no UART on its USB connector). The first port (ttyACM0) stays the
 * log console, the second one (ttyACM1, interface 2) takes line commands and binary transfers:
 * reboot into the ROM download mode or self-flash ScummVM's app slot, screenshots of the panel,
 * touch and key injection, status. Host side: tools/tabletctl.py.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* After tablet_usb_console_init(). ESP_ERR_NOT_SUPPORTED without a second CDC port. */
esp_err_t tablet_devlink_init(void);

/* Keys from the "key" command, taken by the backend's pollEvent(): name is a key name
 * ("esc", "f5", "space", "a", ...). Implemented in main.cpp; false if the name is unknown. */
bool tablet_devlink_key(const char *name);

/* One line about the running engine (pause state, mixer), for the "eng" command. main.cpp. */
void tablet_devlink_engine_state(char *buf, int len);

#ifdef __cplusplus
}
#endif
