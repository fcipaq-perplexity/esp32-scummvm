
ScummVM for the ESP32-P4 tablet boards
======================================

This is a fork of [ScummVM](https://github.com/scummvm/scummvm) with an ESP32-P4 backend in
/backends/platform/esp32. This branch (`esp_tablet_1280`) runs it on the ESP32-P4 boards with a
720x1280 NV3052C RGB panel from [esp_extended_screen](https://github.com/fcipaq-perplexity/esp_extended_screen),
used in landscape (1280x720):

| Board definition | Board | Console | Used hardware |
|---|---|---|---|
| `p4_rgb1280_nv3052c_v1_2` | board v1.2 | USB CDC-ACM on the high-speed USB port (bootloader: UART0, GPIO 37 / 38) | display, touch (GT911), SD card, I2S audio, battery, menu button, power off |
| `p4_rgb1280_nv3052c` | dev board (prototype) | UART0 (GPIO 37 / 38) | display, touch (GT911), SD card, battery, power button (menu), power hold (no audio, no USB; Turn off = PWR_EN low) |

The board definitions (ESP Board Manager), the modified `esp_lcd` driver and the `ui_gfx` graphics
library are copied from esp_extended_screen into `components/`. The `esp_lcd` override only works
with ESP-IDF v6.0.x.

Ready-made images
-----------------

`artifacts/` holds a zip for board v1.2 with the flashable images and the SD card support files,
and `artifacts/HOWTO.md` explains how to flash it. After a build, `./make_artifacts.sh [board]`
(ESP-IDF environment loaded) packs a new zip into `artifacts/`.

Building
--------

You need ESP-IDF **v6.0.3** (other v6.0.x releases should work, v6.1 does not because of the
`esp_lcd` override) and the Board Manager helper:

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd backends/platform/esp32
./build_board.sh p4_rgb1280_nv3052c_v1_2                    # board v1.2
./build_board.sh p4_rgb1280_nv3052c                         # dev board
./build_board.sh p4_rgb1280_nv3052c_v1_2 flash monitor      # any idf.py targets after the board
```

`build_board.sh` regenerates the Board Manager code for the board (`idf.py bmgr -b <board>`) and
builds it in its own directory `build_<board>` with its own `sdkconfig.<board>`, so both boards can
be built side by side. The images are in `build_<board>/`: `bootloader/bootloader.bin` at 0x2000,
`partition_table/partition-table.bin` at 0xA000, `ota_data_initial.bin` at 0xB000 and
`scummvm.bin` at 0x10000.

The flash (`partitions.csv`) has two app slots: ota_0 (0x10000, 13760 KiB) for ScummVM and ota_1
(0xD80000, 2560 KiB) for a second firmware such as esp_extended_screen, built with the same
partition table (`CONFIG_PARTITION_TABLE_OFFSET=0xA000`, same `partitions.csv`) and the same chip
revision settings, since it is started by this bootloader. "Ext. Screen" in the on-board menu
makes the other slot the boot slot (`esp_ota_set_boot_partition()`, which verifies the image) and
restarts. There is no NVS partition: settings are stored on the SD card only (a firmware calling
`nvs_flash_init()` gets `ESP_ERR_NOT_FOUND`). `DUAL_BOOT.md` describes what the second firmware needs.

If you change a board's `sdkconfig.defaults.board`, delete its `sdkconfig.<board>`: options that
already exist there are not overwritten by the defaults. ScummVM itself is configured and built
in the repository root; after a failed or old configure run `make distclean` there and delete the
`build_<board>` directory. Building takes a while as a lot of ScummVM code is compiled and linked in (the binary is
more than 10 MiB, flash must be 16 MiB).

The panel needs the modified `esp_lcd` driver and a set of settings that belong together (bounce
buffers, interrupt levels, core assignment, ...); see "LCD driver and display robustness" below
before changing any of them.

Preparing the SD card
---------------------

To run games, you need a micro-SD-card (formatted in FAT) with both the ScummVM support files as
well as any games you want to run on it. To build the support files, go to the ScummVM root
directory and run ``make esp32dist``. This should generate an ``esp32dist`` folder containing a
``scummvm`` folder. Copy the ``scummvm`` folder to the root of the micro-SD-card.

The settings of the on-board menu are stored in `settings.dat` in the root of the card.

Display and touch
-----------------

The PPA scales every picture to fit the 1280x720 landscape screen (aspect ratio kept, black bars)
and rotates it by 270 degrees counter-clockwise into the portrait panel: the landscape orientation
with the better viewing angle of the panel when the tablet is held in the hands. For the opposite
orientation disable `CONFIG_TABLET_ROTATE_270` in menuconfig ("ScummVM tablet"); touch follows
automatically.

Aspect ratio correction: 320x200 and 640x400 games were made for 4:3 monitors with pixels taller
than wide. With ScummVM's "Aspect ratio correction" on (its default; Options, Graphics, globally or
per game, or the Aspect button of the on-board menu) they are shown 4:3, 960x712 (the PPA scales
columns x3 and rows x3.5625, its steps are 1/16). Off, the pixels are square: 1140x712.
ScummVM's stretch mode "Stretch to screen" (Options, Graphics; "Fit to screen" is the default)
fills the whole screen with every game, aspect ratio ignored (320x200: 1280x712, the 1/16 steps
leave 4 lines at the top and bottom).

Touching the screen moves the mouse and clicks. Two fingers bring up the onscreen keyboard.

On-board menu (board v1.2)
--------------------------

The button on GPIO 21 opens and closes the menu. While it is open the game is paused. It shows the
battery level and has:

* **Turn off**: tap twice (within 3 s) to switch the board off.
* **Enable OTG**: tap twice to stop ScummVM and expose the SD card as a USB drive on the high-speed
  USB port (TinyUSB mass storage). Eject the drive on the PC, then press the button: the board
  restarts. The card cannot be shared while a game runs (the PC and ScummVM would both write the FAT
  file system), so unsaved progress is lost, as with Turn off.
* **Brightness** and **Volume** sliders.
* **Audio**: speaker or headphones.
* **Ext. Screen** (only with a second app slot): tap twice to stop ScummVM and boot the
  firmware in the other slot (e.g. esp_extended_screen). If the slot is empty or the image is
  invalid, a message says so and the button restarts ScummVM.
* **Picture**: cycles 4:3 -> full screen -> square pixels. 4:3 and square pixels are ScummVM's
  "Aspect ratio correction" on and off (only 320x200 / 640x400 games differ), full screen is the
  stretch mode "Stretch to screen". In a game they are saved for that game, in the launcher as the
  global default (`scummvm.ini`). Applied when the menu closes.

Holding the button for 6 s (`CONFIG_TABLET_FORCE_OFF_S`) forces the power off, also when ScummVM,
the menu or a driver hangs: a high-priority task on core 1 drives BTN_ST_DIS (GPIO 30) high and
PWR_EN (GPIO 20) low, and restarts the board if it is still running a second later (USB power).
The board's own long-press switch-off pulls PWR_EN to ground through a transistor, but the
firmware has to drive PWR_EN high from the bootloader on (`CONFIG_TABLET_BOOT_POWER_HOLD_GPIO=20`,
`CONFIG_TABLET_POWER_HOLD_DRIVE`): the board's pull-up on PWR_EN does not keep it powered by itself
(tested). The driven pin overrides the hardware long press, the forced power off replaces it.

The menu closes by itself after 30 s without touch (`CONFIG_TABLET_UI_TIMEOUT_S`). Settings are
saved to `/settings.dat` on the SD card when a slider is released and when the menu closes.

LCD driver and display robustness
---------------------------------

The 720x1280 NV3052C panel is an RGB panel without a frame memory: the ESP32-P4 has to send every
frame at the pixel clock (40 MHz, about 36 frames per second), from two 1.8 MB frame buffers in
PSRAM. Two problems had to be solved: the LCD controller cannot count 1280 lines, and the bounce
buffers that feed it must be refilled in time while ScummVM loads the same PSRAM and caches. This
section describes the driver (`components/esp_lcd/rgb/esp_lcd_panel_rgb.c`, copied from
esp_extended_screen) and every setting that keeps the picture stable. Change them together or not
at all.

### Base: ESP-IDF 6.0.1 `esp_lcd` with the split frame (esp_extended_screen)

`components/esp_lcd` overrides the IDF component of the same name. It is the `esp_lcd` of ESP-IDF
6.0.1; the small differences to 6.0.3 in the SPI, I2C, I80 and DSI parts are IDF version changes,
not panel related. It only builds with ESP-IDF v6.0.x.

The panel modification (by the board author) is in the RGB driver:

* **Split frame.** The vertical counter of the P4 LCD controller is too small for 1280 lines. The
  driver programs a "frame" of `v_res / 2` = 640 lines with VSYNC pulse and porches of **1 line**
  each, so the hardware runs two half frames per real frame. The frame buffer is streamed through
  both halves without a break.
* **VSYNC phase.** The LCD interrupt counts the halves (VSYNC_END). After the second half it resets
  the GDMA and the LCD FIFO and switches the vertical timing to the real VSYNC timing of the panel
  (pulse 5, back porch 5, 1 active line, front porch 16 lines). A one-shot GPTimer (1 us
  resolution, interrupt level 3) ends this phase after `RGB_LCD_VSYNC_PHASE_US` = 1500 us: the
  half-frame timing is restored, the LCD reset, a pending interrupt cleared, and the transmission
  restarted (`lcd_rgb_panel_try_restart_transmission`). While the phase runs the LCD interrupt
  ignores VSYNC_END. If the timer cannot be armed, the driver falls back to a busy wait.
* **Restart every frame.** With `CONFIG_LCD_RGB_RESTART_IN_VSYNC` the restart is done after every
  frame: bounce buffer counters reset, LCD stopped, reset and started, GDMA restarted at bounce
  buffer 0.
* **Removed / disabled:** the IDF 6.0.3 GDMA link switch event (frame buffer complete without bounce
  buffers), and, in the VSYNC interrupt, the user `on_vsync` callback and the PCLK update
  (`esp_lcd_rgb_panel_set_pclk()` has no effect). `on_frame_buf_complete` comes from the bounce
  buffer path when a whole frame buffer has been copied.
* `CONFIG_LCD_RGB_SPLIT_FRAME` and `CONFIG_LCD_RGB_SPLIT_FIFO_OFFSET` are still declared in the
  Kconfig and set by the boards, but the code does not use them any more: the split is always on.
* The split frame needs **bounce buffers**: the LCD GDMA reads small buffers in internal RAM in a
  ring, and the EOF interrupt of each one refills it from the frame buffer
  (`lcd_rgb_panel_fill_bounce_buffer`, a CPU `memcpy` with L2 cache preload).

### Changes for ScummVM

ScummVM loads PSRAM and the shared L2 cache much more than the extended screen firmware. The
driver got the following additions (all in `esp_lcd_panel_rgb.c` / `esp_lcd_panel_rgb.h` /
`Kconfig` of `components/esp_lcd`):

* **N bounce buffers** (`CONFIG_LCD_RGB_BOUNCE_BUFFER_NUM`, 2..8, IDF default 2). While one buffer is
  refilled, the LCD still has the other N - 1, so a refill may take (N - 1) buffer times instead of
  one. The number of bounce buffers per frame (frame buffer size / bounce buffer size) must be a
  multiple of N (checked). The start and the per-frame restart fill all buffers that are not
  filled yet, not only buffers 0 and 1.
* **Catch-up of merged EOF interrupts.** A refill can take longer than one bounce buffer; then the
  next EOF events of the GDMA merge into one interrupt. The original driver picked the buffer to
  refill by counting interrupts (`bb_eof_count % N`) and from then on refilled the wrong buffer,
  which showed as a glitch. The EOF interrupt now takes the finished buffer from the EOF descriptor
  address (`tx_eof_desc_addr` against the bounce buffer link list, 16 bytes per list item) and
  refills every buffer up to that one, in order. If the address does not match (counted as
  `unmatched`), it falls back to counting.
* **LCD interrupt at level 3** (`ESP_INTR_FLAG_LEVEL3`, was `LOWMED`, i.e. level 1 like the GDMA EOF
  interrupt). With porches of one line the switch to the VSYNC phase must happen within a line or
  two; at level 1 it waited for a running refill, the LCD meanwhile started the next half frame
  with wrong data, and the picture jumped. Safe because the VSYNC handler does not touch the refill
  state, and the refill's critical sections also hold off level 3.
* **Statistics** for diagnosis: `esp_lcd_rgb_panel_get_bb_stats()` (refill time, interval between
  refill interrupts, frames, bad frames, caught up refills, ...), measured in the ISRs with the CPU
  cycle counter. The backend logs them every 10 s (every 2 s while something is wrong):

  ```
  tablet_lcd: frames 72, bad 0, caught up 0, unmatched 0 | max fill 130 us (budget 1421 us), long 0
  ```

  `frames` per 2 s should be about 72; `bad` = frames with another number of refill interrupts
  than expected (a visible glitch, the range of refill counts is printed then); `caught up` =
  merged EOF interrupts that were repaired; `max fill` = longest refill interrupt including
  catch-ups, `budget` = the time it may take ((N - 1) bounce buffer times); `long` = refills over
  half the budget.
* **DMA refill** (`CONFIG_LCD_RGB_BOUNCE_DMA`, **off**): an AXI-GDMA memory-to-memory channel pair
  with prepared link lists refills the bounce buffers instead of the CPU. Kept for reference; it
  only reached about 35 MB/s from PSRAM (about 1.6 ms for 57.6 KB, the CPU copy needs 0.3 ms) and
  the LCD read half-filled buffers (tearing).

### Settings

Board (`components/p4_rgb1280_nv3052c_v1_2/board_devices.yaml`, `display_lcd`):

| Setting | Value | Why |
|---|---|---|
| `bounce_buffer_size_px` | **7200** (10 lines, 14.4 KB) | with 8 buffers: same 115 KB of internal RAM as 2 x 28800, short refills, 7 x 203 us = 1421 us budget |
| `num_fbs` | 2, `fb_in_psram: true` | double buffering, the PPA draws into the buffer not on screen |
| `pclk_hz`, timings | 40 MHz, HSYNC 10/36/46, VSYNC 5/5/16 | panel timing; one line = 812 clocks = 20.3 us |
| `dma_burst_size` | 64 | |

`sdkconfig.defaults.board` / `sdkconfig.defaults`:

| Option | Value | Why |
|---|---|---|
| `CONFIG_LCD_RGB_BOUNCE_BUFFER_NUM` | **8** | see above; 2 x 28800 and 4 x 14400 glitched under load |
| `CONFIG_LCD_RGB_ISR_IRAM_SAFE` | y | refill and VSYNC code in IRAM, independent of the cache |
| `CONFIG_LCD_RGB_RESTART_IN_VSYNC` | y (board v1.2) | restart the transmission after every frame |
| `CONFIG_LCD_RGB_BOUNCE_DMA` | n | slower than the CPU copy |
| `CONFIG_SPIRAM_XIP_FROM_PSRAM` | y | code and read-only data run from PSRAM. From the 40 MHz flash every code cache miss stalled the shared L2 cache long enough to slow the refill copy (shaking picture, even on idle screens) |
| `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` | 0 | ScummVM's allocations go to PSRAM; internal RAM stays for the bounce buffers, FreeRTOS and drivers |
| `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL` | 32767 | must not grow: it is taken before the LCD allocates its bounce buffers |
| `CONFIG_CACHE_L2_CACHE_256KB`, 128 B lines | | |

Backend (`main/`):

* **Cores.** The LCD is initialised by a task on **core 1**, so its interrupts (LCD level 3, VSYNC
  timer level 3, GDMA EOF level 1) run there. Everything that calls `esp_cache_msync()` runs on
  **core 0**: cache maintenance runs with interrupts disabled on its core. That is the PPA (graphics
  task, on-board menu), the SD card (block cache task) and ScummVM itself; touch, battery, button
  and TinyUSB are on core 0 as well. Only the audio mixer runs on core 1; it does no cache
  maintenance.
* **Initialisation order.** The LCD (and so its bounce buffers, which need contiguous internal RAM)
  is initialised before anything else that allocates internal RAM; the USB console comes right
  after it (TinyUSB in front of it made the bounce buffer allocation fail).
* **Tear-free flips** (`main/tablet_lcd.c`): the PPA scales and rotates the picture into the frame
  buffer that is not on screen, `esp_lcd_panel_draw_bitmap()` with that buffer flips; before the
  next picture is drawn into the old buffer, the driver's `on_frame_buf_complete` (the bounce
  buffers have taken the whole new frame) is awaited.
* **Less PSRAM traffic:** frames are only presented when the game screen, its palette or the GUI
  overlay changed, at most 30 per second; the GUI is rendered at 640x360 and stretched x2
  (`CONFIG_TABLET_GUI_RES`); the PPA uses 32-byte bursts (`PPA_DATA_BURST_LENGTH_32`, default 128)
  so the cache line fills of the refill get to PSRAM in between.
* **SD card DMA** goes to cache line aligned PSRAM buffers (block cache, `dma_aligned_buffer`), so
  the SD driver never needs internal DMA memory.

### What was measured

Refill time of one bounce buffer by the CPU, from the statistics above:

| Configuration | Refill (idle / under load) | Budget | Result |
|---|---|---|---|
| 2 x 28800 px | 320 / up to 1150 us | 812 us | LCD FIFO ran dry under load, picture jumped |
| 2 x 14400 px | | 406 us | worse |
| 2 x 28800 px, DMA refill | ~1600 us | 812 us | tearing (LCD read half-filled buffers) |
| 4 x 14400 px | up to ~640 us | 1218 us | refills in time, still glitches |
| 8 x 7200 px, LCD irq level 3 | up to ~450 us | 1421 us | bad frames with 120..127 of 128 refill interrupts: merged EOF interrupts |
| + EOF descriptor catch-up | 120 us idle | 1421 us | bad frames 0 in normal games; rare ones only when a heavy game (Zak FM-Towns) keeps both cores busy and a refill with catch-up exceeds the budget |

Remaining limit: under very heavy load the CPU copy from PSRAM through the shared cache gets about
four times slower than idle. Levers if that ever matters: a lower refresh rate (pixel clock) or
fewer copies per second.

Running the games
-----------------

First, add the game. Press 'Add game...', select the game folder, then select 'Choose'. Press 'OK'
on the next sceen. Finally, with the game selected, press 'Start' to start it.

Saving and loading depends on the engine selected. For instance, ScummVM games use the 'F5' key,
while in The 7th Guest, touching the top black matte above the active video area brings up
a menu.

Enabling more engines
---------------------

To keep the size of the binary in check, not all engines have been enabled. If you want your
favourite engine to be enabled, you can look up the engine name by running the configure
script in the root directory as ``./configure --help``. Then add the engine name in the
``backends/platform/esp32/components/scummvm/CMakeLists.txt`` file.

Issues
------

* There is no USB keyboard support. The onscreen keyboard does not work in the ScummVM load/save
  dialog, so save names cannot be typed there.

* Some games assume they're driven by a computer mouse and require either hovering of the cursor without
  clicking, or clicking with the left mouse button. These are not possible with the current touchscreen
  code.
