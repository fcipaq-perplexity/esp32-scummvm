# Dual boot with esp_extended_screen (board p4_rgb1280_nv3052c_v1_2)

Handover for adapting **esp_extended_screen** so that it runs as the second firmware next to
ScummVM (branch `esp_tablet_1280` of esp32-scummvm). ScummVM's side is done.

## Flash layout (owned by ScummVM, 16 MB)

ScummVM's bootloader (0x2000) and partition table (0xA000) are used for both firmwares:

```
# Name, Type, SubType, Offset, Size, Flags
otadata,data,ota,0xB000,8K,
ota_0,app,ota_0,0x10000,13760K,      # ScummVM
ota_1,app,ota_1,0xD80000,2560K,      # esp_extended_screen
```

* There is **no NVS** and no phy_init partition.
* esp_extended_screen is flashed as an **app image only**:
  `python -m esptool --chip esp32p4 write-flash 0xD80000 build/<project>.bin`.
  Never flash its bootloader or partition table: that would break ScummVM's boot (power hold, layout).
* The app must fit in **2560 KiB**.

## What esp_extended_screen has to change

1. **Partition table.** Use exactly the table above:
   * `CONFIG_PARTITION_TABLE_CUSTOM=y`, `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"`
   * `CONFIG_PARTITION_TABLE_OFFSET=0xA000`
   * The app finds its partitions through the compiled-in offset. It is 0x8000 today, which is wrong.
2. **Chip revision.** Use the same as ScummVM, because ScummVM's bootloader checks the app header:
   * `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` (rev v1.x, flash at 40 MHz)
   * 16 MB flash, DIO/QIO as today.
3. **Switching back to ScummVM.** Add a menu button **"ScummVM"** that, like ScummVM's
   "Ext. Screen", needs a second tap within 3 s. Then:
   * save the settings;
   * `esp_ota_set_boot_partition(esp_ota_get_next_update_partition(NULL))`, which verifies the
     ScummVM image (about a second for 13 MB);
   * `esp_restart()`;
   * on error, show the message and stay in esp_extended_screen.
   * Add `app_update` to `REQUIRES` / `PRIV_REQUIRES` of `main`.
   * Optional: `esp_ota_get_partition_description()` gives the other image's `project_name`. ScummVM
     uses it in its "Starting <name>..." screen. Give the project a readable name.
4. **No NVS.** Remove `nvs_flash_init()`, `nvs_open()` and `nvs_set_*()` from `main/app_settings.c`
   and `main/app_wifi.c`. Without a partition they return `ESP_ERR_NOT_FOUND`, and an
   `ESP_ERROR_CHECK` there would abort at boot. If a component still calls `nvs_flash_init()`,
   check that no `ESP_ERROR_CHECK` wraps it. The Wi-Fi remote (esp_wifi_remote / esp_hosted) does not
   need NVS on the P4 side when the credentials are passed in `wifi_config_t`. Set
   `esp_wifi_set_storage(WIFI_STORAGE_RAM)` where it is available.
5. **Settings on the SD card.** Mount the SD card (4-bit SDMMC, CLK 43, CMD 44, D0..D3 39..42, FAT32,
   the pins need LDO_VO4 at 3.3 V, already done by `panel_power`). Read and write the settings as
   described in the next section.
6. **Power.** ScummVM's bootloader drives PWR_EN (GPIO 20) high from the start. The board's pull-up
   does not keep the board on.
   * Never call `gpio_reset_pin(20)` or configure GPIO 20 as an input: the board switches off.
   * If the app configures it, preload the level 1 before enabling the output, as
     `main_with_orientation.c` does.
   * Leave BTN_ST_DIS (GPIO 30) floating; drive it high only for Turn off.
   * Recommended, as in ScummVM: holding the button (GPIO 21) for 6 s drives GPIO 30 high and GPIO 20
     low, then `esp_restart()` after 1 s. This is a forced power off when the firmware hangs.

## Shared settings: `/settings.dat` on the SD card

Both firmwares read and write the same file in the card's root. ScummVM mounts the card at
`/sdcard`, so the path there is `/sdcard/settings.dat`. The format is plain text, one `key=value`
per line, decimal integers:

```
brightness=80
volume=70
headphones=0
```

| Key | Range | Meaning |
|---|---|---|
| `brightness` | 5..100 | backlight in percent (LEDC duty on GPIO 8); below 5 is clamped so the menu stays readable |
| `volume` | 0..100 | volume in percent, same scale as `app_audio_volume.c` (ScummVM copied it) |
| `headphones` | 0/1 | 1 = headphone amplifier (GPIO 11), 0 = speaker (GPIO 9) |

Rules, so that both firmwares get along:

* **Missing file or key, or an invalid value:** use the default (80 / 70 / 0) or clamp it.
  Ignore unknown keys.
* **When to read:** at boot, after mounting the card. Apply brightness, volume and audio output.
* **When to write:** only when something changed, after a slider is released, when the menu closes,
  and before switching firmware. Write the whole file with `fopen(..., "w")`, then `fclose()`.
* **Only these three keys.** ScummVM rewrites the file with only these keys, so any other keys in
  `settings.dat` are lost. Keep esp_extended_screen's own settings (Wi-Fi SSID and password, host,
  ...) in a **separate file**, for example `/extscreen.dat` in the same `key=value` format.

## Behaviour on the ScummVM side (for reference)

* **Menu button:** the on-board menu has **"Ext. Screen"** next to "Turn off" and "Enable OTG". It
  needs a second tap. ScummVM then saves the settings, stops its tasks, calls
  `esp_ota_set_boot_partition()` for ota_1 and restarts.
* **Empty or invalid ota_1:** a message says so, and the menu button restarts into ScummVM.
* **Reset line:** every boot pulses GPIO 54 (panel reset, which is also the C6 enable) during the LCD
  init. The C6 therefore starts fresh after each switch.
* **Fresh flashing:** `ota_data_initial.bin` (all 0xFF) at 0xB000 makes the bootloader start
  ota_0 (ScummVM).
