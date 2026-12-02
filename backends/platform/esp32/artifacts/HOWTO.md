# Flashing ScummVM on the tablet (board v1.2)

`scummvm_p4_rgb1280_nv3052c_v1_2.zip` contains everything to get the tablet running:

```
scummvm_p4_rgb1280_nv3052c_v1_2/
  HOWTO.md              this file
  firmware/             bootloader.bin, partition-table.bin, ota_data_initial.bin, scummvm.bin,
                        FLASH.txt (commit, addresses, command), SHA256SUMS
  sdcard/scummvm/       ScummVM support files (themes, engine data, onscreen keyboard)
```

## 1. Flash the firmware

The ESP32-P4 is flashed over its UART0 (GPIO 37 TX / GPIO 38 RX) with a USB-UART adapter; the
USB-C port of the board is the high-speed USB port (console and OTG) and cannot flash.

1. Install esptool: `pip install esptool` (v4.8 or newer, or v5).
2. Connect the adapter and put the chip into download mode (hold BOOT while resetting/powering on).
3. In the `firmware` folder run (replace the port, e.g. `COM5` on Windows):

```bash
python -m esptool --chip esp32p4 -p /dev/ttyUSB0 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-freq 40m --flash-size 16MB 0x2000 bootloader.bin 0xA000 partition-table.bin 0xB000 ota_data_initial.bin 0x10000 scummvm.bin
```

| Address | File |
|---|---|
| 0x2000 | bootloader.bin |
| 0xA000 | partition-table.bin |
| 0xB000 | ota_data_initial.bin (boots ScummVM) |
| 0x10000 | scummvm.bin (slot ota_0) |
| 0xD80000 | optional second firmware, e.g. esp_extended_screen (slot ota_1, max. 2560 KiB) |

The flash has two app slots. "Other firmware" in the on-board menu (tap twice) boots the image in
ota_1; that firmware switches back the same way. Flash a second firmware on its own with
`python -m esptool --chip esp32p4 -p /dev/ttyUSB0 write-flash 0xD80000 <its app>.bin`; it must be built
with the same partition table (`partitions.csv`, table at 0xA000). Images before the two app slots had
no otadata: when updating from one of them, flash all four files once.

Flash settings: DIO, 40 MHz, 16 MB. Without Python, the browser flasher
<https://espressif.github.io/esptool-js/> (Chrome/Edge) works with the same files and addresses.

## 2. Prepare the SD card

1. Format a micro-SD card with FAT32 (exFAT is not supported).
2. Copy the folder `sdcard/scummvm` to the root of the card, so that it contains `/scummvm/`.
3. Copy your games anywhere on the card, e.g. `/games/<game>/`, and add them in the ScummVM
   launcher ("Add Game...").

The board creates `/settings.dat` (on-board menu) and ScummVM its `scummvm.ini` on the card.

## 3. Use it

* Touch moves the mouse and clicks; two fingers open the onscreen keyboard.
* The menu button opens the on-board menu: Turn off / Enable OTG (tap twice), brightness, volume,
  audio output, picture (4:3, full screen, square pixels), Other firmware (tap twice, only shown
  with a second app slot).
* Enable OTG exposes the SD card as a USB drive on the USB-C port to copy games without removing
  the card; eject it on the PC and press the menu button to restart.
* If the board hangs, hold the menu button for 6 s: it switches off (or restarts on USB power).
* Console log: USB CDC on the USB-C port (115200, any terminal).

If the board shows a crash report at boot, please note or photograph it: it is shown for 15 s.
