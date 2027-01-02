<p align="center">
  <img src="screenshots/readme-banner.svg" alt="Hontoh — lightweight µITRON firmware for TempoTec Variations V1" width="100%">
</p>

<p align="center">
  <a href="https://github.com/kosuke14/hontoh-v1/releases/latest"><img src="https://img.shields.io/github/v/release/kosuke14/hontoh-v1?include_prereleases&amp;style=for-the-badge&amp;label=release&amp;labelColor=11141d&amp;color=9a82db" alt="Latest Hontoh release"></a>
  <a href="https://github.com/kosuke14/hontoh-v1/commits/main"><img src="https://img.shields.io/github/last-commit/kosuke14/hontoh-v1?style=for-the-badge&amp;label=last%20commit&amp;labelColor=11141d&amp;color=d0bcff" alt="Last commit"></a>
  <a href="https://github.com/kosuke14/hontoh-v1/blob/main/LICENSE"><img src="https://img.shields.io/github/license/kosuke14/hontoh-v1?style=for-the-badge&amp;label=license&amp;labelColor=11141d&amp;color=8bd5ca" alt="License"></a>
  <a href="https://github.com/kosuke14/hontoh-v1/stargazers"><img src="https://img.shields.io/github/stars/kosuke14/hontoh-v1?style=for-the-badge&amp;label=stars&amp;labelColor=11141d&amp;color=f9c74f" alt="GitHub stars"></a>
  <a href="https://github.com/kosuke14/hontoh-v1/issues"><img src="https://img.shields.io/github/issues/kosuke14/hontoh-v1?style=for-the-badge&amp;label=issues&amp;labelColor=11141d&amp;color=ee99a0" alt="Open issues"></a>
  <img src="https://img.shields.io/badge/kernel-%C2%B5ITRON%204.0-6750a4?style=for-the-badge&amp;labelColor=11141d" alt="µITRON 4.0 kernel">
</p>

# Hontoh

**Hontoh** — from *RTOS → Real-time OS → 本当 (hontō, "the real thing")* — is a
community firmware for the **TempoTec Variations V1**. *Pure V1, be light.*
It brings the complete feature set of the SonixOS Apple Music fork onto a
compact **µITRON 4.0-based kernel**, with first-run migration from SonixOS and
stock firmware, and a Material 3 / Material You-inspired interface designed for
the V1's 240×320 touchscreen.

<p align="center">
  <a href="https://github.com/kosuke14/hontoh-v1/releases"><strong>Releases</strong></a> ·
  <a href="https://github.com/kosuke14/hontoh-v1/releases/tag/v1.1.2-hontoh"><strong>Download v1.upt</strong></a> ·
  <a href="docs/HONTOH_KERNEL.md"><strong>Kernel</strong></a> ·
  <a href="docs/UI_DESIGN.md"><strong>UI design</strong></a> ·
  <a href="https://github.com/kosuke14/hontoh-v1/issues"><strong>Issues</strong></a>
</p>

## Why Hontoh

- **Apple Music, natively.** Sign in with a normal Apple ID (2FA included), browse
  the catalog and your library, play full tracks with native C FairPlay on the
  device, stream Lossless ALAC up to 24-bit/192 kHz, and toggle Dolby Atmos
  (E-AC-3/JOC → Spatial Audio). Synced lyrics, LRCLIB fallback and **Keep on
  card** downloads are built in.
- **A real-time kernel.** The Hontoh kernel in [`kernel/`](kernel/) implements
  tasks, priority-inheriting mutexes, semaphores, event flags, mailboxes,
  memory pools, message buffers and timer handlers. All player workers run on
  it through a pthread compatibility runtime — no ad-hoc thread code.
- **A fresh, usable UI.** Material Symbols Rounded icons, Material You dynamic
  tonal palettes, tonal surfaces, rounded-rectangle shapes, tonal navigation
  indicators, chips, state layers, a translucent control centre, a softer ripple
  and emphasized page motion, adapted for 40–44 px touch targets on the small
  panel. The temporary Hontoh logo is the Lucide "scan-box" mark in flat bright magenta (#FF2BD6), used on the home header, boot screens, About screen and README banner. The default English UI face is Nova Square, with Noto Sans kept behind it for Cyrillic, Greek, CJK and symbols.
- **Performance controls.** Developer options includes an off-by-default CPU
  overclock for the primary XBurst1 core of the Ingenic X1600E's asymmetric
  dual-core SoC (XBurst1 + XBurst0 real-time/security core). The X1600E is
  rated at 1.0 GHz and the stock firmware's top operating point is 1.2 GHz,
  but the V1 ships running the XBurst1 core at 800 MHz; the overclock goes
  beyond the rating to 1.5 GHz (L2 cache 500 MHz, DDR and AHB at their stock
  clocks). The secondary XBurst0 core stays at its stock 240 MHz. Applied
  after a restart, with a boot guard that reverts to the stock clock if the
  overclocked start does not come up.
- **Bare-metal RTOS execution foundation (1.1).** The complete player now
  links and boots directly from a small stage-1 loader on U-Boot into a
  genuine bare-metal µITRON target: real MIPS context switching, per-task TLS,
  X1600E SFC/NAND asset archive, SD/FAT/exFAT, ST7789 display, CST8xx touch,
  keys, AHB/I2C/PMIC/fuel gauge, HBC3000 clock hub + dual CS43198 audio,
  ALSA-compatible audio bridge, lwIP TCP/IP, mbedTLS TLS, and a native
  minimal C++ runtime for Gearboy — with no Linux kernel or POSIX forwarding.
- **Your settings survive the move.** Hontoh imports settings from current
  SonixOS and from the stock TempoTec firmware automatically on first boot.
- **Everything from the SonixOS fork.** Local playback, Tidal, Qobuz, SoundCloud,
  Jellyfin, Subsonic, podcasts, radio, PEQ/EQ/MSEB, Tape Deck, Tag Manager,
  Vault, video, Bad Apple, games, stats, themes, icon sets, DLNA, Listen
  Together, OTA updates and more.
- **Landscape USB DAC mode.** Opening the DAC page keeps DAC mode on, switches
  to a landscape 320×240 display with a huge Google Sans Flex sample-rate
  readout, and puts filled-when-on **GAIN** and **L.LATENCY** tonal buttons in
  the lower half. Swipe back to exit.
- **Ready for more players.** Board descriptors live in `kernel/boards/`; a
  HiBy R1 profile is prepared for future ports.

## Target device

| Component | Specification |
|---|---|
| **Model** | TempoTec Variations V1 |
| **SoC** | Ingenic X1600E (asymmetric dual-core: XBurst1 main core MIPS32r2, o32, 1.0 GHz rated / 800 MHz stock firmware / off-by-default 1.5 GHz overclock; XBurst0 real-time core at 240 MHz, stock) |
| **Display** | 2.0″ QVGA TFT, 240×320 portrait, capacitive touch |
| **DAC** | Dual Cirrus Logic CS43131 (3.5 mm + 4.4 mm) |
| **Storage** | microSD (exFAT / FAT32) |
| **Wireless** | 2.4 GHz Wi-Fi, Bluetooth |
| **USB** | USB-C (USB DAC in/out) |
| **Firmware package** | `v1.upt` + `v1_md5.txt` |

## Installation

1. **Back up the official stock `v1.upt` and its `v1_md5.txt`.** Keep them
   somewhere safe for recovery.
2. Download `v1.upt` from the latest release and copy it to the **root of your
   microSD card**.
3. Open the V1's built-in **firmware updater** and run the update.
4. On first boot, Hontoh migrates compatible settings from SonixOS or the
   stock firmware into `/usr/data/hontoh/`. To return to stock, flash the
   original vendor `v1.upt` the same way.

> This is unofficial community firmware. Read the release notes before flashing
> and keep your stock files available.

## OTA updates

Open **Settings → System → Firmware update** to check for and install a newer
release over Wi-Fi. Hontoh also checks when Wi-Fi connects and periodically in
the background (configurable under **Update notifications**).

- Downloads `v1.upt` to the card root, verifies SHA-256, then starts the same
  recovery update as a manual update.
- **Prefer pre-releases** (Settings → System) includes pre-release builds in
  update checks and prefers them over the same stable version. It is off by
  default; enable it to follow Hontoh pre-releases.
- OTA uses the public GitHub Releases API of `kosuke14/hontoh-v1` (configured
  in `system-info.json`), so it works once the repository and releases are
  public.

## Build from source

Host requirements: Linux, `gcc`/`g++`, `make`, Python 3, `7z`,
`squashfs-tools`, and the MIPS toolchain under
`sonix-player/rockbox-toolchain/`.

```sh
# 1. Kernel + µITRON runtime self-tests (host)
make -C kernel test

# 2. Player target build (MIPS32r2, TempoTec V1 default)
make -C sonix-player target

# 3. Settings-migration and selected UI/host tests
make -C sonix-player/tests migration
make -C sonix-player/tests ampui
make -C sonix-player/tests ui

# 4. Package the bare-metal RTOS firmware (after the target build supplied
#    the toolchain and static audio/FreeType libraries)
make -f rtos/player/Makefile all
make -C rtos/loader all
rtos/scripts/mk_rtos_rootfs.sh
sonix-packer/pack_rtos_upt.sh sonix-packer/v1.upt
# outputs: v1.upt (stage-1 kernel slot + HONTOHAS1 rootfs archive), v1_md5.txt
```

The previous Linux-hosted packer (`sonix-packer/sonix_firmware_packer.sh`)
remains in the tree as the 1.0.11 reference build; 1.1 packs the bare-metal
RTOS image instead (see `rtos/docs/BOOT.md`).

`sonix-packer/` expects the stock `v1_original.upt` beside the script. To try
another board profile, build with `make -C sonix-player target BOARD=hiby_r1`.

## Development and contributing

Pull requests, bug reports and hardware test results are welcome.

- **Project layout**
  - `kernel/` — µITRON kernel core, native BSP port, pthread compatibility,
    board descriptors and kernel tests.
  - `sonix-player/` — player sources (LVGL UI, audio, networking, streaming,
    Apple Music/FairPlay), launcher and build system.
  - `sonix-packer/` — stock-image preparation, overlay and firmware packaging.
  - `docs/` — kernel, migration, UI, porting and feature guides.
- **Kernel work:** service calls live in `kernel/include/tron/tron.h`; the
  portable core is `kernel/src/tron_kernel.c`. Add a test under
  `kernel/tests/` for every new kernel object or port behavior.
- **Player work:** use the existing task/synchronisation API (pthread calls are
  mapped to µITRON by `kernel/compat/pthread.h`). Keep background work off the
  UI thread and use `gui_post()` to return to it.
- **UI work:** follow [docs/UI_DESIGN.md](docs/UI_DESIGN.md) and the Material 3
  guidelines (https://m3.material.io/). Use the shared styles and tokens in
  `src/gui/shell/theme.h` / `md3.h`; avoid hard-coded panel dimensions and use
  `board_profile.c` helpers. Keep touch targets at least 40–44 px on the V1.
- **Porting:** copy `kernel/boards/tempotec_v1.c`, add your board descriptor,
  and map `BOARD=` in `sonix-player/Makefile` — see
  [docs/PORTING.md](docs/PORTING.md).
- **Before sending a PR:** run `make -C kernel test`, build the target, and run
  the relevant tests under `sonix-player/tests/`. Include logs and the exact
  model/firmware build in bug reports (never attach streaming credentials).

## Documentation

- [Hontoh kernel](docs/HONTOH_KERNEL.md) — µITRON profile and how the player runs on it
- [Settings migration](docs/MIGRATION.md) — SonixOS and stock TempoTec import
- [UI design](docs/UI_DESIGN.md) — Material 3 / Android 17-inspired design system
- [Porting](docs/PORTING.md) — board descriptors and HiBy R1 preparation
- [Apple Music](docs/apple-music.md) — native playback, FairPlay, quality, lyrics and downloads
- [Collecting logs](docs/collecting-logs.md) — bug-report diagnostics
- [Custom themes](docs/custom-themes.md), [Icon sets](docs/icon-sets.md)
- [FEATURES.md](FEATURES.md) — complete feature reference

## Credits and license

Hontoh builds on the original **[Sonix Player](https://github.com/Jepl4r/sonix-player)**
by Jepl4r (Tartarus) and the TempoTec V1 community fork by mr-f0xx, including
its native Apple Music implementation. Hontoh adds the µITRON kernel port,
settings migration, Material 3 UI refresh and board abstraction in this
repository.

Licensed under **GPL-3.0** — see [LICENSE](LICENSE). Third-party components
retain their own licenses.
