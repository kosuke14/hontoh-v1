# Hontoh RTOS boot packaging (TempoTec V1 / Ingenic X1600E)

How the stock V1 boot chain starts an image, how to package the Hontoh RTOS
so that same chain starts it, and the limits that keep an OTA from bricking
the device.  All stock facts below come from the extracted stock 1.4/1.5
update (`ota_v0/`, `rootfs`, `xImage`) and the X1600 SDK.

## Stock boot flow

```
BootROM
  └─ SPL                (SFC NAND, first blocks; params area at flash 0x5800)
      └─ U-Boot         (loaded at 0x80100000 per the cloner config)
          └─ legacy uImage   copied to 0x80F00000, then jumped to
```

U-Boot runs `bootcmd=burn` and keeps an A/B scheme:

- Two kernel slots (`kernel`, `kernel2`) and two rootfs slots (`rootfs`,
  `rootfs2`); the `ota` marker partition (`/dev/mtd5` on stock units) holds
  the string `ota:kernel` or `ota:kernel2` and selects the slot
  (`bootmode.sh` writes it, `ota_local_method.sh` reads it).
- The stock kernel is a **legacy uImage**: `xImage` starts with
  `ih_magic=0x27051956`, `ih_os=5` (Linux), `ih_arch=5` (MIPS),
  `ih_type=2` (kernel), `ih_comp=0` (none), name `Linux-4.4.94+`, and
  `ih_load = ih_ep = 0x80F00000`.  U-Boot copies the payload to the load
  address and jumps to the entry address; nothing is returned to U-Boot.
- The Hontoh RTOS reuses this exact contract: a legacy uImage at
  `0x80F00000` (`rtos/link.x1600.ld` sets the same entry point).

## Partition and OTA safety — read before flashing

The stock updater (`rootfs: /etc/ota_bin/ota_update_kernel.sh`) erases the
**whole** target MTD partition (`flash_erase <dev> 0 0`) and then writes the
image in 512 KiB chunks with `nandwrite`.  Before flashing,
`mtd_check_size` refuses any image larger than the partition
(`img_size <= partition size`, checked at 100 %).  Consequences:

- An image larger than the kernel slot never passes the updater, so the size
  limit below is a hard gate, not a style preference.
- Flashing a broken image into the **currently selected** slot can leave no
  bootable slot.  Keep a known-good `.upt` on the SD card for recovery, and
  prefer flashing and testing the RTOS into the inactive slot: run
  `bootmode.sh Recovery` (selects `kernel2`) or `bootmode.sh <other>`
  (selects `kernel`) first, so a failure still leaves the stock slot.
- Replacing a kernel slot with the RTOS means Linux no longer boots from
  that slot; the stock player lives only in the untouched slot pair.
- The OTA package re-chunks each image into 512 KiB pieces
  (`xImage.0000.<md5>` …), chains their MD5s in
  `ota_md5_xImage.<md5-of-first-chunk>`, and describes the image in
  `ota_update.in` (`img_size` includes the 64-byte header).  A custom RTOS
  image must update those entries and chunks, or be installed over a debug
  channel (UART/USB) instead.

### Stock kernel partition size (the default limit)

Determined from the stock OTA metadata and rootfs:

- `ota_v0/ota_update.in`: kernel `img_size=3731520` bytes (`0x38F040`),
  matching the 8 shipped 512 KiB chunks (7 × 524288 + 61504) and the uImage
  header (`ih_size=0x0038F000` payload + 64 header bytes).
- SPI-NAND erase block is 128 KiB (SDK `CONFIG_SYS_NAND_BLOCK_SIZE`), so
  slots are erase-block aligned and the updater needs the image to fit the
  slot exactly.
- **Default bound: 4 MiB (4194304 bytes)** — the smallest 512 KiB-aligned
  (and 32 × 128 KiB) size above the stock image.  `mk_rtos_uimage.sh` and
  `check_rtos_image.py` default to it; override with the first script
  argument or `$RTOS_UIMAGE_MAX` if a real unit's `/proc/mtd` shows a
  different `kernel`/`kernel2` size.

The authoritative partition table lives in the on-device U-Boot, not in the
kernel device tree (the stock DTB carries no partitions).  Confirm with
`cat /proc/mtd` on hardware before shipping anything near the limit; on
stock units `mtd5` is the `ota` marker partition used by `bootmode.sh`.

## Memory map (X1600E, as used by the RTOS)

| Region | Address |
|---|---|
| RAM | 64 MB, `0x80000000..0x84000000` (kseg0) |
| uImage load / entry | `0x80F00000` |
| Initial RTOS stack top | `0x83F00000` |
| MMIO | kseg1, `0xA0000000 | phys` (uncached) |

Peripheral MMIO (physical → kseg1):

| Peripheral | Physical | kseg1 |
|---|---|---|
| CPM (clock/power) | `0x10000000` | `0xB0000000` |
| INTC | `0x10001000` | `0xB0001000` |
| GPIO / pinctrl | `0x10010000` | `0xB0010000` |
| UART0 | `0x10030000` | `0xB0030000` |
| UART2 (V1 console) | `0x10032000` | `0xB0032000` |
| OST (OS timer) | `0x12000000` | `0xB2000000` |

(Addresses confirmed against the stock kernel device tree; the RTOS is
entered with the MMU in the legacy MIPS map, so peripherals are touched
through the `0xB…` kseg1 aliases.)

## Tools and commands

| File | Purpose |
|---|---|
| `rtos/tools/mkuimage.py` | Wrap a raw binary in a legacy uImage header (magic `0x27051956`, big-endian, correct data + header CRC, `ih_time=0` for reproducible builds, name `Hontoh RTOS`) |
| `rtos/tools/check_rtos_image.py` | Validate a uImage (magic, both CRCs, load/entry, size limit) or an ELF (no `PT_INTERP`/`PT_DYNAMIC`, entry `0x80F00000`) or a raw binary (size limit); nonzero exit on any failure |
| `rtos/scripts/mk_rtos_uimage.sh` | Package `rtos/build/hontoh-rtos.bin` → `rtos/build/hontoh-rtos.uImage` and validate it |

```sh
# Build the RTOS and its self-checks (host verification; never skips make check)
make -C rtos
make -C rtos check

# Package and validate (limit: arg > $RTOS_UIMAGE_MAX > 4 MiB)
rtos/scripts/mk_rtos_uimage.sh              # or: rtos/scripts/mk_rtos_uimage.sh 4194304

# Tool self-tests and manual use
python3 rtos/tools/mkuimage.py --selftest
python3 rtos/tools/mkuimage.py --in rtos/build/hontoh-rtos.bin \
        --out rtos/build/hontoh-rtos.uImage --load 0x80F00000 --entry 0x80F00000
python3 rtos/tools/check_rtos_image.py rtos/build/hontoh-rtos.uImage --max-size 4194304
```

### Proving the wrapper is stock-identical

`mkuimage.py` reproduces the stock `xImage` byte-for-byte when given its
payload and header fields — the strongest check that U-Boot will accept the
RTOS image the same way it accepts the stock kernel:

```sh
tail -c +65 /tmp/opencode/stockv1/xImage > /tmp/stock-payload.bin
python3 rtos/tools/mkuimage.py --in /tmp/stock-payload.bin \
        --out /tmp/stock-rebuilt.uImage \
        --load 0x80F00000 --entry 0x80F00000 \
        --name "Linux-4.4.94+" --time 0x6B1231A9
cmp /tmp/stock-rebuilt.uImage /tmp/opencode/stockv1/xImage && echo identical
```

`cmp` prints nothing (images identical) and `echo identical` runs.  The
stock timestamp `0x6B1231A9` matters only for this comparison; RTOS builds
keep `ih_time=0` so the packaged bytes never change between rebuilds.

## Full-player boot: stage-1 loader + NAND asset archive

The full player image is ~16 MB uncompressed and cannot be booted directly
from the stock 8 MiB kernel slot (and U-Boot's default `bootm` gunzip limit
is `CONFIG_SYS_BOOTM_LEN = 8 MiB`).  The firmware is therefore split in two:

| Flash area | Content | Size |
|---|---|---|
| `kernel` slot (legacy uImage at `0x80F00000`) | Stage-1 loader (`rtos/loader/`, uncompressed) | ~32 KB |
| `rootfs` partition (`0x900000` default base) | HONTOHAS1 archive: `/usr/resource/sonix/...` + `/usr/resource/.boot/player.gz` | ~26 MB (<40 MiB) |

Boot flow:

1. U-Boot copies the stage-1 uImage to `0x80F00000` and jumps there.
   The payload starts with a 128-byte MIPS trampoline
   (`rtos/tools/mk_stage1_image.py`) that copies the loader from
   `0x80F00080` to `0x83800000` and jumps to it.
2. The loader (`rtos/loader/stage1.c`) brings up the SFC NAND driver, mounts
   the HONTOHAS1 archive (assetfs), reads `/usr/resource/.boot/player.gz`
   into `0x83000000`, inflates it with miniz `tinfl` to `0x80F00000`
   (16.3 MB), flushes D/I caches over the range and jumps to the player.
3. The player's `main()` mounts the same archive at `/usr/resource` through
   the VFS asset hooks, so fonts/languages/themes load from NAND with no
   Linux rootfs (the archive can also coexist with a card at `/mnt/sd_0`).

Build and package:

```sh
make -f rtos/player/Makefile all          # rtos/build-player/hontoh-player.bin
rtos/scripts/mk_rtos_rootfs.sh            # rootfs.img (HONTOHAS1 + player.gz)
make -C rtos/loader                       # stage1.uImage (kernel slot)
rtos/scripts/mk_player_uimage.sh          # optional direct gzip uImage (8 MiB slot)
```

`mk_rtos_rootfs.sh` stages the stock V1 resource tree plus `.boot/player.gz`
and calls `rtos/tools/mk_asset_image.py`; the resulting `rootfs.img` must be
flashed with `nandwrite -p` (bad-block skipping) and the stage-1 `.uImage`
into the active kernel slot.  The archive format and NAND assumptions are in
`rtos/docs/ASSETS.md`.
