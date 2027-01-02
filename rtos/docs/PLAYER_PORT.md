# Hontoh RTOS — bare-metal player build (sonix-player)

Status: **all sources cross-compile; the image links against a /tmp-only
stub object carrying the unresolved inventory (never committed), on the
dedicated `link.player.ld` script with per-task TLS wired into the port.**
Still unresolved: the real implementations behind the stub list below.
This document is the inventory of that link and the porting plan.

## What exists

```
rtos/player/Makefile          cross build of the player against the RTOS runtime
rtos/player/glue_*.c          bare-metal POSIX/libc glue (see below)
rtos/player/.gitignore        ignores rtos/build-player/
rtos/build-player/            932 objects (gitignored)
```

Build (`sonix-player` sources are compiled, never modified):

```
make -f rtos/player/Makefile all      # objects only (the link fails, on purpose)
make -f rtos/player/Makefile link     # shows the unresolved-symbol inventory
make -f rtos/player/Makefile count    # object counts
make -f rtos/player/Makefile OPT=-O0 DEBUG=1   # debug objects
```

Object counts: app 380 (`find src -name '*.c' -not -path 'src/system/decode/ec3/*'`),
EC3 24 (player Makefile list, `-DHAVE_AV_CONFIG_H -DUSE_FIXED=1`), LVGL 483,
kernel 4 (tron_kernel + tron_pthread + board + tempotec_v1), RTOS 39 (port,
platform/x1600, drivers, fs, FatFs ff/ffunicode, runtime, libc_min), glue 9,
plus startup.S/vector.S. Excluded on purpose: `rtos/src/main.c`, `selftest.c`,
`board_v1.c`, and **src/gb (C++/Gearboy) — not built in this pass**.

Flags: RTOS foundation flags (`-march=mips32r2 -mno-madd4 -mno-abicalls
-fno-pic -G0 -ffreestanding -nostdlib -O2 -ffunction-sections -fdata-sections
-fno-asynchronous-unwind-tables`) with the sysroot glibc headers used for
declarations only, `-I`-shadowing of `pthread.h` by the compat layer, forced
`tron_prec.h`/`tron_time.h`, `-DHONTOH_RTOS=1 -DHONTOH_NO_BOARD_DRIVERS=1
-DGB_CORE=1 -DLV_CONF_INCLUDE_SIMPLE=1`. `_FILE_OFFSET_BITS` is deliberately
NOT set: the VFS speaks 32-bit `off_t` (rtos/docs/FS.md). `-lgcc` is linked
(64-bit shift/divide and int↔float helpers; `printf.c` already carries
`__udivdi3`/`__umoddi3`); no libc/libm/libpthread/libdl/libasound.

## Link status

`make link` fails with **179 distinct unresolved symbols** at -O0 (the
audit's 196 predate the glue additions merged since; the subsystem split
below is unchanged in shape — glue_libm.c resolved the libm rows,
glue_alsa.c is in progress and will resolve the ALSA rows). At -O2 the
--gc-sections reachability differs and the list is 203 distinct symbols
when the in-progress glue_alsa.o is excluded from the link. The list is
complete — verified by linking a /tmp-only stub object defining exactly
those symbols (never committed; `make count` must show `rtos 39`, see the
note below):

- image then links clean on **`rtos/link.player.ld`** (added for the
  player): `ELF32 MIPS EXEC`, entry `0x81000000`; -O0 measures
  text 15.79 MB + data 0.06 MB + bss 14.52 MB ≈ **30.4 MB**, -O2
  **30.2 MB**. Region: `ram` 48 MiB (0x81000000..0x84000000) with a
  link-time `ASSERT(_heap_start < _heap_end)`. Current -O2 build:
  `_end`/`_heap_start` = 0x82EE88B0 → **~16.0 MiB** heap to
  `_heap_end` = 0x83EF0000; boot stack grows down from `_stack_top` =
  0x83FF0000 (1 MiB, `0x83EF0000..0x83FF0000`, disjoint from the heap).
- TLS is now fully wired: `.tdata`/`.tbss` are placed by the script with
  `_tls_start`/`_tls_filesz` (4 B) /`_tls_memsz` (0x2AD4 ≈ 10.8 KB at
  -O0), and `tron_port_x1600.c` allocates a heap block per task (copy
  .tdata, zero the rest), writes CP0 UserLocal = block + 0x7000 on every
  dispatcher switch-in, and enables HWREna bit 29 at init (UserLocal
  verified by a pattern round-trip; TLS disables itself on cores without
  the register — QEMU's Malta 24Kf/34Kf; use `-cpu P5600` there). The
  18 TLS-bearing objects (`.tbss`: `audio.o` pcm state, `http.o`,
  `sqlite3_impl.o`, stb flags, Rust OpenJOC `std` internals, …) all use
  `R_MIPS_TLS_TPREL_HI16/LO16` (local-exec), which resolves to
  `TP + (template_offset - 0x7000)` — verified in the linked image
  (`rdhwr` + `lbu -28664(TP)` for a template offset 8 variable).
- port scalability for the player: `PORT_MAX_TASKS` 16 → 128, and the
  64 KiB stack pool is gone — task stacks are heap-allocated per spawn
  (requested size, 16-aligned, min 1024 B) and freed on the deferred
  reclaim list together with the TLS block (a later trap/spawn frees
  them, never the exit path itself). Selftest covers stack exhaustion
  (E_NOMEM) and 260 spawn/exit cycles with 1 MB stacks (slot/stack reuse,
  no leak) — see ../docs/PORT.md for the TLS/QEMU details.
- Makefile note: `RTOS_OBJS` used to map the FatFs sources twice (the
  generic `$(RTOS)/%.c` patsubst also matched `third_party/*.c`), so
  `ff.o`/`ffunicode.o` were linked twice and ld aborted with "multiple
  definition" before reporting anything; fixed — `make count` shows
  `rtos 39` (duplicates would show 41).

## Unresolved symbols by subsystem

| subsystem | syms | refs | top sources (objects) |
|---|---|---|---|
| ALSA (`snd_*`: PCM/ctl/config/tlv) | 90 | 146 | audio.o(54), usbaudio.o(31), alsa-controls.o(24), badapple.o(11) |
| network (socket/inet/getaddrinfo/getifaddrs/poll/pipe/eventfd) | 33 | 124 | sonixlink.o, transferhttp.o, http.o, dlna.o |
| process/signal/platform (fork/exec*/waitpid/sigaction/ioctl/reboot/mount/sync/prctl…) | 46 | 107 | btlog.o, system.o, bluetooth.o, adb.o |
| libm transcendentals (cos/sin/sincos/acos/atan2/exp/log/log10/log2/pow/hypot ±f) | 16 | 41 | eq.o, stb_vorbis.o, theme.o, visualizer.o, **ec3 tx_int32.o (MDCT tables)**, OpenJOC |
| stdio/VFS residue (fdopendir/dirfd/rewinddir, mntent, termios) | 9 | 20 | usbexport.o, usb.o, tapepads.o |
| dlopen/_Unwind (backtrace, runtime-loaded libs) | 5 | 15 | sndfile.o, aacdec.o, networkshare.o, tls.o |
| gb_core_* (C++ Gearboy facade — skipped this pass) | 15 | 15 | gearboy.o |
| OpenJOC Rust std (`syscall`: futex/getrandom/backtrace) | 1 | 7 | libopenjoc_capi.a internals |
| other (`__xpg`-style residue) | — | 8 | listentogether.o, mdns.o, dbuslite.o |

FreeType/Opus/WavPack archives themselves linked (abicalls warning only);
their libc needs (memchr, bcmp, setjmp/longjmp, __uflow, qsort) are provided
by the glue.

## What the glue provides (all native, no Linux forwarding)

`rtos/player/glue_*.c` (10 files):

- **time** (`glue_time.c`): clocks/sleeps over `x1600_ost_now_us()` and
  `tk_sleep_us`/`tk_dly_tsk`; wall clock pinned to the `get_fattime()`
  epoch (2027-01-01 UTC) — no RTC; gmtime/mktime/strftime/strptime (UTC).
- **sched/env** (`glue_sched.c`): `sched_yield`→`tk_rot_rdq`; scheduler
  policy recorded, not enforced; `sysconf` answers real values;
  getpid/uid → the bare-metal truth.
- **ctype tables** (`glue_ctype.c`): `__ctype_b_loc`/`__ctype_tolower_loc`/
  `__ctype_toupper_loc` in the C locale (glibc-2.22 semantics for 0x80+).
- **stdio** (`glue_stdio.c`): `stdout`/`stderr`/`stdin` as reassignable
  FILE* (logging.c does reassign them) → UART console; fprintf/vfprintf/
  fputs/fputc/fgetc/fgets/getline/__getdelim/ungetc/putchar-family/\
  fopencookie/fmemopen/open_memstream/fdopen/fileno/setvbuf/rewind/
  fseeko(64)/ftello(64)/fopen64/freopen(64)/perror/strerror(+_r)/\
  _IO_putc/_IO_getc/__uflow.
- **scanf** (`glue_scanf.c`): sscanf/vsscanf/fscanf/vfscanf (+`__isoc99_*`)
  — real subset: %d %i %u %o %x %c %s %[ %n %% with width + h/l/ll/z.
- **stat/fs** (`glue_stat.c`): `__xstat`/`__lxstat`/`__fxstat`/`__fxstatat`
  + *64 translations + `*at` (AT_FDCWD only) + open64/lseek64/pread(64)/
  pwrite(64) (lseek-based, documented) + fstatvfs + mmap/mmap64 anonymous
  over the heap + mallinfo/mallopt/posix_memalign(≤8)/nftw + honest
  failures (symlink→EOPNOTSUPP, mremap→ENOSYS, chmod→no-op: FAT).
- **misc** (`glue_misc.c`): env table (starts empty), strlcpy/strsep/
  memmem/strcasestr/strchrnul/mempcpy/memchr/bcmp/strtok(_r), strtoll/
  strtoull/strtod/strtof/strtold (decimal+hex, not subnormal-exact),
  realpath (lexical+stat), rand/srand LCG, mkstemp, atexit (records,
  never runs — `exit()` parks the CPU), uname, basename/dirname,
  sigemptyset, fortify `__memcpy_chk` family, assert_fail.
- **math** (`glue_math.c`): the hardware ops only (sqrt/sqrtf via
  `sqrt.d/sqrt.s`, fabs, floor/ceil/trunc/round/lround/llround/lrint/
  nearbyint ±f, fmin/fmax/fmod, ldexp, cbrt). Transcendentals
  deliberately unresolved (see plan).
- **setjmp** (`glue_setjmp.c`): MIPS32r2 o32 `_setjmp`/`longjmp`/
  `__sigsetjmp` in the glibc jmp_buf layout.
- **FreeType stream** (`glue_freetype.c`): `--wrap=FT_New_Face` opens each
  font through `FT_Open_Face` with a streaming `FT_Stream` over the VFS fd,
  avoiding ftsystem.o's whole-file malloc fallback for the ~12.4 MB font
  set.  (Late-1.1.5 note: the runtime gap text below about console writes
  and cookie streams is superseded by 1.1.5: fds 0..2 go to the UART and
  cookie writes reach the stamp callback.)

**Documented runtime gaps in the glue** (not hidden): fd 1/2 raw writes are
refused by the VFS (console output via `write(1)`, the crash handler, and
the logging stamp cookie, lands nowhere until the VFS learns console fds);
fread/fwrite/fclose/fflush/fseek on cookie/memory/fdopen streams only work
through the glue-level calls (the core primitives in `rtos/src/fs/stdio_fat.c`
recognise only their file streams); `rewinddir` left unresolved (needs VFS
support); `pread` is lseek-based (not atomic); no subnormal-exact strtod.

## Foundation builds after these changes

- `make -C kernel test`: **pass** (tron_pthread.c guarded change only).
- `make -C rtos` + `make -C rtos check`: **pass**.
- `make -C rtos QEMU=1 PLATFORM_STUBS=1` (from clean): **pass**.
- `make -C rtos PLATFORM_STUBS=1` (non-QEMU): fails on
  `x1600_irq_dispatch` — pre-existing gap in the never-committed
  `platform_stubs.c` (the QEMU stub variant defines it), unrelated to
  this work.
- Note (pre-existing): the rtos Makefile's `build/.flags` stamp only
  invalidates objects when the *Makefile file* is newer, so switching
  build modes back-to-back without `make -C rtos clean` reuses stale
  objects. `make -C rtos clean` between modes is required.

## Prioritized porting plan

1. **Linker script + TLS** — **DONE**: `rtos/link.player.ld` (48 MiB,
   `.tdata`/`.tbss`, `_tls_*`, heap ASSERT), per-task UserLocal in the
   port dispatcher with heap-backed TLS blocks and stacks,
   `PORT_MAX_TASKS` 128. Remaining follow-up: the ~14 MB heap budget
   (≈54 default 256 KB pthread stacks + player buffers; LVGL/audio
   budgets to be verified when the real parts land).
2. **ALSA shim over the RTOS audio path** (146 refs, 90 syms): map the
   `snd_pcm_*`/`snd_ctl_*` surface onto rtos/src/drivers/audio.c (AIC +
   CS43198). This is the single biggest blocker for audible playback;
   audio.o/usbaudio.o/alsa-controls.o are the three files to satisfy.
3. **libm transcendentals** (41 refs): port newlib/picolibc
   sin/cos/sincos/atan2/exp/log/pow (+f). Needed by EC3's MDCT table
   builder and OpenJOC, not just effects — E-AC-3 decoding depends on it.
4. **Network** (124 refs): lwIP or equivalent + a driver; then decide per
   feature (streaming/Subsonic/Qobuz need TLS too — tls.o also wants
   dlopen). Suggest starting with a stub socket layer returning ENETDOWN
   so offline features boot.
5. **Process/signal/platform** (107 refs): mostly graceful-degrade today;
   wire `reboot`/`sync` to the watchdog/VFS when the platform layer gains
   them; replace ioctl-based input (touch_evdev.o, main.o) with the RTOS
   keys/cst8xx drivers.
6. **OpenJOC** (7 refs to Rust `syscall`): rebuild the archive with
   panic=abort/no-std std or drop the JOC feature (the player already
   builds without libopenjoc_capi.a).
7. **src/gb C++ pass** (15 refs): compile Gearboy + facade with the same
   flags via the cross g++ and re-inventory (libstdc++/libgcc questions).
8. **VFS extensions**: rewinddir, console fds 0/1/2, fcntl(F_GETFL),
   fdopendir/dirfd, f_utime.

## Update: full bare-metal player links (all agents merged)

`make -f rtos/player/Makefile all` now links the complete player with **zero
undefined symbols**: 16.99 MB text, 56 KB data, 15.33 MB bss; heap
`_heap_start=0x82de1200 .. _heap_end=0x83a00000` (~12.3 MB).  The earlier
"does not link yet" sections above are retained as the audit history; the
follow-up work landed:

- lwIP 2.2.1 TCP/IP stack with µITRON `sys_arch`, netif ops and POSIX sockets
  (`rtos/docs/NETWORK.md`).
- mbedTLS 3.6.8 LTS behind the OpenSSL-subset shim + embedded CA bundle
  (`rtos/docs/TLS.md`), replacing the dlopen'd libssl/libcrypto.
- SFC NAND read driver + HONTOHAS1 asset archive mounted at `/usr/resource`
  (`rtos/docs/ASSETS.md`), supplying fonts/languages/themes from NAND.
- Stage-1 loader + rootfs archive packaging (`rtos/docs/BOOT.md`,
  `rtos/loader/`, `rtos/scripts/mk_rtos_rootfs.sh`).
- Native IPC (pipe/eventfd/poll), virtual `/dev`/`/sys`/`/proc` + ioctls,
  `/dev/mem` physical mapping, double-page virtual framebuffer, RTC clock,
  TCU watchdog reset, two-page display flush, gzip uImage tooling.
- Gearboy C++ (40 sources) linked with the native minimal C++ runtime/STL.

Still hardware-dependent/partial: Wi-Fi/BT/USB controller drivers, Apple
Music GrandSlam fingerprint behaviour under mbedTLS, and on-device validation
of all X1600E peripheral drivers.  A hardware-less QEMU Malta foundation run
passes 14/14 selftests (including CP1 preemption).
