# Hontoh RTOS boot packaging (TempoTec V1 / Ingenic X1600E)

How the stock V1 boot chain starts an image, how to package the Hontoh RTOS
so that the same chain starts it, and the limits that keep an OTA from
bricking the device.  The stock facts below are the verified values from the
actual V1 cloner package and update images; the raw evidence is in
`rtos/docs/V1_BOOT_SPEC.md`.  This describes the current release (1.1.5).

## Stock boot flow: on-NAND SPL direct boot

Normal boot never runs the full U-Boot `bootm` path.  The on-NAND
bootloader (`images/u-boot.bin`, 26,624 bytes, "U-Boot SPL 2013.07") is an
SPL that direct-boots a legacy uImage from NAND:

```
BootROM
  └─ SPL                (SFC NAND, first blocks; linked at 0x80001000)
      └─ legacy uImage  read to ih_load-64, entered at ih_ep
```

1. SPL reads the `ota` marker partition (`0x4F80000`): a leading
   `ota:kernel2` selects the `kernel2`+`rootfs2` slot pair, anything else
   selects `kernel`+`rootfs`.
2. It reads the 64-byte uImage header of the selected kernel slot and
   requires `ih_magic == 0x27051956` and **`ih_os == 5`** (IH_OS_LINUX);
   anything else goes to the unsupported path.
3. It reads the whole uImage (`ih_size + 64` bytes) into **`ih_load - 64`**:
   the header lands at `ih_load-64`, the payload at `ih_load` (for
   `0x80F00000` that is header `0x80EFFFC0`, payload `0x80F00000`).  SFC
   reads skip bad blocks via the OOB bad-block markers.
4. It flushes the 16 KiB XBurst D/I caches and jumps to `ih_ep`.

The Hontoh RTOS reuses this exact contract: a legacy uImage with
`ih_os = 5` and `ih_load = ih_ep = 0x80F00000` (`rtos/tools/
mk_stage1_image.py` writes those fields; the loader and player are linked
there by `rtos/loader/loader.ld` / `rtos/link.x1600.ld`).

## Partition map and OTA safety — read before flashing

Authoritative V1 partition table (from the actual cloner config
`hiby_x1600e_ota_sfc_nand_lpddr2_linux.cfg`):

| Partition | Offset      | Size    | Notes                                   |
|-----------|-------------|---------|-----------------------------------------|
| uboot     | `0x0000000` | 512 KiB | on-NAND SPL                             |
| kernel    | `0x0080000` | 5 MiB   | kernel slot A                           |
| rootfs    | `0x0580000` | 45 MiB  | rootfs slot A (HONTOHAS1 archive base)  |
| kernel2   | `0x3280000` | 5 MiB   | kernel slot B                           |
| rootfs2   | `0x3780000` | 24 MiB  | rootfs slot B (A/B archive base)        |
| ota       | `0x4F80000` | 512 KiB | `ota:kernel` / `ota:kernel2` marker     |
| userdata  | `0x5000000` | to end  | —                                       |

The stock updater alternates A/B slots on every OTA: it picks the *other*
kernel+rootfs pair, writes it, then flips the `ota` marker.  Consequences:

- **Kernel uImage limit: 5 MiB** per slot.  The stock updater
  (`rootfs: /etc/ota_bin/ota_update_kernel.sh`) erases the whole target
  partition (`flash_erase <dev> 0 0`), writes the image in 512 KiB chunks
  with `nandwrite`, and `mtd_check_size` refuses any image larger than the
  partition — so this is a hard gate, not a style preference.  The host
  scripts check a conservative 4 MiB default (`mk_rtos_uimage.sh`,
  `check_rtos_image.py`, loader Makefile) unless overridden.
- **Rootfs archive limit: 24 MiB** (`0x01800000` = 25,165,824 bytes): the
  updater may install the archive into `rootfs2`, the smaller slot.
  `rtos/scripts/mk_rtos_rootfs.sh` and `sonix-packer/pack_rtos_upt.sh`
  enforce this limit.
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

## Memory map (X1600E, as used by the RTOS)

| Region | Address |
|---|---|
| RAM | 64 MB, `0x80000000..0x84000000` (kseg0) |
| SPL | linked `0x80001000`; stages the uImage header at `0x80100000` |
| Stage-1 loader | `0x80F00000..0x81000000` (<= 1 MiB, linker-asserted) |
| player.gz staging | `0x83000000` (8 MiB input window) |
| Player image | `0x81000000`.. ; heap to `0x83EF0000` |
| Boot stack top | `0x83FF0000` (1 MiB, disjoint from heap) |
| MMIO | kseg1, `0xA0000000 | phys` (uncached) |

Peripheral MMIO (physical → kseg1):

| Peripheral | Physical | kseg1 |
|---|---|---|
| CPM (clock/power) | `0x10000000` | `0xB0000000` |
| INTC | `0x10001000` | `0xB0001000` |
| GPIO / pinctrl | `0x10010000` | `0xB0010000` |
| SFC (SPI-NAND) | `0x13440000` | `0xB3440000` |
| UART0 | `0x10030000` | `0xB0030000` |
| UART2 (V1 console) | `0x10032000` | `0xB0032000` |
| OST (OS timer) | `0x12000000` | `0xB2000000` |

(Addresses confirmed against the stock kernel device tree; the RTOS is
entered with the MMU in the legacy MIPS map, so peripherals are touched
through the `0xB…` kseg1 aliases.  Console: UART2, PB0 TX / PB1 RX,
**3,000,000 baud 8N1**.)

## Tools and commands

| File | Purpose |
|---|---|
| `rtos/tools/mkuimage.py` | Wrap a raw binary in a legacy uImage header (magic `0x27051956`, `ih_os=5`, big-endian, correct data + header CRC, `ih_time=0` for reproducible builds, name `Hontoh RTOS`) |
| `rtos/tools/mk_stage1_image.py` | Wrap `stage1.bin` as the uncompressed legacy uImage the SPL boots (`ih_os=5`, load/entry `0x80F00000`, name `Hontoh RTOS Stage1`, loader <= 1 MiB) |
| `rtos/tools/check_rtos_image.py` | Validate a uImage (magic, both CRCs, load/entry, size limit) or an ELF (no `PT_INTERP`/`PT_DYNAMIC`, entry `0x80F00000`) or a raw binary (size limit); nonzero exit on any failure |
| `rtos/scripts/mk_rtos_uimage.sh` | Package `rtos/build/hontoh-rtos.bin` → `rtos/build/hontoh-rtos.uImage` and validate it (limit: arg > `$RTOS_UIMAGE_MAX` > 4 MiB conservative default; hard slot limit 5 MiB) |
| `rtos/scripts/mk_rtos_rootfs.sh` | Build `rootfs.img` (HONTOHAS1 archive + `.boot/player.gz`), hard-checked against 24 MiB |
| `rtos/scripts/mk_player_uimage.sh` | Alternative: gzip uImage of the full player (load/entry `0x81000000`, 8 MiB limit) — not used by the current release flow, which boots stage-1 + `rootfs.img` |

```sh
# Build the RTOS and its self-checks (host verification; never skips make check)
make -C rtos
make -C rtos check

# Package and validate (limit: arg > $RTOS_UIMAGE_MAX > 4 MiB)
rtos/scripts/mk_rtos_uimage.sh              # or: rtos/scripts/mk_rtos_uimage.sh 5242880

# Tool self-tests and manual use
python3 rtos/tools/mkuimage.py --selftest
python3 rtos/tools/mkuimage.py --in rtos/build/hontoh-rtos.bin \
        --out rtos/build/hontoh-rtos.uImage --load 0x80F00000 --entry 0x80F00000
python3 rtos/tools/check_rtos_image.py rtos/build/hontoh-rtos.uImage --max-size 5242880
```

### Proving the wrapper is stock-identical

`mkuimage.py` reproduces the stock `xImage` byte-for-byte when given its
payload and header fields — the strongest check that the SPL accepts the
RTOS image exactly the way it accepts the stock kernel:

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

The full player image is ~16 MB uncompressed and cannot fit the 5 MiB
kernel slot, so the firmware is split in two:

| Flash area | Content | Size |
|---|---|---|
| `kernel` slot (legacy uImage at `0x80F00000`) | Stage-1 loader (`rtos/loader/`, uncompressed) | <= 1 MiB (linker-asserted) |
| `rootfs` / `rootfs2` (HONTOHAS1 archive at `0x580000` / `0x3780000`) | `/usr/resource/sonix/...` + `/usr/resource/.boot/player.gz` | ~23.77 MB (23,770,496 bytes, limit 24 MiB) |

Boot flow:

1. The SPL loads the stage-1 uImage payload at `0x80F00000` and jumps
   directly to it (the loader is linked at `0x80F00000`, <= 1 MiB).
2. Stage-1 (`rtos/loader/stage1.c`) first drives the white status LED
   (PC01, active high — the stock `leds_sgm31324_add` `wled_gpio`) and
   brings up the ST7789 panel + backlight, painting a white splash: a
   visible sign of life before anything that can stall (console, NAND,
   inflate, player).
3. It starts the early console: UART2 (PB0 TX / PB1 RX) at 3,000,000 baud
   8N1, reusing the SPL/U-Boot console setup when its scratch-register
   mark is found, otherwise programming the same 3 Mbaud itself.
4. The SFC NAND driver keeps the SPL-programmed SFC clock (100 MHz on V1)
   instead of reprogramming it, and identifies the chip via RDID (plus the
   dummy-RDID variant).
5. It mounts the HONTOHAS1 archive (assetfs) — tried at the rootfs base
   `0x580000` and the rootfs2 base `0x3780000` (skipping factory-bad
   blocks), with a generic block-aligned flash scan as fallback — reads
   `/usr/resource/.boot/player.gz` into `0x83000000` (8 MiB window,
   enforced by `mk_rtos_rootfs.sh`), inflates it with miniz `tinfl` to the
   player link address `0x81000000`, flushes the whole 16 KiB XBurst D/I
   caches (`Index_Writeback_Inv_D` / `Index_Store_Tag_I`, SDK `cache.h`
   sequence), invalidates the BTB and jumps to `0x81000000`.
6. The player's `hontoh_fs_init()` mounts the same archive at
   `/usr/resource` through the VFS asset hooks — **before** attempting the
   SD/FatFs mount, so fonts/languages/themes load from NAND even with no
   card (the archive can also coexist with a card at `/mnt/sd_0`).  The
   player heap runs from the end of the image (~`0x82EE88B0`) to
   `0x83EF0000`; the boot stack top is `0x83FF0000` (1 MiB,
   `0x83EF0000..0x83FF0000`, disjoint from the heap).

Build and package:

```sh
make -f rtos/player/Makefile all          # rtos/build-player/hontoh-player.bin
rtos/scripts/mk_rtos_rootfs.sh            # rootfs.img (HONTOHAS1 + player.gz, <= 24 MiB)
make -C rtos/loader                       # rtos/loader/build/stage1.uImage (kernel slot)
```

`mk_rtos_rootfs.sh` stages the stock V1 resource tree plus
`.boot/player.gz` and calls `rtos/tools/mk_asset_image.py` with
`--compress-max-size 700000` (files <= 700 KiB are zlib-compressed as
type-2 entries when that is smaller); the resulting `rootfs.img` must be
flashed with `nandwrite -p` (bad-block skipping) and the stage-1 `.uImage`
into the active kernel slot.  The archive format and NAND assumptions are
in `rtos/docs/ASSETS.md`.
