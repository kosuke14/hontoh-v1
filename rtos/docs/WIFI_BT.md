# Hontoh RTOS - Wi-Fi / Bluetooth bring-up (X1600E, TempoTec V1)

Status: **SDIO host + radio probe are implemented; the WLAN data path is
not.** The player image still builds and links unchanged; the new code
answers honestly (`hontoh_wifi_start()` -> `-95`/ENOSYS, netif `tx` -> -1,
`link` -> no carrier). **Nothing here has been verified against real
hardware yet** - every pin, register and chip behaviour below is taken
from the stock firmware dump and SDK sources, not from a V1 board.

```
rtos/include/hontoh/sdio.h        SDIO host API (MSC0)
rtos/src/platform/x1600/sdio.c    SDIO host driver (CMD5/3/7/52/53, CCCR/FBR/CIS)
rtos/include/hontoh/wifi.h        radio bring-up API (power, probe, fw hooks, netif skeleton)
rtos/src/drivers/wifi_probe.c     power sequencing + chip identification
rtos/scripts/mk_rtos_rootfs.sh    firmware packaging (opt-in RTOS_WIFI_FW=1)
```

## 1. Hardware map (stock-derived, hardware-unverified)

| Signal / block | X1600E resource | Notes |
|---|---|---|
| SDIO host controller | MSC0 @ 0x13450000 | SoC IRQ 0x25 (37); CLKGR0 bit 4 gate; CPM MSC0CDR @ 0x10000068 (mux + (div+1)*2, CE/busy handshake) |
| SDIO bus | PB12=CLK, PB13=CMD, PB14..PB17=DAT0..3 | stock dts "msc0-pin" 4bit_f0, func0, pull-up CMD/DAT; 4-bit, max 50 MHz |
| Card detect | none (soldered radio) | soc_msc.sh: `msc0_cd_method=manual` (non-removable on X1600E) |
| WLAN_REG_ON | PA19 | radio power enable, active high; 100 ms low pulse then high |
| WLAN_HOST_WAKE | PB24 | out-of-band Wi-Fi interrupt, input, active high (future OOB IRQ) |
| BT_REG_ON | PA18 | BT power enable, active high; 300 ms settle |
| HOST_WAKE_BT | PA12 | host output, held high while BT is powered |
| 32 kHz LPO | PC26 device function 0 (`clk32k_out_o`) | radio sleep clock; refcounted in stock soc_utils |
| BT UART | uart3 @ 0x10033000 (likely) | stock dts has uart3-pb func0 (PB4/PB5) mux; BCM BT runs HCI over a UART + patchram HCD; **the exact V1 BT UART wiring still needs schematic/`bt_init` confirmation** |
| TF/microSD slot | MSC1 @ 0x13460000 | served by `rtos/src/drivers/sd.c`; untouched by the SDIO work |

In-band SDIO card interrupt: the MSC raises IFLG bit 7 (IRQ_SDIO in the
stock driver) when the card asserts DAT1; the CCCR-level per-function
pending bits live at CCCR 0x05. Both are polled today; wiring MSC0 IRQ 37
through `hontoh/irq.h` and/or GPIO IRQ on PB24 is future work.

Stock references (extracted under `/tmp` during development; the facts are
duplicated in code comments):

- `stockv1/root/module_driver/soc_msc.sh` - msc0 4-bit 50 MHz manual detect
- `stockv1/root/module_driver/cywdhd.v1` - V1 BCM power/pin map
- `stockv1/root/module_driver/aic8800_bsp.v1` + `aic8800_fdrv.load` - AIC power-gate base
- `stockv1/root/module_driver/v1_wireless_select.sh` - SoC/vendor selection logic
- `compas-kernel/kit/modules/bcm_wlbt_power/bcm_wlbt_power.c` - power sequences, chipvendor tuple, rfkill behaviour
- `compas-kernel/kit/modules/soc_msc/soc_msc.c` - MSC register behaviour (IRQ_SDIO bit, CMD53 CRC retry, PIO semantics)
- `compas-kernel/kit/modules/soc_utils/soc_utils.c` - LPO on PC26
- SDK `kernel/kernel-4.4.94/drivers/mmc/core/sdio*` - protocol details
  (R5 payload bits, OCR function-count field, FBR offsets, EHS bits)
- SDK `drivers/net/wireless/bcmdhd_1_363_59_144/` - BCM WLAN driver porting source
- SDK `external/wifi-ble/wifi/wifi_bt_aic8800/` - AIC firmware set

## 2. What is implemented now

### SDIO host (`rtos/src/platform/x1600/sdio.c`, `include/hontoh/sdio.h`)

PIO driver for MSC0 only; it shares host management with the existing
`msc.c` (gate, PB12..PB17 pinmux, reset, MSC0CDR clock programming,
recovery) through that file's internal API and adds the SDIO protocol:

- `x1600_sdio_host_init/reset/release` - controller lifecycle (400 kHz
  identification clock; release drives the bus low while unpowered).
- `x1600_sdio_probe` - CMD0 (74 clocks) -> CMD5 OCR poll (1 s) -> CMD3
  RCA -> CMD7 select -> CCCR/FBR/CIS parse.  Fills
  `struct hontoh_sdio_card`: OCR (bit 27 memory-present, bits 30:28
  function count), RCA, CCCR/SDIO revision, common CIS MANFID
  vendor/device, module vendor tuple (0x81), per-function interface code,
  CIS pointer, vendor/device and max block size.
- `x1600_sdio_read_byte/write_byte/rw_byte` - CMD52 with R5 decode
  (kernel bit positions: 15 COM_CRC_ERROR, 14 ILLEGAL_COMMAND, 11 ERROR,
  9 FUNCTION_NUMBER, 8 OUT_OF_RANGE, data in [7:0]).
- `x1600_sdio_read/write` - CMD53, byte mode (1..512 B, any count) and
  block mode (multiple of the programmed function block size, up to 512
  blocks), incrementing or fixed register address.  Byte-granular wire
  lengths are handled exactly like the stock PIO path (final FIFO word
  zero-padded on writes, masked on reads; the controller sends exactly
  BLKLEN*NOB bytes).  The stock "CMD53 CRC error at 50 MHz - retry once"
  behaviour is reproduced.
- `x1600_sdio_fn_enable` (CCCR IOE + IOR wait, bit N = function N per the
  kernel core), `x1600_sdio_fn_blocksize` (FBR +0x10, two registers),
  `x1600_sdio_bus_width` (CCCR IF bits [1:0] + host 4-bit),
  `x1600_sdio_highspeed` (CCCR SPEED: SHS bit 0 = support, EHS bit 1 =
  enable; then 50 MHz).
- `x1600_sdio_dat1_assert/clear`, `x1600_sdio_irq_pending/enable`,
  `x1600_sdio_card_reset` (CCCR ABORT RES) - interrupt polling and
  recovery for the driver task that will run the WLAN bus.

All waits are bounded by `x1600_ost_now_us()` deadlines; every error path
runs the controller recovery (reset + clock restore) and returns a
negative code.  The MSC1/TF path is not touched.

### Radio bring-up (`rtos/src/drivers/wifi_probe.c`, `include/hontoh/wifi.h`)

- Power sequencing copied from `bcm_wlbt_power.c`/`cywdhd.v1`:
  `hontoh_wifi_power(1)` = LPO on + WL_REG_ON 100 ms low pulse + high;
  `hontoh_wifi_bt_power(1)` = LPO on + BT_REG_ON high + 300 ms;
  off paths mirror the stock (LPO release, BT_REG_ON low 100 ms).
- `hontoh_wifi_init()`: pins, power, MSC0 host init, bounded probe retry
  loop (2 s), identification, UART report line:
  `wifi: SDIO 02d0:a9a6 fn=2 cccr=3.0 vendor=81 BCM/43430A1`
  (name = family + detected SDIO device id; `hontoh_wifi_name()` never
  returns NULL and answers "none" before a successful probe).
- Classification: common CIS MANFID vendor `0x02D0` -> BCM
  (HONTOH_WIFI_KIND_BCM, module AP6212A vs AzureWave from the 0x81
  tuple), `0xC8A1`/`0x5449` -> AIC (HONTOH_WIFI_KIND_AIC) - the same
  vendor test `v1_wireless_select.sh` performs on the stock system.
- Firmware hooks: `hontoh_wifi_fw_info()` (+ `_nvram`/`_bt` for BCM)
  return path/size of the blobs the chip needs;
  `hontoh_wifi_fw_set_reader()` accepts a chunked reader that the fs
  layer will provide (assetfs can serve the files read-only already).
- `hontoh_wifi_netif()` returns a `hontoh_netif_ops` instance whose
  `tx` returns -1 and `link` returns 0 (no carrier) - honest until the
  WLAN driver exists.  `hontoh_wifi_netif_attach()` returns -95/ENOSYS
  so no fake interface can appear in lwIP/getifaddrs.
- `hontoh_wifi_start()` -> -95 (ENOSYS), `hontoh_wifi_stop()` powers the
  radio off and forgets the probe state.

Nobody calls this automatically yet (board_v1.c was left untouched):
integration code should call `hontoh_wifi_init()` after `tron_kernel_ready()`
like the other drivers.

## 3. BCM path (stock V1 radio)

Chip: BCM43430A1 (module AP6212A or AzureWave AW-NB372SM; the module
vendor byte 0x81/0x01 in the common CIS picks the nvram).

Stock flow (`cywdhd.v1` + `bcm_wlbt_power`): power pins -> MMC core
enumerates (jzmmc manual detect) -> `cywdhd.ko` claims the SDIO function,
downloads firmware + nvram through the dhd_sdio bus protocol and registers
`wlan0`.  Stock module params: `wlan_mmc_num=0`, `gpio_wlan_reg_on=PA19`,
`gpio_wlan_wake_host=PB24`, `gpio_bt_reg_on=PA18`, `gpio_host_wake_bt=PA12`.

Porting plan (sources: SDK `drivers/net/wireless/bcmdhd_1_363_59_144/`,
especially `dhd_sdio.c`, `bcmsdh_sdmmc.c`, `bcmsdstd_regs.h`):

1. **Firmware transport (dhd_sdio RAM download).**  After CCCR setup the
   host talks to the chip's Sonics backplane through function 1 register
   windows: write SBADDRLOW/MID/HIGH (0x1000A/0x1000B/0x1000C in fn1
   register space), request the ALP clock (`SBSDIO_FUNC1_CLKCTL`,
   `SBSDIO_ALP_AVAIL` request + poll), reset the WLAN core via the
   `AI_IOCTRL` window, upload the firmware image with CMD53 block writes
   into the RAM window, kick the core, wait for `SDIO_SHARED` /
   `DHD Inform` signature, then download the nvram text the same way.
2. **Bus data path.**  SDPCM framing over fn2 (or fn1 depending on chip
   core): 4-byte header control/data/event/glm frames, flow control
   (FC8/FWIL), `IOVAR` ioctls for scan/assoc/etc.  RX frames arrive via
   the DAT1/CCCR interrupt and are read with CMD53 into an rx buffer,
   Ethernet-converted and pushed through `hontoh_netif_rx()`.
3. **MAC address.**  From the nvram (`il0macaddr`/`macaddr=`); until the
   nvram is applied the netif keeps all-zero MAC (and therefore stays
   detached).
4. **WPA.**  The firmware does 802.11 but the supplicant (4-way
   handshake, PMK handling) is host-side in stock (wpa_supplicant).
   The player's `wifi.c` talks an iwpriv-style interface through
   `glue_platform`; the RTOS target replaces it with driver ioctls +
   a minimal WPA state machine (or WPA-less open networks first).

## 4. AIC path (X1600EN variant, not populated on V1)

Chip: AIC8800D40 (SDIO vendor 0xC8A1 or 0x5449).  Stock
`aic8800_bsp.v1`: `insmod aic8800_bsp.ko wlan_mmc_num=0
gpio_wlan_reg_on=PA19 gpio_wlan_wake_host=PB24
aic8800d40_rx_phase_val=0x80 early_power_off=1 fw_poll_us=500`, then
`aic8800_btlpm.ko`; the fdrv (function driver) is loaded on demand
(`aic8800_fdrv.load`).  `v1_wireless_select.sh` also holds the BCM-only
BT_REG_ON low while AIC radios are used.

Porting source: SDK `external/wifi-ble/wifi/wifi_bt_aic8800` (firmware
set below) plus the aic8800 bsp/fdrv module sources from the vendor tree.
The same SDIO host layer serves it; only the power-on nuance
(`early_power_off`, combo power gate under `/run/aic_combo_power_gate`)
and the firmware/protocol differ.

## 5. Firmware assets (stock dump -> HONTOHAS1)

Target layout inside the HONTOHAS1 rootfs archive (served by assetfs):

```
/usr/resource/firmware/wifi/bcm/   <- stock lib/firmware/wifi_bcm + bt_bcm
/usr/resource/firmware/wifi/aic/   <- stock lib/firmware/aic8800d40_sdio_fw
```

| File | Size (B) | Purpose |
|---|---|---|
| `bcm/cyw43438-7.46.58.35.bin` | 412 471 | BCM43438A1 WLAN firmware (primary) |
| `bcm/fw_bcm43438a1.bin` | 422 837 | same image, dhd-style name (fallback) |
| `bcm/nvram_ap6212a.txt` | 1 016 | nvram for the AP6212A module |
| `bcm/nvram_azw372.txt` | 962 | nvram for the AzureWave module |
| `bcm/BCM4343A1_001.002.009.*.hcd` (4) | 36 920 / 35 614 / 35 421 / 46 324 | BT patchram (UART HCI) |
| `aic/fmacfw_8800d80_u02.bin` | 337 488 | AIC8800D80 FMAC WLAN firmware |
| `aic/fmacfw_8800d80_u02_ipc.bin` | 341 200 | IPC variant |
| `aic/fmacfw_8800d80_h_u02*.bin` | 338 056 / 341 768 | host-capable variants |
| `aic/fmacfwbt_8800d80_u02.bin` | 329 588 | AIC BT firmware (+`_h` 330 092) |
| `aic/lmacfw_rf_8800d80_u02.bin` | 249 570 | RF/LMAC calibration firmware |
| `aic/fw_patch_8800d80_u02*.bin`, `fw_patch_table*` | 32 700 / 16 136 / 1 384 / 1 352 | FW patches |
| `aic/fw_adid_8800d80_u02.bin` | 1 708 | ADIE data |
| `aic/aic_userconfig_8800d80*.txt`, `aic_powerlimit*.txt` | ~14 KB | regulatory config |

Totals: BCM set 991 565 B (~0.95 MiB), AIC set 2 725 132 B (~2.6 MiB),
both ~3.6 MiB against the 24 MiB A/B rootfs archive slot that currently
carries a ~23.77 MB archived player+resource image (would exceed the slot).

`scripts/mk_rtos_rootfs.sh` stages them only with `RTOS_WIFI_FW=1`
(`RTOS_WIFI_FW_SRC` defaults to the stock dump path; warnings print when
the source tree is absent).  No firmware is embedded in the ELF - unlike
the 44 KB HBC3000 bitstream, these blobs are too large for image bss/data
and would blow the link-time budget.

## 6. What remains (honest TODO, in order)

1. **BCM firmware download + bus** (`rtos/src/drivers/wlan_bcm.c`,
   new): dhd_sdio RAM download, nvram download, SDPCM framing, flow
   control, event frames; `hontoh_netif_ops.tx` forwarding into SDPCM
   data frames and `hontoh_netif_rx()` from a driver task; MAC from
   nvram; attach `wl0` to lwIP + DHCP.
2. **Interrupt path**: MSC0 IRQ 37 via `hontoh/irq.h` (or CCCR polling
   thread first), then PB24 (WL_HOST_WAKE) GPIO IRQ for power savings.
3. **WPA**: 4-way handshake (mbedTLS is already linked; AES-CMAC/CCMP
   needed), scan/assoc ioctls, and the replacement for the player's
   `wifi.c` board interface (`glue_platform`).
4. **AIC8800D40 port**: fmacfw download + the aic8800D40 bus protocol
   (vendor fdrv sources), only reachable on X1600EN boards.
5. **Bluetooth**: confirm BT UART (uart3?), HCI/H4 + BCM patchram
   download from the `.hcd`, then the BlueZ/BlueALSA replacement (HCI
   socket -> A2DP/AVRCP stack) - this is the M5 work item; the power
   half (`hontoh_wifi_bt_power`) is already here.
6. **Hardware validation**: run `hontoh_wifi_init()` on a V1 via UART
   console; expected output `wifi: SDIO 02d0:a9a6 fn=2 cccr=3.0 ...`
   for a stock BCM module (or the AIC IDs on X1600EN).  Until then all
   of the above is compile-verified only.

## 7. Build notes

- `sdio.c` auto-globs into both `rtos/Makefile` (foundation) and
  `rtos/player/Makefile` (mipsel player) - no Makefile edits.
- `make -C rtos && make -C rtos check` and `make -f rtos/player/Makefile
  link` must stay green; the new files add no undefined symbols
  (freestanding, µITRON-only, no POSIX).
- The MSC0 controller is shared with `msc.c`'s slot-1 host API; the
  TF (MSC1) code path is unchanged.
