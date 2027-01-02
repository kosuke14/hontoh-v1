# Hontoh RTOS architecture (X1600E bare-metal migration)

## Goal

Run the complete Hontoh player and all of its hardware features on a
µITRON 4.0-compliant RTOS directly on the Ingenic X1600E, with **no Linux
kernel, no Linux syscalls, no glibc/pthread/libdl/libasound, and no POSIX
calls implemented by forwarding to Linux**. The existing Linux firmware
(`sonix-player/`, `sonix-packer/`) remains the reference and shipped target
until the bare-metal target is validated on hardware.

## Non-negotiable rules for the RTOS target

- `rtos/` sources must not include Linux headers or call POSIX/Linux symbols
  (`pthread_*`, `open/read/write/ioctl`, `mmap`, `socket`, `fopen`, `printf`,
  `malloc` from glibc, etc.).
- Every concurrency primitive is a µITRON service call (`tk_cre_tsk`,
  `tk_wai_sem`, `tk_loc_mtx`, ...). The application compatibility layer only
  maps its API onto µITRON objects; it does not delegate to another OS.
- Every driver talks to X1600E MMIO/DMA/IRQ directly using the platform
  contract in `rtos/include/hontoh/platform.h` or subsystem headers.
- No dynamic Linux kernel modules (`*.ko`), no BlueZ/BlueALSA/D-Bus/wpa
  daemons, no `/dev`, `/sys` or `/proc` filesystem dependencies.

## Layers

| Layer | Location | Responsibility |
|---|---|---|
| Boot | U-Boot SPL/U-Boot (stock) -> legacy uImage | Loads Hontoh RTOS image at `0x80F00000` |
| Startup/trap | `rtos/src/startup.S`, `rtos/src/vector.S` | BSS/stack, EBase vector, full-register context save/restore, `eret` |
| K μITRON core | `kernel/src/tron_kernel.c` | Tasks, priority scheduling, semaphores, event flags, mailboxes, PI mutexes, pools, time |
| BSP port | `rtos/src/port/tron_port_x1600.c` | Interrupt-masked critical sections, real MIPS context switch, tick/timeouts, scheduler |
| Platform HAL | `rtos/src/platform/x1600/` | CPM clocks/gates, UART, OST timer, GPIO, INTC, I2C, SPI, PWM, SD/MMC, LCD, audio AIC/CS43131, PMIC/charger, keys, ADC |
| RTOS runtime | future `rtos/lib/` | Freestanding C runtime, heap, printf/string, VFS, FAT/exFAT, block cache, TCP/IP, TLS, time/RTC, random |
| Service layer | future `rtos/services/` | Wi-Fi (AIC8800 over SDIO), Bluetooth (HCI/A2DP/AVRCP), USB (gadget/DAC/host), OTA/recovery, config store |
| Player runtime | recompiled `sonix-player/src` | Same UI/feature sources, compiled against RTOS runtime; `kernel/compat` pthread API mapped to µITRON; Linux-only calls replaced by HAL/runtime equivalents |

## Porting order and gates

1. **M0 — Kernel + console (current):** bare-metal ELF/BIN, UART output, OST
   tick, real context switching, preemption, selftests.
2. **M1 — Storage + display + input:** SD/MMC block driver, FAT/exFAT VFS,
   ST7789 8080 LCD, backlight/PWM, touch CST8xx on I2C, key ADC, AXP2101/CW2015
   power/battery.
3. **M2 — Audio:** CS43131 I2C control, AIC/I2S/DMA playback, ALSA-replacement
   audio graph, DSD/DoP paths, volume/EQ pipeline.
4. **M3 — Networking:** AIC8800 SDIO Wi-Fi (firmware + host driver port),
   lwIP or equivalent TCP/IP, mbedTLS/wolfSSL, HTTP/HLS, DNS/DHCP, SNTP.
5. **M4 — Local feature parity:** decoders (ALAC/AAC/FLAC/Opus/Vorbis/WavPack/
   APE/MP3/DSD/WAV), tag/library DB, covers/lyrics, playlists, EQ/PEQ/MSEB,
   Tape Deck, games, Vault, video/Bad Apple, Tag Manager, eBooks, podcasts,
   radio, DLNA/AirPlay/Listen Together, USB DAC/host, OTA/recovery.
6. **M5 — Streaming feature parity:** Apple Music native FairPlay/OpenJOC,
   Tidal, Qobuz, SoundCloud, YouTube Music, Jellyfin, Subsonic; replace
   BlueZ/BlueALSA/D-Bus with native BT stack; remove all Linux/POSIX symbols
   from the final binary.
7. **M6 — Hardware validation and packaging:** boot/kernel chunk replacement in
   the recovery updater, OTA, crash/watchdog recovery, battery/power tests,
   performance and RAM qualification.

## Boot and memory map

- Stock U-Boot loads a legacy uImage at `0x80F00000` in kseg0 and jumps there.
  `rtos/link.x1600.ld` keeps entry `0x80F00000`.
- RAM: 64 MB (`0x80000000..0x84000000` kseg0). Initial RTOS stack top:
  `0x83EF0000` (1 MiB stack above, to `0x83FF0000`).
- MMIO: uncached kseg1 (`0xAD000000 | phys`): e.g. UART0 `0xB0030000`, CPM
  `0xB0000000`, OST `0xB2000000`, INTC `0xB0001000`, GPIO `0xB0010000`.
- Exception vector: CP0 EBase set to a 4 KB-aligned `.vector` section in the
  image; general/interrupt vector at +0x180 (IV=0). OST interrupt is CPU IP4
  (Cause/Status bit 12).
- No CP0 Count on X1600 (`cpu_has_counter=0`): all time comes from OST timer 2
  (free-running 64-bit microsecond clock) and OST timer 1 (periodic tick).

## Verification without hardware

- `make -C rtos` builds with the MIPS32r2 cross toolchain and produces ELF +
  raw BIN.
- `make -C rtos check` rejects dynamic sections/libs, wrong entry point, and
  undefined Linux/POSIX symbols.
- `rtos/tools/mkuimage.py` produces a stock-compatible legacy uImage and
  verifies CRCs/load/entry.
- Existing host kernel/UI tests remain the regression baseline for the
  portable kernel and player code. Hardware validation requires the V1 over
  UART console and SD-card recovery.
