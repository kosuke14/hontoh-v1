#!/bin/sh
# mk_player_uimage.sh - package the full Hontoh RTOS player as a gzip uImage.
#
# The full player is ~16 MB raw and does not fit the stock 8 MiB kernel
# partition uncompressed; U-Boot's legacy bootm decompresses IH_COMP_GZIP to
# the load address (5.2 MB gzipped, deterministic mtime=0).  The foundation
# image stays uncompressed via mk_rtos_uimage.sh.
#
# Usage: rtos/scripts/mk_player_uimage.sh [MAX_SIZE_BYTES]
# Limit: $1 > $RTOS_UIMAGE_MAX > 8388608 (8 MiB stock kernel slot).
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RTOS_DIR=$(dirname -- "$SCRIPT_DIR")

IN="${RTOS_PLAYER_BIN:-$RTOS_DIR/build-player/hontoh-player.bin}"
OUT="${RTOS_PLAYER_UIMAGE:-$RTOS_DIR/build-player/hontoh-player.uImage}"
LOAD=0x80F00000
ENTRY=0x80F00000
NAME="Hontoh RTOS Player"
MAX_SIZE="${RTOS_UIMAGE_MAX:-8388608}"

case "${1:-}" in
"") ;;
-h|--help)
	echo "usage: $0 [MAX_SIZE_BYTES]   (env: RTOS_UIMAGE_MAX, RTOS_PLAYER_BIN, RTOS_PLAYER_UIMAGE)"
	exit 0
	;;
*)
	MAX_SIZE="$1"
	;;
esac

if [ ! -f "$IN" ]; then
	echo "mk_player_uimage: $IN not found; build it first with 'make -f rtos/player/Makefile all'" >&2
	exit 2
fi

python3 "$RTOS_DIR/tools/mkuimage.py" \
	--in "$IN" \
	--out "$OUT" \
	--load "$LOAD" \
	--entry "$ENTRY" \
	--name "$NAME" \
	--compress gzip

python3 "$RTOS_DIR/tools/check_rtos_image.py" \
	"$OUT" \
	--max-size "$MAX_SIZE" \
	--expect-entry "$ENTRY" \
	--expect-load "$LOAD"

echo "mk_player_uimage: ready to flash: $OUT (limit $MAX_SIZE bytes)"
