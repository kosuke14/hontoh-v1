#!/bin/sh
# mk_rtos_rootfs.sh - build the HONTOHAS1 NAND rootfs archive for stage-1 boot.
#
# The stock rootfs partition (40 MiB) is replaced by one HONTOHAS1 archive:
#   /usr/resource/sonix/...     stock fonts, languages, themes, gui assets
#   /usr/resource/.boot/player.gz  gzip-compressed full player binary
# Stage-1 (small uncompressed kernel-slot uImage) mounts this archive, inflates
# the player to 0x80F00000 and jumps to it; the player then serves
# /usr/resource from the same archive through assetfs.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RTOS_DIR=$(dirname -- "$SCRIPT_DIR")
REPO_DIR=$(dirname -- "$RTOS_DIR")

PLAYER_BIN="${RTOS_PLAYER_BIN:-$RTOS_DIR/build-player/hontoh-player.bin}"
ASSET_SRC="${RTOS_ASSET_SRC:-$REPO_DIR/sonix-packer/assets/V1/usr/resource/sonix}"
OUT="${RTOS_ROOTFS_OUT:-$RTOS_DIR/build-player/rootfs.img}"
MAX_SIZE="${RTOS_ROOTFS_MAX:-41943040}"   # 40 MiB stock rootfs partition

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

# Verify compressed payload fits the stage-1 8 MiB input window.
GZ_SIZE=$(wc -c < "$STAGE/.boot/player.gz")
if [ "$GZ_SIZE" -gt 8388608 ]; then
	echo "mk_rtos_rootfs: compressed player $GZ_SIZE exceeds 8 MiB stage-1 buffer" >&2
	exit 1
fi

python3 "$RTOS_DIR/tools/mk_asset_image.py" \
	--root "$STAGE" --prefix /usr/resource --out "$OUT" \
	--build-time 0

python3 "$RTOS_DIR/tools/mk_asset_image.py" --verify "$OUT"
SIZE=$(wc -c < "$OUT")
if [ "$SIZE" -gt "$MAX_SIZE" ]; then
	echo "mk_rtos_rootfs: archive $SIZE exceeds limit $MAX_SIZE" >&2
	exit 1
fi
echo "mk_rtos_rootfs: $OUT ($SIZE bytes, player.gz $GZ_SIZE bytes, limit $MAX_SIZE)"
