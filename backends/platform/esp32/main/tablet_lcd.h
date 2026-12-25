/*
 * Display of the tablet boards: 720x1280 RGB panel (Board Manager device display_lcd) used in
 * landscape. Everything above this layer works in landscape coordinates (TABLET_W x TABLET_H);
 * the PPA scales and rotates pictures into the two framebuffers of the RGB panel.
 *
 * Owned by one lock: game frames, the on-board menu and overlay scaling never touch the
 * framebuffers or the PPA at the same time. While the menu is open, game frames are dropped.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TABLET_W 1280
#define TABLET_H 720

/* Panel power, panel init (on core 1, so its interrupts stay there), PPA. Backlight off. */
esp_err_t tablet_lcd_init(void);

/* Shows an RGB565 picture (packed rows, w x h) scaled to fit the screen, aspect ratio kept,
 * centered with black bars. Waits for the previous flip. ESP_ERR_INVALID_STATE while the menu is open. */
esp_err_t tablet_lcd_present(const uint16_t *src, int w, int h);

/* Same, when only the rows y0..y1-1 of src changed since the last present (same size): the PPA
 * then only redraws those rows (and the ones of the last present, the other framebuffer lacks
 * them). Falls back to the whole picture when the framebuffers do not allow it. */
esp_err_t tablet_lcd_present_rows(const uint16_t *src, int w, int h, int y0, int y1);

/* Aspect ratio correction: 320x200 and 640x400 pictures are shown 4:3 (pixels 1.2x as high as
 * wide, like on the CRT monitors these games were made for) instead of with square pixels.
 * Applies to tablet_lcd_present, tablet_lcd_viewport, tablet_lcd_fit and tablet_lcd_scale_to. */
void tablet_lcd_set_aspect(bool on);
bool tablet_lcd_get_aspect(void);
/* Full screen: pictures are stretched to the whole screen (each axis scaled on its own, aspect
 * ratio and aspect ratio correction ignored). Same functions as above. */
void tablet_lcd_set_stretch(bool on);
bool tablet_lcd_get_stretch(void);

/* Where a w x h picture ends up on the landscape screen (same rule as tablet_lcd_present) */
void tablet_lcd_viewport(int w, int h, int *ox, int *oy, int *ow, int *oh);
/* Same rule for a dw x dh target */
void tablet_lcd_fit(int w, int h, int dw, int dh, int *ox, int *oy, int *ow, int *oh);

/* Scales a w x h RGB565 picture to fit a dw x dh RGB565 buffer (not rotated, aspect kept,
 * borders black). dst must be 128-byte aligned and dst_size (bytes) a multiple of 128. */
esp_err_t tablet_lcd_scale_to(const uint16_t *src, int w, int h, uint16_t *dst, int dw, int dh, size_t dst_size);

/* On-board menu session: begin, present full TABLET_W x TABLET_H RGB565 pictures, end (the game
 * picture comes back). */
esp_err_t tablet_lcd_ui_begin(void);
esp_err_t tablet_lcd_ui_present(const uint16_t *src);
/* Only the rows y1..y2 of the menu picture (faster, e.g. for a slider) */
esp_err_t tablet_lcd_ui_present_rows(const uint16_t *src, int y1, int y2);
void tablet_lcd_ui_end(void);

/* Backlight 0..100 % (Board Manager device lcd_brightness) */
esp_err_t tablet_backlight_set(int percent);

/* Touch controller (Board Manager device lcd_touch). Init starts a polling task on core 0.
 * ESP_ERR_NOT_FOUND if the board has none. */
esp_err_t tablet_touch_init(void);

/* Latest contacts for ScummVM in landscape coordinates (none while the menu owns the touch).
 * Returns the number of contacts, fills at most max points. */
int tablet_touch_get(uint16_t *x, uint16_t *y, int max);

/* Development link (tablet_devlink.c): a remote contact in landscape coordinates that replaces
 * the controller's contacts while down. */
void tablet_touch_inject(bool down, uint16_t x, uint16_t y);

/* Development link: PPA burst length (8..128 bytes) and pausing the periodic statistics log
 * (which resets the statistics) */
esp_err_t tablet_lcd_set_ppa_burst(int bytes);
void tablet_lcd_stats_pause(bool pause);

/* Development link: the framebuffer on screen (panel orientation, RGB565, pw x ph). */
const uint16_t *tablet_lcd_front_fb(int *pw, int *ph);

/* Development link: bounce buffer refill statistics as one line (reset: start a new period; the
 * statistics task's 2 s / 10 s log then covers less). */
void tablet_lcd_stats_line(char *buf, size_t len, bool reset);

/* Entry i (0 = newest) of the log of the last 8 PPA panel operations, one line */
void tablet_lcd_ppa_log_line(int i, char *buf, size_t len);

/* Development link: one PPA pass of rows in_y + in_h of a 640x480 test picture, see tablet_lcd.c */
int tablet_lcd_ppa_test(int in_y, int in_h, int qos, int timeout_ms);

#ifdef __cplusplus
}
#endif
