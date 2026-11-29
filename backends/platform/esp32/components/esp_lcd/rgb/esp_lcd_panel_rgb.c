/*
 * SPDX-FileCopyrightText: 2021-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <stdarg.h>
#include <sys/cdefs.h>
#include <sys/param.h>
#include <string.h>
#include "sdkconfig.h"
#if CONFIG_LCD_ENABLE_DEBUG_LOG
// The local log level must be defined before including esp_log.h
// Set the maximum log level for gptimer driver
#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_pm.h"
#include "esp_lcd_panel_interface.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_panel_ops.h"
#include "esp_rom_gpio.h"
#include "soc/soc_caps.h"
#include "esp_clk_tree.h"
#include "hal/dma_types.h"
#include "esp_bit_defs.h"
#include "esp_private/esp_clk_tree_common.h"
#include "esp_private/gdma.h"
#include "esp_private/gdma_link.h"
#include "esp_private/esp_dma_utils.h"
#include "esp_private/periph_ctrl.h"
#include "esp_private/gpio.h"
#include "esp_private/esp_gpio_reserve.h"
#include "esp_psram.h"
#include "esp_lcd_common.h"
#include "esp_cache.h"
#include "esp_memory_utils.h"
#include "hal/lcd_periph.h"
#include "soc/io_mux_reg.h"
#include "hal/lcd_hal.h"
#include "hal/lcd_ll.h"
#include "hal/cache_hal.h"
#include "hal/cache_ll.h"
#include "hal/color_hal.h"
#include "rgb_lcd_rotation_sw.h"
#include "esp_private/sleep_retention.h"
#include "esp_cpu.h"
#include "esp_private/esp_clk.h"
#include "hal/gdma_ll.h"

/* Bounce buffer refill statistics (ScummVM tablet port, see esp_lcd_rgb_panel_get_bb_stats) */
static DRAM_ATTR struct {
    uint32_t last_eof;          /* cycle count at the previous EOF ISR entry */
    uint32_t max_interval;      /* longest time between two EOF ISR entries, cycles */
    uint32_t max_fill;          /* longest refill (memcpy) in the EOF ISR, cycles */
    uint32_t fills;
    uint32_t late_interval;     /* EOF ISR entries later than 1.25 bounce buffer times */
    uint32_t long_fill;         /* refills longer than half a bounce buffer time */
    uint32_t budget;            /* one bounce buffer time, cycles */
    uint32_t deadline;          /* time a refill may take: (number of bounce buffers - 1) x budget */
    uint32_t cpu_fills;         /* refills done by the CPU although the DMA refill is enabled */
    uint32_t frames;            /* frame restarts */
    uint32_t bad_frames;        /* frames with another number of refill interrupts than expected */
    uint32_t bad_min, bad_max;  /* lowest and highest refill count seen in a bad frame */
    uint32_t caught_up;         /* extra refills for EOF interrupts that were merged */
    uint32_t unmatched;         /* EOF descriptor addresses outside the bounce buffer list */
    uint32_t dma_start;         /* cycle count when the running DMA refill was started */
} s_bb_stats;
#include "esp_rom_sys.h"
#include "driver/gptimer.h"

// Duration of the VSYNC phase before the state machine is reprogrammed again
#ifndef RGB_LCD_VSYNC_PHASE_US
#define RGB_LCD_VSYNC_PHASE_US 1500
#endif

// hardware issue workaround
#if CONFIG_IDF_TARGET_ESP32S3
#define RGB_LCD_NEEDS_SEPARATE_RESTART_LINK 1
#endif

#if CONFIG_LCD_RGB_ISR_IRAM_SAFE
#define LCD_RGB_INTR_ALLOC_FLAGS     (ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_INTRDISABLED)
#define LCD_RGB_MEM_ALLOC_CAPS       (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#else
#define LCD_RGB_INTR_ALLOC_FLAGS     ESP_INTR_FLAG_INTRDISABLED
#define LCD_RGB_MEM_ALLOC_CAPS       MALLOC_CAP_DEFAULT
#endif

#if defined(SOC_GDMA_TRIG_PERIPH_LCD0_BUS) && (SOC_GDMA_TRIG_PERIPH_LCD0_BUS == SOC_GDMA_BUS_AHB)
#define LCD_GDMA_NEW_CHANNEL gdma_new_ahb_channel
#define LCD_GDMA_DESCRIPTOR_ALIGN 4
#elif defined(SOC_GDMA_TRIG_PERIPH_LCD0_BUS) && (SOC_GDMA_TRIG_PERIPH_LCD0_BUS == SOC_GDMA_BUS_AXI)
#define LCD_GDMA_NEW_CHANNEL gdma_new_axi_channel
#define LCD_GDMA_DESCRIPTOR_ALIGN 8
#else
#error "Unsupported GDMA bus type for RGB LCD"
#endif

// Distance between two GDMA link list items (3 words, aligned like the list, see gdma_link.c)
#define LCD_GDMA_LLI_STRIDE ((12 + LCD_GDMA_DESCRIPTOR_ALIGN - 1) & ~(LCD_GDMA_DESCRIPTOR_ALIGN - 1))

#ifdef CONFIG_LCD_RGB_BOUNCE_BUFFER_NUM
#define RGB_LCD_PANEL_BOUNCE_BUF_NUM     CONFIG_LCD_RGB_BOUNCE_BUFFER_NUM // bounce buffer number
#else
#define RGB_LCD_PANEL_BOUNCE_BUF_NUM     2 // bounce buffer number
#endif

ESP_LOG_ATTR_TAG(TAG, "lcd.rgb");

typedef struct esp_rgb_panel_t esp_rgb_panel_t;

static esp_err_t rgb_panel_del(esp_lcd_panel_t *panel);
static esp_err_t rgb_panel_reset(esp_lcd_panel_t *panel);
static esp_err_t rgb_panel_init(esp_lcd_panel_t *panel);
static esp_err_t rgb_panel_draw_bitmap(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end, const void *color_data);
static esp_err_t rgb_panel_invert_color(esp_lcd_panel_t *panel, bool invert_color_data);
static esp_err_t rgb_panel_mirror(esp_lcd_panel_t *panel, bool mirror_x, bool mirror_y);
static esp_err_t rgb_panel_swap_xy(esp_lcd_panel_t *panel, bool swap_axes);
static esp_err_t rgb_panel_set_gap(esp_lcd_panel_t *panel, int x_gap, int y_gap);
static esp_err_t rgb_panel_disp_on_off(esp_lcd_panel_t *panel, bool off);
static esp_err_t lcd_rgb_panel_select_clock_src(esp_rgb_panel_t *rgb_panel, lcd_clock_source_t clk_src);
static esp_err_t lcd_rgb_create_dma_channel(esp_rgb_panel_t *rgb_panel);
static esp_err_t lcd_rgb_panel_init_trans_link(esp_rgb_panel_t *rgb_panel);
static esp_err_t lcd_rgb_panel_configure_gpio(esp_rgb_panel_t *rgb_panel, const esp_lcd_rgb_panel_config_t *panel_config);
static void lcd_rgb_panel_release_gpio(esp_rgb_panel_t *rgb_panel);
static void lcd_rgb_panel_start_transmission(esp_rgb_panel_t *rgb_panel);
static void rgb_lcd_default_isr_handler(void *args);
static esp_err_t lcd_rgb_panel_init_vsync_timer(esp_rgb_panel_t *rgb_panel);
#if CONFIG_LCD_RGB_BOUNCE_DMA
static esp_err_t lcd_rgb_panel_init_bb_dma(esp_rgb_panel_t *rgb_panel);
#endif

struct esp_rgb_panel_t {
    esp_lcd_panel_t base;  // Base class of generic lcd panel
    int panel_id;          // LCD panel ID
    lcd_hal_context_t hal; // Hal layer object
    size_t data_width;     // Number of data lines
    size_t num_fbs;        // Number of frame buffers
    lcd_color_format_t in_color_format;  // Input color format
    lcd_color_format_t out_color_format; // Output color format
    size_t fb_bits_per_pixel; // Frame buffer (the input buffer of the LCD controller) color depth, in bpp
    size_t dma_burst_size;    // DMA transfer burst size
    intr_handle_t intr;       // LCD peripheral interrupt handle
    gptimer_handle_t vsync_timer;            // one-shot timer that ends the VSYNC phase
    volatile bool vsync_phase_active;        // true while the VSYNC phase is running, LCD ISR ignores VSYNC_END then
#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t pm_lock; // Power management lock
#endif
    size_t num_dma_nodes;  // Number of DMA descriptors that used to carry the frame buffer
    gdma_channel_handle_t dma_chan; // DMA channel handle
    gdma_link_list_handle_t dma_fb_links[ESP_RGB_LCD_PANEL_MAX_FB_NUM]; // DMA link lists for multiple frame buffers
    gdma_link_list_handle_t dma_bb_link; // DMA link list for bounce buffer
#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
    gdma_link_list_handle_t dma_restart_link; // DMA link list for restarting the DMA
#endif
    uint8_t *fbs[ESP_RGB_LCD_PANEL_MAX_FB_NUM]; // Frame buffers
    uint8_t *bounce_buffer[RGB_LCD_PANEL_BOUNCE_BUF_NUM]; // Pointer to the bounce buffers
    size_t fb_size;        // Size of frame buffer, in bytes
    size_t bb_size;        // Size of the bounce buffer, in bytes. If not-zero, the driver uses two bounce buffers allocated from internal memory
    uint8_t cur_fb_index;  // Current frame buffer index
    uint8_t bb_fb_index;  // Current frame buffer index which used by bounce buffer
    size_t int_mem_align;  // DMA buffer alignment for internal memory
    size_t ext_mem_align;  // DMA buffer alignment for external memory
    gpio_num_t hsync_gpio_num;    // GPIO used for HSYNC signal
    gpio_num_t vsync_gpio_num;    // GPIO used for VSYNC signal
    gpio_num_t de_gpio_num;       // GPIO used for DE signal, set to -1 if it's not used
    gpio_num_t pclk_gpio_num;     // GPIO used for PCLK signal, set to -1 if it's not used
    gpio_num_t disp_gpio_num;     // GPIO used for display control signal, set to -1 if it's not used
    gpio_num_t data_gpio_nums[LCD_LL_GET(RGB_BUS_WIDTH)]; // GPIOs used for data lines, we keep these GPIOs for action like "invert_color"
    uint64_t gpio_reserve_mask; // GPIOs reserved by this panel, used to revoke the GPIO reservation when the panel is deleted
    uint32_t src_clk_hz;   // Peripheral source clock resolution
    esp_lcd_rgb_timing_t timings;   // RGB timing parameters (e.g. pclk, sync pulse, porch width)
    int bounce_pos_px;              // Position in whatever source material is used for the bounce buffer, in pixels
    size_t bb_nodes;                // DMA descriptors per bounce buffer in dma_bb_link
#if CONFIG_LCD_RGB_BOUNCE_DMA
    gdma_channel_handle_t m2m_tx;   // memory-to-memory DMA that refills the bounce buffers from the frame buffers
    gdma_channel_handle_t m2m_rx;
    gdma_link_list_handle_t m2m_rx_link[RGB_LCD_PANEL_BOUNCE_BUF_NUM]; // one per bounce buffer
    gdma_link_list_handle_t *m2m_tx_link; // one per frame buffer section of bb_size bytes: [fb * m2m_sections + section]
    size_t m2m_sections;            // fb_size / bb_size
    volatile bool m2m_busy;         // a DMA refill is running
    bool m2m_ready;                 // DMA refill set up
#endif
    size_t bb_eof_count;            // record the number we received the DMA EOF event, compare with `expect_eof_count` in the VSYNC_END ISR
    size_t expect_eof_count;        // record the number of DMA EOF event we expected to receive
    esp_lcd_rgb_panel_draw_buf_complete_cb_t on_color_trans_done; // draw buffer completes
    esp_lcd_rgb_panel_frame_buf_complete_cb_t on_frame_buf_complete; // callback used to notify when the bounce buffer finish copying the entire frame
    esp_lcd_rgb_panel_vsync_cb_t on_vsync; // VSYNC event callback
    esp_lcd_rgb_panel_bounce_buf_fill_cb_t on_bounce_empty; // callback used to fill a bounce buffer rather than copying from the frame buffer
    void *user_ctx;                 // Reserved user's data of callback functions
    int x_gap;                      // Extra gap in x coordinate, it's used when calculate the flush window
    int y_gap;                      // Extra gap in y coordinate, it's used when calculate the flush window
    portMUX_TYPE spinlock;          // to protect panel specific resource from concurrent access (e.g. between task and ISR)
    int rotate_mask;                // panel rotate_mask mask, Or'ed of `panel_rotate_mask_t`
    struct {
        uint32_t disp_en_level: 1;       // The level which can turn on the screen by `disp_gpio_num`
        uint32_t stream_mode: 1;         // If set, the LCD transfers data continuously, otherwise, it stops refreshing the LCD when transaction done
        uint32_t fb_in_psram: 1;         // Whether the frame buffer is in PSRAM
        uint32_t need_update_pclk: 1;    // Whether to update the PCLK before start a new transaction
        uint32_t need_restart: 1;        // Whether to restart the LCD controller and the DMA
        uint32_t fb_behind_cache: 1;     // Whether the frame buffer is behind the cache
        uint32_t bb_behind_cache: 1;     // Whether the bounce buffer is behind the cache
        uint32_t user_fb: 1;             // Whether the frame buffer is provided by user
    } flags;
};

static esp_err_t lcd_rgb_panel_alloc_frame_buffers(esp_rgb_panel_t *rgb_panel, const esp_lcd_rgb_panel_config_t *panel_config)
{
    bool fb_in_psram = rgb_panel->flags.fb_in_psram;

    // read the cache line size of internal and external memory, we use this information to check if the allocated memory is behind the cache
    uint32_t int_mem_cache_line_size = cache_hal_get_cache_line_size(CACHE_LL_LEVEL_INT_MEM, CACHE_TYPE_DATA);
    uint32_t ext_mem_cache_line_size = cache_hal_get_cache_line_size(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_DATA);

    // alloc frame buffer
    uint8_t user_fb_count = 0;
    for (int i = 0; i < rgb_panel->num_fbs; i++) {
        if (panel_config->user_fbs[i] != NULL) {
            // Frame buffer is provided by user, no need to allocate
            rgb_panel->flags.user_fb = true;
            // Check user frame buffer DMA accessibility
            if (!esp_ptr_dma_capable(panel_config->user_fbs[i]) && !esp_ptr_dma_ext_capable(panel_config->user_fbs[i])) {
                ESP_RETURN_ON_FALSE(false, ESP_ERR_INVALID_ARG, TAG, "frame buffer %d is not DMA accessible", i);
            }
            // Check if user frame buffer is in PSRAM or internal memory
            if (esp_ptr_external_ram(panel_config->user_fbs[i])) {
                ESP_RETURN_ON_FALSE(((uintptr_t)panel_config->user_fbs[i] & (rgb_panel->ext_mem_align - 1)) == 0,
                                    ESP_ERR_INVALID_ARG, TAG, "frame buffer %d is not aligned to "PRIu32"", i, rgb_panel->ext_mem_align);
                rgb_panel->flags.fb_behind_cache = ext_mem_cache_line_size > 0;
            } else {
                ESP_RETURN_ON_FALSE(((uintptr_t)panel_config->user_fbs[i] & (rgb_panel->int_mem_align - 1)) == 0,
                                    ESP_ERR_INVALID_ARG, TAG, "frame buffer %d is not aligned to "PRIu32"", i, rgb_panel->int_mem_align);
                rgb_panel->flags.fb_behind_cache = int_mem_cache_line_size > 0;
            }
            rgb_panel->fbs[i] = (uint8_t *)panel_config->user_fbs[i];
            user_fb_count++;
        } else {
            // Allocate frame buffer by driver
            if (fb_in_psram) {
                // the allocated buffer is also aligned to the cache line size
                rgb_panel->fbs[i] = heap_caps_aligned_calloc(rgb_panel->ext_mem_align, 1, rgb_panel->fb_size,
                                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
                ESP_RETURN_ON_FALSE(rgb_panel->fbs[i], ESP_ERR_NO_MEM, TAG, "no mem for frame buffer");
                rgb_panel->flags.fb_behind_cache = ext_mem_cache_line_size > 0;
            } else {
                rgb_panel->fbs[i] = heap_caps_aligned_calloc(rgb_panel->int_mem_align, 1, rgb_panel->fb_size,
                                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
                ESP_RETURN_ON_FALSE(rgb_panel->fbs[i], ESP_ERR_NO_MEM, TAG, "no mem for frame buffer");
                rgb_panel->flags.fb_behind_cache = int_mem_cache_line_size > 0;
            }
        }

        // flush data from cache to the physical memory
        if (rgb_panel->flags.fb_behind_cache) {
            esp_cache_msync(rgb_panel->fbs[i], rgb_panel->fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
    }

    if (user_fb_count > 0 && user_fb_count != rgb_panel->num_fbs) {
        ESP_RETURN_ON_FALSE(false, ESP_ERR_INVALID_ARG, TAG, "user frame buffer count conflicts with num_fbs");
    }

    // alloc bounce buffer
    if (rgb_panel->bb_size) {
        for (int i = 0; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
            // bounce buffer must be allocated from internal memory for performance
            rgb_panel->bounce_buffer[i] = heap_caps_aligned_calloc(rgb_panel->int_mem_align, 1, rgb_panel->bb_size,
                                                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
            ESP_RETURN_ON_FALSE(rgb_panel->bounce_buffer[i], ESP_ERR_NO_MEM, TAG, "no mem for bounce buffer");
            if (int_mem_cache_line_size > 0) {
                // flush data from cache to the physical memory
                esp_cache_msync(rgb_panel->bounce_buffer[i], rgb_panel->bb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
                rgb_panel->flags.bb_behind_cache = true;
            }
        }
    }
    rgb_panel->cur_fb_index = 0;
    rgb_panel->bb_fb_index = 0;

    return ESP_OK;
}

static esp_err_t lcd_rgb_panel_destroy(esp_rgb_panel_t *rgb_panel)
{
    // ensure the HW state machine is stopped
    lcd_ll_stop(rgb_panel->hal.dev);
    if (rgb_panel->vsync_timer) {
        gptimer_stop(rgb_panel->vsync_timer);
        gptimer_disable(rgb_panel->vsync_timer);
        gptimer_del_timer(rgb_panel->vsync_timer);
        rgb_panel->vsync_timer = NULL;
    }
    LCD_CLOCK_SRC_ATOMIC() {
        lcd_ll_enable_clock(rgb_panel->hal.dev, false);
    }
    if (rgb_panel->panel_id >= 0) {
        PERIPH_RCC_RELEASE_ATOMIC(soc_lcd_rgb_signals[rgb_panel->panel_id].module, ref_count) {
            if (ref_count == 0) {
                lcd_ll_enable_bus_clock(rgb_panel->panel_id, false);
            }
        }
        lcd_com_remove_device(LCD_COM_DEVICE_TYPE_RGB, rgb_panel->panel_id);
    }
    // release the GPIOs
    lcd_rgb_panel_release_gpio(rgb_panel);
    if (rgb_panel->dma_chan) {
        gdma_disconnect(rgb_panel->dma_chan);
        gdma_del_channel(rgb_panel->dma_chan);
    }
    for (size_t i = 0; i < ESP_RGB_LCD_PANEL_MAX_FB_NUM; i++) {
        if (rgb_panel->fbs[i] && !rgb_panel->flags.user_fb) {
            // Only free frame buffer if it was allocated by the driver
            free(rgb_panel->fbs[i]);
        }
        if (rgb_panel->dma_fb_links[i]) {
            gdma_del_link_list(rgb_panel->dma_fb_links[i]);
        }
    }
    for (int i = 0; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
        if (rgb_panel->bounce_buffer[i]) {
            free(rgb_panel->bounce_buffer[i]);
        }
    }
    if (rgb_panel->dma_bb_link) {
        gdma_del_link_list(rgb_panel->dma_bb_link);
    }
#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
    if (rgb_panel->dma_restart_link) {
        gdma_del_link_list(rgb_panel->dma_restart_link);
    }
#endif
    if (rgb_panel->intr) {
        esp_intr_free(rgb_panel->intr);
    }
#if CONFIG_PM_ENABLE
    if (rgb_panel->pm_lock) {
        esp_pm_lock_release(rgb_panel->pm_lock);
        esp_pm_lock_delete(rgb_panel->pm_lock);
    }
#endif
#if CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
    sleep_retention_power_lock_release();
#endif
    free(rgb_panel);
    return ESP_OK;
}

esp_err_t esp_lcd_new_rgb_panel(const esp_lcd_rgb_panel_config_t *rgb_panel_config, esp_lcd_panel_handle_t *ret_panel)
{
    esp_err_t ret = ESP_OK;
    esp_rgb_panel_t *rgb_panel = NULL;
    ESP_RETURN_ON_FALSE(rgb_panel_config && ret_panel, ESP_ERR_INVALID_ARG, TAG, "invalid parameter");
    size_t data_width = rgb_panel_config->data_width;
    ESP_RETURN_ON_FALSE((data_width > 0) && (data_width <= LCD_LL_GET(RGB_BUS_WIDTH)) && ((data_width % 8) == 0), ESP_ERR_INVALID_ARG,
                        TAG, "unsupported data width %d", data_width);
    ESP_RETURN_ON_FALSE(!(rgb_panel_config->flags.double_fb && rgb_panel_config->flags.no_fb),
                        ESP_ERR_INVALID_ARG, TAG, "double_fb conflicts with no_fb");
    ESP_RETURN_ON_FALSE(!(rgb_panel_config->num_fbs > 0 && rgb_panel_config->num_fbs != 2 && rgb_panel_config->flags.double_fb),
                        ESP_ERR_INVALID_ARG, TAG, "num_fbs conflicts with double_fb");
    ESP_RETURN_ON_FALSE(!(rgb_panel_config->num_fbs > 0 && rgb_panel_config->flags.no_fb),
                        ESP_ERR_INVALID_ARG, TAG, "num_fbs conflicts with no_fb");
    ESP_RETURN_ON_FALSE(!(rgb_panel_config->flags.no_fb && rgb_panel_config->bounce_buffer_size_px == 0),
                        ESP_ERR_INVALID_ARG, TAG, "must set bounce buffer if there's no frame buffer");

    // determine number of framebuffers
    size_t num_fbs = 1;
    if (rgb_panel_config->flags.no_fb) {
        num_fbs = 0;
    } else if (rgb_panel_config->flags.double_fb) {
        num_fbs = 2;
    } else if (rgb_panel_config->num_fbs > 0) {
        num_fbs = rgb_panel_config->num_fbs;
    }
    ESP_RETURN_ON_FALSE(num_fbs <= ESP_RGB_LCD_PANEL_MAX_FB_NUM, ESP_ERR_INVALID_ARG, TAG, "too many frame buffers");

    // by default, we guess the input color format according to the data lines number, usually 16 lines means RGB565, 24 lines means RGB888
    lcd_color_format_t in_color_format = 0;
    if (rgb_panel_config->data_width == 24) {
        in_color_format = LCD_COLOR_FMT_RGB888;
    } else if (rgb_panel_config->data_width == 16) {
        in_color_format = LCD_COLOR_FMT_RGB565;
    }
    // override the color format if it's explicitly specified by the user
    if (rgb_panel_config->in_color_format) {
        in_color_format = rgb_panel_config->in_color_format;
    }
    ESP_RETURN_ON_FALSE(in_color_format != 0, ESP_ERR_INVALID_ARG, TAG, "cannot determine input color format");
    // if out_color_format is not specified, set it the same as in_color_format
    lcd_color_format_t out_color_format = rgb_panel_config->out_color_format ? rgb_panel_config->out_color_format : in_color_format;

    // calculate buffer size
    size_t fb_bits_per_pixel = color_hal_pixel_format_fourcc_get_bit_depth(in_color_format);
    size_t fb_size = rgb_panel_config->timings.h_res * rgb_panel_config->timings.v_res * fb_bits_per_pixel / 8;
    size_t bb_size = rgb_panel_config->bounce_buffer_size_px * fb_bits_per_pixel / 8;
    size_t expect_bb_eof_count = 0;
    if (bb_size) {
        ESP_RETURN_ON_FALSE(fb_size % bb_size == 0, ESP_ERR_INVALID_ARG, TAG, "frame buffer size must be multiple of bounce buffer size");
        expect_bb_eof_count = fb_size / bb_size;
        ESP_RETURN_ON_FALSE(expect_bb_eof_count % RGB_LCD_PANEL_BOUNCE_BUF_NUM == 0, ESP_ERR_INVALID_ARG, TAG,
                            "frame buffer size must be a multiple of %d bounce buffers", RGB_LCD_PANEL_BOUNCE_BUF_NUM);
    }

#if CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
    // acquire the retention power lock to prevent the power domain from being turned off during light sleep
    sleep_retention_power_lock_acquire();
#endif

    // calculate the number of DMA descriptors
    size_t num_dma_nodes = 0;
    // allocate memory for rgb panel
    rgb_panel = heap_caps_calloc(1, sizeof(esp_rgb_panel_t), LCD_RGB_MEM_ALLOC_CAPS);
    ESP_GOTO_ON_FALSE(rgb_panel, ESP_ERR_NO_MEM, err, TAG, "no mem for rgb panel");
    rgb_panel->panel_id = -1;
    rgb_panel->num_dma_nodes = num_dma_nodes;
    rgb_panel->num_fbs = num_fbs;
    rgb_panel->fb_size = fb_size;
    rgb_panel->bb_size = bb_size;
    rgb_panel->fb_bits_per_pixel = fb_bits_per_pixel;
    rgb_panel->in_color_format = in_color_format;
    rgb_panel->out_color_format = out_color_format;
    rgb_panel->expect_eof_count = expect_bb_eof_count;
    // register to platform
    int panel_id = lcd_com_register_device(LCD_COM_DEVICE_TYPE_RGB, rgb_panel);
    ESP_GOTO_ON_FALSE(panel_id >= 0, ESP_ERR_NOT_FOUND, err, TAG, "no free rgb panel slot");
    rgb_panel->panel_id = panel_id;

    // enable APB to access LCD registers
    PERIPH_RCC_ACQUIRE_ATOMIC(soc_lcd_rgb_signals[panel_id].module, ref_count) {
        if (ref_count == 0) {
            lcd_ll_enable_bus_clock(panel_id, true);
            lcd_ll_reset_register(panel_id);
        }
    }

    // initialize HAL layer, so we can call LL APIs later
    lcd_hal_init(&rgb_panel->hal, panel_id);
    lcd_hal_context_t *hal = &rgb_panel->hal;
    // enable clock
    LCD_CLOCK_SRC_ATOMIC() {
        lcd_ll_enable_clock(hal->dev, true);
    }
    // set clock source
    ret = lcd_rgb_panel_select_clock_src(rgb_panel, rgb_panel_config->clk_src);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "set source clock failed");

    // reset peripheral and FIFO after we select a correct clock source
    lcd_ll_fifo_reset(hal->dev);
    lcd_ll_reset(hal->dev);
    // install interrupt service, (LCD peripheral shares the interrupt source with Camera by different mask)
    // Level 3 (like the VSYNC timer): the VSYNC_END of the split frame must be handled within a
    // line or two, so it has to preempt a bounce buffer refill running in the GDMA EOF ISR (level 1)
    int isr_flags = LCD_RGB_INTR_ALLOC_FLAGS | ESP_INTR_FLAG_SHARED | ESP_INTR_FLAG_LEVEL3;
    ret = esp_intr_alloc_intrstatus(soc_lcd_rgb_signals[panel_id].irq_id, isr_flags,
                                    (uint32_t)lcd_ll_get_interrupt_status_reg(hal->dev),
                                    LCD_LL_EVENT_RGB, rgb_lcd_default_isr_handler, rgb_panel, &rgb_panel->intr);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "install interrupt failed");
    PERIPH_RCC_ATOMIC() {
        lcd_ll_enable_interrupt(hal->dev, LCD_LL_EVENT_RGB, false); // disable all interrupts
    }
    lcd_ll_clear_interrupt_status(hal->dev, UINT32_MAX); // clear pending interrupt
    ESP_GOTO_ON_ERROR(lcd_rgb_panel_init_vsync_timer(rgb_panel), err, TAG, "create vsync timer failed");

    // install DMA service
    rgb_panel->flags.stream_mode = !rgb_panel_config->flags.refresh_on_demand;
    rgb_panel->dma_burst_size = rgb_panel_config->dma_burst_size ? rgb_panel_config->dma_burst_size : 64;
    rgb_panel->flags.fb_in_psram = rgb_panel_config->flags.fb_in_psram;
    ESP_GOTO_ON_ERROR(lcd_rgb_create_dma_channel(rgb_panel), err, TAG, "install DMA failed");
    // allocate frame buffers + bounce buffers
    ESP_GOTO_ON_ERROR(lcd_rgb_panel_alloc_frame_buffers(rgb_panel, rgb_panel_config), err, TAG, "alloc frame buffers failed");
    // initialize DMA descriptor link
    ESP_GOTO_ON_ERROR(lcd_rgb_panel_init_trans_link(rgb_panel), err, TAG, "init DMA link failed");
#if CONFIG_LCD_RGB_BOUNCE_DMA
    lcd_rgb_panel_init_bb_dma(rgb_panel);
#endif

    // configure GPIO
    ret = lcd_rgb_panel_configure_gpio(rgb_panel, rgb_panel_config);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "configure GPIO failed");
    // fill other rgb panel runtime parameters
    memcpy(rgb_panel->data_gpio_nums, rgb_panel_config->data_gpio_nums, sizeof(rgb_panel->data_gpio_nums));
    rgb_panel->disp_gpio_num = rgb_panel_config->disp_gpio_num;
    rgb_panel->de_gpio_num = rgb_panel_config->de_gpio_num;
    rgb_panel->hsync_gpio_num = rgb_panel_config->hsync_gpio_num;
    rgb_panel->vsync_gpio_num = rgb_panel_config->vsync_gpio_num;
    rgb_panel->pclk_gpio_num = rgb_panel_config->pclk_gpio_num;
    rgb_panel->timings = rgb_panel_config->timings;
    rgb_panel->data_width = rgb_panel_config->data_width;
    rgb_panel->flags.disp_en_level = !rgb_panel_config->flags.disp_active_low;
    rgb_panel->spinlock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    // fill function table
    rgb_panel->base.del = rgb_panel_del;
    rgb_panel->base.reset = rgb_panel_reset;
    rgb_panel->base.init = rgb_panel_init;
    rgb_panel->base.draw_bitmap = rgb_panel_draw_bitmap;
    rgb_panel->base.disp_on_off = rgb_panel_disp_on_off;
    rgb_panel->base.invert_color = rgb_panel_invert_color;
    rgb_panel->base.mirror = rgb_panel_mirror;
    rgb_panel->base.swap_xy = rgb_panel_swap_xy;
    rgb_panel->base.set_gap = rgb_panel_set_gap;
    // return base class
    *ret_panel = &(rgb_panel->base);
    ESP_LOGD(TAG, "new rgb panel(%d) @%p, num_fbs=%zu, fb_size=%zu, bb0 @%p, bb1 @%p, bb_size=%zu",
             rgb_panel->panel_id, rgb_panel, rgb_panel->num_fbs, rgb_panel->fb_size,
             rgb_panel->bounce_buffer[0], rgb_panel->bounce_buffer[1], rgb_panel->bb_size);
    for (size_t i = 0; i < rgb_panel->num_fbs; i++) {
        ESP_LOGD(TAG, "fb[%zu] @%p", i, rgb_panel->fbs[i]);
    }
    return ESP_OK;

err:
    if (rgb_panel) {
        lcd_rgb_panel_destroy(rgb_panel);
    }
    return ret;
}

esp_err_t esp_lcd_rgb_panel_register_event_callbacks(esp_lcd_panel_handle_t panel, const esp_lcd_rgb_panel_event_callbacks_t *callbacks, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(panel && callbacks, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
#if CONFIG_LCD_RGB_ISR_IRAM_SAFE
    if (callbacks->on_vsync) {
        ESP_RETURN_ON_FALSE(esp_ptr_in_iram(callbacks->on_vsync), ESP_ERR_INVALID_ARG, TAG, "on_vsync callback not in IRAM");
    }
    if (callbacks->on_color_trans_done) {
        ESP_RETURN_ON_FALSE(esp_ptr_in_iram(callbacks->on_color_trans_done), ESP_ERR_INVALID_ARG, TAG, "on_color_trans_done callback not in IRAM");
    }
    if (callbacks->on_frame_buf_complete) {
        ESP_RETURN_ON_FALSE(esp_ptr_in_iram(callbacks->on_frame_buf_complete), ESP_ERR_INVALID_ARG, TAG, "on_frame_buf_complete callback not in IRAM");
    }
    if (callbacks->on_bounce_empty) {
        ESP_RETURN_ON_FALSE(esp_ptr_in_iram(callbacks->on_bounce_empty), ESP_ERR_INVALID_ARG, TAG, "on_bounce_empty callback not in IRAM");
    }
    if (user_ctx) {
        ESP_RETURN_ON_FALSE(esp_ptr_internal(user_ctx), ESP_ERR_INVALID_ARG, TAG, "user context not in internal RAM");
    }
#endif // CONFIG_LCD_RGB_ISR_IRAM_SAFE
    rgb_panel->on_vsync = callbacks->on_vsync;
    rgb_panel->on_color_trans_done = callbacks->on_color_trans_done;
    rgb_panel->on_frame_buf_complete = callbacks->on_frame_buf_complete;
    rgb_panel->on_bounce_empty = callbacks->on_bounce_empty;
    rgb_panel->user_ctx = user_ctx;
    return ESP_OK;
}

esp_err_t esp_lcd_rgb_panel_set_pclk(esp_lcd_panel_handle_t panel, uint32_t freq_hz)
{
    ESP_RETURN_ON_FALSE(panel, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    // the pclk frequency will be updated in the `LCD_LL_EVENT_VSYNC_END` event handler
    portENTER_CRITICAL(&rgb_panel->spinlock);
    rgb_panel->flags.need_update_pclk = true;
    rgb_panel->timings.pclk_hz = freq_hz;
    portEXIT_CRITICAL(&rgb_panel->spinlock);
    return ESP_OK;
}

esp_err_t esp_lcd_rgb_panel_restart(esp_lcd_panel_handle_t panel)
{
    ESP_RETURN_ON_FALSE(panel, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    ESP_RETURN_ON_FALSE(rgb_panel->flags.stream_mode, ESP_ERR_INVALID_STATE, TAG, "not in stream mode");

    // the underlying restart job will be done in the `LCD_LL_EVENT_VSYNC_END` event handler
    portENTER_CRITICAL(&rgb_panel->spinlock);
    rgb_panel->flags.need_restart = true;
    portEXIT_CRITICAL(&rgb_panel->spinlock);
    return ESP_OK;
}

esp_err_t esp_lcd_rgb_panel_get_frame_buffer(esp_lcd_panel_handle_t panel, uint32_t fb_num, void **fb0, ...)
{
    ESP_RETURN_ON_FALSE(panel, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    ESP_RETURN_ON_FALSE(fb_num && fb_num <= rgb_panel->num_fbs, ESP_ERR_INVALID_ARG, TAG, "invalid frame buffer number");
    void **fb_itor = fb0;
    va_list args = {};
    va_start(args, fb0);
    for (int i = 0; i < fb_num; i++) {
        if (fb_itor) {
            *fb_itor = rgb_panel->fbs[i];
            if (i < fb_num - 1) {  /* Only get next arg if we're not at the last iteration */
                fb_itor = va_arg(args, void **);
            }
        }
    }
    va_end(args);
    return ESP_OK;
}

esp_err_t esp_lcd_rgb_panel_refresh(esp_lcd_panel_handle_t panel)
{
    ESP_RETURN_ON_FALSE(panel, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    ESP_RETURN_ON_FALSE(!rgb_panel->flags.stream_mode, ESP_ERR_INVALID_STATE, TAG, "refresh on demand is not enabled");
    lcd_rgb_panel_start_transmission(rgb_panel);
    return ESP_OK;
}

esp_err_t esp_lcd_rgb_panel_set_yuv_conversion(esp_lcd_panel_handle_t panel, const esp_lcd_color_conv_yuv_config_t *config)
{
    ESP_RETURN_ON_FALSE(panel && config, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    lcd_hal_context_t *hal = &rgb_panel->hal;

    lcd_ll_set_yuv2rgb_convert_mode(hal->dev, rgb_panel->in_color_format, rgb_panel->out_color_format);

    // set conversion standard
    lcd_ll_set_yuv_convert_std(hal->dev, config->conv_std);
    // set color range
    lcd_ll_set_input_color_range(hal->dev, config->in_color_range);
    lcd_ll_set_output_color_range(hal->dev, config->out_color_range);
    // set conversion data width
    lcd_ll_set_convert_data_width(hal->dev, rgb_panel->data_width);
    return ESP_OK;
}

void *esp_lcd_rgb_alloc_draw_buffer(esp_lcd_panel_handle_t panel, size_t size, uint32_t caps)
{
    ESP_RETURN_ON_FALSE(panel, NULL, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    void *buf = NULL;
    // alloc from external memory
    if (caps & MALLOC_CAP_SPIRAM) {
        buf = heap_caps_aligned_calloc(rgb_panel->ext_mem_align, 1, size, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    } else {
        buf = heap_caps_aligned_calloc(rgb_panel->int_mem_align, 1, size, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    return buf;
}

static esp_err_t rgb_panel_del(esp_lcd_panel_t *panel)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    int panel_id = rgb_panel->panel_id;
    ESP_RETURN_ON_ERROR(lcd_rgb_panel_destroy(rgb_panel), TAG, "destroy rgb panel(%d) failed", panel_id);
    ESP_LOGD(TAG, "del rgb panel(%d)", panel_id);
    return ESP_OK;
}

static esp_err_t rgb_panel_reset(esp_lcd_panel_t *panel)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    lcd_ll_fifo_reset(rgb_panel->hal.dev);
    lcd_ll_reset(rgb_panel->hal.dev);
    return ESP_OK;
}

static esp_err_t rgb_panel_init(esp_lcd_panel_t *panel)
{
    esp_err_t ret = ESP_OK;
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    // set pixel clock frequency
    hal_utils_clk_div_t lcd_clk_div = {};
    rgb_panel->timings.pclk_hz = lcd_hal_cal_pclk_freq(&rgb_panel->hal, rgb_panel->src_clk_hz, rgb_panel->timings.pclk_hz, &lcd_clk_div);
    LCD_CLOCK_SRC_ATOMIC() {
        lcd_ll_set_group_clock_coeff(rgb_panel->hal.dev, lcd_clk_div.integer, lcd_clk_div.denominator, lcd_clk_div.numerator);
    }
    // pixel clock phase and polarity
    lcd_ll_set_clock_idle_level(rgb_panel->hal.dev, rgb_panel->timings.flags.pclk_idle_high);
    lcd_ll_set_pixel_clock_edge(rgb_panel->hal.dev, rgb_panel->timings.flags.pclk_active_neg);
    // enable RGB mode and set data width
    lcd_ll_enable_rgb_mode(rgb_panel->hal.dev, true);
    lcd_ll_set_dma_read_stride(rgb_panel->hal.dev, rgb_panel->data_width);
    // enable conversion if the input color format is different from the output color format
    lcd_ll_enable_color_convert(rgb_panel->hal.dev, rgb_panel->in_color_format != rgb_panel->out_color_format);
    // enable data phase only
    lcd_ll_set_phase_cycles(rgb_panel->hal.dev, 0, 0, 1);
    // number of data cycles is controlled by DMA buffer size
    lcd_ll_enable_output_always_on(rgb_panel->hal.dev, true);
    // configure HSYNC, VSYNC, DE signal idle state level
    lcd_ll_set_idle_level(rgb_panel->hal.dev, !rgb_panel->timings.flags.hsync_idle_low,
                          !rgb_panel->timings.flags.vsync_idle_low, rgb_panel->timings.flags.de_idle_high);
    // configure blank region timing
    lcd_ll_set_blank_cycles(rgb_panel->hal.dev, 1, 1); // RGB panel always has a front and back blank (porch region)
    size_t out_bits_per_pixel = color_hal_pixel_format_fourcc_get_bit_depth(rgb_panel->out_color_format);
    lcd_ll_set_horizontal_timing(rgb_panel->hal.dev, rgb_panel->timings.hsync_pulse_width,
                                 rgb_panel->timings.hsync_back_porch, rgb_panel->timings.h_res * out_bits_per_pixel / rgb_panel->data_width,
                                 rgb_panel->timings.hsync_front_porch);
    lcd_ll_set_vertical_timing(rgb_panel->hal.dev, 1,
                               1, rgb_panel->timings.v_res / 2,
                               1);
    // output hsync even in porch region
    lcd_ll_enable_output_hsync_in_porch_region(rgb_panel->hal.dev, true);
    // generate the hsync at the very beginning of line
    lcd_ll_set_hsync_position(rgb_panel->hal.dev, 0);
    // in stream mode, after finish one frame, the LCD controller will ask for data automatically from the DMA
    // DMA should prepare the next frame data within porch region
    lcd_ll_enable_auto_next_frame(rgb_panel->hal.dev, rgb_panel->flags.stream_mode);
    PERIPH_RCC_ATOMIC() {
        // trigger interrupt on the end of frame
        lcd_ll_enable_interrupt(rgb_panel->hal.dev, LCD_LL_EVENT_RGB, true);
    }
    // enable intr
    esp_intr_enable(rgb_panel->intr);
    // start transmission
    if (rgb_panel->flags.stream_mode) {
        lcd_rgb_panel_start_transmission(rgb_panel);
    }
    ESP_LOGD(TAG, "rgb panel(%d) start, pclk=%"PRIu32"Hz", rgb_panel->panel_id, rgb_panel->timings.pclk_hz);
    return ret;
}

static esp_err_t rgb_panel_draw_bitmap(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end, const void *color_data)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    ESP_RETURN_ON_FALSE(rgb_panel->num_fbs > 0, ESP_ERR_NOT_SUPPORTED, TAG, "no frame buffer installed");
    esp_lcd_rgb_panel_draw_buf_complete_cb_t cb = rgb_panel->on_color_trans_done;

    uint8_t *draw_buffer = (uint8_t *)color_data;
    size_t fb_size = rgb_panel->fb_size;
    int h_res = rgb_panel->timings.h_res;
    int v_res = rgb_panel->timings.v_res;
    int bytes_per_pixel = rgb_panel->fb_bits_per_pixel / 8;
    uint32_t bytes_per_line = bytes_per_pixel * h_res;

    // adjust the flush window by adding extra gap
    x_start += rgb_panel->x_gap;
    y_start += rgb_panel->y_gap;
    x_end += rgb_panel->x_gap;
    y_end += rgb_panel->y_gap;

    // clip to boundaries
    if (rgb_panel->rotate_mask & ROTATE_MASK_SWAP_XY) {
        x_start = MAX(x_start, 0);
        x_end = MIN(x_end, v_res);
        y_start = MAX(y_start, 0);
        y_end = MIN(y_end, h_res);
    } else {
        x_start = MAX(x_start, 0);
        x_end = MIN(x_end, h_res);
        y_start = MAX(y_start, 0);
        y_end = MIN(y_end, v_res);
    }

    // check if we want to copy the draw buffer to the internal frame buffer
    bool draw_buf_copy_to_fb = true;
    uint8_t draw_buf_fb_index = 0;
    for (int i = 0; i < rgb_panel->num_fbs; i++) {
        if (draw_buffer >= rgb_panel->fbs[i] && draw_buffer < rgb_panel->fbs[i] + fb_size) {
            draw_buf_fb_index = i;
            draw_buf_copy_to_fb = false;
            break;
        }
    }

    if (draw_buf_copy_to_fb) {
        // sync the draw buffer with the frame buffer by CPU copy
        ESP_LOGV(TAG, "copy draw buffer to frame buffer by CPU");
        uint8_t *fb = rgb_panel->fbs[rgb_panel->cur_fb_index];
        size_t bytes_to_flush = v_res * bytes_per_line;
        uint8_t *flush_ptr = fb;

        const uint8_t *from = (const uint8_t *)color_data;
        uint32_t copy_bytes_per_line = (x_end - x_start) * bytes_per_pixel;
        size_t offset = y_start * copy_bytes_per_line + x_start * bytes_per_pixel;
        uint8_t *to = fb;
        if (1 == bytes_per_pixel) {
            COPY_PIXEL_CODE_BLOCK(8)
        } else if (2 == bytes_per_pixel) {
            COPY_PIXEL_CODE_BLOCK(16)
        } else if (3 == bytes_per_pixel) {
            COPY_PIXEL_CODE_BLOCK(24)
        }
        // do memory sync only when the frame buffer is mounted to the DMA link list and behind the cache
        if (!rgb_panel->bb_size && rgb_panel->flags.fb_behind_cache) {
            esp_cache_msync(flush_ptr, bytes_to_flush, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
        // after the draw buffer finished copying, notify the user to recycle the draw buffer
        if (cb) {
            cb(&rgb_panel->base, NULL, rgb_panel->user_ctx);
        }
    } else {
        ESP_LOGV(TAG, "draw buffer is part of the frame buffer");
        // the new frame buffer index is changed
        rgb_panel->cur_fb_index = draw_buf_fb_index;
        // when this function is called, the frame buffer already reflects the draw buffer changes
        // if the frame buffer is also mounted to the DMA, we need to do the sync between them
        if (!rgb_panel->bb_size && rgb_panel->flags.fb_behind_cache) {
            uint8_t *cache_sync_start = rgb_panel->fbs[draw_buf_fb_index] + (y_start * h_res) * bytes_per_pixel;
            size_t cache_sync_size = (y_end - y_start) * bytes_per_line;
            esp_cache_msync(cache_sync_start, cache_sync_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
        // after the draw buffer finished copying, notify the user to recycle the draw buffer
        if (cb) {
            cb(&rgb_panel->base, NULL, rgb_panel->user_ctx);
        }
    }

    if (!rgb_panel->bb_size) {
        if (rgb_panel->flags.stream_mode) {
            for (int i = 0; i < rgb_panel->num_fbs; i++) {
                // Note, because of DMA prefetch, there's possibility that the old frame buffer might be sent out again
                // it's hard to know the time when the new frame buffer starts
                gdma_link_concat(rgb_panel->dma_fb_links[i], -1, rgb_panel->dma_fb_links[rgb_panel->cur_fb_index], 0);
            }

        }
    }
    return ESP_OK;
}

static esp_err_t rgb_panel_invert_color(esp_lcd_panel_t *panel, bool invert_color_data)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    int panel_id = rgb_panel->panel_id;
    // inverting the data line by GPIO matrix
    for (int i = 0; i < rgb_panel->data_width; i++) {
        if (rgb_panel->data_gpio_nums[i] >= 0) {
            esp_rom_gpio_connect_out_signal(rgb_panel->data_gpio_nums[i], soc_lcd_rgb_signals[panel_id].data_sigs[i],
                                            invert_color_data, false);
        }
    }
    return ESP_OK;
}

static esp_err_t rgb_panel_mirror(esp_lcd_panel_t *panel, bool mirror_x, bool mirror_y)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    rgb_panel->rotate_mask &= ~(ROTATE_MASK_MIRROR_X | ROTATE_MASK_MIRROR_Y);
    rgb_panel->rotate_mask |= (mirror_x << RGB_PANEL_MIRROR_X | mirror_y << RGB_PANEL_MIRROR_Y);
    return ESP_OK;
}

static esp_err_t rgb_panel_swap_xy(esp_lcd_panel_t *panel, bool swap_axes)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    rgb_panel->rotate_mask &= ~(ROTATE_MASK_SWAP_XY);
    rgb_panel->rotate_mask |= swap_axes << RGB_PANEL_SWAP_XY;
    return ESP_OK;
}

static esp_err_t rgb_panel_set_gap(esp_lcd_panel_t *panel, int x_gap, int y_gap)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    rgb_panel->x_gap = x_gap;
    rgb_panel->y_gap = y_gap;
    return ESP_OK;
}

static esp_err_t rgb_panel_disp_on_off(esp_lcd_panel_t *panel, bool on_off)
{
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    if (rgb_panel->disp_gpio_num < 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!on_off) { // turn off screen
        gpio_set_level(rgb_panel->disp_gpio_num, !rgb_panel->flags.disp_en_level);
    } else { // turn on screen
        gpio_set_level(rgb_panel->disp_gpio_num, rgb_panel->flags.disp_en_level);
    }
    return ESP_OK;
}

static esp_err_t lcd_rgb_panel_configure_gpio(esp_rgb_panel_t *rgb_panel, const esp_lcd_rgb_panel_config_t *panel_config)
{
    uint64_t gpio_reserve_mask = 0;
    int panel_id = rgb_panel->panel_id;
    // Set the number of output data lines
    lcd_ll_set_data_wire_width(rgb_panel->hal.dev, panel_config->data_width);
    // connect peripheral signals via GPIO matrix
    for (size_t i = 0; i < panel_config->data_width; i++) {
        if (GPIO_IS_VALID_OUTPUT_GPIO(panel_config->data_gpio_nums[i])) {
            gpio_matrix_output(panel_config->data_gpio_nums[i],
                               soc_lcd_rgb_signals[panel_id].data_sigs[i], false, false);
            gpio_reserve_mask |= (1ULL << panel_config->data_gpio_nums[i]);
        }
    }
    if (GPIO_IS_VALID_OUTPUT_GPIO(panel_config->hsync_gpio_num)) {
        gpio_matrix_output(panel_config->hsync_gpio_num,
                           soc_lcd_rgb_signals[panel_id].hsync_sig, false, false);
        gpio_reserve_mask |= (1ULL << panel_config->hsync_gpio_num);
    }
    if (GPIO_IS_VALID_OUTPUT_GPIO(panel_config->vsync_gpio_num)) {
        gpio_matrix_output(panel_config->vsync_gpio_num,
                           soc_lcd_rgb_signals[panel_id].vsync_sig, false, false);
        gpio_reserve_mask |= (1ULL << panel_config->vsync_gpio_num);
    }
    // PCLK may not be necessary in some cases (i.e. VGA output)
    if (GPIO_IS_VALID_OUTPUT_GPIO(panel_config->pclk_gpio_num)) {
        gpio_matrix_output(panel_config->pclk_gpio_num,
                           soc_lcd_rgb_signals[panel_id].pclk_sig, false, false);
        gpio_reserve_mask |= (1ULL << panel_config->pclk_gpio_num);
    }
    // DE signal might not be necessary for some RGB LCD
    if (GPIO_IS_VALID_OUTPUT_GPIO(panel_config->de_gpio_num)) {
        gpio_matrix_output(panel_config->de_gpio_num,
                           soc_lcd_rgb_signals[panel_id].de_sig, false, false);
        gpio_reserve_mask |= (1ULL << panel_config->de_gpio_num);
    }
    // disp enable GPIO is optional, it is a general purpose output GPIO
    if (GPIO_IS_VALID_OUTPUT_GPIO(panel_config->disp_gpio_num)) {
        gpio_matrix_output(panel_config->disp_gpio_num,
                           soc_lcd_rgb_signals[panel_id].disp_sig, false, false);
        gpio_reserve_mask |= (1ULL << panel_config->disp_gpio_num);
    }

    // reserve the GPIOs
    uint64_t busy_mask = esp_gpio_reserve(gpio_reserve_mask);
    uint64_t conflict_mask = busy_mask & gpio_reserve_mask;
    for (; conflict_mask > 0;) {
        uint8_t pos = __builtin_ctzll(conflict_mask);
        conflict_mask &= ~(1ULL << pos);
        ESP_LOGW(TAG, "GPIO %d is not usable, maybe is reserved by others", pos);
    }

    rgb_panel->gpio_reserve_mask = gpio_reserve_mask;
    return ESP_OK;
}

static void lcd_rgb_panel_release_gpio(esp_rgb_panel_t *rgb_panel)
{
    if (rgb_panel->gpio_reserve_mask) {
        // disconnect the GPIOs from the LCD signals
        for (size_t i = 0; i < rgb_panel->data_width; i++) {
            if (rgb_panel->data_gpio_nums[i] >= 0) {
                gpio_output_disable(rgb_panel->data_gpio_nums[i]);
            }
        }
        if (rgb_panel->hsync_gpio_num >= 0) {
            gpio_output_disable(rgb_panel->hsync_gpio_num);
        }
        if (rgb_panel->vsync_gpio_num >= 0) {
            gpio_output_disable(rgb_panel->vsync_gpio_num);
        }
        // PCLK may not be necessary in some cases (i.e. VGA output)
        if (rgb_panel->pclk_gpio_num >= 0) {
            gpio_output_disable(rgb_panel->pclk_gpio_num);
        }
        // DE signal might not be necessary for some RGB LCD
        if (rgb_panel->de_gpio_num >= 0) {
            gpio_output_disable(rgb_panel->de_gpio_num);
        }
        // disp enable GPIO is optional, it is a general purpose output GPIO
        if (rgb_panel->disp_gpio_num >= 0) {
            gpio_output_disable(rgb_panel->disp_gpio_num);
        }
        // release the IOs so they can be used by others again
        esp_gpio_revoke(rgb_panel->gpio_reserve_mask);
    }
}

static esp_err_t lcd_rgb_panel_select_clock_src(esp_rgb_panel_t *rgb_panel, lcd_clock_source_t clk_src)
{
    // get clock source frequency
    uint32_t src_clk_hz = 0;
    ESP_RETURN_ON_ERROR(esp_clk_tree_src_get_freq_hz((soc_module_clk_t)clk_src, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &src_clk_hz),
                        TAG, "get clock source frequency failed");
    rgb_panel->src_clk_hz = src_clk_hz;
    ESP_RETURN_ON_ERROR(esp_clk_tree_enable_src((soc_module_clk_t)clk_src, true), TAG, "clock source enable failed");
    LCD_CLOCK_SRC_ATOMIC() {
        lcd_ll_select_clk_src(rgb_panel->hal.dev, clk_src);
    }

    // create pm lock based on different clock source
#if CONFIG_PM_ENABLE
    // clock sources like PLL and XTAL will be turned off in light sleep, so basically a NO_LIGHT_SLEEP lock is sufficient
    esp_pm_lock_type_t lock_type = ESP_PM_NO_LIGHT_SLEEP;
#if CONFIG_IDF_TARGET_ESP32P4
    // use CPU_MAX lock to ensure PSRAM bandwidth and usability during DFS
    lock_type = ESP_PM_CPU_FREQ_MAX;
#endif
    ESP_RETURN_ON_ERROR(esp_pm_lock_create(lock_type, 0, "rgb_panel", &rgb_panel->pm_lock), TAG, "create pm lock failed");
    // hold the lock during the whole lifecycle of RGB panel
    esp_pm_lock_acquire(rgb_panel->pm_lock);
    ESP_LOGD(TAG, "installed pm lock and hold the lock during the whole panel lifecycle");
#endif

    return ESP_OK;
}

static IRAM_ATTR bool lcd_rgb_panel_fill_bounce_buffer(esp_rgb_panel_t *panel, uint8_t *buffer)
{
    bool need_yield = false;
    int bytes_per_pixel = panel->fb_bits_per_pixel / 8;
    if (unlikely(panel->num_fbs == 0)) {
        // driver doesn't maintain a frame buffer, so ask the user to fill the bounce buffer
        if (panel->on_bounce_empty) {
            if (panel->on_bounce_empty(&panel->base, buffer, panel->bounce_pos_px, panel->bb_size, panel->user_ctx)) {
                need_yield = true;
            }
        }
    } else {
        bool done = false;
#if CONFIG_LCD_RGB_BOUNCE_DMA
        // Refill by DMA: it reads the frame buffer from PSRAM directly, not through the L2 cache
        // that the CPUs load heavily (the CPU copy got up to 3x slower then and ran the LCD FIFO dry)
        if (panel->m2m_ready && !panel->m2m_busy) {
            int bb = 0;
            while (bb < RGB_LCD_PANEL_BOUNCE_BUF_NUM - 1 && buffer != panel->bounce_buffer[bb]) {
                bb++;
            }
            size_t section = (size_t)panel->bounce_pos_px * bytes_per_pixel / panel->bb_size;
            if (section < panel->m2m_sections) {
                panel->m2m_busy = true;
                s_bb_stats.dma_start = esp_cpu_get_cycle_count();
                gdma_start(panel->m2m_rx, gdma_link_get_head_addr(panel->m2m_rx_link[bb]));
                gdma_start(panel->m2m_tx, gdma_link_get_head_addr(panel->m2m_tx_link[panel->bb_fb_index * panel->m2m_sections + section]));
                done = true;
            }
        }
        if (!done && panel->m2m_ready) {
            s_bb_stats.cpu_fills++;
        }
#endif
        if (!done) {
            // copy partial frame buffer to the bounce buffer
            // Note: if the frame buffer is behind a cache, and the cache is disabled, crash would happen here when auto write back happens
            memcpy(buffer, &panel->fbs[panel->bb_fb_index][panel->bounce_pos_px * bytes_per_pixel], panel->bb_size);
            // do memory sync if the bounce buffer is behind the cache
            if (panel->flags.bb_behind_cache) {
                esp_cache_msync(buffer, panel->bb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
            }
        }
    }

    panel->bounce_pos_px += panel->bb_size / bytes_per_pixel;
    // If the bounce pos is larger than the frame buffer size, wrap around so the next isr starts pre-loading the next frame.
    if (panel->bounce_pos_px >= panel->fb_size / bytes_per_pixel) {
        panel->bounce_pos_px = 0;
        panel->bb_fb_index = panel->cur_fb_index;
        esp_lcd_rgb_panel_frame_buf_complete_cb_t cb = panel->on_frame_buf_complete;
        if (cb) {
            if (cb(&panel->base, NULL, panel->user_ctx)) {
                need_yield = true;
            }
        }
    }

    // Preload the next bit of buffer to the cache memory, this can improve the performance
    if (panel->num_fbs > 0 && panel->flags.fb_behind_cache) {
#if CONFIG_IDF_TARGET_ESP32S3
        Cache_Start_DCache_Preload((uint32_t)&panel->fbs[panel->bb_fb_index][panel->bounce_pos_px * bytes_per_pixel],
                                   panel->bb_size, 0);
#elif CONFIG_IDF_TARGET_ESP32P4
        Cache_Start_L2_Cache_Preload((uint32_t)&panel->fbs[panel->bb_fb_index][panel->bounce_pos_px * bytes_per_pixel],
                                     panel->bb_size, 0);
#else
#error "Unsupported target"
#endif
    }
    return need_yield;
}

static IRAM_ATTR bool lcd_rgb_panel_eof_handler(gdma_channel_handle_t dma_chan, gdma_event_data_t *event_data, void *user_data)
{
    bool need_yield = false;
    esp_rgb_panel_t *rgb_panel = (esp_rgb_panel_t *)user_data;

    if (rgb_panel->bb_size) {
        // in bounce buffer mode, the DMA EOF means time to fill the finished bounce buffer
        // Figure out which bounce buffer to write to
        // Which bounce buffer did the LCD DMA just finish? The EOF descriptor tells, so EOF events
        // that were merged into one interrupt (the previous refill took longer than one bounce
        // buffer) are caught up here instead of putting the following refills out of step.
        int done = -1;
        uintptr_t head = gdma_link_get_head_addr(rgb_panel->dma_bb_link);
        uintptr_t span = rgb_panel->bb_nodes * LCD_GDMA_LLI_STRIDE;
        uintptr_t eof = event_data ? (uintptr_t)event_data->tx_eof_desc_addr : 0;
        if (span && eof >= head && eof < head + span * RGB_LCD_PANEL_BOUNCE_BUF_NUM) {
            done = (int)((eof - head) / span);
        } else {
            s_bb_stats.unmatched++;
        }
        int todo = 1;
        portENTER_CRITICAL_ISR(&rgb_panel->spinlock);
        int next = rgb_panel->bb_eof_count % RGB_LCD_PANEL_BOUNCE_BUF_NUM;
        portEXIT_CRITICAL_ISR(&rgb_panel->spinlock);
        if (done >= 0) {
            todo = (done - next + RGB_LCD_PANEL_BOUNCE_BUF_NUM) % RGB_LCD_PANEL_BOUNCE_BUF_NUM + 1;
            if (todo == RGB_LCD_PANEL_BOUNCE_BUF_NUM) {
                todo = 0;   // that buffer was already refilled by a catch-up
            }
        }
        uint32_t t0 = esp_cpu_get_cycle_count();
        for (int i = 0; i < todo; i++) {
            portENTER_CRITICAL_ISR(&rgb_panel->spinlock);
            int bb = rgb_panel->bb_eof_count % RGB_LCD_PANEL_BOUNCE_BUF_NUM;
            rgb_panel->bb_eof_count++;
            portEXIT_CRITICAL_ISR(&rgb_panel->spinlock);
            if (lcd_rgb_panel_fill_bounce_buffer(rgb_panel, rgb_panel->bounce_buffer[bb])) {
                need_yield = true;
            }
        }
        if (todo > 1) {
            s_bb_stats.caught_up += todo - 1;
        }
        uint32_t t1 = esp_cpu_get_cycle_count();
        uint32_t fill = t1 - t0;
        if (s_bb_stats.last_eof) {
            uint32_t interval = t0 - s_bb_stats.last_eof;
            /* the first EOF after a frame restart follows the VSYNC phase: not a refill interval */
            if (rgb_panel->bb_eof_count > 1) {
                if (interval > s_bb_stats.max_interval) s_bb_stats.max_interval = interval;
                if (s_bb_stats.budget && interval > s_bb_stats.budget + s_bb_stats.budget / 4) s_bb_stats.late_interval++;
            }
        }
        s_bb_stats.last_eof = t0;
        if (fill > s_bb_stats.max_fill) s_bb_stats.max_fill = fill;
        if (s_bb_stats.deadline && fill > s_bb_stats.deadline / 2) s_bb_stats.long_fill++;
        s_bb_stats.fills++;
    } else {
        // if not bounce buffer, the DMA EOF event means the end of a frame has been sent out to the LCD controller
        if (rgb_panel->on_frame_buf_complete) {
            if (rgb_panel->on_frame_buf_complete(&rgb_panel->base, NULL, rgb_panel->user_ctx)) {
                need_yield = true;
            }
        }
    }
    return need_yield;
}

static esp_err_t lcd_rgb_create_dma_channel(esp_rgb_panel_t *rgb_panel)
{
    // alloc DMA channel and connect to LCD peripheral
    gdma_channel_alloc_config_t dma_chan_config = {
#if CONFIG_LCD_RGB_ISR_IRAM_SAFE
        .flags.isr_cache_safe = true,
#endif
    };
    ESP_RETURN_ON_ERROR(LCD_GDMA_NEW_CHANNEL(&dma_chan_config, &rgb_panel->dma_chan, NULL), TAG, "alloc DMA channel failed");
    gdma_connect(rgb_panel->dma_chan, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0));

    // configure DMA strategy
    gdma_strategy_config_t dma_strategy = {
        .eof_till_data_popped = false,
    };
    gdma_apply_strategy(rgb_panel->dma_chan, &dma_strategy);

    // configure DMA transfer
    gdma_transfer_config_t trans_cfg = {
        .max_data_burst_size = rgb_panel->dma_burst_size,
        .access_ext_mem = rgb_panel->flags.fb_in_psram,
    };
    ESP_RETURN_ON_ERROR(gdma_config_transfer(rgb_panel->dma_chan, &trans_cfg), TAG, "config DMA transfer failed");
    // get the memory alignment required by the DMA
    gdma_get_alignment_constraints(rgb_panel->dma_chan, &rgb_panel->int_mem_align, &rgb_panel->ext_mem_align);

    // register DMA EOF callback
    gdma_tx_event_callbacks_t cbs = {
        .on_trans_eof = lcd_rgb_panel_eof_handler,
    };
    ESP_RETURN_ON_ERROR(gdma_register_tx_event_callbacks(rgb_panel->dma_chan, &cbs, rgb_panel), TAG, "register DMA EOF callback failed");

    return ESP_OK;
}

#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
// If we restart GDMA, the data sent to the LCD peripheral needs to start LCD_FIFO_PRESERVE_SIZE_PX pixels after the FB start
// so we use a dedicated DMA link (called restart link) to restart the transaction
#define LCD_FIFO_PRESERVE_SIZE_PX (LCD_LL_FIFO_DEPTH + 1)
#endif

#if CONFIG_LCD_RGB_BOUNCE_DMA
static IRAM_ATTR bool lcd_rgb_m2m_rx_eof(gdma_channel_handle_t dma_chan, gdma_event_data_t *event_data, void *user_data)
{
    (void)dma_chan; (void)event_data;
    esp_rgb_panel_t *rgb_panel = (esp_rgb_panel_t *)user_data;
    uint32_t t = esp_cpu_get_cycle_count() - s_bb_stats.dma_start;
    if (t > s_bb_stats.max_fill) s_bb_stats.max_fill = t;
    if (s_bb_stats.deadline && t > s_bb_stats.deadline / 2) s_bb_stats.long_fill++;
    rgb_panel->m2m_busy = false;
    return false;
}

// Memory-to-memory DMA for the bounce buffer refill. Prepared link lists: one TX list per frame
// buffer section (bb_size bytes), one RX list per bounce buffer; the EOF ISR only starts them.
// On any failure the CPU copy is used.
static esp_err_t lcd_rgb_panel_init_bb_dma(esp_rgb_panel_t *rgb_panel)
{
    if (!rgb_panel->bb_size || rgb_panel->num_fbs == 0) {
        return ESP_OK;
    }
    esp_err_t ret = ESP_OK;
    gdma_channel_alloc_config_t chan_cfg = {
#if CONFIG_LCD_RGB_ISR_IRAM_SAFE
        .flags.isr_cache_safe = true,
#endif
    };
    ESP_RETURN_ON_ERROR(gdma_new_axi_channel(&chan_cfg, &rgb_panel->m2m_tx, &rgb_panel->m2m_rx), TAG, "alloc M2M DMA failed");
    gdma_reset(rgb_panel->m2m_tx);
    gdma_reset(rgb_panel->m2m_rx);
    gdma_trigger_t m2m_trigger = GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_M2M, 0);
    uint32_t free_mask = 0;
    gdma_get_free_m2m_trig_id_mask(rgb_panel->m2m_tx, &free_mask);
    ESP_GOTO_ON_FALSE(free_mask, ESP_ERR_NOT_FOUND, err, TAG, "no free M2M trigger");
    m2m_trigger.instance_id = __builtin_ctz(free_mask);
    ESP_GOTO_ON_ERROR(gdma_connect(rgb_panel->m2m_rx, m2m_trigger), err, TAG, "M2M rx connect failed");
    ESP_GOTO_ON_ERROR(gdma_connect(rgb_panel->m2m_tx, m2m_trigger), err, TAG, "M2M tx connect failed");
    // the link lists are reused: no owner check, no descriptor write back
    gdma_strategy_config_t strategy = {
        .owner_check = false,
        .auto_update_desc = false,
        .eof_till_data_popped = true,
    };
    gdma_apply_strategy(rgb_panel->m2m_tx, &strategy);
    gdma_apply_strategy(rgb_panel->m2m_rx, &strategy);
    gdma_transfer_config_t trans_cfg = {
        .max_data_burst_size = 64,
        .access_ext_mem = true,
    };
    ESP_GOTO_ON_ERROR(gdma_config_transfer(rgb_panel->m2m_tx, &trans_cfg), err, TAG, "M2M tx config failed");
    ESP_GOTO_ON_ERROR(gdma_config_transfer(rgb_panel->m2m_rx, &trans_cfg), err, TAG, "M2M rx config failed");
    // the refill must win against other DMA users of the bus
    gdma_set_priority(rgb_panel->m2m_tx, GDMA_LL_CHANNEL_MAX_PRIORITY);
    gdma_set_priority(rgb_panel->m2m_rx, GDMA_LL_CHANNEL_MAX_PRIORITY);

    size_t tx_int_align = 0, tx_ext_align = 0, rx_int_align = 0, rx_ext_align = 0;
    gdma_get_alignment_constraints(rgb_panel->m2m_tx, &tx_int_align, &tx_ext_align);
    gdma_get_alignment_constraints(rgb_panel->m2m_rx, &rx_int_align, &rx_ext_align);
    size_t src_align = esp_ptr_external_ram(rgb_panel->fbs[0]) ? tx_ext_align : tx_int_align;
    size_t dst_align = rx_int_align;
    if (src_align < 1) src_align = 1;
    if (dst_align < 1) dst_align = 1;
    ESP_GOTO_ON_FALSE(rgb_panel->bb_size % src_align == 0 && rgb_panel->bb_size % dst_align == 0, ESP_ERR_INVALID_SIZE, err, TAG,
                      "bounce buffer size %u does not fit the M2M DMA alignment (%u / %u)",
                      (unsigned)rgb_panel->bb_size, (unsigned)src_align, (unsigned)dst_align);
    for (int i = 0; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
        ESP_GOTO_ON_FALSE(((uintptr_t)rgb_panel->bounce_buffer[i] % dst_align) == 0, ESP_ERR_INVALID_ARG, err, TAG, "bounce buffer alignment");
    }
    for (int i = 0; i < rgb_panel->num_fbs; i++) {
        ESP_GOTO_ON_FALSE(((uintptr_t)rgb_panel->fbs[i] % src_align) == 0, ESP_ERR_INVALID_ARG, err, TAG, "frame buffer alignment");
    }

    // RX: one list per bounce buffer
    size_t rx_nodes = esp_dma_calculate_node_count(rgb_panel->bb_size, dst_align, LCD_DMA_DESCRIPTOR_BUFFER_MAX_SIZE);
    for (int i = 0; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
        gdma_link_list_config_t cfg = {
            .item_alignment = LCD_GDMA_DESCRIPTOR_ALIGN,
            .num_items = rx_nodes,
            .flags = { .check_owner = true },
        };
        ESP_GOTO_ON_ERROR(gdma_new_link_list(&cfg, &rgb_panel->m2m_rx_link[i]), err, TAG, "M2M rx link failed");
        gdma_buffer_mount_config_t mount = {
            .buffer = rgb_panel->bounce_buffer[i],
            .buffer_alignment = dst_align,
            .length = rgb_panel->bb_size,
            .flags = { .mark_eof = true, .mark_final = GDMA_FINAL_LINK_TO_NULL },
        };
        ESP_GOTO_ON_ERROR(gdma_link_mount_buffers(rgb_panel->m2m_rx_link[i], 0, &mount, 1, NULL), err, TAG, "M2M rx mount failed");
    }
    // TX: one list per frame buffer section
    rgb_panel->m2m_sections = rgb_panel->fb_size / rgb_panel->bb_size;
    size_t n_tx = rgb_panel->num_fbs * rgb_panel->m2m_sections;
    rgb_panel->m2m_tx_link = heap_caps_calloc(n_tx, sizeof(gdma_link_list_handle_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(rgb_panel->m2m_tx_link, ESP_ERR_NO_MEM, err, TAG, "no mem for M2M tx links");
    size_t tx_nodes = esp_dma_calculate_node_count(rgb_panel->bb_size, src_align, LCD_DMA_DESCRIPTOR_BUFFER_MAX_SIZE);
    for (size_t i = 0; i < n_tx; i++) {
        gdma_link_list_config_t cfg = {
            .item_alignment = LCD_GDMA_DESCRIPTOR_ALIGN,
            .num_items = tx_nodes,
            .flags = { .check_owner = true },
        };
        ESP_GOTO_ON_ERROR(gdma_new_link_list(&cfg, &rgb_panel->m2m_tx_link[i]), err, TAG, "M2M tx link failed");
        gdma_buffer_mount_config_t mount = {
            .buffer = rgb_panel->fbs[i / rgb_panel->m2m_sections] + (i % rgb_panel->m2m_sections) * rgb_panel->bb_size,
            .buffer_alignment = src_align,
            .length = rgb_panel->bb_size,
            .flags = { .mark_eof = true, .mark_final = GDMA_FINAL_LINK_TO_NULL },
        };
        ESP_GOTO_ON_ERROR(gdma_link_mount_buffers(rgb_panel->m2m_tx_link[i], 0, &mount, 1, NULL), err, TAG, "M2M tx mount failed");
    }
    gdma_rx_event_callbacks_t cbs = { .on_recv_eof = lcd_rgb_m2m_rx_eof };
    ESP_GOTO_ON_ERROR(gdma_register_rx_event_callbacks(rgb_panel->m2m_rx, &cbs, rgb_panel), err, TAG, "M2M rx callback failed");
    rgb_panel->m2m_ready = true;
    ESP_LOGI(TAG, "bounce buffers refilled by DMA (%u + %u link lists, alignment %u / %u)",
             (unsigned)n_tx, (unsigned)RGB_LCD_PANEL_BOUNCE_BUF_NUM, (unsigned)src_align, (unsigned)dst_align);
    return ESP_OK;

err:
    ESP_LOGW(TAG, "DMA refill not available (%s), the CPU copies the bounce buffers", esp_err_to_name(ret));
    // keep it simple: leave the channels and lists allocated, the CPU path is used
    rgb_panel->m2m_ready = false;
    return ESP_OK;
}
#endif // CONFIG_LCD_RGB_BOUNCE_DMA

static esp_err_t lcd_rgb_panel_init_trans_link(esp_rgb_panel_t *rgb_panel)
{
#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
    // the restart link shares the same buffer with the frame/bounce buffer but start from a different offset
    int restart_skip_bytes = LCD_FIFO_PRESERVE_SIZE_PX * (rgb_panel->fb_bits_per_pixel / 8);
#endif
    if (rgb_panel->bb_size) {
        // DMA is used to convey the bounce buffer
        size_t buffer_alignment = rgb_panel->int_mem_align;
        size_t num_dma_nodes_per_bounce_buffer = esp_dma_calculate_node_count(rgb_panel->bb_size, buffer_alignment, LCD_DMA_DESCRIPTOR_BUFFER_MAX_SIZE);
        rgb_panel->bb_nodes = num_dma_nodes_per_bounce_buffer;
        gdma_link_list_config_t link_cfg = {
            .item_alignment = LCD_GDMA_DESCRIPTOR_ALIGN,
            .num_items = num_dma_nodes_per_bounce_buffer * RGB_LCD_PANEL_BOUNCE_BUF_NUM,
            .flags = {
                .check_owner = true,
            }
        };
        ESP_RETURN_ON_ERROR(gdma_new_link_list(&link_cfg, &rgb_panel->dma_bb_link), TAG, "create bounce buffer DMA link failed");
        // mount bounce buffers to the DMA link list
        gdma_buffer_mount_config_t mount_cfgs[RGB_LCD_PANEL_BOUNCE_BUF_NUM] = {0};
        for (int i = 0; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
            mount_cfgs[i].buffer = rgb_panel->bounce_buffer[i];
            mount_cfgs[i].buffer_alignment = buffer_alignment;
            mount_cfgs[i].length = rgb_panel->bb_size;
            mount_cfgs[i].flags.mark_eof = true; // we use the DMA EOF interrupt to copy the frame buffer (partially) to the bounce buffer
        }
        ESP_RETURN_ON_ERROR(gdma_link_mount_buffers(rgb_panel->dma_bb_link, 0, mount_cfgs, RGB_LCD_PANEL_BOUNCE_BUF_NUM, NULL),
                            TAG, "mount DMA bounce buffers failed");
#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
        // create restart link
        gdma_link_list_config_t restart_link_cfg = {
            .item_alignment = LCD_GDMA_DESCRIPTOR_ALIGN,
            .num_items = 1, // the restart link only contains one node
            .flags = {
                .check_owner = true,
            }
        };
        ESP_RETURN_ON_ERROR(gdma_new_link_list(&restart_link_cfg, &rgb_panel->dma_restart_link), TAG, "create DMA restart link list failed");
        gdma_buffer_mount_config_t restart_buffer_mount_cfg = {
            .buffer = rgb_panel->bounce_buffer[0] + restart_skip_bytes,
            .buffer_alignment = buffer_alignment,
            .length = MIN(LCD_DMA_DESCRIPTOR_BUFFER_MAX_SIZE, rgb_panel->bb_size) - restart_skip_bytes,
        };
        ESP_RETURN_ON_ERROR(gdma_link_mount_buffers(rgb_panel->dma_restart_link, 0, &restart_buffer_mount_cfg, 1, NULL),
                            TAG, "mount DMA restart buffer failed");

        // Magic here: we use the restart link to restart the bounce buffer link list, so concat them
        gdma_link_concat(rgb_panel->dma_restart_link, 0, rgb_panel->dma_bb_link, 1);
#endif
    } else {
        // DMA is used to convey the frame buffer
        size_t buffer_alignment = rgb_panel->flags.fb_in_psram ? rgb_panel->ext_mem_align : rgb_panel->int_mem_align;
        uint32_t num_dma_nodes = esp_dma_calculate_node_count(rgb_panel->fb_size, buffer_alignment, LCD_DMA_DESCRIPTOR_BUFFER_MAX_SIZE);
        gdma_link_list_config_t link_cfg = {
            .item_alignment = LCD_GDMA_DESCRIPTOR_ALIGN,
            .num_items = num_dma_nodes,
            .flags = {
                .check_owner = true,
            },
        };
        gdma_buffer_mount_config_t mount_cfg = {
            .length = rgb_panel->fb_size,
            .flags = {
                .mark_final = rgb_panel->flags.stream_mode ? GDMA_FINAL_LINK_TO_DEFAULT : GDMA_FINAL_LINK_TO_NULL,
                .mark_eof = true,
            },
        };
        for (size_t i = 0; i < rgb_panel->num_fbs; i++) {
            ESP_RETURN_ON_ERROR(gdma_new_link_list(&link_cfg, &rgb_panel->dma_fb_links[i]), TAG, "create frame buffer DMA link failed");
            // mount bounce buffers to the DMA link list
            mount_cfg.buffer = rgb_panel->fbs[i];
            mount_cfg.buffer_alignment = buffer_alignment;
            ESP_RETURN_ON_ERROR(gdma_link_mount_buffers(rgb_panel->dma_fb_links[i], 0, &mount_cfg, 1, NULL),
                                TAG, "mount DMA frame buffer failed");
        }
#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
        // create restart link
        gdma_link_list_config_t restart_link_cfg = {
            .item_alignment = LCD_GDMA_DESCRIPTOR_ALIGN,
            .num_items = 1, // the restart link only contains one node
            .flags = {
                .check_owner = true,
            }
        };
        ESP_RETURN_ON_ERROR(gdma_new_link_list(&restart_link_cfg, &rgb_panel->dma_restart_link), TAG, "create DMA restart link list failed");
        gdma_buffer_mount_config_t restart_buffer_mount_cfg = {
            .buffer = rgb_panel->fbs[0] + restart_skip_bytes,
            .buffer_alignment = buffer_alignment,
            .length = MIN(LCD_DMA_DESCRIPTOR_BUFFER_MAX_SIZE, rgb_panel->fb_size) - restart_skip_bytes,
            .flags.bypass_buffer_align_check = true, // the restart buffer may doesn't match the buffer alignment but it doesn't really matter in this case
        };
        ESP_RETURN_ON_ERROR(gdma_link_mount_buffers(rgb_panel->dma_restart_link, 0, &restart_buffer_mount_cfg, 1, NULL),
                            TAG, "mount DMA restart buffer failed");

        // Magic here: we use the restart link to restart the frame buffer link list, so concat them
        gdma_link_concat(rgb_panel->dma_restart_link, 0, rgb_panel->dma_fb_links[0], 1);
#endif
    }

    return ESP_OK;
}

// reset the GDMA channel every VBlank to stop permanent desyncs from happening.
// Note that this fix can lead to single-frame desyncs itself, as in: if this interrupt
// is late enough, the display will shift as the LCD controller already read out the
// first data bytes, and resetting DMA will re-send those. However, the single-frame
// desync this leads to is preferable to the permanent desync that could otherwise
// happen. It's also not super-likely as this interrupt has the entirety of the VBlank
// time to reset DMA.
static IRAM_ATTR void lcd_rgb_panel_try_restart_transmission(esp_rgb_panel_t *panel)
{
    int bb_size_px = panel->bb_size / (panel->fb_bits_per_pixel / 8);
    bool do_restart = false;
    if (panel->bb_size) {
        s_bb_stats.frames++;
        if (panel->bb_eof_count != panel->expect_eof_count) {
            uint32_t c = (uint32_t)panel->bb_eof_count;
            if (!s_bb_stats.bad_frames || c < s_bb_stats.bad_min) s_bb_stats.bad_min = c;
            if (!s_bb_stats.bad_frames || c > s_bb_stats.bad_max) s_bb_stats.bad_max = c;
            s_bb_stats.bad_frames++;
        }
    }
#if CONFIG_LCD_RGB_RESTART_IN_VSYNC
    do_restart = true;
    portENTER_CRITICAL_ISR(&panel->spinlock);
    panel->bb_eof_count = 0;            /* the DMA starts again with bounce buffer 0 */
    portEXIT_CRITICAL_ISR(&panel->spinlock);
#else
    portENTER_CRITICAL_ISR(&panel->spinlock);
    if (panel->flags.need_restart) {
        panel->flags.need_restart = false;
        do_restart = true;
    }
    if (panel->bb_eof_count < panel->expect_eof_count) {
        do_restart = true;
    }
    panel->bb_eof_count = 0;
    portEXIT_CRITICAL_ISR(&panel->spinlock);
#endif // CONFIG_LCD_RGB_RESTART_IN_VSYNC

    if (!do_restart) {
        return;
    }

    if (panel->bb_size) {
        // Catch de-synced frame buffer and reset if needed.
        if (panel->bounce_pos_px > bb_size_px * RGB_LCD_PANEL_BOUNCE_BUF_NUM) {
            panel->bounce_pos_px = 0;
        }
        // Pre-fill bounce buffer 0, if the EOF ISR didn't do that already. It must be complete
        // before the LCD DMA starts: CPU copy (the DMA refill completes asynchronously).
        if (panel->bounce_pos_px < bb_size_px) {
#if CONFIG_LCD_RGB_BOUNCE_DMA
            bool ready = panel->m2m_ready;
            panel->m2m_ready = false;
            lcd_rgb_panel_fill_bounce_buffer(panel, panel->bounce_buffer[0]);
            panel->m2m_ready = ready;
#else
            lcd_rgb_panel_fill_bounce_buffer(panel, panel->bounce_buffer[0]);
#endif
        }
    }

    lcd_ll_stop(panel->hal.dev);
    lcd_ll_fifo_reset(panel->hal.dev);
    gdma_reset(panel->dma_chan);
    lcd_ll_reset(panel->hal.dev);
    lcd_ll_start(panel->hal.dev);
#if RGB_LCD_NEEDS_SEPARATE_RESTART_LINK
    // restart the DMA by a special DMA node
    gdma_start(panel->dma_chan, gdma_link_get_head_addr(panel->dma_restart_link));
#else
    if (panel->bb_size) {
        gdma_start(panel->dma_chan, gdma_link_get_head_addr(panel->dma_bb_link));
    } else {
        gdma_start(panel->dma_chan, gdma_link_get_head_addr(panel->dma_fb_links[panel->cur_fb_index]));
    }
#endif

    if (panel->bb_size) {
        // Fill the other bounce buffers while the 1st is being sent out, if needed.
        for (int i = 1; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
            if (panel->bounce_pos_px < bb_size_px * (i + 1)) {
                lcd_rgb_panel_fill_bounce_buffer(panel, panel->bounce_buffer[i]);
            }
        }
    }

}

static void lcd_rgb_panel_start_transmission(esp_rgb_panel_t *rgb_panel)
{
    // reset FIFO of DMA and LCD, in case there remains old frame data
    gdma_reset(rgb_panel->dma_chan);
    lcd_ll_stop(rgb_panel->hal.dev);
    lcd_ll_reset(rgb_panel->hal.dev);
    lcd_ll_fifo_reset(rgb_panel->hal.dev);

    // pre-fill bounce buffers if needed
    if (rgb_panel->bb_size) {
        rgb_panel->bounce_pos_px = 0;
#if CONFIG_LCD_RGB_BOUNCE_DMA
        bool ready = rgb_panel->m2m_ready;   // both must be complete before the LCD starts: CPU copy
        rgb_panel->m2m_ready = false;
#endif
        for (int i = 0; i < RGB_LCD_PANEL_BOUNCE_BUF_NUM; i++) {
            lcd_rgb_panel_fill_bounce_buffer(rgb_panel, rgb_panel->bounce_buffer[i]);
        }
#if CONFIG_LCD_RGB_BOUNCE_DMA
        rgb_panel->m2m_ready = ready;
#endif
    }

    // the start of DMA should be prior to the start of LCD engine
    if (rgb_panel->bb_size) {
        gdma_start(rgb_panel->dma_chan, gdma_link_get_head_addr(rgb_panel->dma_bb_link));
    } else {
        gdma_start(rgb_panel->dma_chan, gdma_link_get_head_addr(rgb_panel->dma_fb_links[rgb_panel->cur_fb_index]));
    }
    // delay 1us is sufficient for DMA to pass data to LCD FIFO
    // in fact, this is only needed when LCD pixel clock is set too high
    esp_rom_delay_us(1);
    // start LCD engine
    lcd_ll_start(rgb_panel->hal.dev);
}

IRAM_ATTR static void lcd_rgb_panel_try_update_pclk(esp_rgb_panel_t *rgb_panel)
{
    hal_utils_clk_div_t lcd_clk_div = {};
    portENTER_CRITICAL_ISR(&rgb_panel->spinlock);
    if (unlikely(rgb_panel->flags.need_update_pclk)) {
        rgb_panel->flags.need_update_pclk = false;
        rgb_panel->timings.pclk_hz = lcd_hal_cal_pclk_freq(&rgb_panel->hal, rgb_panel->src_clk_hz, rgb_panel->timings.pclk_hz, &lcd_clk_div);
        LCD_CLOCK_SRC_ATOMIC() {
            lcd_ll_set_group_clock_coeff(rgb_panel->hal.dev, lcd_clk_div.integer, lcd_clk_div.denominator, lcd_clk_div.numerator);
        }
    }
    portEXIT_CRITICAL_ISR(&rgb_panel->spinlock);
}

// Second half of the VSYNC hack: leave the VSYNC phase and go back to half-frame timing
IRAM_ATTR static void lcd_rgb_panel_finish_vsync_phase(esp_rgb_panel_t *rgb_panel)
{
    lcd_ll_set_vertical_timing(rgb_panel->hal.dev,
                               1,
                               1,
                               rgb_panel->timings.v_res / 2,
                               1);
    (rgb_panel->hal.dev)->lcd_user.lcd_update_reg = 1;
    lcd_ll_reset(rgb_panel->hal.dev);

    // the reset above might have raised the interrupt again
    lcd_ll_clear_interrupt_status(rgb_panel->hal.dev, LCD_LL_EVENT_RGB);
    rgb_panel->vsync_phase_active = false;

    if (rgb_panel->flags.stream_mode) {
        // check whether to restart the transmission
        lcd_rgb_panel_try_restart_transmission(rgb_panel);
    }
}

IRAM_ATTR static bool lcd_rgb_vsync_timer_cb(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *user_ctx)
{
    esp_rgb_panel_t *rgb_panel = (esp_rgb_panel_t *)user_ctx;
    gptimer_stop(timer);   // one-shot: the counter keeps running after the alarm otherwise
    lcd_rgb_panel_finish_vsync_phase(rgb_panel);
    return false;          // no task wake-up needed
}

static esp_err_t lcd_rgb_panel_init_vsync_timer(esp_rgb_panel_t *rgb_panel)
{
    gptimer_config_t timer_cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,   // 1 tick = 1 us
        .intr_priority = 3,
    };
    ESP_RETURN_ON_ERROR(gptimer_new_timer(&timer_cfg, &rgb_panel->vsync_timer), TAG, "new gptimer failed");
    gptimer_event_callbacks_t cbs = {
        .on_alarm = lcd_rgb_vsync_timer_cb,
    };
    ESP_RETURN_ON_ERROR(gptimer_register_event_callbacks(rgb_panel->vsync_timer, &cbs, rgb_panel),
                        TAG, "register gptimer callback failed");
    ESP_RETURN_ON_ERROR(gptimer_enable(rgb_panel->vsync_timer), TAG, "enable gptimer failed");
    return ESP_OK;
}

IRAM_ATTR static void rgb_lcd_default_isr_handler(void *args)
{
    esp_rgb_panel_t *rgb_panel = (esp_rgb_panel_t *)args;
    bool need_yield = false;
    static int skip_half = 0;

    // clear the interrupt status
    uint32_t intr_status = lcd_ll_get_interrupt_status(rgb_panel->hal.dev);
    lcd_ll_clear_interrupt_status(rgb_panel->hal.dev, intr_status);

#if LCD_LL_EVENT_UNDERRUN
    if (intr_status & LCD_LL_EVENT_UNDERRUN) {
        ESP_EARLY_LOGE(TAG, "LCD underrun");
    }
#endif

    // VSYNC event happened
    if (intr_status & LCD_LL_EVENT_VSYNC_END) {
        // the VSYNC phase is running, the timer ISR will finish it
        if (rgb_panel->vsync_phase_active) {
            return;
        }
        skip_half++;
        if (skip_half == 2) {
            skip_half = 0;
            gdma_reset(rgb_panel->dma_chan);
            lcd_ll_fifo_reset(rgb_panel->hal.dev);
            rgb_panel->vsync_phase_active = true;
            lcd_ll_set_vertical_timing(rgb_panel->hal.dev,
                                       rgb_panel->timings.vsync_pulse_width,
                                       rgb_panel->timings.vsync_back_porch,
                                       1,
                                       rgb_panel->timings.vsync_front_porch);
            (rgb_panel->hal.dev)->lcd_user.lcd_update_reg = 1;
            lcd_ll_reset(rgb_panel->hal.dev);

            // arm the one-shot timer as the last step, so the time base starts right after the reset
            const gptimer_alarm_config_t alarm_cfg = {
                .alarm_count = RGB_LCD_VSYNC_PHASE_US,
                .reload_count = 0,
                .flags.auto_reload_on_alarm = false,
            };
            gptimer_handle_t t = rgb_panel->vsync_timer;
            if (gptimer_set_raw_count(t, 0) != ESP_OK ||
                gptimer_set_alarm_action(t, &alarm_cfg) != ESP_OK ||
                gptimer_start(t) != ESP_OK) {
                // fallback: old blocking behaviour
                esp_rom_delay_us(RGB_LCD_VSYNC_PHASE_US);
                lcd_rgb_panel_finish_vsync_phase(rgb_panel);
            }
        }
#if 0
        // call user registered callback
        if (rgb_panel->on_vsync) {
            if (rgb_panel->on_vsync(&rgb_panel->base, NULL, rgb_panel->user_ctx)) {
                need_yield = true;
            }
        }

        // check whether to update the PCLK frequency, it should be safe to update the PCLK frequency in the VSYNC interrupt
        lcd_rgb_panel_try_update_pclk(rgb_panel);
#endif
    }
    // yield if needed
    if (need_yield) {
        portYIELD_FROM_ISR();
    }
}

#if CONFIG_LCD_ENABLE_DEBUG_LOG
__attribute__((constructor))
static void rgb_lcd_override_default_log_level(void)
{
    esp_log_level_set(TAG, ESP_LOG_VERBOSE);
}
#endif

esp_err_t esp_lcd_rgb_panel_get_bb_stats(esp_lcd_panel_handle_t panel, esp_lcd_rgb_bb_stats_t *stats, bool reset)
{
    ESP_RETURN_ON_FALSE(panel && stats, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_rgb_panel_t *rgb_panel = __containerof(panel, esp_rgb_panel_t, base);
    const uint32_t mhz = (uint32_t)(esp_clk_cpu_freq() / 1000000);
    if (!s_bb_stats.budget && rgb_panel->bb_size && rgb_panel->timings.pclk_hz) {
        /* one bounce buffer = bb lines of (h_res + horizontal porches) pixel clocks */
        uint64_t lines = rgb_panel->bb_size / (rgb_panel->fb_bits_per_pixel / 8) / rgb_panel->timings.h_res;
        uint64_t line_clk = rgb_panel->timings.h_res + rgb_panel->timings.hsync_pulse_width +
                            rgb_panel->timings.hsync_back_porch + rgb_panel->timings.hsync_front_porch;
        s_bb_stats.budget = (uint32_t)(lines * line_clk * esp_clk_cpu_freq() / rgb_panel->timings.pclk_hz);
        s_bb_stats.deadline = s_bb_stats.budget * (RGB_LCD_PANEL_BOUNCE_BUF_NUM - 1);
    }
    stats->budget_us = s_bb_stats.deadline / mhz;
    stats->max_interval_us = s_bb_stats.max_interval / mhz;
    stats->max_fill_us = s_bb_stats.max_fill / mhz;
    stats->fills = s_bb_stats.fills;
    stats->late_interval = s_bb_stats.late_interval;
    stats->long_fill = s_bb_stats.long_fill;
    stats->cpu_fills = s_bb_stats.cpu_fills;
    stats->frames = s_bb_stats.frames;
    stats->bad_frames = s_bb_stats.bad_frames;
    stats->bad_min = s_bb_stats.bad_min;
    stats->bad_max = s_bb_stats.bad_max;
    stats->expected = rgb_panel->expect_eof_count;
    stats->caught_up = s_bb_stats.caught_up;
    stats->unmatched = s_bb_stats.unmatched;
    if (reset) {
        s_bb_stats.caught_up = 0;
        s_bb_stats.unmatched = 0;
        s_bb_stats.cpu_fills = 0;
        s_bb_stats.frames = 0;
        s_bb_stats.bad_frames = 0;
        s_bb_stats.max_interval = 0;
        s_bb_stats.max_fill = 0;
        s_bb_stats.fills = 0;
        s_bb_stats.late_interval = 0;
        s_bb_stats.long_fill = 0;
    }
    return ESP_OK;
}
