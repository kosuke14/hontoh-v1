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

### Hontoh 1.1.5 stage-1 layout (implemented)

| Item | Address |
|---|---|
| Stage-1 loader (kernel-slot uImage payload) | linked/executed at `0x80F00000`, <= 1 MiB (`loader.ld` assert) |
| Player link/entry | `0x81000000` |
| `player.gz` staging buffer (8 MiB window) | `0x83000000` |
| Player heap | from end of image (~`0x82EE88B0`) to `0x83EF0000` |
| Boot stack top | `0x83FF0000` (1 MiB, `0x83EF0000..0x83FF0000`, disjoint from heap) |
| Panel handoff word (`HDM1`) | `0x80FFFFF0` (top of loader window) |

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
  archive to ~23.77 MB (23,770,496 bytes) — under the limit.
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
- V1 display: 2.0" 240x320 ST7789V on the X1600 DPU smart-LCD bus
  (`SLCD_CFG = 0x01100140`: DBI type 010 (8080), TE anti-jitter, WR_DP, TE_DP; `DISP_COM = 0x62`: bits 5/6 set, IF_SEL=2, dither off; stock pixel clock
  clamps to ~5 MHz from MPLL; PA0-7 data, PA25 DC, PA26 WR, PA27 TE as
  device function; PA24 RD, PB04 CS, PB05 RST as GPIO; bldo1/bldo2 panel
  rails; PWM0 PC00 + PA22 backlight).
- Touch: CST8xx on I2C bus 1 at 400 kHz, address 0x15, reset PA17,
  IRQ PA16, aldo2 3.3 V; keys: PC31 power (active-low), PC28 previous
  (active-high), ADC ch0 transport/volume ladder; LED: SGM31324 bus 0
  address 0x30, white LED PC01.
- Audio: 2x Cirrus Logic CS43131; 3.5mm SE + 4.4mm balanced.  V1 headset
  switch (`SADC ch1`, node `/sys/class/switch/headset/state`) reads **1
  with the sockets empty, 0 plugged**; wired remote buttons are on SADC
  ch2 (0-10/100-300/400-600 mV) with mic bias on aldo4.
- Battery 1400 mAh; AXP2101 PMIC (REG64h CV table: 1=4.00, 2=4.10,
  3=4.20, 4=4.35, 5=4.40 V; stock 4400 mV selects 5 = 4.40 V, charge
  current 480 mA, precharge 100 mA (REG61h selector 4), termination
  100 mA; power-off via COMM_CFG bit 0), CW2015 gauge, SGM31324 RGB LED.
- On-device OTA: the `ota` partition at `0x4f80000` (mtd5) holds the slot
  selector; writing `ota:kernel2` and rebooting starts the stock Recovery
  OS (kernel2/rootfs2), which reads `v1.upt` from the SD card.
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

## 1.1.4 fix — display controller register parity (black screen with backlight)

Hardware test of 1.1.3 showed the white LED and backlight on but the
panel black.  Re-checking stock `soc_fb.ko` disassembly and the working
compas `soc_fb.c` showed two wrong register assumptions in 1.1.3:

- **DBI type is 8080 type B, not 6800.** The panel module's lcdc_data
  smart-type value 7 is translated by stock `jzfb_blank` to DBI type 010
  (`DC_DBI_TYPE_B_8080`), and stock also sets TE anti-jitter (bit20).
  Correct `SLCD_CFG` is **`0x01100140`**, not `0x00800140`.
- **`DC_DISP_COM` must be `0x62`.** Stock `jzfb_blank` and compas
  `soc_fb.c` both set bits 5 and 6, select IF_SEL=2 (SLCD) and keep
  dither (bit4) off.  1.1.3 wrote `0x12` (bit4 set, bits 5/6 clear),
  which leaves the SLCD bus inactive.

1.1.4 now writes `DISP_COM = 0x62`, `SLCD_CFG = 0x01100140`, clears
CPM_LPCDR bit26 as stock does for this panel, sets `DC_COM_CONFIG |= 0x30`
and uses the stock interrupt-control/clear sequence (`INTC = 0x182`,
clear the pending `DC_INT_FLAG` flags) instead of forcing `DC_CTRL` stop.
Stage-1 also prints `stage1: display ok/FAIL` after UART init and retries
the display initialisation once if the first attempt failed; panel rail
failures now make `x1600_display_init()` fail instead of silently leaving
the panel unpowered.

## 1.1.3 fixes

- **Compressed asset reads respect EOF.** 1.1.2 added type-2 zlib assets,
  but `hontoh_assetfs_read()` handled the inflated buffer before the shared
  EOF/size clamp, so a read larger than the remaining bytes could copy past
  the end of the inflated buffer and never report EOF. 1.1.3 moves the zlib
  branch below the clamp. `rtos/tests/assetfs_host_test.c` now packs
  compressed files and covers an oversized read, EOF after it, and seeking
  back for a full read.
- **Display parity with stock `soc_fb.ko` / `lcd_st7789_8080_8bit.ko`:**
  `SLCD_CFG` now programs `0x00800140` (DBI type 001 + WR_DP + TE_DP; **wrong, corrected in 1.1.4**)
  instead of just `WR_DP`; pixel clock target lowered from 30 MHz to
  ~5 MHz (stock's divider clamps there); missing gamma+ byte `0x0E`
  restored; stage-1 panel rails are re-asserted when the player later
  calls display init (cold-boot PMIC retry).
- **PMIC parity with stock `axp2101.ko`:** (1.1.3/1.1.4 had a wrong
  private CV table and precharge; corrected in 1.1.5) verified compas /
  stock mapping is REG64h 1=4.00, 2=4.10, 3=4.20, 4=4.35, 5=4.40 V, so
  4400 mV selects 5 = 4.40 V; charge current 480 mA (selector 10),
  precharge 100 mA (REG61h selector 4), termination 100 mA;
  ADC enable 0x30=0x02, 0x31=0x08, TS_CTRL 0x0a->0, TS_H=0, BAT_DET=4.
- **Headset / wired remote / keys:** `/sys/class/switch/headset/state`,
  `/sys/devices/platform/earpods_adc/earpods_adc/earpods_adc_sw` and a
  named `/dev/input/event3` (`earpods_adc`) expose SADC headset/remote
  detection to the player; touch I2C raised to the stock 400 kHz.
- **Storage / power / OTA:** `/dev/mmcblk*` reports ENOENT and opens fail
  when no card is present; card removal unmounts FatFs and re-probe picks
  up a new card; `reboot(RB_POWER_OFF)` powers off via the AXP2101 and
  on-device firmware update writes the `ota:kernel2` selector on the
  `ota` partition through the SFC NAND driver, then reboots into stock
  Recovery; `system()` handles `bootmode.sh`, `reboot` and `poweroff`;
  stdio `dup2` redirection and 64 stdio slots support logging and
  FreeType's open font files; `/usr/resource/bt_name` added.
- Player heap/stack grew: heap `_end..0x83EF0000`, stack
  `0x83FF0000` (1 MiB, disjoint from the heap in 1.1.5). Archive is
  23,770,496 bytes (104 entries).

## 1.1.5 fixes — boot past the white screen (stage-1 rewind bug, CP1, fonts)

Hardware test of 1.1.4 showed a full bluish-white screen with the backlight
on.  The display register bring-up was working (stage-1 painted its white
splash), but the loader then hung before the player ever started:

- **Stage-1 clobbered the image size on rewind.**  It stored the
  `/usr/resource/.boot/player.gz` size in `end` via
  `hontoh_assetfs_lseek(fd, 0, SEEK_END, &end)`, then passed `&end` again to
  the `SEEK_SET` rewind.  The lseek hook writes the new offset (0) through
  its output pointer, so `end` became 0, the read loop read zero bytes, and
  `fail("not a gzip stream", 0)` parked forever after the white splash.
  1.1.5 keeps `image_size` in its own `off_t` and validates the rewind
  output.  A host simulation against the real `rootfs.img` now reads all
  5,556,446 bytes of `player.gz`, inflates 17,063,540 bytes with tinfl and
  matches `hontoh-player.bin` byte-for-byte.

- **Stage-1 → player panel handoff.**  Stage-1 records magic `HDM1` at
  `0x80FFFFF0` once the ST7789 panel/SLCD/backlight are live.  The player's
  `x1600_display_init()` adopts the live panel instead of resetting and
  re-initialising it, so the splash stays up until the first LVGL frame and
  a second PMIC/I2C bring-up cannot fail independently.  Stage-1 also paints
  a small top-left progress square (blue = archive mounted, green =
  `player.gz` read, yellow = inflated) and turns the whole screen red on any
  later `fail()`; white with no square means display init failed/stuck.
  The dead black-frame push in `x1600_display_init()` (it ran while
  `display_ready` was still 0) now actually executes for the cold-init path,
  and the player's `display_ensure()` only latches ready after success.

- **Hard-float CP1 context save/restore.**  The player is a hard-float
  MIPS32r2 image with preemptively scheduled tasks, but the trap frame only
  saved GPRs/HI/LO/CP0.  1.1.5 extends the frame from 160 to 304 bytes to
  save/restore all 32 32-bit FPRs and FCSR (`swc1`/`lwc1`, `cfc1`/`ctc1`)
  in `rtos/src/vector.S` and `struct port_frame`.  The QEMU P5600 selftest
  now includes a two-task FPU preemption test (14 passed, 0 failed).

- **FreeType streams fonts instead of copying them whole.**  The prebuilt
  `libfreetype.a` POSIX `FT_Stream_Open` falls back to
  `malloc(file_size)` + full read when `mmap` fails (it always fails on
  bare metal).  `fonts_init()` opens all UI/script/CJK faces at startup
  (~12.4 MB of fonts vs a 16 MB heap), which would OOM in `gui_init()`.
  1.1.5 links with `-Wl,--wrap=FT_New_Face` and adds
  `rtos/player/glue_freetype.c`, which calls `FT_Open_Face()` with a custom
  read-only `FT_Stream` over the VFS fd (assetfs or FatFs).  Font files are
  read on demand; the host check with all ten opened faces retained ~0.7 MB
  of FreeType heap instead of ~12 MB, and compressed assetfs fonts render
  glyphs through the wrapper.

- **Diagnostics/runtime fixes.**  `glue_stdio.c` now dispatches
  `fprintf`/`fputs`/`fputc` on `fopencookie` streams to the cookie write
  callback, so the player's timestamped `stdout`/`stderr` lines reach the
  UART instead of being dropped with `EBADF`; `printf.c` treats `%zu`/`%zd`
  as 32-bit (o32 `size_t`) instead of consuming a 64-bit vararg; the player
  heap now ends at `0x83EF0000` so the top 1 MiB stack
  (`0x83EF0000..0x83FF0000`) no longer overlaps the heap by 64 KiB.

- **PMIC/I2C correction carried in 1.1.5.**  AXP2101 REG64h CV selector
  5 = 4.40 V, precharge 100 mA (REG61h selector 4), ADC enable
  `0x30=0x02, 0x31=0x08`, `TS_CTRL` 0x0a clear, `TS_H=0`, `BAT_DET=4`;
  `hontoh_power_init()` retries the chip ID and treats optional
  charger/ADC settings as best-effort so the display rails are always
  configured.  The I2C master sets the controller's repeated-start bit on
  the first read command after a write segment (compas `I2C_DC_RESTART`,
  bit 10) and checks `TXABRT` early in both loops.  These match the
  compas/stock drivers; they are not the 1.1.3 private CV table.
