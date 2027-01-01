#!/bin/sh
# mk_rtos_uimage.sh - package the Hontoh RTOS for the stock V1 boot chain.
#
# Wraps rtos/build/hontoh-rtos.bin in a legacy U-Boot uImage header
# (rtos/tools/mkuimage.py) and validates the result against the kernel
# partition bound (rtos/tools/check_rtos_image.py) before it is ever given
# to the recovery updater.  See rtos/docs/BOOT.md for the boot flow, the
# memory map and how the size bound was determined.
#
# Usage:
#   rtos/scripts/mk_rtos_uimage.sh [MAX_SIZE_BYTES]
#
# The size limit comes from $1, else $RTOS_UIMAGE_MAX, else 4194304 (4 MiB,
# the stock kernel partition bound determined in rtos/docs/BOOT.md).
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RTOS_DIR=$(dirname -- "$SCRIPT_DIR")

IN="${RTOS_IMAGE_BIN:-$RTOS_DIR/build/hontoh-rtos.bin}"
OUT="${RTOS_UIMAGE_OUT:-$RTOS_DIR/build/hontoh-rtos.uImage}"
LOAD=0x80F00000
ENTRY=0x80F00000
NAME="Hontoh RTOS"
MAX_SIZE="${RTOS_UIMAGE_MAX:-4194304}"

case "${1:-}" in
"") ;;
-h|--help)
	echo "usage: $0 [MAX_SIZE_BYTES]   (env: RTOS_UIMAGE_MAX, RTOS_IMAGE_BIN, RTOS_UIMAGE_OUT)"
	exit 0
	;;
*)
	MAX_SIZE="$1"
	;;
esac

if [ ! -f "$IN" ]; then
	echo "mk_rtos_uimage: $IN not found; build it first with 'make -C rtos'" >&2
	exit 2
fi

python3 "$RTOS_DIR/tools/mkuimage.py" \
	--in "$IN" \
	--out "$OUT" \
	--load "$LOAD" \
	--entry "$ENTRY" \
	--name "$NAME"

python3 "$RTOS_DIR/tools/check_rtos_image.py" \
	"$OUT" \
	--max-size "$MAX_SIZE" \
	--expect-entry "$ENTRY" \
	--expect-load "$LOAD"

echo "mk_rtos_uimage: ready to flash: $OUT (limit $MAX_SIZE bytes)"
