#!/bin/bash
# Packs the flashable images of a built board and the SD card support files into
# artifacts/scummvm_<board>.zip (see artifacts/HOWTO.md).
#   ./make_artifacts.sh [board]   (default: p4_rgb1280_nv3052c_v1_2; ESP-IDF environment loaded,
#                                  board built with build_board.sh)
set -e
BOARD=${1:-p4_rgb1280_nv3052c_v1_2}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
BUILD="$HERE/build_$BOARD"
OUT="$HERE/artifacts"
for f in bootloader/bootloader.bin partition_table/partition-table.bin ota_data_initial.bin scummvm.bin; do
	[ -f "$BUILD/$f" ] || { echo "missing $BUILD/$f: run ./build_board.sh $BOARD first" >&2; exit 1; }
done

# SD card support files (themes, engine data, onscreen keyboard)
make -C "$ROOT" esp32dist >/dev/null

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
PKG="$STAGE/scummvm_$BOARD"
mkdir -p "$PKG/firmware" "$PKG/sdcard"
cp "$BUILD/bootloader/bootloader.bin" "$BUILD/partition_table/partition-table.bin" "$BUILD/ota_data_initial.bin" "$BUILD/scummvm.bin" "$PKG/firmware/"
cp -r "$ROOT/esp32dist/scummvm" "$PKG/sdcard/"
COMMIT=$(git -C "$ROOT" rev-parse --short=8 HEAD)
[ -z "$(git -C "$ROOT" status --porcelain --untracked-files=no -- backends engines common gui graphics)" ] || COMMIT="$COMMIT (modified)"
cat > "$PKG/firmware/FLASH.txt" <<TXT
Board:  $BOARD
Commit: $COMMIT (branch esp_tablet_1280), built $(date -u +%Y-%m-%d)

0x2000   bootloader.bin
0xA000   partition-table.bin
0xB000   ota_data_initial.bin   (boot slot: ScummVM)
0x10000  scummvm.bin            (slot ota_0)
         second firmware        (slot ota_1 at 0xD80000, max. 2560 KiB, optional)

python -m esptool --chip esp32p4 -b 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-freq 40m --flash-size 16MB 0x2000 bootloader.bin 0xA000 partition-table.bin 0xB000 ota_data_initial.bin 0x10000 scummvm.bin
TXT
(cd "$PKG/firmware" && sha256sum bootloader.bin partition-table.bin ota_data_initial.bin scummvm.bin > SHA256SUMS)
cp "$OUT/HOWTO.md" "$PKG/"
mkdir -p "$OUT"
rm -f "$OUT/scummvm_$BOARD.zip"
(cd "$STAGE" && zip -qr "$OUT/scummvm_$BOARD.zip" "scummvm_$BOARD")
echo "$OUT/scummvm_$BOARD.zip ($COMMIT)"
