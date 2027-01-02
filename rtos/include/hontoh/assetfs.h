#ifndef HONTOH_ASSETFS_H
#define HONTOH_ASSETFS_H

/*
 * Hontoh RTOS - read-only asset archive filesystem (HONTOHAS1) over the
 * X1600 SFC SPI-NAND (see hontoh/nand.h and rtos/docs/ASSETS.md).
 *
 * The player's stock resources (/usr/resource/sonix fonts, languages,
 * themes, ...) are packed into a single "HONTOHAS1" image and flashed
 * into a NAND partition.  At init this module scans the flash for the
 * archive header, caches the (few-KiB) directory table in RAM and serves
 * the files read-only.  rtos/src/fs/vfs.c dispatches open/read/lseek/
 * fstat/stat/access/opendir/readdir/closedir for paths under the mount
 * prefix to this module before falling through to FatFs; when no archive
 * is present (or the path is not in it) every call falls back to the
 * card, so behaviour without NAND is byte-identical to before.
 *
 * FDs: asset files use the reserved range [HONTOH_ASSET_FD_BASE,
 * HONTOH_ASSET_FD_BASE + HONTOH_ASSET_MAX_FD), disjoint from the FatFs
 * fd table (0..63), the device layer (64..), IPC (4096..) and network
 * (8192..) descriptors.  The directory streams are private objects in
 * assetfs.c handed out as opaque DIR* (same pattern as the device layer).
 *
 * Concurrency: every entry point is called with the VFS mutex held
 * (hontoh_assetfs_init from hontoh_fs_init, all fd/dir entry points from
 * the VFS dispatch), so no internal locking is needed.  Never call any
 * of these from an interrupt handler.
 *
 * All functions follow the device-hook convention: return 1 when the
 * call was handled (result in the out parameter, -1/NULL with errno set
 * on error) and 0 when the path/fd/stream is not the archive's, so the
 * caller falls through.  init() returns 0/-1 POSIX-style.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reserved descriptor range (see rtos/docs/FS.md fd map). */
#define HONTOH_ASSET_FD_BASE	12288
#define HONTOH_ASSET_MAX_FD	64

/* Default base offset of the archive in NAND (bytes).  Verified from the
 * TempoTec V1 cloner partition table:
 *   uboot   0x0000000 .. 0x0080000
 *   kernel  0x0080000 .. 0x0580000
 *   rootfs  0x0580000 .. 0x3280000  (45 MiB)  <- main slot
 *   kernel2 0x3280000 .. 0x3780000
 *   rootfs2 0x3780000 .. 0x4f80000  (24 MiB)  <- A/B recovery slot
 *   ota     0x4f80000 .. 0x5000000
 * The OTA updater alternates rootfs/rootfs2, so init tries both bases
 * (and scans for factory-bad blocks), not the old generic 0x900000. */
#define HONTOH_ASSET_BASE_DEFAULT 0x00580000u
#define HONTOH_ASSET_BASE_ROOTFS2 0x03780000u

/*
 * Probe the NAND for the HONTOHAS1 archive and mount it.  Idempotent:
 * once mounted, later calls return 0 immediately.  Order tried:
 *   1. hontoh_assetfs_set_base() value (default HONTOH_ASSET_BASE_DEFAULT)
 *   2. block-aligned scan upward through the flash for a valid header
 *      (first 8 bytes == "HONTOHAS" and header CRC ok); factory-bad
 *      blocks are skipped.
 * Returns 0 when the archive is mounted, -1 with errno set (ENODEV when
 * the NAND driver is absent or reports no chip, ENOENT when no archive
 * was found, EIO/EINVAL for a damaged archive).  A failed init leaves
 * the VFS untouched (all calls fall through to FatFs).
 */
int hontoh_assetfs_init(void);

/* 1 when an archive is mounted, else 0. */
int hontoh_assetfs_is_mounted(void);

/*
 * Override the archive base offset (byte address in NAND) before init.
 * Pass 0 to restore the default.  Also unmounts a previously mounted
 * archive so the next init re-scans.
 */
void hontoh_assetfs_set_base(uint32_t byte_off);

/* Base offset actually used by the last successful init (0 if none). */
uint32_t hontoh_assetfs_get_base(void);

/*
 * Release everything (close-free the cached table).  Only useful for
 * tests; the VFS never unmounts.
 */
void hontoh_assetfs_shutdown(void);

/* ---- VFS dispatch hooks (called by rtos/src/fs/vfs.c) -------------------- */

/*
 * Try to open `path` (absolute or cwd-relative) from the archive.
 * Serves read-only requests (O_RDONLY without O_TRUNC/O_CREAT/O_APPEND)
 * for files that exist in the archive; anything else returns 0 so the
 * VFS falls through to FatFs.  On success *out_fd holds an fd in the
 * HONTOH_ASSET_FD_BASE range.
 */
int hontoh_assetfs_open(const char *path, int flags, int *out_fd);

/* fd-level hooks: return 0 when fd is outside the asset range. */
int  hontoh_assetfs_read(int fd, void *buf, size_t count, ssize_t *out);
int  hontoh_assetfs_lseek(int fd, off_t offset, int whence, off_t *out);
int  hontoh_assetfs_close(int fd, int *rc);
int  hontoh_assetfs_fstat(int fd, struct stat *st);
int  hontoh_assetfs_fsync(int fd, int *rc);

/* Path-level hooks: return 0 when the path is not served by the archive. */
int  hontoh_assetfs_stat(const char *path, struct stat *st);
int  hontoh_assetfs_access(const char *path, int amode);

/* Directory streams (opaque DIR* objects owned by assetfs.c). */
int  hontoh_assetfs_opendir(const char *path, void **out);
int  hontoh_assetfs_readdir(void *dir, struct dirent **out);
int  hontoh_assetfs_rewinddir(void *dir);
int  hontoh_assetfs_closedir(void *dir, int *rc);

#ifdef __cplusplus
}
#endif

#endif /* HONTOH_ASSETFS_H */
