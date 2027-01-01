# Hontoh RTOS - File system (FatFs + POSIX-like VFS)

Layered architecture, all backed by the microSD card; no Linux syscalls and
no Linux headers anywhere.

```
ported player code  (open/stat/opendir/... signatures via libc headers)
        |
rtos/src/fs/vfs.c         POSIX-like VFS: path mapping, fd/dir tables,
        |                 errno, one recursive priority-inheritance mutex
        |
rtos/third_party/fatfs    ChaN FatFs R0.15 (FAT12/16/32 + exFAT, LFN UTF-8)
        |
rtos/src/fs/diskio.c      FatFs disk interface + ff_memalloc/ff_memfree/
        |                 get_fattime glue; drive 0 -> X1600_SD_TF
        |
rtos/src/platform/x1600   x1600_sd_* (hontoh/sd.h) + freestanding heap
```

Optional stdio subset (`rtos/src/fs/stdio_fat.c`): unbuffered
`fopen/fclose/fread/fwrite/fseek/ftell/feof/ferror/fflush/clearerr/remove`
on top of the VFS; `rename`/`stat` are provided by vfs.c.

## Mount and volumes

`hontoh_fs_init()`:

1. creates the VFS mutex (lazily; recursive, priority inheritance via
   `tk_cre_mtx/tk_loc_mtx/tk_unl_mtx`),
2. mounts the first FAT/exFAT partition of the microSD (`X1600_SD_TF`) as
   FatFs logical drive `"0:"` - returns 0 on success, negative when the card
   is absent or has no FAT volume,
3. creates the data root directory (below) if missing.

Physical drive 1 (`X1600_SD_WIFI`) is reserved for a future SDIO block
device; diskio reports `STA_NOINIT`, so it never mounts. `FF_VOLUMES 2`,
`FF_MULTI_PARTITION 0`, sectors are 512 bytes, `FF_LBA64 1` (64-bit sector
arithmetic; the 32-bit SD driver API caps usable addresses at 4 GiB-1 and
`GET_SECTOR_COUNT` reports `uint32_t` blocks, i.e. 2 TiB max).

## Path mapping

Paths are normalized first (duplicate slashes collapsed, `.` dropped, `..`
resolved lexically; relative paths resolve against the process cwd, which
starts at `/`).  Then the longest matching prefix wins:

| VFS path                  | Maps to                                  |
|---------------------------|------------------------------------------|
| `/mnt/sd_0`, `/sd`        | card volume root (`0:/`)                 |
| `/usr/data/mnt/sd_0`, `/data/mnt/sd_0` | card volume root (stock aliases) |
| `/usr/data`, `/data`      | data root on the card                    |
| anything else under `/`   | card volume root (full path on the card) |

The data root defaults to `/mnt/sd_0/.hontoh-data` (created at init) and can
be changed with `hontoh_fs_set_data_root("/mnt/sd_0/mydata")` - the argument
is itself a VFS path and is re-mapped, so e.g. `/usr/data/config.ini` ends
up at `0:/.hontoh-data/config.ini` on the card.

`chdir()`/`getcwd()` work on the VFS namespace; the process cwd is a single
static path (the RTOS has one player task using these APIs).

## Concurrency

Every VFS call takes the recursive PI mutex; FatFs is compiled with
`FF_FS_REENTRANT 0` (the VFS lock covers it) and `FF_FS_LOCK 0`.  Only one
task ever performs SD I/O; interrupts are never disabled across transfers
and no VFS call may be made from an ISR.  Holding the lock across SD I/O is
intentional: FatFs metadata updates must not interleave.

## Configuration highlights (rtos/third_party/fatfs/ffconf.h)

read/write; LFN with heap working buffer (`FF_USE_LFN 3`, UTF-8 API via
`FF_LFN_UNICODE 2`, CP437 for legacy SFN); exFAT + 64-bit LBA; no mkfs; no
RTC - `get_fattime()` in diskio.c returns a fixed 2027-01-01 00:00:00; no
FatFs-internal locking (VFS provides it).

## API coverage

`fs.h` declares: `hontoh_fs_init`, `hontoh_fs_set_data_root`,
`hontoh_fs_is_mounted`, `hontoh_fs_get_data_root` plus
`open/creat/close/read/write/lseek/fsync/ftruncate/fstat/stat/statvfs/
unlink/rename/mkdir/rmdir/access/getcwd/chdir/opendir/readdir/closedir`
(all implemented in vfs.c) and the stdio subset above (stdio_fat.c).

## Limits / known deviations

- FDs 0-2 are reserved (no stdio redirection yet); 64 fds and 16 directory
  streams total.  `readdir()` does not synthesize `.` / `..`.
- `off_t`/`struct stat`/`struct statvfs` are the toolchain's 32-bit types:
  sizes/offsets saturate at 2 GiB-1 (exFAT volumes themselves can be
  larger); `statvfs` block counts saturate at 2^32-1.
- Permissions are emulated: files are 0777 (0555 when the FAT R/O attribute
  is set), directories 0777; `mkdir`/`open` mode arguments are ignored and
  there is no chmod/chown/umask.  `access(X_OK)` succeeds when F_OK does.
- FAT semantics: no atomic rename-replace (target must not exist), a
  directory can be removed only when empty (ENOTEMPTY), deleting/renaming
  an open file is not blocked (FF_FS_LOCK 0) - avoid it.
- Opening the same file twice for writing bypasses FatFs' share control and
  can corrupt cached sectors; the player must avoid it.
- The first `statvfs`/`f_getfree` after mount scans the whole allocation
  table (can take seconds on large cards).
- Timestamps are fixed (no RTC yet); mtimes of files written now are
  2027-01-01.
- The first `hontoh_fs_init()` failure mode is "no card": the player should
  retry later (init is idempotent and re-probes).
- Streams in stdio_fat.c are unbuffered (no `setvbuf`/line buffering, no
  `fgets`/`fprintf` yet - add in a later phase if ported code needs them).
