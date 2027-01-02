# Hontoh RTOS - native USB (X1600E DWC2 device mode)

Native USB gadget support for the TempoTec V1 (X1600E), replacing the
stock firmware's Linux configfs gadget stack
(`sonix-player/src/system/device/usb.c`, `usbexport.c`, the ADB gadget and
the `uac_sa` gadget) with a bare-metal DWC2 device controller driver and
class drivers.  No Linux, no configfs, no sysfs, no UDC abstraction.

## Files

| File | Role |
|---|---|
| `rtos/include/hontoh/usb.h` | Device/gadget API: lifecycle, endpoints, EP0 helpers, class vtable, event pump |
| `rtos/include/hontoh/usb_msc.h` | Mass-storage class API (backend contract, start/stop/status) |
| `rtos/src/platform/x1600/usb_dwc2.c` | DWC2 core driver (device mode, PIO) |
| `rtos/src/platform/x1600/usb_phy.c` | Ingenic "inno" UTMI PHY + CPM USB registers |
| `rtos/src/drivers/usb_msc.c` | USB Mass Storage BOT (SCSI transparent) gadget class |

## Controller facts (verified against the SDK and stock firmware)

- **Core**: Synopsys DWC2 at physical `0x13500000` (256 KiB window;
  kseg1 `0xB3500000`).  Stock dts `otg@0x13500000` compatible
  `ingenic,dwc2-hsotg` (kernel dwc2 with `params_ingenic_x2000_v12`) and
  `otg_new@0x13500000` compatible `ingenic,x1600-dwc2-hsotg`, both with
  `dr_mode = "otg"`.
- **IRQ**: INTC flat IRQ 1 (`interrupts = <1>` under the INTC node) -
  registered with `x1600_irq_register(1, ...)`.  Level IRQ: the handler
  must clear the device-side source (GINTSTS / GRXSTSP / DxEPINT) or the
  CPU re-traps; the RXFIFO drain has a per-interrupt budget and defers to
  the task by masking `GINTSTS.RXFLVL` when it overruns.
- **Clocks**: CPM `CLKGR0` bit 3 gates the OTG AHB clock
  (`gate_otg`, parent `div_ahb2`, set-to-disable - u-boot
  `arch-x1600/cpm.h CPM_CLKGR_OTG`, clk-x1600.c).  The PHY APB clock is
  CPM `OPCR` bit 23 (`gate_usbphy`, set-to-disable).
- **FIFOs** (stock dts `otg_new`, words of the 4 KiB-per-EP data FIFO
  windows at `0x1000 + ep*0x1000`):
  - `g-rx-fifo-size = 0x448` (1096 words, all OUT data)
  - `g-np-tx-fifo-size = 0x200` (512 words: EP0 IN + shared NP FIFO)
  - `g-tx-fifo-size = 0x10 0x10 0x10 0x80 0x100 0x100 0x200 0x300` ->
    dedicated TX FIFO slots 1..8 (64 B, 64 B, 64 B, 512 B, 1 KiB, 1 KiB,
    2 KiB, 3 KiB).  Total depth comes from `GHWCFG3` at runtime and goes
    into `GDFIFOCFG`.
  - `ep_open()` assigns an IN endpoint the smallest free slot that fits
    **two** maxpackets (falls back to one), mirroring the stock
    `dwc2_hsotg_ep_enable()` FIFO search - a 512-byte bulk IN EP lands on
    slot 5 (1 KiB).
- **Mode**: PIO/"slave" - the stock dts has **no `g-use-dma`**, so
  `g_using_dma` is false and OUT data flows through the RX FIFO
  (`GRXSTSP` entries: SETUPRX/SETUPDONE/OUTRX/OUTDONE).  This port does
  the same: no DMA descriptors, no bounce buffers, no cache maintenance,
  and every request buffer may be unaligned (word accesses are done via
  the same padded-word trick as the kernel's `ioread32_rep` paths).
- **PHY**: Ingenic "inno" UTMI PHY at `0x10078000` (byte registers;
  stock dts `otg_new_phy` compatible `ingenic,usbphy-x1600`, kernel
  `phy-ingenic-inno.c` `usb_phy_x1600_priv`).  Device mode init
  (`iphy_init()` for `CONFIG_USB_DWC2_PERIPHERAL`, plus u-boot's
  `otg_phy_init()` gate ordering):
  1. `OPCR` bit 23 cleared (PHY APB clock on)
  2. `USBPCR1` (0x48): clear DP/DM pull-downs (bits 29/28)
  3. `USBPCR` (0x3c): `USB_MODE` (bit 31) = 0 = device, IDPULLUP (29:28)
     = 0 (OTG)
  4. `USBPCR1.PORT_RST` (bit 21) = 1; `USBPCR.POR` (bit 22) = 1,
     11 us, POR = 0, 11 us; `OPCR.USB_SPENDN` (bit 7) = 1, 501 us;
     PORT_RST = 0, 1 us
  5. `USBPCR1`: DP/DM pull-downs back on (the stock x1600 driver does
     this for both device and host)
  6. PHY byte reg `0x64` bits 6:3 = 0x8 (squelch 125 mV)
  7. x1600 tuning table (verbatim `usb_phy_x1600_priv`, 7 entries):
     `0x11c[4:0]=0x1c` (45-ohm HS ODT), `0x30[2:0]=0x7` (always
     pre-emphasis), `0x40[5:3]=0x7` (Tx HS pre-emph strength),
     `0x10c[2:0]=0x5` + `0x10c[5:3]=0x5` (A/B session valid ref),
     `0x110[2:0]=0x5` + `0x110[5:3]=0x5` (vbus valid / session end ref)
  8. `USBRDT` (0x40): `IDDIG_EN|IDDIG_REG` (ID high = B-device,
     peripheral role - the same write the stock driver's
     `usb_vbus_connect()` makes)
- **VBUS/ID pins**: `DRV_VBUS` is GPC24 (dts
  `ingenic,drvvbus-gpio = <gpc 24 0 0>`; datasheet ball J12, Func0 =
  DRV_VBUS).  Device mode never drives VBUS (stock writes the GPIO
  low); `x1600_usb_phy_drvvbus()` exists for the future host mode.
  There is no ID GPIO in the dts - the USB0ID ball is an analog PHY pad,
  handled by USBRDT as above.
- **Speed**: `DCFG.DEVSPD_HS`; speed read back at ENUMDONE from
  `DSTS.ENUMSPD` (HS/FS/FS48).  Full-speed hosts get bulk/int endpoints
  clamped to 64 bytes at `ep_open()`.

## Core initialisation order (dwc2_hsotg_core_init_disconnected flow)

UTMI+ 16-bit select + TOUTCAL(7) + TRDTIM 9 (reset default, stock
behaviour) + no HNP/SRP + `FORCEDEVMODE` (device-only milestone) -> core
soft reset -> FIFO programming + flush -> `DCTL.SFTDISCON` ->
`DCFG = DEVSPD_HS|EPMISCNT(1)` -> clear GOTGINT/GINTSTS -> GINTMSK event
set -> GAHBCFG global-intr (+ empty-level bits as the stock dedicated-
FIFO PIO setup writes) -> DIEPMSK/DOEPMSK -> EP0 armed (`DOEPTSIZ0 =
SUPCNT(1)|PKTCNT(1)|XFERSIZE(8)`, `DOEPCTL0 = CNAK|EPENA|USBACTEP`) ->
clear global NAKs.  `hontoh_usb_connect()` drops SFTDISCON and enables
INTC IRQ 1.

## Threading model

- The ISR (EXL=1) only moves FIFO data between the core and request
  buffers, records completions in a static ring and flags the USB task
  (`tk_set_flg` is dispatch-safe from the trap context).  It never calls
  class callbacks, never allocates, never busy-waits beyond a register
  read, and never blocks.
- `hontoh_usb_poll()` is the task-side pump: request completions (class
  callbacks), EP0 setup processing (core standard requests + class
  setup), and bus-state events.  `hontoh_usb_init()` +
  `hontoh_usb_connect()` start a built-in "usb" task (priority 25, 8 KiB
  stack) that waits on the event flag (100 ms self-poll backstop) and
  calls `hontoh_usb_poll()`.  You may also drive USB from your own task
  by calling `hontoh_usb_poll()` there - the built-in task is harmless
  in that case.
- Task-side mutations of shared state hold IRQ 1 disabled for the
  duration (`x1600_irq_disable/enable(1)`).
- All register waits are bounded with `x1600_ost_now_us()` (core reset
  100 ms, FIFO flush 10 ms, etc.); there is no unbounded spin anywhere.

## EP0 control transfers

The core handles `SET_ADDRESS` (DCFG write), `GET_STATUS` (device /
endpoint), `SET/CLEAR_FEATURE` (ENDPOINT_HALT with data-toggle reset,
DEVICE_REMOTE_WAKEUP, TEST_MODE with the DCTL.TSTCTL apply deferred to
the end of the status stage).  Everything else goes to the class
`setup()` callback, which replies with:

- `hontoh_usb_control_reply(buf, len)` - clamped to the setup wLength,
  copied into a 256-byte static EP0 buffer (callers never need to keep
  the buffer alive; a length that is an exact multiple of 64 gets an
  automatic trailing ZLP)
- `hontoh_usb_control_accept()` - arms the EP0 OUT data stage; the class
  `control_out()` callback delivers the received bytes
- `hontoh_usb_control_stall()` / `hontoh_usb_control_status_zlp()`

A class that returns >= 0 without queueing the obvious reply is forgiven
(zero-length status IN is auto-queued; the OUT data stage is
auto-accepted); returning < 0 stalls EP0.

## Mass storage gadget (usb_msc.c)

- Identity: VID `0x32BB`, PID `0x0101`, iManufacturer "HiBy", iProduct
  "TempoTec V1" (stock player values, kept distinct from the UAC2 DAC
  identity 0x22E1:0xF008 so hosts do not reuse cached descriptors).
- One configuration, one interface (class 0x08, subclass 0x06 SCSI
  transparent, protocol 0x50 BOT), bulk EP1 IN + EP1 OUT, 512 bytes.
- BOT framing with full CBW validation (signature, LUN, flags, CB
  length), CSW with residue, `Get Max LUN` (0xFE) and `Bulk-Only Mass
  Storage Reset` (0xFF) class requests.
- SCSI: TEST UNIT READY, REQUEST SENSE (fixed format), INQUIRY, MODE
  SENSE(6)/(10) header, PREVENT/ALLOW MEDIUM REMOVAL, READ CAPACITY(10),
  READ(10), WRITE(10), SYNCHRONIZE CACHE(10), START STOP UNIT (eject
  flag exposed via `hontoh_usb_msc_ejected()`).
- READ/WRITE stream 16 KiB chunks; the completion refills from the
  backend and re-arms.  Backend errors raise MEDIUM ERROR sense, stall
  the data endpoint and report CSW FAIL with the correct residue once
  the host clears the halt (the f_mass_storage protocol).
- Backing storage: `struct hontoh_usb_msc_backend` (read/write 512-byte
  sectors + capacity).  The default backend exports TF slot 0 through
  `x1600_sd_read_blocks()`/`x1600_sd_write_blocks()` under its own
  µITRON mutex.  **The player must pause local SD users itself before
  `hontoh_usb_msc_start()`** (the stock firmware unmounts first,
  usbexport.c) - the driver-level locks prevent data races, not logical
  FAT corruption.  `hontoh_usb_msc_stop()` signals when users may
  resume; `hontoh_usb_msc_ejected()` reports a host eject.
- Status: `hontoh_usb_msc_active()` (configured by a host) and
  `hontoh_usb_msc_ejected()`.

## What remains (future milestones)

- **UAC2 gadget (USB DAC mode)** - next class on this core.  Skeleton
  plan: second class registered instead of MSC (one gadget, one class at
  a time - exactly how the stock `android0` gadget switches between
  storage and `uac_sa`); interrupt-IN EP for the feedback endpoint +
  isochronous OUT EP for streaming (the DWC2 endpoint allocator already
  reserves per-EP FIFOs; ISO needs `DXEPCTL_EPTYPE_ISO` + even/odd frame
  parity in `ep_open()`/`ep_start_req()`, which is not wired yet); the
  AIC/I2S playback graph feeds the OUT stream, the feedback EP reports
  the actual AIC rate.  Do not fake streaming before that exists.
- **ADB gadget** - functionfs-style class on the same core; needs the
  bulk pair + the ADB protocol state machine, plus a shell/transport
  policy decision (the stock ADB keeps the card mounted; a native port
  should keep the same guarantee).
- **USB host mode** (USB DAC probing, `usbhostprobe.c` equivalents):
  requires clearing `GUSBCFG.FORCEDEVMODE` + `USBPCR.USB_MODE` (host),
  the DRV_VBUS GPIO (GPC24) driving VBUS, the core HCD (channel-based)
  path, and `CONIDSTSCHNG` handling - the device-mode milestone
  deliberately hard-codes the B-device role.
- **Remote wakeup**: `GET_STATUS` reports 0; the PHY advertises
  `phy_remote_wakeup` support but `DCTL.RMTWKUPSIG` is not wired.
- **Stalled transfers**: a request that never completes because the host
  disappears mid-transfer (no reset, no VBUS event observed) stays queued
  until the next bus reset or `hontoh_usb_msc_stop()`.  Every recovery
  path a host can drive (BOT reset, clear-halt, unplug -> suspend/
  session-end) tears the state down; there is no watchdog timer on
  individual requests yet.
- **DMA**: PIO is SD/USB-speed-limited (~15-25 MB/s class with the CPU
  pushing FIFO words); if a future class needs more (UAC2 with many
  endpoints), the `g-use-dma` path (DIEPDMA/DOEPDMA + cache maintenance
  on the request buffers) is the next step, mirroring gadget-ddma.c.

## Integration plan for the player (HONTOH_RTOS)

| Stock component | Native replacement |
|---|---|
| `usb.c` watcher + storage gadget | `hontoh_usb_msc_start()/stop()/active()` on the same thread that currently arbitrates the controller (one gadget at a time: MSC, UAC2 or ADB) |
| `usbexport.c` (unmount + exclusive claim) | player pauses local SD users, calls `hontoh_fs_sync_all()`, then `hontoh_usb_msc_start()`; on `hontoh_usb_msc_ejected()` or `stop()`, remount |
| `usbdac.c` / `usbaudio.c` (UAC2 gadget) | future UAC2 class (see above); the controller handover logic maps 1:1 onto register/unregister + reconnect |
| `adb.c` (configfs gadget) | future ADB class (see above) |
| `usbhostprobe.c` / `usbhostmode.c` | future host-mode driver (see above) |

The VBUS/charger question ("is there a cable") stays where the stock
player put it: the charger/power_supply state (`/sys/class/power_supply/
*` on Linux; the AXP2101/PMIC driver under HONTOH) - NOT the USB
controller, which is soft-disconnected most of the time.
`hontoh_usb_vbus_present()` (GOTGCTL.BSESVLD) exists as a best-effort
extra signal only.
