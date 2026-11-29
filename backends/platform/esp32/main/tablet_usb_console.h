/*
 * Console on a TinyUSB CDC-ACM device on the USB OTG 2.0 high-speed port (board v1.2). The USB
 * Serial/JTAG controller of the P4 is fixed to the full-speed PHY (GPIO 24/25), which is not the
 * USB port of the board. Enabled with CONFIG_TINYUSB_CDC_ENABLED (board defaults).
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Call after tablet_lcd_init(): TinyUSB takes internal RAM that the LCD bounce buffers need in
 * one piece. Starts TinyUSB with one CDC-ACM port and redirects stdin/stdout/stderr (and so ESP_LOG and the
 * ScummVM log) to it for all tasks created afterwards. Output without a host is dropped, nothing
 * blocks. ESP_ERR_NOT_SUPPORTED if CDC is not enabled for this board. */
esp_err_t tablet_usb_console_init(void);

#ifdef __cplusplus
}
#endif
