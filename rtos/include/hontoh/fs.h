#ifndef HONTOH_FS_H
#define HONTOH_FS_H

/*
 * Hontoh RTOS - POSIX-like file system layer over ChaN FatFs R0.15.
 *
 * Architecture (see rtos/docs/FS.md):
 *
 *   ported player code (open/stat/opendir/... signatures from libc headers)
 *        |
 *   rtos/src/fs/vfs.c     path translation + fd table + one µITRON mutex
 *        |
 *   ChaN FatFs R0.15      (rtos/third_party/fatfs, FF_FS_REENTRANT 0)
 *        |
 *   rtos/src/fs/diskio.c  physical drive 0 -> X1600_SD_TF (hontoh/sd.h)
 *
 * Everything is backed by the SD card through the x1600_sd_* driver.  There
 * are no Linux syscalls and no Linux headers; only standard toolchain type
 * headers (<sys/stat.h>, <fcntl.h>, <dirent.h>, <unistd.h>, <sys/statvfs.h>)
 * are used so that ported player code links without adaptation.
 *
 * Mount / path mapping:
 *   /mnt/sd_0 and /sd     -> microSD FAT/exFAT volume root
 *   /usr/data, /data      -> writable data root on the card
 *                            (default /mnt/sd_0/.hontoh-data, created at
 *                            init; change with hontoh_fs_set_data_root())
 *   /usr/data/mnt/sd_0,
 *   /data/mnt/sd_0        -> microSD volume root (stock-firmware aliases)
 *   anything else under / -> microSD volume root
 * Relative paths resolve against the process cwd (initially "/").
 *
 * Read-only overlay: when the NAND asset archive (HONTOHAS1) is mounted
 * by hontoh_assetfs_init() - called from hontoh_fs_init() - paths under
 * its prefix (/usr/resource by default) are served from flash through
 * rtos/src/fs/assetfs.c before the mapping above applies; unknown paths
 * keep falling through to the card.  See hontoh/assetfs.h and
 * rtos/docs/ASSETS.md.  Asset file descriptors live in the reserved
 * range 12288..12351 (HONTOH_ASSET_FD_BASE), disjoint from every other
 * descriptor range.
 *
 * Concurrency: every call is serialised with a priority-inheritance µITRON
 * mutex (tk_cre_mtx/tk_loc_mtx/tk_unl_mtx), created by hontoh_fs_init().
 * Never call any of these functions from an interrupt handler, and never
 * disable interrupts across an SD transfer.
 *
 * Return conventions: POSIX style.  0/-bytes on success, -1 on error with
 * the global errno set (ENOENT, EACCES, EEXIST, EBADF, EINVAL, EISDIR,
 * ENOTDIR, EMFILE, ENOSPC, ...).  readdir() returns NULL at end of directory
 * with errno left at its entry value.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits ------------------------------------------------------------- */

#define HONTOH_FS_MAX_FD   64	/* open file descriptors (0/1/2 reserved)  */
#define HONTOH_FS_MAX_PATH 512	/* longest absolute path handled, incl NUL */
#define HONTOH_FS_MAX_NAME 256	/* longest single component (UTF-8, LFN)   */

/* ---- Mount points / well-known paths ------------------------------------ */

#define HONTOH_FS_MOUNT_SD      "/mnt/sd_0"	/* microSD volume root    */
#define HONTOH_FS_MOUNT_SD_ALT  "/sd"		/* alias for /mnt/sd_0    */
#define HONTOH_FS_DATA_DEFAULT  "/mnt/sd_0/.hontoh-data" /* data root     */
#define HONTOH_FS_DATA_ALIAS_1  "/usr/data"	/* stock internal data    */
#define HONTOH_FS_DATA_ALIAS_2  "/data"		/* stock symlink target   */

/* ---- Init / mount ------------------------------------------------------- */

/*
 * Bring up the file system: create the VFS mutex, initialise the microSD
 * through the SD driver and mount the first FAT/exFAT partition at the
 * logical drive "0:" (visible as /mnt/sd_0).  Then create the data root
 * directory (default /mnt/sd_0/.hontoh-data) if it does not exist.
 *
 * Returns 0 when the volume is mounted, negative when no card is present
 * or mount failed (-1).  Safe to call again; a later call re-probes the
 * card when the previous one failed.
 */
int hontoh_fs_init(void);

/*
 * Override the writable data root.  The argument is a VFS path on the card
 * (e.g. "/mnt/sd_0/hontoh"); the aliases "/usr/data" and "/data" map onto
 * it.  Pass NULL to restore the default.  Call before hontoh_fs_init() or
 * afterwards: the new root is created on demand at init/first use and the
 * previous directory is not removed.
 */
void hontoh_fs_set_data_root(const char *path);

/* 1 when a volume is currently mounted by hontoh_fs_init(), else 0. */
int hontoh_fs_is_mounted(void);

/* Tear the FatFs mount down and close every VFS file/directory handle.
 * Used when the card is removed or force-unmounted; the asset archive
 * stays mounted.  Safe when nothing is mounted. */
int hontoh_fs_unmount(void);

/*
 * Copy the currently active data root (VFS path) into buf.  Returns buf or
 * NULL when buf is too small.
 */
char *hontoh_fs_get_data_root(char *buf, size_t size);

/*
 * Flush every open file back to the card: the sync(2) equivalent.  FatFs
 * keeps no global write cache, so a per-file f_sync() covers everything
 * dirty.  Used by the player glue (sync(), reboot()).
 */
int hontoh_fs_sync_all(void);

/* ---- POSIX-like file API (implemented in rtos/src/fs/vfs.c) -------------- */

int      open(const char *path, int flags, ...);
int      creat(const char *path, mode_t mode);
int      close(int fd);
ssize_t  read(int fd, void *buf, size_t count);
ssize_t  write(int fd, const void *buf, size_t count);
off_t    lseek(int fd, off_t offset, int whence);
int      fsync(int fd);
int      ftruncate(int fd, off_t length);
int      fstat(int fd, struct stat *st);
int      stat(const char *path, struct stat *st);
int      statvfs(const char *path, struct statvfs *st);
int      unlink(const char *path);
int      rename(const char *oldpath, const char *newpath);
int      mkdir(const char *path, mode_t mode);
int      rmdir(const char *path);
int      access(const char *path, int amode);
char    *getcwd(char *buf, size_t size);
int      chdir(const char *path);

DIR             *opendir(const char *path);
struct dirent   *readdir(DIR *dir);
int              closedir(DIR *dir);

/* ---- Notes / current limitations ----------------------------------------- */

/*
 *  - FDs 0, 1 and 2 are permanently reserved (stdio); open() starts at 3
 *    and there is no stdin/stdout/stderr redirection yet.
 *  - opendir()/readdir() use a private 16-entry directory table and return
 *    pointers into it; DIR is treated as opaque by callers, as POSIX
 *    requires.  "." and ".." entries are not returned by readdir().
 *  - off_t/struct stat are the 32-bit toolchain types: file offsets and
 *    sizes are clamped at 2 GiB-1 even though exFAT volumes can be larger.
 *  - access() never reports X_OK failures (no exec permission concept);
 *    R_OK/W_OK pass when the object exists and the card is writable.
 *  - Timestamps are fixed (no RTC yet): files created now carry the
 *    2027-01-01 00:00:00 mtime from get_fattime() in diskio.c.
 *  - Mode bits on mkdir()/open()/creat() are accepted and ignored (FAT has
 *    no permissions); fchmod/chmod are not implemented.
 */

#ifdef __cplusplus
}
#endif

#endif /* HONTOH_FS_H */
