#!/bin/bash
# pack_rtos_upt.sh - build a TempoTec V1 .upt carrying the bare-metal RTOS.
#
# Replaces the stock Linux kernel chunks (xImage.*) with the stage-1 loader
# uImage and the stock rootfs chunks with the HONTOHAS1 NAND archive
# (resources + gzip player).  Every other member of the stock update
# (ota_config.in, ota_release.in, ota_compatibility.in, ota_v0.ok) is kept
# byte-for-byte.  The stock Linux updater flashes the chunks unchanged, so
# after the reboot the on-NAND SPL direct-boots the RTOS stage-1 loader (see
# rtos/docs/BOOT.md and rtos/docs/V1_BOOT_SPEC.md).
#
# Usage: sonix-packer/pack_rtos_upt.sh [out.upt]
# Inputs (override via env):
#   RTOS_UPT_TEMPLATE default: sonix-packer/v1_original.upt
#   RTOS_STAGE1        default: rtos/loader/build/stage1.uImage
#   RTOS_ROOTFS        default: rtos/build-player/rootfs.img
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"
TEMPLATE="${RTOS_UPT_TEMPLATE:-$SCRIPT_DIR/v1_original.upt}"
STAGE1="${RTOS_STAGE1:-$REPO_DIR/rtos/loader/build/stage1.uImage}"
ROOTFS="${RTOS_ROOTFS:-$REPO_DIR/rtos/build-player/rootfs.img}"
OUT="${1:-$SCRIPT_DIR/v1_rtos.upt}"
MAX_ROOTFS="${RTOS_ROOTFS_PART_MAX:-25165824}"	# 24 MiB rootfs2 (A/B) slot

for f in "$TEMPLATE" "$STAGE1" "$ROOTFS"; do
	[ -f "$f" ] || { echo "pack_rtos_upt: missing $f" >&2; exit 2; }
done
for tool in 7z split md5sum; do
	command -v "$tool" >/dev/null || { echo "pack_rtos_upt: $tool not found" >&2; exit 2; }
done
ISO_TOOL=""
for tool in mkisofs genisoimage xorriso; do
	if command -v "$tool" >/dev/null; then ISO_TOOL="$tool"; break; fi
done
[ -n "$ISO_TOOL" ] || { echo "pack_rtos_upt: mkisofs/genisoimage/xorriso not found" >&2; exit 2; }

SIZE=$(wc -c < "$ROOTFS")
if [ "$SIZE" -gt "$MAX_ROOTFS" ]; then
	echo "pack_rtos_upt: rootfs image $SIZE exceeds $MAX_ROOTFS bytes" >&2
	exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/hontoh-rtos-upt.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/extract"
( cd "$WORK/extract" && 7z x -y "$TEMPLATE" >/dev/null )
OTA="$WORK/extract/ota_v0"
[ -f "$OTA/ota_update.in" ] || { echo "pack_rtos_upt: not a V1 .upt (no ota_v0)" >&2; exit 2; }

get_md5() { md5sum "$1" | awk '{print $1}'; }

# Replace one image's chunks and build its MD5 chain exactly like the stock
# update: first chunk suffix is md5(whole image), then md5(previous chunk).
install_image() {
	local name="$1" src="$2"
	local whole size chunk_sum sum_file first=1 suffix count=0 f
	rm -f "$OTA/$name".0* "$OTA/ota_md5_$name".*
	split -b 524288 -a 4 "$src" "$WORK/chunk_"
	whole="$(get_md5 "$src")"
	size=$(wc -c < "$src")
	sum_file="$OTA/ota_md5_$name.$whole"
	: > "$sum_file"
	chunk_sum="$whole"
	for f in "$WORK"/chunk_*; do
		[ -e "$f" ] || continue
		suffix="$(printf '%04d' "$count")"
		mv "$f" "$OTA/$name.$suffix.$chunk_sum"
		chunk_sum="$(get_md5 "$OTA/$name.$suffix.$chunk_sum")"
		echo "$chunk_sum" >> "$sum_file"
		count=$((count + 1))
	done
	# Feed size/md5 back to the caller through globals.
	IMG_SIZE="$size"
	IMG_MD5="$whole"
	IMG_CHUNKS="$count"
}

install_image xImage "$STAGE1"
X_SIZE="$IMG_SIZE" X_MD5="$IMG_MD5"
install_image rootfs.squashfs "$ROOTFS"
R_SIZE="$IMG_SIZE" R_MD5="$IMG_MD5"

# Update ota_update.in in place for both entries.
awk -v xs="$X_SIZE" -v xm="$X_MD5" -v rs="$R_SIZE" -v rm="$R_MD5" '
	{
		line = $0
		cr = sub(/\r$/, "", line) ? "\r" : ""
		eq = index(line, "=")
		key = eq ? substr(line, 1, eq - 1) : line
		val = eq ? substr(line, eq + 1) : ""
		if (key == "img_name") cur = val
		if (key == "img_size" && cur == "xImage") { print "img_size=" xs cr; n++; next }
		if (key == "img_md5"  && cur == "xImage") { print "img_md5=" xm cr; n++; next }
		if (key == "img_size" && cur == "rootfs.squashfs") { print "img_size=" rs cr; n++; next }
		if (key == "img_md5"  && cur == "rootfs.squashfs") { print "img_md5=" rm cr; n++; next }
		print
	}
	END { if (n != 4) exit 3 }
' "$OTA/ota_update.in" > "$OTA/ota_update.in.tmp"
mv "$OTA/ota_update.in.tmp" "$OTA/ota_update.in"

rm -f "$OUT"
if [ "$(basename "$ISO_TOOL")" = "xorriso" ]; then
	xorriso -as mkisofs -J -r -o "$OUT" "$WORK/extract" >/dev/null 2>&1
else
	"$ISO_TOOL" -J -r -o "$OUT" "$WORK/extract" >/dev/null 2>&1
fi
[ -f "$OUT" ] || { echo "pack_rtos_upt: failed to write $OUT" >&2; exit 1; }

MD5="$(get_md5 "$OUT")"
if [ "$(basename "$OUT")" = "v1.upt" ]; then
	MD5_OUT="$(dirname "$OUT")/v1_md5.txt"
else
	MD5_OUT="${OUT%.upt}.md5.txt"
fi
printf '%s  %s\n' "$MD5" "$(basename "$OUT")" > "$MD5_OUT"
echo "pack_rtos_upt: $OUT ($(wc -c < "$OUT") bytes, md5 $MD5; xImage $X_SIZE/$X_MD5, rootfs $R_SIZE/$R_MD5)"
