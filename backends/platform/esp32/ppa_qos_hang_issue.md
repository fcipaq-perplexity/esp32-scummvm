# PPA SRM never completes with the AXI ICM QoS regulator enabled on the DMA2D port: DIG-734 bypass threshold too small (ESP32-P4 v1.x)

## Environment

- Chip: ESP32-P4, revision v1.<x> (`CONFIG_ESP32P4_REV_MIN_0=y`, so `ppa_ll_srm_get_mb_size()` reports 16x16)
- ESP-IDF: v6.0.3
- PSRAM: 200 MHz (XIP from PSRAM enabled)
- Other bus traffic: an RGB panel (720x1280, RGB565) scans out of PSRAM through bounce buffers (a CPU copy from PSRAM in the bounce buffer ISR), plus USB OTG HS (TinyUSB CDC)

## Summary

The AXI interconnect's QoS regulator can be enabled on the DMA2D master port (`axi_icm_ll_set_qos_burstiness()` + `axi_icm_ll_set_qos_peak_transaction_rate()`). We enable it to keep the PPA from starving the RGB LCD bounce-buffer refill from PSRAM. With it on, some scale/rotate operations never finish:

- `ppa_do_scale_rotate_mirror()` blocks forever in `xSemaphoreTake(trans_elm->sem, portMAX_DELAY)` (`ppa_core.c`).
- There is no error, no timeout and no log output.
- The PPA stays unusable until reset: every later transaction queues behind the hung one.

The same operations always complete when the regulator is off.

The failing block heights match the small-leftover-block hardware bug that the DIG-734 workaround in `ppa_srm.c` handles. **Forcing `bypass_mb_order = true` makes every failing case complete.** With the regulator on, the workaround's threshold (leftover data smaller than the DMA2D FIFO depth, 12 x 128 bits) is too small: leftovers of 3 to 4 output rows x 64 px (3072 to 4096 bits) also hang.

The DIG-734 fix for 90/270 degree rotations (469aa16, #19023 / #18768, in v5.5.7, v6.1.1 and release/v6.0) changes which dimension the leftover is computed on, but keeps the FIFO-depth threshold. As far as we can tell from the new code, it still would not set the bypass for most of our failing cases (see below).

## Operation

- In: 640x480 RGB565, `block_w = 640`, `block_h = H`, `block_offset_y = Y`
- Out: picture 720x1280 RGB565 (portrait framebuffer)
- `rotation_angle = PPA_SRM_ROTATION_ANGLE_270`
- `scale_x = scale_y = 1.5`
- `out.block_offset_x = 720 - Y*1.5 - H*1.5`, `out.block_offset_y = 160`
- `data_burst_length = PPA_DATA_BURST_LENGTH_32`
- QoS on the DMA2D port, both read and write: burstiness 8, peak level 3, transaction level 7. The first hang was seen with transaction level 6.

## Results

Each case was run separately, with a reset after every hang. `Y` = 0 unless noted.

| H (source rows) | H mod 32 | regulator off | regulator on, driver's decision | regulator on, `bypass_mb_order` forced 1 | regulator on, forced 0 |
|---|---|---|---|---|---|
| 480 | 0 | - | ok (90 ms) | | |
| 384 (Y = 32 / 46) | 0 | - | ok | | |
| 200 | 8 | - | ok | | |
| 385 | 1 | ok | ok (driver sets bypass) | | **hang** |
| 386 (Y = 0 / 46) | 2 | ok (17 ms) | **hang** | ok | |
| 387 | 3 | - | **hang** | ok | |
| 388, 390, 392, 394, 396, 400, 408 | 4 to 24 | - | ok | | |
| 34 | 2 | - | **hang** | ok | |
| 66 | 2 | - | **hang** | | |
| 418 | 2 | - | **hang** | | |
| 450 | 2 | ok | **hang** | ok | |
| 18, 20, 49, 50, 51, 52 | 18 to 20 | - | ok | | |
| 1, 2, 3 (single block) | | - | ok | | |

Observations:

- `block_offset_y` does not matter (46+384 ok, 46+386 hangs).
- The leftover behaves like **32-row** macro blocks: 18 and 50 rows (16 + 2 and 48 + 2) do not hang. For chips before v3, `ppa_ll_srm_get_mb_size()` assumes 16x16, and on v1.x there is no `sr_bk_size_sel` field to select one.
- What hangs is a leftover of 1 to 3 source rows (1, 3 or 4 output rows, x1.5) after at least one full 32-row block, without the bypass.

What the 469aa16 logic would decide here (90/270 swap, `h_mb` = 16): `in_block_h` = 640, so `h_left` = 24 and `w_out` = H x 1.5. It sets the bypass only if `w_out % 64 < 4`. That covers H = 385 and 386, but not 34, 66, 387, 418 or 450 (`w_out % 64` = 51, 35, 4, 51, 35). We have not run the fixed driver itself; this comes from reading the code.

## Hardware state while hung

From one hang, read through a debug link:

- `PPA_INT_RAW` = 0x1 (`sr_eof` raw set; `int_ena` is 0)
- `PPA_SR_STATUS` = 0x190: `tx_dscr_sample_state` = 1, `tx_scan_state` = 6. The output side never returns to idle.
- DMA2D TX channel (PPA input): `int_raw` = 0xb (done and EOF raised)
- DMA2D RX channel (PPA output): `int_raw` = 0, `in_link` parked, `in_state` = 0, so no SUC_EOF
- Disabling the regulator, or raising its rates, while the operation is hung does not get it moving again.

## Reproduction code

This is a cut-down version of the test we ran on our board, inside the application, while the panel was scanning out. We have not run it as a standalone app, so other PSRAM traffic, like our panel refill, may be needed to trigger the hang.

```c
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "driver/ppa.h"
#include "hal/axi_icm_ll.h"

static const char *TAG = "ppa_qos";
static SemaphoreHandle_t s_done;

static bool on_done(ppa_client_handle_t c, ppa_event_data_t *e, void *user)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woken);
    return woken == pdTRUE;
}

static void dma2d_qos(bool on)
{
    for (int rw = 0; rw < 2; rw++) {
        if (on) {
            axi_icm_ll_set_qos_burstiness(AXI_ICM_MASTER_DMA2D, 8, rw);
            axi_icm_ll_set_qos_peak_transaction_rate(AXI_ICM_MASTER_DMA2D, 3, 7, rw);
        } else {   /* same command, enable bit (data bit 0) clear */
            while (AXI_ICM_QOS.cmd.reg_axi_cmd_en);
            AXI_ICM_QOS.data.val = (8 - 1) << 16;
            AXI_ICM_QOS.cmd.reg_axi_rd_wr_cmd = 1;
            AXI_ICM_QOS.cmd.reg_rd_wr_chan = rw;
            AXI_ICM_QOS.cmd.reg_axi_master_port = AXI_ICM_MASTER_DMA2D;
            AXI_ICM_QOS.cmd.reg_axi_cmd = 0;
            AXI_ICM_QOS.cmd.reg_axi_cmd_en = 1;
            while (AXI_ICM_QOS.cmd.reg_axi_cmd_en);
        }
    }
}

/* returns ms, or -1 if the PPA did not finish within 1 s (it stays hung: reset) */
static int run(ppa_client_handle_t c, uint16_t *src, uint16_t *dst, size_t dst_size, int in_y, int in_h)
{
    const int W = 640, H = 480, OUT_W = 720, OUT_H = 1280;   /* out: portrait framebuffer */
    int oy = in_y * 3 / 2, oh = in_h * 3 / 2;
    ppa_srm_oper_config_t op = {
        .in = { .buffer = src, .pic_w = W, .pic_h = H, .block_w = W, .block_h = in_h,
                .block_offset_y = in_y, .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .out = { .buffer = dst, .buffer_size = dst_size, .pic_w = OUT_W, .pic_h = OUT_H,
                 .block_offset_x = OUT_W - oy - oh, .block_offset_y = (OUT_H - W * 3 / 2) / 2,
                 .srm_cm = PPA_SRM_COLOR_MODE_RGB565 },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x = 1.5f,
        .scale_y = 1.5f,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };
    xSemaphoreTake(s_done, 0);
    int64_t t = esp_timer_get_time();
    ESP_ERROR_CHECK(ppa_do_scale_rotate_mirror(c, &op));
    if (!xSemaphoreTake(s_done, pdMS_TO_TICKS(1000))) {
        return -1;
    }
    return (int)((esp_timer_get_time() - t) / 1000);
}

void app_main(void)
{
    const size_t src_size = 640 * 480 * 2, dst_size = 720 * 1280 * 2;
    uint16_t *src = heap_caps_aligned_calloc(128, 1, src_size, MALLOC_CAP_SPIRAM);
    uint16_t *dst = heap_caps_aligned_calloc(128, 1, dst_size, MALLOC_CAP_SPIRAM);
    for (int i = 0; i < 640 * 480; i++) {
        src[i] = (uint16_t)(i * 2654435761u >> 16);
    }
    esp_cache_msync(src, src_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    s_done = xSemaphoreCreateBinary();
    ppa_client_handle_t c;
    ppa_client_config_t cfg = { .oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_32 };
    ESP_ERROR_CHECK(ppa_register_client(&cfg, &c));
    ppa_event_callbacks_t cbs = { .on_trans_done = on_done };
    ESP_ERROR_CHECK(ppa_client_register_event_callbacks(c, &cbs));

    dma2d_qos(false);
    ESP_LOGI(TAG, "regulator off, 386 rows: %d ms", run(c, src, dst, dst_size, 0, 386));   /* completes */

    dma2d_qos(true);
    ESP_LOGI(TAG, "regulator on, 384 rows: %d ms", run(c, src, dst, dst_size, 0, 384));    /* completes */
    ESP_LOGI(TAG, "regulator on, 386 rows: %d ms", run(c, src, dst, dst_size, 0, 386));    /* -1: hung */
}
```

## Expected behaviour

- The DIG-734 workaround should also set `bypass_mb_order` for these leftovers when the QoS regulator throttles DMA2D, or the threshold should be raised. Alternatively, it could always bypass on revisions affected by DIG-734, if the cost is acceptable: in our measurements, the forced bypass took 83 ms against 76 ms without it.
- `ppa_get_mb_size()` / the leftover computation should use the macro block size the hardware really uses on v1.x, which looks like 32 rows.
- The driver should not wait forever. A bounded wait, or a way to abort and reset a hung SRM transaction, would turn this into an error the application can handle instead of a frozen display.

## Workaround we use

We keep the regulator only where it is needed, and we split any PPA operation whose source block height leaves 1 to 3 rows over a multiple of 32. The first part is the whole 32-row blocks, the second part is the leftover rows (blocks of 1 to 3 rows on their own are fine).
