/*
 * Display, backlight and touch of the tablet boards, see tablet_lcd.h.
 *
 * Framebuffers: the RGB panel driver (components/esp_lcd) owns two PSRAM framebuffers and feeds
 * the panel from them through bounce buffers. One framebuffer is on screen, the PPA writes the next
 * picture into the other one (s_back), then esp_lcd_panel_draw_bitmap() with that framebuffer only
 * flips. The old one is still read by the bounce buffer ISR until the frame ends
 * (on_frame_buf_complete), so the next picture waits for that before it is written there.
 *
 * Rotation: landscape picture (x, y), TABLET_W x TABLET_H, to panel (px, py), 720 x 1280:
 *   90 degrees counter-clockwise (default):  px = y,              py = TABLET_W - 1 - x
 *   270 degrees (CONFIG_TABLET_ROTATE_270):  px = TABLET_H - 1 - y, py = x
 */
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/ledc.h"
#include "driver/ppa.h"
#include "esp_attr.h"
#include "esp_board_manager_includes.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "hal/axi_icm_ll.h"
#include "tablet_lcd.h"
#include "tablet_ui.h"
#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
#include "esp_lcd_touch.h"
#endif

static const char *TAG = "tablet_lcd";

#if CONFIG_TABLET_ROTATE_270
#define ROTATION_DEG 270
#else
#define ROTATION_DEG 90
#endif

#define PANEL_POWER_DEVICE  "panel_power"
#define LCD_INIT_CORE       1
#define FLIP_TIMEOUT_MS     100
#define TOUCH_TASK_CORE     0
#define TOUCH_POLL_MS       20      /* the GT911 gives false reports when read faster */
#define TOUCH_MAX           5
/* AXI QoS regulator of the 2D-DMA (PPA), see tablet_lcd_init() */
#define DMA2D_QOS_BURSTINESS    8
#define DMA2D_QOS_PEAK_LEVEL    3   /* 1/16 */
#define DMA2D_QOS_RATE_LEVEL    7   /* 1/256 */
/* Sources up to this size (the classic 320x200 / 320x240 games) are presented whole and with an
 * unthrottled PPA, see big_source() */
#define SMALL_SRC_W             320
#define SMALL_SRC_H             240

static esp_lcd_panel_handle_t s_panel;
static volatile bool s_stats_paused;    /* development link: no periodic statistics log */
static void apply_ppa_burst(void);
static uint16_t *s_fb[2];
static size_t s_fb_size;
static int s_pw, s_ph;                  /* panel size, 720 x 1280 */
static int s_back;                      /* framebuffer that is not on screen */
static uint32_t s_fb_geom[2];           /* letterbox geometry drawn into each framebuffer, 0 = unknown */
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_flip_sem;
static volatile bool s_flip_pending;
static bool s_flip_timeout_logged;
static ppa_client_handle_t s_ppa;
static bool s_ui_active, s_ui_shown;
static esp_err_t s_init_ret = ESP_FAIL;

static IRAM_ATTR bool on_frame_done(esp_lcd_panel_handle_t panel, const esp_lcd_rgb_panel_event_data_t *edata,
                                    void *user_ctx)
{
    (void)panel; (void)edata; (void)user_ctx;
    if (!s_flip_pending) {
        return false;
    }
    s_flip_pending = false;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_flip_sem, &woken);
    return woken == pdTRUE;
}

/* The framebuffer s_back may be written once the last flip is on screen */
static void wait_flip(void)
{
    if (!s_flip_pending) {
        return;
    }
    if (xSemaphoreTake(s_flip_sem, pdMS_TO_TICKS(FLIP_TIMEOUT_MS)) != pdTRUE) {
        s_flip_pending = false;
        if (!s_flip_timeout_logged) {
            s_flip_timeout_logged = true;
            ESP_LOGW(TAG, "No frame complete event within %d ms (logged once)", FLIP_TIMEOUT_MS);
        }
    }
}

static void flip(void)
{
    xSemaphoreTake(s_flip_sem, 0);      /* drop a stale give */
    esp_err_t ret = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, s_pw, s_ph, s_fb[s_back]);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "flip failed: %s", esp_err_to_name(ret));
        return;
    }
    s_flip_pending = true;
    s_back ^= 1;
}

/* 4:3 for 320x200 and 640x400 pictures (games made for 4:3 monitors with non-square pixels) */
static volatile bool s_aspect;

void tablet_lcd_set_aspect(bool on)
{
    s_aspect = on;
}

bool tablet_lcd_get_aspect(void)
{
    return s_aspect;
}

/* Full screen: every picture stretched to the whole screen, aspect ratio ignored */
static volatile bool s_stretch;

void tablet_lcd_set_stretch(bool on)
{
    s_stretch = on;
}

bool tablet_lcd_get_stretch(void)
{
    return s_stretch;
}

static bool aspect_applies(int w, int h)
{
    return s_aspect && (h == 200 || h == 400) && w * 3 > h * 4;
}

/* Placement and PPA scale factors (in 1/16, the step of the PPA) of a w x h picture in dw x dh */
static void fit_scales(int w, int h, int dw, int dh, int *ox, int *oy, int *ow, int *oh, int *sx16, int *sy16)
{
    if (w <= 0 || h <= 0) {
        *ox = *oy = 0; *ow = dw; *oh = dh;
        *sx16 = *sy16 = 16;
        return;
    }
    int sx = dw * 16 / w;
    int sy = dh * 16 / h;
    if (s_stretch) {
        /* each axis on its own */
    } else if (aspect_applies(w, h)) {
        /* rows 1.2x as high as the columns are wide: 320x200 shows as 320x240 */
        if (sy * 5 > sx * 6) {
            sy = sx * 6 / 5;            /* width limited */
        } else {
            sx = (sy * 5 * 2 + 6) / 12; /* height limited: nearest step */
        }
    } else if (sy < sx) {
        sx = sy;
    } else {
        sy = sx;
    }
    sx = sx < 1 ? 1 : sx;
    sy = sy < 1 ? 1 : sy;
    *sx16 = sx;
    *sy16 = sy;
    *ow = w * sx / 16;
    *oh = h * sy / 16;
    *ox = (dw - *ow) / 2;
    *oy = (dh - *oh) / 2;
}

void tablet_lcd_fit(int w, int h, int dw, int dh, int *ox, int *oy, int *ow, int *oh)
{
    int sx16, sy16;
    fit_scales(w, h, dw, dh, ox, oy, ow, oh, &sx16, &sy16);
}

void tablet_lcd_viewport(int w, int h, int *ox, int *oy, int *ow, int *oh)
{
    tablet_lcd_fit(w, h, TABLET_W, TABLET_H, ox, oy, ow, oh);
}

static esp_err_t ppa_to_panel_rows(const uint16_t *src, int w, int h, int in_y, int in_h, uint16_t *fb,
                                   int ox, int oy, int ow, int oh, int sx16, int sy16);

/* PPA: src (w x h, landscape) scaled by sx16/16 x sy16/16 into the panel framebuffer fb, rotated */
static esp_err_t ppa_to_panel(const uint16_t *src, int w, int h, uint16_t *fb, int ox, int oy, int ow, int oh,
                              int sx16, int sy16)
{
    return ppa_to_panel_rows(src, w, h, 0, h, fb, ox, oy, ow, oh, sx16, sy16);
}

/* Last PPA operations, for the dev link "ppalog" command (a hung PPA shows which op it was) */
typedef struct {
    uint32_t n;
    int16_t w, h, in_y, in_h, ox, oy, ow, oh, sx16, sy16;
    int32_t t_start, t_end;             /* ms, t_end -1 while running */
} ppa_log_t;
#define PPA_LOG_N 8
static ppa_log_t s_ppa_log[PPA_LOG_N];
static uint32_t s_ppa_log_n;

void tablet_lcd_ppa_log_line(int i, char *buf, size_t len)
{
    const ppa_log_t *e = &s_ppa_log[(s_ppa_log_n - 1 - i) % PPA_LOG_N];
    snprintf(buf, len, "#%lu src %dx%d rows %d+%d -> out %d,%d %dx%d scale %d/16,%d/16 t %ld..%ld",
             (unsigned long)e->n, e->w, e->h, e->in_y, e->in_h, e->ox, e->oy, e->ow, e->oh, e->sx16, e->sy16,
             (long)e->t_start, (long)e->t_end);
}

/* Same for the rows in_y .. in_y + in_h - 1 of src only (oy/oh: where these rows end up) */
static esp_err_t ppa_pass(const uint16_t *src, int w, int h, int in_y, int in_h, uint16_t *fb,
                          int ox, int oy, int ow, int oh, int sx16, int sy16)
{
    ppa_srm_oper_config_t op;
    memset(&op, 0, sizeof(op));
    op.in.buffer = src;
    op.in.pic_w = w;
    op.in.pic_h = h;
    op.in.block_w = w;
    op.in.block_h = in_h;
    op.in.block_offset_y = in_y;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = fb;
    op.out.buffer_size = s_fb_size;
    op.out.pic_w = s_pw;
    op.out.pic_h = s_ph;
    op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
#if CONFIG_TABLET_ROTATE_270
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_270;
    op.out.block_offset_x = TABLET_H - oy - oh;
    op.out.block_offset_y = ox;
#else
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_90;
    op.out.block_offset_x = oy;
    op.out.block_offset_y = TABLET_W - ox - ow;
#endif
    op.scale_x = (float)sx16 / 16.0f;
    op.scale_y = (float)sy16 / 16.0f;
    op.mode = PPA_TRANS_MODE_BLOCKING;
    ppa_log_t *e = &s_ppa_log[s_ppa_log_n % PPA_LOG_N];
    *e = (ppa_log_t){ .n = s_ppa_log_n, .w = w, .h = h, .in_y = in_y, .in_h = in_h, .ox = ox, .oy = oy, .ow = ow,
                      .oh = oh, .sx16 = sx16, .sy16 = sy16, .t_start = esp_timer_get_time() / 1000, .t_end = -1 };
    s_ppa_log_n++;
    esp_err_t ret = ppa_do_scale_rotate_mirror(s_ppa, &op);
    e->t_end = esp_timer_get_time() / 1000;
    return ret;
}

static int s_qos_big;                   /* regulator state, see qos_for_source() */

/* With the AXI QoS regulator on, a block of more than 32 source rows (one PPA macro block) that
 * leaves 1 to 3 rows over (34, 66, 385, 386, 387, 418, 450 rows: x1.5, rotated, 640 wide) hangs
 * the PPA: the scaled output is never finished, the 2D-DMA never reports the end and the caller
 * waits forever. It is the leftover block bug the driver works around (DIG-734, macro block
 * order bypass), but its threshold is too small with the regulator on: it only covers 1 row
 * over (and not with every IDF version). The same passes are fine with the regulator off, and
 * so are 4+ rows over and blocks of up to 3 rows (development link "ppatest"; details in
 * ppa_qos_hang_issue.md). Such blocks are passed in two parts:
 * the whole macro blocks, then the rows over (32 rows end on a whole output row for every
 * scale, sy16 / 16 * 32). */
static esp_err_t ppa_to_panel_rows(const uint16_t *src, int w, int h, int in_y, int in_h, uint16_t *fb,
                                   int ox, int oy, int ow, int oh, int sx16, int sy16)
{
    int rest = in_h % 32;
    if (s_qos_big == 1 && in_h > 32 && rest >= 1 && rest <= 3) {
        int part = in_h - rest;
        int part_oh = part * sy16 / 16;
        esp_err_t ret = ppa_pass(src, w, h, in_y, part, fb, ox, oy, ow, part_oh, sx16, sy16);
        if (ret != ESP_OK) {
            return ret;
        }
        return ppa_pass(src, w, h, in_y + part, rest, fb, ox, oy + part_oh, ow, oh - part_oh, sx16, sy16);
    }
    return ppa_pass(src, w, h, in_y, in_h, fb, ox, oy, ow, oh, sx16, sy16);
}

static void clear_fb(int i)
{
    memset(s_fb[i], 0, s_fb_size);
    esp_cache_msync(s_fb[i], s_fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

/* Large sources (Broken Sword: 640x480) need the throttled PPA and the partial presents: their
 * full passes come often (scrolling) and take long enough to starve the bounce buffer refill.
 * Small ones are scaled about 3.6x: the partial blocks leave visible seams there (the scaler
 * has no neighbour rows at a block edge), and the throttle makes their presents slow, while
 * their full passes did not disturb the panel much. */
static bool big_source(int w, int h)
{
    return w > SMALL_SRC_W || h > SMALL_SRC_H;
}

/* Partial updates: every present gets a number; each framebuffer remembers the present it holds
 * and the source size of that picture. The back framebuffer holds the picture before the last
 * one, so a present only needs the rows that changed in the last present plus its own. */
static uint32_t s_seq;                  /* number of the last present */
static uint32_t s_fb_seq[2];            /* present held by each framebuffer, 0 = unknown */
static uint32_t s_fb_src[2];            /* source w << 16 | h of that present */
static int s_last_y0, s_last_y1;        /* source rows that changed in the last present */

/* Draws the source rows y0..y1-1 that changed (the whole picture if the back framebuffer does not
 * hold the picture before the last one) into the back framebuffer, letterboxed */
static esp_err_t render_back(const uint16_t *src, int w, int h, int y0, int y1)
{
    int ox, oy, ow, oh, sx16, sy16;
    fit_scales(w, h, TABLET_W, TABLET_H, &ox, &oy, &ow, &oh, &sx16, &sy16);
    const uint32_t geom = ((uint32_t)ow << 16) | (uint32_t)oh;
    const uint32_t wh = ((uint32_t)w << 16) | (uint32_t)h;
    bool partial = big_source(w, h) && s_fb_geom[s_back] == geom && s_fb_seq[s_back] && s_fb_seq[s_back] + 1 == s_seq &&
                   s_fb_src[s_back] == wh && s_fb_src[s_back ^ 1] == wh;
    if (s_fb_geom[s_back] != geom) {
        clear_fb(s_back);               /* black bars around the new picture size */
        s_fb_geom[s_back] = geom;
    }
    esp_err_t ret = ESP_OK;
    if (partial) {
        int a = y0 < s_last_y0 ? y0 : s_last_y0;
        int b = y1 > s_last_y1 ? y1 : s_last_y1;
        /* Whole PPA macro blocks (32 rows; 16 with the smaller block size divides that): a block
         * that leaves a few rows over (386 rows: 12 x 32 + 2) can hang the PPA, the scaled output
         * is never finished and the DMA never reports the end (the driver's DIG-734 workaround
         * does not catch every case). 32 is also a whole number of scale steps for every scale:
         * source row r starts at output row r * sy16 / 16, exactly when r is a multiple of
         * 16 / gcd(sy16, 16). Full pictures only have rows over at the bottom, which is fine. */
        const int step = 32;
        a = a / step * step;
        b = (b + step - 1) / step * step;
        b = b > h ? h : b;
        if (a < b) {                    /* else the back framebuffer is up to date */
            int out_y = oy + a * sy16 / 16;
            int out_h = (b == h ? oy + oh : oy + b * sy16 / 16) - out_y;
            ret = ppa_to_panel_rows(src, w, h, a, b - a, s_fb[s_back], ox, out_y, ow, out_h, sx16, sy16);
        }
    } else {
        ret = ppa_to_panel(src, w, h, s_fb[s_back], ox, oy, ow, oh, sx16, sy16);
    }
    s_fb_seq[s_back] = ret == ESP_OK ? ++s_seq : 0;
    s_fb_src[s_back] = wh;
    s_last_y0 = y0;
    s_last_y1 = y1;
    return ret;
}

/* AXI QoS regulator of the 2D-DMA port: on with the settings above, or off. Same command
 * sequence as axi_icm_ll_set_qos_burstiness(), which can only switch it on. */
static void dma2d_qos(bool on)
{
    for (int rw = 0; rw < 2; rw++) {
        if (on) {
            axi_icm_ll_set_qos_burstiness(AXI_ICM_MASTER_DMA2D, DMA2D_QOS_BURSTINESS, (axi_icm_ll_access_type_t)rw);
            axi_icm_ll_set_qos_peak_transaction_rate(AXI_ICM_MASTER_DMA2D, DMA2D_QOS_PEAK_LEVEL, DMA2D_QOS_RATE_LEVEL,
                                                     (axi_icm_ll_access_type_t)rw);
        } else {
            while (AXI_ICM_QOS.cmd.reg_axi_cmd_en);
            AXI_ICM_QOS.data.val = (DMA2D_QOS_BURSTINESS - 1) << 16;    /* bit 0: regulator enable */
            AXI_ICM_QOS.cmd.reg_axi_rd_wr_cmd = 1;
            AXI_ICM_QOS.cmd.reg_rd_wr_chan = rw;
            AXI_ICM_QOS.cmd.reg_axi_master_port = AXI_ICM_MASTER_DMA2D;
            AXI_ICM_QOS.cmd.reg_axi_cmd = 0;
            AXI_ICM_QOS.cmd.reg_axi_cmd_en = 1;
            while (AXI_ICM_QOS.cmd.reg_axi_cmd_en);
        }
    }
}

/* Switches the regulator when the source size class changes (in between, the development
 * link's "qos" command can try other settings) */
static int s_qos_big = -1;

static void qos_for_source(int w, int h)
{
    int big = big_source(w, h);
    if (big != s_qos_big) {
        dma2d_qos(big);
        s_qos_big = big;
    }
}

/* Development link "ppatest": one scale/rotate pass of the rows in_y .. in_y + in_h - 1 of a
 * 640x480 test picture (x1.5, rotated like the panel) into a buffer of its own, regulator on
 * (qos 1), off (0) or as it is (-1). Returns the time in ms, -1 if the PPA did not finish within
 * timeout_ms (it stays hung then: reboot), -2 on other errors. */
static SemaphoreHandle_t s_test_done;

static bool ppa_test_done(ppa_client_handle_t c, ppa_event_data_t *e, void *user)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_test_done, &woken);
    return woken == pdTRUE;
}

int tablet_lcd_ppa_test(int in_y, int in_h, int qos, int timeout_ms)
{
    const int w = 640, h = 480, sx16 = 24, sy16 = 24;
    if (in_y < 0 || in_h <= 0 || in_y + in_h > h || !s_panel) {
        return -2;
    }
    if (!s_test_done) {
        s_test_done = xSemaphoreCreateBinary();
    }
    size_t in_size = w * h * 2, out_size = (size_t)s_pw * s_ph * 2;
    uint16_t *src = heap_caps_aligned_calloc(128, 1, in_size, MALLOC_CAP_SPIRAM);
    uint16_t *dst = heap_caps_aligned_calloc(128, 1, out_size, MALLOC_CAP_SPIRAM);
    ppa_client_handle_t c = NULL;
    ppa_client_config_t cfg = { .oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_32 };
    if (!src || !dst || ppa_register_client(&cfg, &c) != ESP_OK) {
        free(src);
        free(dst);
        return -2;
    }
    ppa_event_callbacks_t cbs = { .on_trans_done = ppa_test_done };
    ppa_client_register_event_callbacks(c, &cbs);
    for (int i = 0; i < w * h; i++) {
        src[i] = (uint16_t)(i * 2654435761u >> 16);
    }
    esp_cache_msync(src, in_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    int ox = (TABLET_W - w * sx16 / 16) / 2, ow = w * sx16 / 16;
    int oy = in_y * sy16 / 16, oh = in_h * sy16 / 16;
    (void)ow;                           /* only used for one rotation */
    ppa_srm_oper_config_t op;
    memset(&op, 0, sizeof(op));
    op.in.buffer = src;
    op.in.pic_w = w;
    op.in.pic_h = h;
    op.in.block_w = w;
    op.in.block_h = in_h;
    op.in.block_offset_y = in_y;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = dst;
    op.out.buffer_size = out_size;
    op.out.pic_w = s_pw;
    op.out.pic_h = s_ph;
    op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
#if CONFIG_TABLET_ROTATE_270
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_270;
    op.out.block_offset_x = TABLET_H - oy - oh;
    op.out.block_offset_y = ox;
#else
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_90;
    op.out.block_offset_x = oy;
    op.out.block_offset_y = TABLET_W - ox - ow;
#endif
    op.scale_x = sx16 / 16.0f;
    op.scale_y = sy16 / 16.0f;
    op.mode = PPA_TRANS_MODE_NON_BLOCKING;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (qos >= 0) {
        dma2d_qos(qos);
        s_qos_big = -1;                 /* the next present sets it again */
    }
    xSemaphoreTake(s_test_done, 0);
    int64_t t = esp_timer_get_time();
    int ret = -2;
    if (ppa_do_scale_rotate_mirror(c, &op) == ESP_OK) {
        ret = xSemaphoreTake(s_test_done, pdMS_TO_TICKS(timeout_ms)) ? (int)((esp_timer_get_time() - t) / 1000) : -1;
    }
    xSemaphoreGive(s_lock);
    if (ret != -1) {                    /* a hung transaction still uses them */
        ppa_unregister_client(c);
        free(src);
        free(dst);
    }
    return ret;
}

esp_err_t tablet_lcd_present_rows(const uint16_t *src, int w, int h, int y0, int y1)
{
    if (!s_panel || !src) {
        return ESP_ERR_INVALID_STATE;
    }
    y0 = y0 < 0 ? 0 : y0;
    y1 = y1 > h ? h : y1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (!s_ui_active) {
        apply_ppa_burst();
        wait_flip();
        qos_for_source(w, h);           /* the PPA is idle here */
        ret = render_back(src, w, h, y0, y1);
        if (ret == ESP_OK) {
            flip();
        }
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t tablet_lcd_present(const uint16_t *src, int w, int h)
{
    return tablet_lcd_present_rows(src, w, h, 0, h);
}

esp_err_t tablet_lcd_scale_to(const uint16_t *src, int w, int h, uint16_t *dst, int dw, int dh, size_t dst_size)
{
    if (!s_ppa || !src || !dst) {
        return ESP_ERR_INVALID_STATE;
    }
    int ox, oy, ow, oh, sx16, sy16;
    fit_scales(w, h, dw, dh, &ox, &oy, &ow, &oh, &sx16, &sy16);
    memset(dst, 0, (size_t)dw * dh * sizeof(uint16_t));
    esp_cache_msync(dst, dst_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    ppa_srm_oper_config_t op;
    memset(&op, 0, sizeof(op));
    op.in.buffer = src;
    op.in.pic_w = w;
    op.in.pic_h = h;
    op.in.block_w = w;
    op.in.block_h = h;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = dst;
    op.out.buffer_size = dst_size;
    op.out.pic_w = dw;
    op.out.pic_h = dh;
    op.out.block_offset_x = ox;
    op.out.block_offset_y = oy;
    op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
    op.scale_x = (float)sx16 / 16.0f;
    op.scale_y = (float)sy16 / 16.0f;
    op.mode = PPA_TRANS_MODE_BLOCKING;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = ppa_do_scale_rotate_mirror(s_ppa, &op);
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t tablet_lcd_ui_begin(void)
{
    ESP_RETURN_ON_FALSE(s_panel, ESP_ERR_INVALID_STATE, TAG, "display not initialized");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = s_ui_active ? ESP_ERR_INVALID_STATE : ESP_OK;
    s_ui_active = true;
    s_ui_shown = false;
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t tablet_lcd_ui_present_rows(const uint16_t *src, int y1, int y2)
{
    y1 = y1 < 0 ? 0 : y1;
    y2 = y2 > TABLET_H - 1 ? TABLET_H - 1 : y2;
    if (y2 < y1) {
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_ui_active && s_ui_shown) {
        /* only the changed rows, straight into the framebuffer on screen */
        ret = ppa_to_panel_rows(src, TABLET_W, TABLET_H, y1, y2 - y1 + 1, s_fb[s_back ^ 1],
                                0, y1, TABLET_W, y2 - y1 + 1, 16, 16);
    }
    xSemaphoreGive(s_lock);
    if (ret == ESP_ERR_INVALID_STATE && s_ui_active) {
        return tablet_lcd_ui_present(src);      /* first picture of the session: whole screen */
    }
    return ret;
}

esp_err_t tablet_lcd_ui_present(const uint16_t *src)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_ui_active) {
        if (!s_ui_shown) {
            /* First picture: into the free framebuffer, the game picture stays in the other one */
            wait_flip();
            ret = ppa_to_panel(src, TABLET_W, TABLET_H, s_fb[s_back], 0, 0, TABLET_W, TABLET_H, 16, 16);
            s_fb_geom[s_back] = 0;
            s_fb_seq[s_back] = 0;
            if (ret == ESP_OK) {
                flip();
                s_ui_shown = true;
            }
        } else {
            /* Updates go straight into the framebuffer on screen */
            ret = ppa_to_panel(src, TABLET_W, TABLET_H, s_fb[s_back ^ 1], 0, 0, TABLET_W, TABLET_H, 16, 16);
        }
    }
    xSemaphoreGive(s_lock);
    return ret;
}

void tablet_lcd_ui_end(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ui_active && s_ui_shown) {
        wait_flip();
        flip();                         /* back to the framebuffer with the game picture */
    }
    s_ui_active = false;
    s_ui_shown = false;
    xSemaphoreGive(s_lock);
}

/* ---- Backlight ---------------------------------------------------------------------------- */

#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
static periph_ledc_handle_t *s_ledc;
static uint32_t s_max_duty;
#endif

esp_err_t tablet_backlight_set(int percent)
{
#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
    if (!esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS)) {
        return ESP_OK;
    }
    if (!s_ledc) {
        ESP_RETURN_ON_ERROR(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS),
                            TAG, "initialize LCD brightness device failed");
        periph_ledc_handle_t *handle = NULL;
        ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS,
                                                                (void **)&handle),
                            TAG, "get LCD brightness handle failed");
        dev_ledc_ctrl_config_t *brightness_config = NULL;
        ESP_RETURN_ON_ERROR(esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS,
                                                                (void **)&brightness_config),
                            TAG, "get LCD brightness config failed");
        periph_ledc_config_t *ledc_config = NULL;
        ESP_RETURN_ON_ERROR(esp_board_manager_get_periph_config(brightness_config->ledc_name,
                                                                (void **)&ledc_config),
                            TAG, "get LCD backlight LEDC config failed");
        s_max_duty = (1U << ledc_config->duty_resolution) - 1;
        s_ledc = handle;
    }
    percent = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    const uint32_t duty = (uint32_t)percent * s_max_duty / 100;
    ESP_RETURN_ON_ERROR(ledc_set_duty(s_ledc->speed_mode, s_ledc->channel, duty), TAG, "set backlight duty");
    ESP_RETURN_ON_ERROR(ledc_update_duty(s_ledc->speed_mode, s_ledc->channel), TAG, "update backlight duty");
#else
    (void)percent;
#endif
    return ESP_OK;
}

/* ---- Init --------------------------------------------------------------------------------- */

static esp_err_t lcd_init_impl(void)
{
#if !CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
    ESP_LOGE(TAG, "Selected Board Manager board has no display_lcd device");
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (esp_board_manager_check_name(PANEL_POWER_DEVICE)) {
        esp_err_t ret = esp_board_manager_init_device_by_name(PANEL_POWER_DEVICE);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "%s init failed: %s", PANEL_POWER_DEVICE, esp_err_to_name(ret));
        }
    }
    ESP_RETURN_ON_ERROR(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD),
                        TAG, "initialize display_lcd failed");
    dev_display_lcd_handles_t *display = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&display),
                        TAG, "get display_lcd handle failed");
    ESP_RETURN_ON_FALSE(display && display->panel_handle, ESP_ERR_INVALID_STATE, TAG, "invalid panel handle");
    dev_display_lcd_config_t *cfg = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&cfg),
                        TAG, "get display_lcd config failed");
    s_pw = cfg->lcd_width;
    s_ph = cfg->lcd_height;
    ESP_RETURN_ON_FALSE(s_pw == TABLET_H && s_ph == TABLET_W, ESP_ERR_INVALID_SIZE, TAG,
                        "panel is %dx%d, expected %dx%d (portrait)", s_pw, s_ph, TABLET_H, TABLET_W);
    void *fb0 = NULL, *fb1 = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_rgb_panel_get_frame_buffer(display->panel_handle, 2, &fb0, &fb1), TAG,
                        "the panel needs two framebuffers (num_fbs: 2)");
    ESP_RETURN_ON_FALSE(fb0 && fb1, ESP_ERR_INVALID_STATE, TAG, "no framebuffers");
    s_fb[0] = (uint16_t *)fb0;
    s_fb[1] = (uint16_t *)fb1;
    s_fb_size = (size_t)s_pw * s_ph * sizeof(uint16_t);
    clear_fb(0);
    clear_fb(1);

    const esp_lcd_rgb_panel_event_callbacks_t cbs = { .on_frame_buf_complete = on_frame_done };
    ESP_RETURN_ON_ERROR(esp_lcd_rgb_panel_register_event_callbacks(display->panel_handle, &cbs, NULL), TAG,
                        "register frame callback failed");

    /* Framebuffer 0 is on screen after the init */
    s_back = 1;
    s_panel = display->panel_handle;
    ESP_LOGI(TAG, "Panel %dx%d (%s), framebuffers %p %p, landscape %dx%d rotated by %d degrees",
             s_pw, s_ph, cfg->sub_type, fb0, fb1, TABLET_W, TABLET_H, ROTATION_DEG);
    return ESP_OK;
#endif
}

/* Logs the bounce buffer refill statistics of the RGB driver: every 2 s if a refill interrupt
 * came late or a refill took long, otherwise every 10 s. Diagnostic for LCD FIFO underruns. */
static void bb_stats_task(void *arg)
{
    (void)arg;
    int quiet = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_lcd_rgb_bb_stats_t st;
        if (s_stats_paused) continue;       /* the development link reads them */
        if (esp_lcd_rgb_panel_get_bb_stats(s_panel, &st, false) != ESP_OK) continue;
        if (st.bad_frames || st.long_fill || st.cpu_fills || ++quiet >= 5) {
            esp_lcd_rgb_panel_get_bb_stats(s_panel, &st, true);
            if (st.bad_frames) {
                ESP_LOGI(TAG, "frames %u, bad %u (refills %u..%u, expected %u), caught up %u, unmatched %u | max fill %u us (budget %u us), long %u",
                         (unsigned)st.frames, (unsigned)st.bad_frames, (unsigned)st.bad_min, (unsigned)st.bad_max,
                         (unsigned)st.expected, (unsigned)st.caught_up, (unsigned)st.unmatched,
                         (unsigned)st.max_fill_us, (unsigned)st.budget_us, (unsigned)st.long_fill);
            } else {
                ESP_LOGI(TAG, "frames %u, bad 0, caught up %u, unmatched %u | max fill %u us (budget %u us), long %u",
                         (unsigned)st.frames, (unsigned)st.caught_up, (unsigned)st.unmatched,
                         (unsigned)st.max_fill_us, (unsigned)st.budget_us, (unsigned)st.long_fill);
            }
            quiet = 0;
        }
    }
}

/* Applied by the next present (under s_lock): the development link must not wait for s_lock,
 * the graphics task (higher priority) takes it again right after every frame */
static volatile int s_ppa_burst_req;

static void apply_ppa_burst(void)
{
    int bytes = s_ppa_burst_req;
    if (!bytes) {
        return;
    }
    s_ppa_burst_req = 0;
    ppa_client_handle_t c = NULL;
    ppa_client_config_t cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .data_burst_length = (ppa_data_burst_length_t)bytes,
    };
    if (ppa_register_client(&cfg, &c) == ESP_OK) {
        ppa_unregister_client(s_ppa);
        s_ppa = c;
        ESP_LOGI(TAG, "PPA burst length %d", bytes);
    }
}

esp_err_t tablet_lcd_set_ppa_burst(int bytes)
{
    if (bytes != 8 && bytes != 16 && bytes != 32 && bytes != 64 && bytes != 128) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ppa_burst_req = bytes;
    return ESP_OK;
}

void tablet_lcd_stats_pause(bool pause)
{
    s_stats_paused = pause;
}

const uint16_t *tablet_lcd_front_fb(int *pw, int *ph)
{
    *pw = s_pw;
    *ph = s_ph;
    return s_fb[0] ? s_fb[s_back ^ 1] : NULL;
}

void tablet_lcd_stats_line(char *buf, size_t len, bool reset)
{
    esp_lcd_rgb_bb_stats_t st;
    if (!s_panel || esp_lcd_rgb_panel_get_bb_stats(s_panel, &st, reset) != ESP_OK) {
        snprintf(buf, len, "no LCD statistics");
        return;
    }
    snprintf(buf, len, "frames %u, bad %u (refills %u..%u, expected %u), caught up %u, unmatched %u | max fill %u us (budget %u us), long %u",
             (unsigned)st.frames, (unsigned)st.bad_frames, (unsigned)st.bad_min, (unsigned)st.bad_max,
             (unsigned)st.expected, (unsigned)st.caught_up, (unsigned)st.unmatched,
             (unsigned)st.max_fill_us, (unsigned)st.budget_us, (unsigned)st.long_fill);
}

static void lcd_init_task(void *arg)
{
    s_init_ret = lcd_init_impl();
    xTaskNotifyGive((TaskHandle_t)arg);
    vTaskDelete(NULL);
}

esp_err_t tablet_lcd_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_flip_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_lock && s_flip_sem, ESP_ERR_NO_MEM, TAG, "no memory for locks");
    tablet_backlight_set(0);

    /* The panel interrupts are allocated on the core that runs the init */
    BaseType_t ok = xTaskCreatePinnedToCore(lcd_init_task, "lcd_init", 8192, xTaskGetCurrentTaskHandle(), 5, NULL,
                                            LCD_INIT_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create LCD init task failed");
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    ESP_RETURN_ON_ERROR(s_init_ret, TAG, "LCD init failed");

    /* The PPA (2D-DMA) must not take the PSRAM from the bounce buffer refill: unthrottled, a
     * full-screen PPA pass (scaled 640x480 -> 1280x720, rotated: 0.6 MB read, 1.8 MB written in
     * short rotated bursts) slowed the refill copy so much that up to half of the frames had late
     * refills (Broken Sword intro and menus). The AXI interconnect's regulator for the 2D-DMA
     * port limits it to a peak of 1/16 and an average of 1/256 transactions per cycle, with a
     * token bucket of 8: a full PPA pass takes 55 ms instead of 21 ms, and there are no late
     * refills even while Broken Sword scrolls (every frame a full PPA pass, about 15 per second).
     * An average of 1/128 (29 ms) was fine for the intro but left 10-25 % late frames while
     * scrolling; the peak level and the bucket size made no difference. Partial presents (see
     * render_back) only pass the changed rows, mostly a few ms. Only for sources larger than
     * 320x240: tablet_lcd_present_rows() switches it off for the small ones (big_source()).
     * The development link's "qos" command changes it at run time. */
    dma2d_qos(true);
    s_qos_big = 1;

    /* Short PPA bursts leave PSRAM bandwidth to the cache line fills of the LCD bounce buffer
     * interrupt (the default is 128 bytes) */
    xTaskCreatePinnedToCore(bb_stats_task, "lcd_stats", 3072, NULL, 1, NULL, 0);

    ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .data_burst_length = PPA_DATA_BURST_LENGTH_32,
    };
    ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_cfg, &s_ppa), TAG, "register PPA client failed");
    return ESP_OK;
}

/* ---- Touch -------------------------------------------------------------------------------- */

static portMUX_TYPE s_touch_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_touch_cnt;
static uint16_t s_touch_x[TOUCH_MAX], s_touch_y[TOUCH_MAX];

static volatile bool s_inject_down;
static volatile uint16_t s_inject_x, s_inject_y;

void tablet_touch_inject(bool down, uint16_t x, uint16_t y)
{
    portENTER_CRITICAL(&s_touch_mux);
    s_inject_x = x < TABLET_W ? x : TABLET_W - 1;
    s_inject_y = y < TABLET_H ? y : TABLET_H - 1;
    s_inject_down = down;
    portEXIT_CRITICAL(&s_touch_mux);
}

int tablet_touch_get(uint16_t *x, uint16_t *y, int max)
{
    portENTER_CRITICAL(&s_touch_mux);
    if (s_inject_down && max > 0) {
        x[0] = s_inject_x;
        y[0] = s_inject_y;
        portEXIT_CRITICAL(&s_touch_mux);
        return 1;
    }
    int cnt = s_touch_cnt;
    for (int i = 0; i < cnt && i < max; i++) {
        x[i] = s_touch_x[i];
        y[i] = s_touch_y[i];
    }
    portEXIT_CRITICAL(&s_touch_mux);
    return cnt;
}

#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
static esp_lcd_touch_handle_t s_tp;
static uint16_t s_touch_w, s_touch_h;   /* controller coordinate range */

static uint16_t scale_clamp(uint32_t v, uint32_t src, uint32_t dst)
{
    uint32_t r = (src == 0 || src == dst) ? v : v * dst / src;
    return (uint16_t)(r >= dst ? dst - 1 : r);
}

static void touch_task(void *arg)
{
    (void)arg;
    esp_lcd_touch_point_data_t raw[TOUCH_MAX];
    uint16_t lx[TOUCH_MAX], ly[TOUCH_MAX];
    while (1) {
        uint8_t cnt = 0;
        if (esp_lcd_touch_read_data(s_tp) == ESP_OK && esp_lcd_touch_get_data(s_tp, raw, &cnt, TOUCH_MAX) == ESP_OK) {
            if (cnt > TOUCH_MAX) {
                cnt = TOUCH_MAX;
            }
            for (int i = 0; i < cnt; i++) {
                const uint16_t px = scale_clamp(raw[i].x, s_touch_w, s_pw);
                const uint16_t py = scale_clamp(raw[i].y, s_touch_h, s_ph);
#if CONFIG_TABLET_ROTATE_270
                lx[i] = py;
                ly[i] = (uint16_t)(TABLET_H - 1 - px);
#else
                lx[i] = (uint16_t)(TABLET_W - 1 - py);
                ly[i] = px;
#endif
            }
            if (tablet_ui_touch(cnt, lx, ly)) {
                cnt = 0;                /* the menu has the contacts */
            }
            portENTER_CRITICAL(&s_touch_mux);
            s_touch_cnt = cnt;
            memcpy(s_touch_x, lx, sizeof(lx));
            memcpy(s_touch_y, ly, sizeof(ly));
            portEXIT_CRITICAL(&s_touch_mux);
        }
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
}
#endif

esp_err_t tablet_touch_init(void)
{
#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
    ESP_RETURN_ON_FALSE(esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_LCD_TOUCH), ESP_ERR_NOT_FOUND, TAG,
                        "board has no lcd_touch device");
    ESP_RETURN_ON_ERROR(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_LCD_TOUCH), TAG,
                        "initialize lcd_touch failed");
    dev_lcd_touch_handles_t *touch = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_LCD_TOUCH, (void **)&touch), TAG,
                        "get lcd_touch handle failed");
    ESP_RETURN_ON_FALSE(touch && touch->touch_handle, ESP_ERR_INVALID_STATE, TAG, "invalid touch handle");
    s_tp = touch->touch_handle;
    dev_lcd_touch_config_t *cfg = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_LCD_TOUCH, (void **)&cfg), TAG,
                        "get lcd_touch config failed");
    s_touch_w = cfg->touch_config.x_max;
    s_touch_h = cfg->touch_config.y_max;
    /* Core 0: keep the I2C interrupt away from the LCD interrupts on core 1 */
    BaseType_t ok = xTaskCreatePinnedToCore(touch_task, "touch", 4096, NULL, 5, NULL, TOUCH_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create touch task failed");
    ESP_LOGI(TAG, "Touch controller %ux%u", s_touch_w, s_touch_h);
    return ESP_OK;
#else
    return ESP_ERR_NOT_FOUND;
#endif
}
