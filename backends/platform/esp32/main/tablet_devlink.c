/* Development link on the second CDC-ACM port, see tablet_devlink.h.
 *
 * Protocol: the host sends one command per line ("\n"). Every command answers with one line
 * "@@ok ..." or "@@err ...", binary transfers are announced by such a line:
 *
 *   ping                          @@ok pong
 *   info                          @@ok key=value ... (app, partitions, heap, uptime, reset reason)
 *   reboot                        @@ok, then esp_restart()
 *   dl                            @@ok, then restart into the ROM download mode (USB-OTG), for esptool
 *   md5 <off> <len>               @@ok <md5 of the flash range>
 *   flash <off> <len> <md5> [zlen] self-flash inside the ota_0 slot (ScummVM) only, raw or zlib,
 *                                 see cmd_flash()
 *   shot [div]                    @@shot <w> <h>, then w*h RGB565 pixels of the framebuffer on
 *                                 screen (panel orientation 720x1280), every div-th pixel
 *   touch <x> <y> | touch up      remote contact in landscape coordinates (1280x720)
 *   tap <x> <y> [ms]              contact for ms (default 100), then released
 *   key <name>                    key press for ScummVM (main.cpp: esc, f1..f12, space, a, ...)
 *   lcd                           @@ok bounce buffer statistics (not reset)
 *   loglevel <tag|*> <0..5>       esp_log_level_set()
 *
 * Self-flash works while ScummVM runs because the whole app runs from PSRAM
 * (CONFIG_SPIRAM_XIP_FROM_PSRAM, the flash cache is not disabled for flash writes either) and
 * needs CONFIG_SPI_FLASH_DANGEROUS_WRITE_ALLOWED (the running slot is protected otherwise).
 * cmd_flash() checks the range itself: never the bootloader, partition table, otadata or ota_1.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sdkconfig.h"
#include "tablet_devlink.h"

#if CONFIG_TINYUSB_CDC_ENABLED && CONFIG_TINYUSB_CDC_COUNT >= 2
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_md5.h"
#include "miniz.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "hal/axi_icm_ll.h"
#include "riscv/rvruntime-frames.h"
#include "soc/lp_system_reg.h"
#include "soc/soc.h"
#include "tinyusb_cdc_acm.h"
#include "tablet_lcd.h"

static const char *TAG = "devlink";

#define ITF             TINYUSB_CDC_ACM_1
#define CMD_LINE_MAX        160
#define CHUNK           (64 * 1024)
#define SECTOR          4096
#define RX_TIMEOUT_MS   3000

static TaskHandle_t s_task;
static int64_t s_tap_release_us;    /* end of a "tap", 0 = none */

static void on_rx(int itf, cdcacm_event_t *event)
{
    (void)itf;
    (void)event;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

/* ---- Transport ------------------------------------------------------------------------- */

static void tx(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    int64_t deadline = esp_timer_get_time() + 2000000;
    while (len > 0) {
        size_t n = tinyusb_cdcacm_write_queue(ITF, p, len);
        p += n;
        len -= n;
        if (len > 0) {
            if (tinyusb_cdcacm_write_flush(ITF, pdMS_TO_TICKS(50)) != ESP_OK && esp_timer_get_time() > deadline) {
                return;                 /* nobody reads: drop the rest */
            }
        }
    }
    tinyusb_cdcacm_write_flush(ITF, pdMS_TO_TICKS(50));
}

static void reply(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof(buf) - 2) {
        n = sizeof(buf) - 2;
    }
    buf[n++] = '\n';
    tx(buf, n);
}

/* Bytes received but not consumed yet */
static uint8_t s_rx[2048];
static size_t s_rx_len, s_rx_pos;

/* Fills s_rx; waits up to timeout_ms for data. False on timeout. */
static bool rx_fill(int timeout_ms)
{
    if (s_rx_pos < s_rx_len) {
        return true;
    }
    s_rx_pos = s_rx_len = 0;
    for (;;) {
        size_t got = 0;
        if (tinyusb_cdcacm_read(ITF, s_rx, sizeof(s_rx), &got) == ESP_OK && got > 0) {
            s_rx_len = got;
            return true;
        }
        if (timeout_ms <= 0) {
            return false;
        }
        int step = timeout_ms < 20 ? timeout_ms : 20;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(step));
        timeout_ms -= step;
    }
}

static bool rx_exact(uint8_t *dst, size_t len)
{
    while (len > 0) {
        if (!rx_fill(RX_TIMEOUT_MS)) {
            return false;
        }
        size_t n = s_rx_len - s_rx_pos;
        if (n > len) {
            n = len;
        }
        memcpy(dst, s_rx + s_rx_pos, n);
        s_rx_pos += n;
        dst += n;
        len -= n;
    }
    return true;
}

/* ---- Commands -------------------------------------------------------------------------- */

static void hex(const uint8_t *d, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) {
        sprintf(out + 2 * i, "%02x", d[i]);
    }
}

static const esp_partition_t *slot0(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
}

static void cmd_info(void)
{
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_partition_t *p0 = slot0();
    const esp_partition_t *p1 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    esp_app_desc_t other;
    const char *other_name = "-";
    if (p1 && esp_ota_get_partition_description(p1, &other) == ESP_OK) {
        other_name = other.project_name;
    }
    char elf[17];
    esp_app_get_elf_sha256(elf, sizeof(elf));
    reply("@@ok project=%s version=%s elf=%s idf=%s running=%s@0x%lx boot=%s ota_0=0x%lx+0x%lx ota_1=0x%lx+0x%lx(%s) "
          "heap_int=%u heap_int_min=%u heap_int_big=%u heap_psram=%u uptime_ms=%lld reset=%d",
          d->project_name, d->version, elf, d->idf_ver,
          run ? run->label : "?", run ? (unsigned long)run->address : 0UL, boot ? boot->label : "?",
          p0 ? (unsigned long)p0->address : 0UL, p0 ? (unsigned long)p0->size : 0UL,
          p1 ? (unsigned long)p1->address : 0UL, p1 ? (unsigned long)p1->size : 0UL, other_name,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
          esp_timer_get_time() / 1000, (int)esp_reset_reason());
}

static bool flash_md5(uint32_t off, uint32_t len, uint8_t *buf, uint8_t digest[16])
{
    md5_context_t ctx;
    esp_rom_md5_init(&ctx);
    while (len > 0) {
        uint32_t n = len > CHUNK ? CHUNK : len;
        if (esp_flash_read(NULL, buf, off, n) != ESP_OK) {
            return false;
        }
        esp_rom_md5_update(&ctx, buf, n);
        off += n;
        len -= n;
    }
    esp_rom_md5_final(digest, &ctx);
    return true;
}

static void cmd_md5(uint32_t off, uint32_t len)
{
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    uint8_t d[16];
    char h[33];
    if (!buf) {
        reply("@@err no memory");
        return;
    }
    if (!flash_md5(off, len, buf, d)) {
        reply("@@err read failed");
    } else {
        hex(d, 16, h);
        reply("@@ok %s", h);
    }
    free(buf);
}

/* Self-flash. The host sends the image (len bytes) raw or as one zlib stream (zlen > 0), in
 * blocks of at most "@@ready <block>" bytes, each one after an "@@more" request. Progress:
 * "@@ack <bytes done> <sectors written>" per 64 KiB. Only the 4 KiB sectors that differ are erased
 * and written. At the end the range is read back: "@@ok <md5> ..." if it matches, else "@@err". */
#define BLOCK   (16 * 1024)

typedef struct {
    uint32_t in_left;           /* bytes the host still has to send */
    uint8_t *in;                /* current input block */
    size_t in_len, in_pos;
    tinfl_decompressor *inf;    /* NULL: raw */
    bool done;                  /* zlib stream ended */
} flash_src_t;

static int64_t s_t_rx, s_t_inf;     /* time spent receiving / inflating in one self-flash */

static bool src_next_block(flash_src_t *src)
{
    int64_t t = esp_timer_get_time();
    if (src->in_left == 0) {
        return false;
    }
    size_t n = src->in_left > BLOCK ? BLOCK : src->in_left;
    reply("@@more");
    bool ok = rx_exact(src->in, n);
    s_t_rx += esp_timer_get_time() - t;
    if (!ok) {
        return false;
    }
    src->in_left -= n;
    src->in_len = n;
    src->in_pos = 0;
    return true;
}

/* Fills out with exactly n bytes of the image (n <= CHUNK; the ring is CHUNK bytes, a multiple of
 * the 32 KiB dictionary, and every call starts at its beginning) */
static bool src_read(flash_src_t *src, uint8_t *out, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (src->in_pos == src->in_len && !src->done && !src_next_block(src)) {
            return false;
        }
        if (!src->inf) {
            size_t k = src->in_len - src->in_pos;
            if (k > n - got) {
                k = n - got;
            }
            memcpy(out + got, src->in + src->in_pos, k);
            src->in_pos += k;
            got += k;
            continue;
        }
        if (src->done) {
            return false;
        }
        /* the ring must be offered whole (a power of two): the stream itself ends after n
         * bytes in the last chunk */
        size_t in_bytes = src->in_len - src->in_pos;
        size_t out_bytes = CHUNK - got;
        int flags = TINFL_FLAG_PARSE_ZLIB_HEADER | (src->in_left ? TINFL_FLAG_HAS_MORE_INPUT : 0);
        int64_t t = esp_timer_get_time();
        tinfl_status st = tinfl_decompress(src->inf, src->in + src->in_pos, &in_bytes, out, out + got, &out_bytes, flags);
        s_t_inf += esp_timer_get_time() - t;
        src->in_pos += in_bytes;
        got += out_bytes;
        if (got > n) {
            ESP_LOGE(TAG, "inflate: image longer than announced");
            return false;
        }
        if (st == TINFL_STATUS_DONE) {
            src->done = true;
        } else if (st < 0) {
            ESP_LOGE(TAG, "inflate failed (%d)", (int)st);
            return false;
        }
    }
    return true;
}

static void cmd_flash(uint32_t off, uint32_t len, const char *md5_hex, uint32_t zlen)
{
    const esp_partition_t *p0 = slot0();
    if (!p0 || off < p0->address || off % SECTOR || len == 0 || off + len > p0->address + p0->size || off + len < off) {
        reply("@@err range must lie inside ota_0 (0x%lx+0x%lx), sector aligned",
              p0 ? (unsigned long)p0->address : 0UL, p0 ? (unsigned long)p0->size : 0UL);
        return;
    }
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    uint8_t *old = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    flash_src_t src = { .in_left = zlen ? zlen : len, .in = heap_caps_malloc(BLOCK, MALLOC_CAP_SPIRAM) };
    if (zlen) {
        src.inf = heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM);
        if (src.inf) {
            tinfl_init(src.inf);
        }
    }
    if (!buf || !old || !src.in || (zlen && !src.inf)) {
        free(buf);
        free(old);
        free(src.in);
        free(src.inf);
        reply("@@err no memory");
        return;
    }
    ESP_LOGW(TAG, "self-flash 0x%lx+0x%lx%s", (unsigned long)off, (unsigned long)len, zlen ? " (zlib)" : "");
    int64_t t0 = esp_timer_get_time();
    s_t_rx = s_t_inf = 0;
    unsigned written = 0;
    reply("@@ready %u", (unsigned)BLOCK);
    uint32_t pos = 0;
    bool ok = true;
    while (pos < len) {
        uint32_t n = len - pos > CHUNK ? CHUNK : len - pos;
        if (!src_read(&src, buf, n)) {
            reply("@@err no data (timeout or bad stream) at 0x%lx", (unsigned long)pos);
            ok = false;
            break;
        }
        /* pad the last chunk to whole sectors with 0xFF */
        uint32_t span = (n + SECTOR - 1) / SECTOR * SECTOR;
        memset(buf + n, 0xFF, span - n);
        if (esp_flash_read(NULL, old, off + pos, span) != ESP_OK) {
            reply("@@err read failed at 0x%lx", (unsigned long)(off + pos));
            ok = false;
            break;
        }
        /* Sectors that differ. If most of a whole 64 KiB block differs, one block erase is much
         * faster than one erase per sector; then every sector that is not blank is written. */
        unsigned w = 0, diff = 0;
        bool differs[CHUNK / SECTOR];
        for (uint32_t s = 0; s < span; s += SECTOR) {
            differs[s / SECTOR] = memcmp(buf + s, old + s, SECTOR) != 0;
            diff += differs[s / SECTOR];
        }
        bool block = span == CHUNK && (off + pos) % CHUNK == 0 && diff >= CHUNK / SECTOR / 2;
        if (block && esp_flash_erase_region(NULL, off + pos, CHUNK) != ESP_OK) {
            reply("@@err erase failed at 0x%lx", (unsigned long)(off + pos));
            ok = false;
        }
        for (uint32_t s = 0; s < span && ok; s += SECTOR) {
            if (block) {
                bool blank = true;
                for (uint32_t i = 0; i < SECTOR && blank; i += 4) {
                    blank = *(const uint32_t *)(buf + s + i) == 0xFFFFFFFFu;
                }
                if (blank) {
                    continue;
                }
            } else if (!differs[s / SECTOR]) {
                continue;
            } else if (esp_flash_erase_region(NULL, off + pos + s, SECTOR) != ESP_OK) {
                reply("@@err erase failed at 0x%lx", (unsigned long)(off + pos + s));
                ok = false;
                break;
            }
            if (esp_flash_write(NULL, buf + s, off + pos + s, SECTOR) != ESP_OK) {
                reply("@@err write failed at 0x%lx", (unsigned long)(off + pos + s));
                ok = false;
            }
        }
        w = diff;
        if (!ok) {
            break;
        }
        written += w;
        pos += n;
        reply("@@ack %lu %u", (unsigned long)pos, w);
    }
    if (ok) {
        uint8_t d[16];
        char h[33];
        if (!flash_md5(off, len, buf, d)) {
            reply("@@err read back failed");
        } else {
            hex(d, 16, h);
            if (strcasecmp(h, md5_hex) == 0) {
                reply("@@ok %s sectors=%u ms=%lld rx_ms=%lld inflate_ms=%lld", h, written,
                      (esp_timer_get_time() - t0) / 1000, s_t_rx / 1000, s_t_inf / 1000);
            } else {
                reply("@@err md5 %s, expected %s", h, md5_hex);
            }
        }
    } else {
        /* drop whatever the host still sends */
        while (rx_fill(300)) {
            s_rx_pos = s_rx_len;
        }
    }
    ESP_LOGW(TAG, "self-flash %s, %u sectors written", ok ? "done" : "failed", written);
    free(buf);
    free(old);
    free(src.in);
    free(src.inf);
}

/* AXI interconnect QoS (experiments with the LCD refill under load): arbiter priorities of the
 * master ports and the regulators (rate, burstiness) */
static void cmd_qos(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "prio")) {
        /* qos prio <cpu|cache|dma2d|gdma> <write> <read> */
        int w = atoi(argv[3]), r = argc > 4 ? atoi(argv[4]) : w;
        const char *m = argv[2];
        if (!strcmp(m, "cpu")) axi_icm_ll_set_cpu_qos_arbiter_prio(w, r);
        else if (!strcmp(m, "cache")) axi_icm_ll_set_cache_qos_arbiter_prio(w, r);
        else if (!strcmp(m, "dma2d")) axi_icm_ll_set_dma2d_qos_arbiter_prio(w, r);
        else if (!strcmp(m, "gdma")) axi_icm_ll_set_gdma_qos_arbiter_prio(w, r);
        else { reply("@@err master: cpu cache dma2d gdma"); return; }
    } else if (argc == 6 && !strcmp(argv[1], "rate")) {
        /* qos rate <master id> <peak level> <transaction level> <r|w> */
        axi_icm_ll_set_qos_peak_transaction_rate((axi_icm_ll_master_id_t)atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
                                                 argv[5][0] == 'w' ? AXI_ICM_ACCESS_WRITE : AXI_ICM_ACCESS_READ);
    } else if (argc == 5 && !strcmp(argv[1], "burst")) {
        /* qos burst <master id> <1..256> <r|w> */
        axi_icm_ll_set_qos_burstiness((axi_icm_ll_master_id_t)atoi(argv[2]), atoi(argv[3]),
                                      argv[4][0] == 'w' ? AXI_ICM_ACCESS_WRITE : AXI_ICM_ACCESS_READ);
    } else if (argc != 1) {
        reply("@@err qos [prio <m> <w> [r] | rate <id> <peak> <xct> <r|w> | burst <id> <n> <r|w>]");
        return;
    }
    reply("@@ok arqos=0x%08lx awqos=0x%08lx (4 bits each: cpu cache dma2d gdma1 gdma2 h264_1 h264_2 axi_gdma)",
          (unsigned long)AXI_ICM.mst_arqos_reg0.val, (unsigned long)AXI_ICM.mst_awqos_reg0.val);
}

/* Where a task is: state, saved PC and RA, and the words on its stack that look like code
 * addresses (the host decodes them with addr2line; a stack scan, not an exact backtrace). Only
 * for tasks that are not running at the moment (blocked, ready or suspended). */
static const char *const s_task_names[] = {
    "main", "gfx", "audio", "blkcache", "devlink", "touch", "battery", "button", "ui", "lcd_stats",
    "TinyUSB", "tusb_tsk", "IDLE0", "IDLE1", "ipc0", "ipc1", "esp_timer",
};

static bool is_code(uint32_t v)
{
    return (v & 1) == 0 && ((v >= 0x40000000 && v < 0x4C000000) || (v >= 0x4FF00000 && v < 0x4FFC0000));
}

static void cmd_bt(const char *name, int words)
{
    TaskHandle_t t = xTaskGetHandle(name);
    if (!t) {
        reply("@@err no task %s", name);
        return;
    }
    if (t == xTaskGetCurrentTaskHandle()) {
        reply("@@err that is me");
        return;
    }
    if (words <= 0 || words > 4096) {
        words = 512;
    }
    static const char st[] = "RrBSDI";     /* running, ready, blocked, suspended, deleted, invalid */
    eTaskState state = eTaskGetState(t);
    /* the first member of the TCB is the saved stack pointer, which points at the context frame */
    const RvExcFrame *f = *(RvExcFrame *const *)t;
    const uint32_t *sp = (const uint32_t *)((const uint8_t *)f + sizeof(RvExcFrame));
    char line[480];
    int n = snprintf(line, sizeof(line), "@@ok %s state=%c core=%d prio=%u pc=0x%08lx ra=0x%08lx sp=0x%08lx stack:",
                     name, st[state < 6 ? state : 5], (int)xTaskGetCoreID(t), (unsigned)uxTaskPriorityGet(t),
                     (unsigned long)f->mepc, (unsigned long)f->ra, (unsigned long)f->sp);
    int found = 0;
    for (int i = 0; i < words && found < 40 && n < (int)sizeof(line) - 12; i++) {
        uint32_t v = sp[i];
        if (is_code(v)) {
            n += snprintf(line + n, sizeof(line) - n, " 0x%08lx", (unsigned long)v);
            found++;
        }
    }
    reply("%s", line);
}

static void cmd_tasks(void)
{
    char line[480];
    int n = snprintf(line, sizeof(line), "@@ok");
    for (size_t i = 0; i < sizeof(s_task_names) / sizeof(s_task_names[0]); i++) {
        TaskHandle_t t = xTaskGetHandle(s_task_names[i]);
        if (t && n < (int)sizeof(line) - 40) {
            n += snprintf(line + n, sizeof(line) - n, " %s:%c/%u/%u", s_task_names[i], "RrBSDI"[eTaskGetState(t) < 6 ? eTaskGetState(t) : 5],
                          (unsigned)uxTaskPriorityGet(t), (unsigned)uxTaskGetStackHighWaterMark(t));
        }
    }
    reply("%s", line);
}

/* Link throughput test: receives n bytes, discards them */
static void cmd_sink(uint32_t n)
{
    uint8_t tmp[512];
    int64_t t0 = esp_timer_get_time();
    reply("@@ready");
    while (n > 0) {
        uint32_t k = n > sizeof(tmp) ? sizeof(tmp) : n;
        if (!rx_exact(tmp, k)) {
            reply("@@err timeout, %lu left", (unsigned long)n);
            return;
        }
        n -= k;
    }
    reply("@@ok ms=%lld", (esp_timer_get_time() - t0) / 1000);
}

static void cmd_shot(int div)
{
    int pw, ph;
    const uint16_t *fb = tablet_lcd_front_fb(&pw, &ph);
    if (!fb) {
        reply("@@err no framebuffer");
        return;
    }
    if (div < 1 || div > 8) {
        div = 1;
    }
    int w = pw / div, h = ph / div;
    uint16_t *copy = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM);
    if (!copy) {
        reply("@@err no memory");
        return;
    }
    /* copy first (quick), then send: the picture is one frame, not torn by the transfer time */
    for (int y = 0; y < h; y++) {
        const uint16_t *src = fb + (size_t)y * div * pw;
        uint16_t *dst = copy + (size_t)y * w;
        if (div == 1) {
            memcpy(dst, src, (size_t)w * 2);
        } else {
            for (int x = 0; x < w; x++) {
                dst[x] = src[x * div];
            }
        }
    }
    reply("@@shot %d %d", w, h);
    tx(copy, (size_t)w * h * 2);
    free(copy);
}

static void cmd_dl(void)
{
    reply("@@ok rebooting into the ROM download mode");
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGW(TAG, "restart into download mode");
#if CONFIG_TABLET_POWER_HOLD_GPIO >= 0
    /* The ROM does not drive PWR_EN: try to latch the pad across the reset (the host tool
     * drives it again as soon as esptool is connected) */
    gpio_hold_en(CONFIG_TABLET_POWER_HOLD_GPIO);
#endif
    REG_SET_BIT(LP_SYSTEM_REG_SYS_CTRL_REG, LP_SYSTEM_REG_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}

int tablet_gfx_stats(char *buf, size_t len, bool reset);   /* esp-graphics.cpp */
void tablet_gfx_set_fps(int fps);
void tablet_gfx_set_skip(int mask);

static void handle(char *line)
{
    char *argv[8];
    int argc = 0;
    for (char *t = strtok(line, " \t\r"); t && argc < 8; t = strtok(NULL, " \t\r")) {
        argv[argc++] = t;
    }
    if (argc == 0) {
        return;
    }
    const char *c = argv[0];
    if (!strcmp(c, "ping")) {
        reply("@@ok pong");
    } else if (!strcmp(c, "info")) {
        cmd_info();
    } else if (!strcmp(c, "reboot")) {
        reply("@@ok");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else if (!strcmp(c, "dl")) {
        cmd_dl();
    } else if (!strcmp(c, "md5") && argc == 3) {
        cmd_md5(strtoul(argv[1], NULL, 0), strtoul(argv[2], NULL, 0));
    } else if (!strcmp(c, "flash") && (argc == 4 || argc == 5)) {
        cmd_flash(strtoul(argv[1], NULL, 0), strtoul(argv[2], NULL, 0), argv[3], argc == 5 ? strtoul(argv[4], NULL, 0) : 0);
    } else if (!strcmp(c, "gfx")) {
        /* gfx [reset] | gfx fps <n> */
        if (argc == 3 && !strcmp(argv[1], "fps")) {
            tablet_gfx_set_fps(atoi(argv[2]));
        }
        if (argc == 3 && !strcmp(argv[1], "skip")) {
            tablet_gfx_set_skip(atoi(argv[2]));
        }
        char buf[300];
        tablet_gfx_stats(buf, sizeof(buf), argc == 2 && !strcmp(argv[1], "reset"));
        reply("@@ok %s", buf);
    } else if (!strcmp(c, "ppaburst") && argc == 2) {
        esp_err_t e = tablet_lcd_set_ppa_burst(atoi(argv[1]));
        reply(e == ESP_OK ? "@@ok" : "@@err %s", esp_err_to_name(e));
    } else if (!strcmp(c, "lcdlog") && argc == 2) {
        tablet_lcd_stats_pause(atoi(argv[1]) == 0);
        reply("@@ok");
    } else if (!strcmp(c, "lcdreset")) {
        char buf[256];
        tablet_lcd_stats_line(buf, sizeof(buf), true);
        reply("@@ok %s", buf);
    } else if (!strcmp(c, "bt") && argc >= 2) {
        cmd_bt(argv[1], argc > 2 ? atoi(argv[2]) : 512);
    } else if (!strcmp(c, "tasks")) {
        cmd_tasks();
    } else if (!strcmp(c, "qos")) {
        cmd_qos(argc, argv);
    } else if (!strcmp(c, "peek") && argc == 2) {
        uint32_t a = strtoul(argv[1], NULL, 0) & ~3u;
        reply("@@ok 0x%08lx", (unsigned long)*(volatile uint32_t *)a);
    } else if (!strcmp(c, "poke") && argc == 3) {
        *(volatile uint32_t *)(strtoul(argv[1], NULL, 0) & ~3u) = strtoul(argv[2], NULL, 0);
        reply("@@ok");
    } else if (!strcmp(c, "sink") && argc == 2) {
        cmd_sink(strtoul(argv[1], NULL, 0));
    } else if (!strcmp(c, "shot")) {
        cmd_shot(argc > 1 ? atoi(argv[1]) : 1);
    } else if (!strcmp(c, "touch") && argc == 2 && !strcmp(argv[1], "up")) {
        tablet_touch_inject(false, 0, 0);
        reply("@@ok");
    } else if (!strcmp(c, "touch") && argc == 3) {
        tablet_touch_inject(true, atoi(argv[1]), atoi(argv[2]));
        reply("@@ok");
    } else if (!strcmp(c, "tap") && argc >= 3) {
        int ms = argc > 3 ? atoi(argv[3]) : 100;
        tablet_touch_inject(true, atoi(argv[1]), atoi(argv[2]));
        s_tap_release_us = esp_timer_get_time() + (int64_t)ms * 1000;
        reply("@@ok");
    } else if (!strcmp(c, "key") && argc == 2) {
        reply(tablet_devlink_key(argv[1]) ? "@@ok" : "@@err unknown key");
    } else if (!strcmp(c, "ppatest") && argc >= 3) {
        /* ppatest <in_y> <in_h> [qos 0|1|-1] */
        int r = tablet_lcd_ppa_test(atoi(argv[1]), atoi(argv[2]), argc > 3 ? atoi(argv[3]) : -1, 1000);
        reply(r >= 0 ? "@@ok %d ms" : r == -1 ? "@@err timeout: PPA hung (reboot)" : "@@err failed", r);
    } else if (!strcmp(c, "ppalog")) {
        char buf[160];
        for (int i = 0; i < 8; i++) {
            tablet_lcd_ppa_log_line(i, buf, sizeof(buf));
            reply("%s", buf);
        }
        reply("@@ok");
    } else if (!strcmp(c, "eng")) {
        char buf[200];
        tablet_devlink_engine_state(buf, sizeof(buf));
        reply("@@ok %s", buf);
    } else if (!strcmp(c, "lcd")) {
        char buf[256];
        tablet_lcd_stats_line(buf, sizeof(buf), false);
        reply("@@ok %s", buf);
    } else if (!strcmp(c, "loglevel") && argc == 3) {
        esp_log_level_set(argv[1], (esp_log_level_t)atoi(argv[2]));
        reply("@@ok");
    } else {
        reply("@@err unknown command or arguments: %s", c);
    }
}

static void devlink_task(void *arg)
{
    (void)arg;
    char line[CMD_LINE_MAX];
    size_t n = 0;
    for (;;) {
        int wait = 1000;
        if (s_tap_release_us) {
            int64_t left = (s_tap_release_us - esp_timer_get_time()) / 1000;
            if (left <= 0) {
                tablet_touch_inject(false, 0, 0);
                s_tap_release_us = 0;
            } else {
                wait = left < 1000 ? (int)left : 1000;
            }
        }
        if (!rx_fill(wait)) {
            continue;
        }
        while (s_rx_pos < s_rx_len) {
            char ch = (char)s_rx[s_rx_pos++];
            if (ch == '\n') {
                line[n] = 0;
                n = 0;
                handle(line);       /* may consume binary data from s_rx */
            } else if (n < sizeof(line) - 1) {
                line[n++] = ch;
            }
        }
    }
}

esp_err_t tablet_devlink_init(void)
{
    tinyusb_config_cdcacm_t acm = {
        .cdc_port = ITF,
        .callback_rx = on_rx,
    };
    ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&acm), TAG, "CDC-ACM 1 init failed");
    /* Core 0, above ScummVM (2) so that transfers and taps are not starved */
    BaseType_t ok = xTaskCreatePinnedToCore(devlink_task, "devlink", 6144, NULL, 4, &s_task, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create task failed");
    ESP_LOGI(TAG, "Development link on the second CDC-ACM port");
    return ESP_OK;
}

#else

esp_err_t tablet_devlink_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif
