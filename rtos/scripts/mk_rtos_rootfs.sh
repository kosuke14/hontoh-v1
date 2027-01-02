#!/bin/sh
# mk_rtos_rootfs.sh - build the HONTOHAS1 NAND rootfs archive for stage-1 boot.
#
# The stock rootfs partition (45 MiB) / rootfs2 (24 MiB A/B slot; the
# updater alternates slots, so this archive must fit 24 MiB) is replaced by
# one HONTOHAS1 archive:
#   /usr/resource/sonix/...     stock fonts, languages, themes, gui assets
#   /usr/resource/.boot/player.gz  gzip-compressed full player binary
# Stage-1 (small uncompressed kernel-slot uImage) mounts this archive, inflates
# the player to 0x81000000 and jumps to it; the player then serves
# /usr/resource from the same archive through assetfs.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RTOS_DIR=$(dirname -- "$SCRIPT_DIR")
REPO_DIR=$(dirname -- "$RTOS_DIR")

PLAYER_BIN="${RTOS_PLAYER_BIN:-$RTOS_DIR/build-player/hontoh-player.bin}"
RESOURCE_DIR="${RTOS_RESOURCE_DIR:-$REPO_DIR/sonix-packer/assets/V1/usr/resource}"
ASSET_SRC="${RTOS_ASSET_SRC:-$RESOURCE_DIR/sonix}"
OUT="${RTOS_ROOTFS_OUT:-$RTOS_DIR/build-player/rootfs.img}"
MAX_SIZE="${RTOS_ROOTFS_MAX:-25165824}"   # 24 MiB rootfs2 (A/B) slot

if [ ! -f "$PLAYER_BIN" ]; then
	echo "mk_rtos_rootfs: $PLAYER_BIN not found; build the player first" >&2
	exit 2
fi
if [ ! -d "$ASSET_SRC" ]; then
	echo "mk_rtos_rootfs: asset directory $ASSET_SRC not found" >&2
	exit 2
fi

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/hontoh-rootfs.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/.boot"
gzip -9 -n -c "$PLAYER_BIN" > "$STAGE/.boot/player.gz"
ln -s "$ASSET_SRC" "$STAGE/sonix"
# mk_asset_image walks real directories (not symlinks), so copy the tree.
rm -f "$STAGE/sonix"
cp -a "$ASSET_SRC" "$STAGE/sonix"

# Other top-level resource files (e.g. bt_name) sit beside sonix/ under
# /usr/resource and are read by the player through the same archive prefix.
if [ -d "$RESOURCE_DIR" ]; then
	for f in "$RESOURCE_DIR"/*; do
		[ -e "$f" ] || continue
		base=$(basename "$f")
		[ "$base" = "sonix" ] && continue
		cp -a "$f" "$STAGE/$base"
	done
fi

# Verify compressed payload fits the stage-1 8 MiB input window.
GZ_SIZE=$(wc -c < "$STAGE/.boot/player.gz")
if [ "$GZ_SIZE" -gt 8388608 ]; then
	echo "mk_rtos_rootfs: compressed player $GZ_SIZE exceeds 8 MiB stage-1 buffer" >&2
	exit 1
fi

# Wi-Fi/BT firmware (opt-in: RTOS_WIFI_FW=1).  Copies the stock radio
# firmware blobs into /usr/resource/firmware/wifi/{bcm,aic} inside the
# archive.  Off by default: the WLAN data path is not ported yet and the
# blobs add ~3.6 MiB (see rtos/docs/WIFI_BT.md for the per-file sizes).
# RTOS_WIFI_FW_SRC is where the stock files live (V1 firmware dump).
if [ "${RTOS_WIFI_FW:-0}" = "1" ]; then
	FW_SRC="${RTOS_WIFI_FW_SRC:-/tmp/opencode/stockv1/root/lib/firmware}"
	mkdir -p "$STAGE/firmware/wifi/bcm" "$STAGE/firmware/wifi/aic"
	if [ -d "$FW_SRC/wifi_bcm" ]; then
		cp -a "$FW_SRC/wifi_bcm/." "$STAGE/firmware/wifi/bcm/"
		cp -a "$FW_SRC/bt_bcm/."   "$STAGE/firmware/wifi/bcm/"
	else
		echo "mk_rtos_rootfs: RTOS_WIFI_FW=1 but $FW_SRC/wifi_bcm missing; BCM firmware skipped" >&2
	fi
	if [ -d "$FW_SRC/aic8800d40_sdio_fw" ]; then
		cp -a "$FW_SRC/aic8800d40_sdio_fw/." "$STAGE/firmware/wifi/aic/"
	else
		echo "mk_rtos_rootfs: RTOS_WIFI_FW=1 but $FW_SRC/aic8800d40_sdio_fw missing; AIC firmware skipped" >&2
	fi
fi

python3 "$RTOS_DIR/tools/mk_asset_image.py" \
	--root "$STAGE" --prefix /usr/resource --out "$OUT" \
	--build-time 0 --compress-max-size 700000

python3 "$RTOS_DIR/tools/mk_asset_image.py" --verify "$OUT"
SIZE=$(wc -c < "$OUT")
if [ "$SIZE" -gt "$MAX_SIZE" ]; then
	echo "mk_rtos_rootfs: archive $SIZE exceeds limit $MAX_SIZE" >&2
	exit 1
fi
echo "mk_rtos_rootfs: $OUT ($SIZE bytes, player.gz $GZ_SIZE bytes, limit $MAX_SIZE)"
