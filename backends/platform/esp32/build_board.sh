#!/usr/bin/env bash
# Builds ScummVM for one board, each board in its own build directory and sdkconfig:
#   ./build_board.sh p4_rgb1280_nv3052c_v1_2                 # build
#   ./build_board.sh p4_rgb1280_nv3052c flash monitor        # any idf.py targets
# Board definitions: components/p4_rgb1280_nv3052c (dev board), components/p4_rgb1280_nv3052c_v1_2.
# Needs an exported ESP-IDF v6.0.x environment and `pip install esp-bmgr-assist`.
set -e
if [ $# -lt 1 ]; then
	echo "usage: $0 <board> [idf.py targets...]   boards: p4_rgb1280_nv3052c p4_rgb1280_nv3052c_v1_2" >&2
	exit 1
fi
board=$1
shift
cd "$(dirname "$0")"
# Generates components/gen_bmgr_codes for the board (shared by all build directories, so it is
# regenerated on every call)
idf.py bmgr -b "$board"
[ $# -eq 0 ] && set -- build
exec idf.py -B "build_$board" -D SDKCONFIG="sdkconfig.$board" "$@"
