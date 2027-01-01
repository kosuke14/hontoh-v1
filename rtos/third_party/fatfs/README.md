# FatFs R0.15 (upstream copy) - Hontoh RTOS

This directory contains an unmodified copy of ChaN's FatFs R0.15 generic
FAT/exFAT filesystem module, plus the Hontoh configuration and glue code.

License: FatFs is open source under the FatFs license (see `LICENSE.txt`);
source: http://elm-chan.org/fsw/ff/00index_e.html

## Files

| File          | Origin                  | Notes                                   |
|---------------|-------------------------|-----------------------------------------|
| `ff.c`        | upstream R0.15, pristine| FAT12/16/32 + exFAT core                |
| `ff.h`        | upstream R0.15, pristine| API and object definitions              |
| `ffconf.h`    | Hontoh                  | configuration (see table below)         |
| `ffunicode.c` | upstream R0.15, pristine| Unicode conversion tables (CP437, LFN)  |
| `diskio.h`    | upstream R0.15, pristine| low-level disk interface definition     |
| `ffsystem.c`  | upstream R0.15, pristine| **reference only, not compiled**        |
| `LICENSE.txt` | upstream                |                                         |

## Hontoh configuration (ffconf.h)

read/write, LFN heap mode (FF_USE_LFN 3) with UTF-8 API strings
(FF_LFN_UNICODE 2), exFAT + 64-bit LBA, CP437, two volumes, no mkfs, no
FatFs-internal locking (FF_FS_REENTRANT 0 - the VFS in `rtos/src/fs/vfs.c`
serialises everything with a priority-inheritance mutex).

## Build notes

- `ffsystem.c` is the upstream *sample* of the OS-dependent functions.  The
  Hontoh image implements `ff_memalloc()`/`ff_memfree()` (heap) and
  `get_fattime()` (fixed timestamp, no RTC yet) directly in
  `rtos/src/fs/diskio.c`, so `ffsystem.c` must **not** be added to the build
  (duplicate symbols).  It is kept here only for upstream parity/reference.
- `diskio.c` is *not* in this directory: the Hontoh implementation lives at
  `rtos/src/fs/diskio.c` where it maps physical drive 0 to the X1600 SD TF
  slot through the `rtos/include/hontoh/sd.h` driver API.

## Upstream-facing changes

None.  Only `ffconf.h` was configured; `ff.c`, `ff.h`, `ffunicode.c`,
`diskio.h` and `ffsystem.c` are byte-identical to the R0.15 distribution
(Nov 6/11 2022).
