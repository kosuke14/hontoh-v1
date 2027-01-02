# TempoTec Variations V1 (X1600E) boot and hardware facts — verified

This file is the authoritative record of facts confirmed from the actual V1
bootloader/cloner package.  Update it whenever a new fact is proven; do not
replace confirmed values with assumptions.

## Sources inspected

- `TempoTec_V1_1.0_cloner_2.5.80.2.zip` (extracted at `/tmp/opencode/v1_cloner`):
  - `configs/x1600/hiby_x1600e_ota_sfc_nand_lpddr2_linux.cfg`
    — actual V1 SPI-NAND partition table and DDR config.
  - `images/u-boot.bin` (26,624 bytes) — the **on-NAND bootloader** (SPL with
    direct Linux boot; base/link address `0x80001000`, code starts at file
    offset `0x800`, entry `0x80001800`).  Strings: "U-Boot SPL 2013.07".
  - `images/ota.bin` — padded 256-byte `ota` marker, currently `ota:kernel`.
  - `firmwares/x1600/{spl.bin,uboot.bin,config.cfg}` — cloner USB protocol
    preloaders only; `uboot.bin` (366 KB) is the RAM burner U-Boot, not the
    normal NAND bootloader.
- Official V1 update (`/tmp/opencode/v1_upt_110/v1.upt` / stock 1.4/1.5):
  - legacy uImage `xImage`: magic `0x27051956`, `ih_os=5` (Linux),
    `ih_arch=5` (MIPS), `ih_type=2` (kernel), `ih_comp=0`, load/entry
    `0x80F00000`.
- `rtos/docs/BOOT.md` (older note) once claimed that U-Boot `bootm` loads
  the uImage at 0x80F00000; that was wrong for normal boot and has been
  corrected — BOOT.md now describes the on-NAND SPL direct-boot flow
  documented here.

## Confirmed SPI-NAND partition layout (V1, X1600E, LPDDR2)

From `hiby_x1600e_ota_sfc_nand_lpddr2_linux.cfg` (offsets in bytes):

| Partition | Offset | Size | Size (human) |
|---|---:|---:|---:|
| uboot   | `0x0000000` | `0x0080000` | 512 KiB |
| kernel  | `0x0080000` | `0x0500000` | 5 MiB |
| rootfs  | `0x0580000` | `0x2D00000` | 45 MiB |
| kernel2 | `0x3280000` | `0x0500000` | 5 MiB |
| rootfs2 | `0x3780000` | `0x1800000` | 24 MiB |
| ota     | `0x4F80000` | `0x0080000` | 512 KiB |
| userdata| `0x5000000` | to end | — |

- **rootfs main base is `0x00580000`, NOT `0x00900000`.**
- **rootfs2 (A/B recovery OS slot) base is `0x03780000`; its size is only
  24 MiB (`0x01800000` = 25,165,824 bytes).**
- The stock updater alternates slots on every OTA:
  `local_get_kernel_dev_path` / `local_get_rootfs_dev_path` pick
  `kernel2`+`rootfs2` when current `ota` marker is `ota:kernel`, and
  `kernel`+`rootfs` when current marker is `ota:kernel2`; then
  `local_set_next_boot_device` switches the marker.
- Therefore any RTOS image must fit both kernel slots (5 MiB each) and the
  rootfs archive must be **<= 24 MiB** to install from either slot.
- The OTA metadata `ota_update.in` must report the actual sizes; updater
  checks `img_size <= mtd partition size` before writing.

## How normal boot actually works (SPL direct boot)

The on-NAND bootloader (`images/u-boot.bin`, 26,624 bytes, SFC-NAND header at
offset 0) is a U-Boot SPL that directly boots a uImage from NAND.  It does
**not** run the full U-Boot burner and does **not** use `bootm`.

Disassembly of the actual V1 SPL (`/tmp/opencode/spl_v1.asm`, linked at
`0x80001000`) shows:

1. Reads the `ota` partition (`0x4F80000`) and checks if it starts with
   `"ota:kernel2"`.
   - match   -> selects `kernel2` (`0x3280000`) and `rootfs2` (`0x3780000`),
     bootargs root `/dev/mtdblock_bbt_ro4`.
   - no match -> selects `kernel` (`0x80000`) and `rootfs` (`0x580000`),
     bootargs root `/dev/mtdblock_bbt_ro2`.
2. Reads the 64-byte header of the selected kernel uImage to `0x80100000` and
   parses it (`0x80002f04`).  It checks only `ih_magic == 0x27051956`.
   - It requires **`ih_os == 5` (IH_OS_LINUX)**; any other OS goes to the
     unsupported path.
   - The rest of the header is byte-swapped: load, entry, size, name.
3. Reads the entire uImage (`ih_size + 64` bytes) from the kernel partition
   into **`ih_load - 64`**.  For `ih_load == 0x80F00000`, that is
   `0x80EFFFC0` (header at `0x80EFFFC0`, payload at `0x80F00000`).
   - SFC reads skip bad blocks via OOB bad-block markers.
4. Flushes the caches (SPL `flush_cache_all`: `Index_WriteBack_Inv_D` /
   `Index_Store_Tag_I` over 16 KiB) and jumps to **`ih_ep`** (0x80F00000).
5. Register handoff at jump: `a0 = 2`, `a1 = 0x80000800`, `a2 = 0`,
   `a3 = 0`; SPL writes `0` at `0x80000800` and bootargs string pointer at
   `0x80000804`.  (This is the Linux non-FDT `fw_arg*` convention; a bare-metal
   entry must not depend on `a0..a3`.)
   - SPL `$sp` is not the kernel stack; our stage-1 sets its own `$sp`.
6. No FDT is passed on this path (stock kernel has its DT built in).

### Consequences for Hontoh RTOS

- Stage-1 payload executes at `0x80F00000` with the caches flushed and the
  uImage header at `0x80EFFFC0`.  Link stage-1 at `0x80F00000` directly.
- Stage-1 MUST have `ih_os = 5` in its uImage header (`mk_stage1_image.py`
  writes 5), otherwise SPL refuses to boot it.
- Stage-1 must not rely on bootloader registers or a valid `$sp`.
- Console UART on V1 is **UART2, 3,000,000 baud, 8N1** (U-Boot/kernel
  `console=ttyS2,3000000n8`; cloner config `baud_rate=3000000`).  UART2
  pins are PB0 (TX) / PB1 (RX), function 1 per stock DTS `uart2-pb`.
  Stage-1 reuses the U-Boot console when SCR=0xa9 marks it, and the
  fallback path programs UART2 at the same 3,000,000 baud
  (`UART_CONSOLE_BAUD` in `rtos/src/platform/x1600/uart.c`).

### Hontoh 1.1.2 stage-1 layout (implemented)

| Item | Address |
|---|---|
| Stage-1 loader (kernel-slot uImage payload) | linked/executed at `0x80F00000`, <= 1 MiB (`loader.ld` assert) |
| Player link/entry | `0x81000000` |
| `player.gz` staging buffer (8 MiB window) | `0x83000000` |
| Player heap | from end of image (~`0x82EE2300`) to `0x83A00000` |
| Boot stack top | `0x83F00000` |

Stage-1 sequence: white LED PC01 high -> ST7789 display/backlight init and
white splash -> UART2 console (3,000,000 baud 8N1) -> SFC NAND init
(keeps the SPL-programmed 100 MHz SFC clock; RDID/dummy-RDID
identification) -> mount HONTOHAS1 (bases `0x580000` / `0x3780000`, then
generic scan) -> read `/usr/resource/.boot/player.gz` to `0x83000000` ->
tinfl-inflate to `0x81000000` -> flush 16 KiB D/I caches
(`Index_Writeback_Inv_D` / `Index_Store_Tag_I`) and invalidate the BTB ->
jump to `0x81000000`.

## Boot image / archive offsets — implemented in 1.1.2

- `HONTOH_ASSET_BASE_DEFAULT` is `0x00580000` (rootfs slot A) and
  `HONTOH_ASSET_BASE_ROOTFS2` is `0x03780000` (A/B slot B).  Init tries
  the configured base, then both rootfs bases (scanning upward within a
  1.5 MiB window at each, skipping factory-bad blocks), and finally falls
  back to a generic block-aligned scan of the whole chip.  The old
  generic `0x00900000` default is gone.
- `mk_rtos_rootfs.sh` (`RTOS_ROOTFS_MAX`, default 25165824) and
  `pack_rtos_upt.sh` (`RTOS_ROOTFS_PART_MAX`, default 25165824) enforce
  **<= 0x01800000 (24 MiB)** so the OTA succeeds into `rootfs2` as well.
  Compression (type-2 zlib entries, files <= 700 KiB) brings the current
  archive to ~23.77 MB (23,767,136 bytes) — under the limit.
- Kernel slot size: 5 MiB (`0x500000`) each.  The stage-1 uImage is
  <= 1 MiB; the host check defaults to a conservative 4 MiB.

## Hardware facts confirmed from V1 sources

- SoC: Ingenic X1600E, 64 MB integrated RAM; primary XBurst1 + secondary
  XBurst0; TempoTec Variations V1 (not V1-A).
- SPI-NAND: SFC controller; stock cloner uses `blocksize=32768` in its
  config (verify actual erase block/page size against chip ID; partition
  offsets are 128 KiB-aligned).  `nandwrite -m -p` writes with bad-block
  skipping; SPL/our assetfs must skip bad blocks.
- Stock V1 uImage: load=entry=`0x80F00000`, legacy uImage, os=Linux,
  arch=MIPS, type=kernel, comp=none.
- V1 display: 2.0" 240x320 touchscreen (actual panel/controller must match
  stock V1 driver; stock DTS is generic Halley6).
- Audio: 2x Cirrus Logic CS43131; 3.5mm SE + 4.4mm balanced.
- Battery 1400 mAh; AXP2101 PMIC, CW2015 gauge, SGM31324 RGB LED (from
  stock drivers; verify board pins).
- Cloner package `images/u-boot.bin` version string:
  `U-Boot SPL 2013.07-g2a44fbe (Jun 25 2025 - 18:40:49)`.

## Historical failure diagnosis (1.1 and 1.1.1) — fixed in 1.1.2

Both 1.1 and 1.1.1 packaged a 26.3 MB HONTOHAS1 archive at rootfs base
`0x580000`, while stage-1 searched at `0x900000`, so stage-1 printed
`asset archive not found` on UART (3 Mbaud) and hung — no display/LED.
Additionally 1.1.1's archive was too large for the 24 MiB rootfs2 slot, so
an OTA targeting rootfs2 was rejected before writing (leaving the broken
1.1 slot booted), and 1.1.1 still had the wrong base even when targeting
the main rootfs.

1.1.2 fixes all of this:

- assetfs base/scan corrected to the verified rootfs bases (see the
  previous section);
- archive shrunk under the 24 MiB rootfs2 limit via type-2 zlib
  compression (~23.77 MB, 37 compressed entries);
- SFC NAND driver keeps the SPL-programmed 100 MHz clock instead of
  reprogramming to 200 MHz (RDID + dummy-RDID chip identification);
- UART fallback fixed to 3,000,000 baud to match the U-Boot console;
- CP0 Status CU0|CU1 enablement and exception-vector setup fixed in the
  port (hard-float player needs CP1 in kernel mode);
- early diagnostics: stage-1 drives the white LED (PC01) and paints a
  white ST7789 splash before anything that can stall, so a boot failure
  is visible on the panel even when the archive or player never starts.
