#!/bin/sh
# verify_rtos_upt.sh - validate the bare-metal RTOS .upt package.
# Usage: verify_rtos_upt.sh v1.upt [stage1.uImage] [rootfs.img]
set -eu

UPT="$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)/$(basename -- "$1")"
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RTOS_DIR=$(dirname -- "$SCRIPT_DIR")
STAGE1="${2:-$RTOS_DIR/loader/build/stage1.uImage}"
ROOTFS="${3:-$RTOS_DIR/build-player/rootfs.img}"

[ -f "$UPT" ] || { echo "verify_rtos_upt: missing $UPT" >&2; exit 1; }
command -v 7z >/dev/null || { echo "verify_rtos_upt: 7z not found" >&2; exit 1; }

if [ -f "$STAGE1" ]; then
	python3 "$RTOS_DIR/tools/check_rtos_image.py" "$STAGE1" \
		--max-size 4194304 --expect-entry 0x80F00000 --expect-load 0x80F00000
fi
if [ -f "$ROOTFS" ]; then
	python3 "$RTOS_DIR/tools/mk_asset_image.py" --verify "$ROOTFS"
fi

WORK=$(mktemp -d "$(dirname "$UPT")/.verify-rtos.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
(cd "$WORK" && 7z x -y "$UPT" >/dev/null)
OTA="$WORK/ota_v0"
[ -f "$OTA/ota_update.in" ] || { echo "verify_rtos_upt: missing ota_update.in" >&2; exit 1; }
X_MD5=$(awk '/img_name=xImage/{f=1} f&&/img_md5=/{sub(/^img_md5=/,"");print;exit}' "$OTA/ota_update.in" | tr -d '\r ')
R_MD5=$(awk '/img_name=rootfs.squashfs/{f=1} f&&/img_md5=/{sub(/^img_md5=/,"");print;exit}' "$OTA/ota_update.in" | tr -d '\r ')
X_SIZE=$(awk '/img_name=xImage/{f=1} f&&/img_size=/{sub(/^img_size=/,"");print;exit}' "$OTA/ota_update.in" | tr -d '\r ')
R_SIZE=$(awk '/img_name=rootfs.squashfs/{f=1} f&&/img_size=/{sub(/^img_size=/,"");print;exit}' "$OTA/ota_update.in" | tr -d '\r ')
[ -n "$X_MD5" ] && [ -n "$R_MD5" ] || { echo "verify_rtos_upt: bad ota_update.in" >&2; exit 1; }
[ -f "$OTA/ota_md5_xImage.$X_MD5" ] || { echo "verify_rtos_upt: missing xImage md5 chain" >&2; exit 1; }
[ -f "$OTA/ota_md5_rootfs.squashfs.$R_MD5" ] || { echo "verify_rtos_upt: missing rootfs md5 chain" >&2; exit 1; }

# Check every chunk's MD5 against the chain file order and filename chain:
# chunk0 suffix is md5(whole image), each later suffix is md5(previous chunk),
# and ota_md5_<name>.<whole> lists the MD5 of each chunk in order.
check_chain() {
	name="$1" whole="$2" chain="$OTA/ota_md5_$1.$2"
	prev="$whole"
	i=0
	for f in "$OTA/$name".0*; do
		[ -f "$f" ] || continue
		suffix=$(basename "$f" | sed "s/^$name\\.[0-9]*\\.//")
		[ "$suffix" = "$prev" ] || { echo "verify_rtos_upt: bad chunk suffix $f" >&2; exit 1; }
		actual=$(md5sum "$f" | awk '{print $1}')
		line=$(sed -n "$((i + 1))p" "$chain" | tr -d '\r ')
		[ "$actual" = "$line" ] || { echo "verify_rtos_upt: bad chunk md5 $f" >&2; exit 1; }
		prev="$actual"
		i=$((i + 1))
	done
	[ "$i" -gt 0 ] || { echo "verify_rtos_upt: no chunks for $name" >&2; exit 1; }
	[ "$i" = "$(wc -l < "$chain")" ] || { echo "verify_rtos_upt: chunk count mismatch for $name" >&2; exit 1; }
}
check_chain xImage "$X_MD5"
check_chain rootfs.squashfs "$R_MD5"

# Rebuild each image from chunks and compare size/md5 with ota_update.in.
cat "$OTA"/xImage.0* > "$WORK/xImage.rebuilt"
[ "$(wc -c < "$WORK/xImage.rebuilt")" = "$X_SIZE" ] || { echo "verify_rtos_upt: xImage size mismatch" >&2; exit 1; }
[ "$(md5sum "$WORK/xImage.rebuilt" | awk '{print $1}')" = "$X_MD5" ] || { echo "verify_rtos_upt: xImage md5 mismatch" >&2; exit 1; }
cat "$OTA"/rootfs.squashfs.0* > "$WORK/rootfs.rebuilt"
[ "$(wc -c < "$WORK/rootfs.rebuilt")" = "$R_SIZE" ] || { echo "verify_rtos_upt: rootfs size mismatch" >&2; exit 1; }
[ "$(md5sum "$WORK/rootfs.rebuilt" | awk '{print $1}')" = "$R_MD5" ] || { echo "verify_rtos_upt: rootfs md5 mismatch" >&2; exit 1; }
if [ -f "$STAGE1" ]; then
	cmp -s "$WORK/xImage.rebuilt" "$STAGE1" || { echo "verify_rtos_upt: stage1 mismatch" >&2; exit 1; }
fi
if [ -f "$ROOTFS" ]; then
	cmp -s "$WORK/rootfs.rebuilt" "$ROOTFS" || { echo "verify_rtos_upt: rootfs mismatch" >&2; exit 1; }
fi
echo "verify_rtos_upt: OK: $UPT (xImage $X_SIZE/$X_MD5, rootfs $R_SIZE/$R_MD5, chunks verified)"
