/*
 * Hontoh RTOS - POSIX-like VFS over ChaN FatFs R0.15.
 *
 * Implements the standard POSIX file names (open/read/stat/opendir/...)
 * declared in rtos/include/hontoh/fs.h on top of FatFs.  Everything is
 * backed by the microSD card through rtos/src/fs/diskio.c; there are no
 * Linux syscalls and no Linux headers here - only toolchain type headers
 * (the same ones ported player code includes) and the freestanding runtime.
 *
 * Design:
 *  - One static fd table (files, incl. the 512-byte FatFs FIL each) and one
 *    static directory table (opaque DIR* handles, POSIX style).
 *  - All entry points take a priority-inheritance µITRON mutex (recursive,
 *    created lazily by hontoh_fs_init) so FatFs never runs re-entrantly
 *    (FF_FS_REENTRANT 0) and only one task ever talks to the SD slot.
 *  - Path translation: relative paths resolve against a process-wide cwd,
 *    then duplicate slashes / "." / ".." are normalized, then the well-known
 *    prefixes (/mnt/sd_0, /sd, /usr/data, /data, ...) are mapped onto the
 *    FatFs volume path ("0:/...").  See rtos/docs/FS.md.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>

#include "tron/tron.h"
#include "hontoh/fs.h"
#include "hontoh/assetfs.h"

/* Freestanding runtime heap (rtos/src/runtime/heap.c), declared locally as
 * in rtos/src/runtime/stdlib2.c - <stdlib.h> is not included on purpose. */
extern void *malloc(size_t size);
extern void free(void *ptr);

/* FatFs DIR collides with <dirent.h>'s opaque DIR typedef; rename it for
 * this translation unit only. */
#define DIR FF_DIR
#include "ff.h"
#undef DIR

/* Linux-compatible upper bound for a single read()/write() count. */
#define VFS_IO_MAX 0x7ffff000u

/* ---- Device layer hooks (rtos/player/glue_dev.c) ------------------------- */

/*
 * Special paths (/dev, /sys and /proc trees, plus the console descriptors
 * 0..2) must never fall through to FatFs.  The player build provides the
 * device layer in rtos/player/glue_dev.c; the foundation build (which has
 * no glue) leaves these hooks unset and every dispatch below is skipped.
 *
 * Contract: each hook returns 1 when it handled the call (result in the out
 * parameter, -1 with errno set on error) and 0 when the path or fd is not
 * one of its devices, so the VFS falls through to the FatFs code paths.
 * Device fds live at [VFS_DEV_FD_BASE, ...) and 0..2 is the UART console.
 */
#define VFS_DEV_FD_BASE 64

extern int hontoh_dev_open(const char *path, int flags, int mode, int *out_fd)
	__attribute__((weak));
extern int hontoh_dev_close(int fd, int *rc) __attribute__((weak));
extern int hontoh_dev_read(int fd, void *buf, size_t count, ssize_t *out)
	__attribute__((weak));
extern int hontoh_dev_write(int fd, const void *buf, size_t count, ssize_t *out)
	__attribute__((weak));
extern int hontoh_dev_lseek(int fd, off_t offset, int whence, off_t *out)
	__attribute__((weak));
extern int hontoh_dev_fsync(int fd, int *rc) __attribute__((weak));
extern int hontoh_dev_fstat(int fd, struct stat *st) __attribute__((weak));
extern int hontoh_dev_stat(const char *path, struct stat *st) __attribute__((weak));
extern int hontoh_dev_access(const char *path, int amode)
	__attribute__((weak));
extern int hontoh_dev_opendir(const char *path, void **out) __attribute__((weak));
extern int hontoh_dev_readdir(void *dir, struct dirent **out) __attribute__((weak));
extern int hontoh_dev_closedir(void *dir, int *rc) __attribute__((weak));
extern int hontoh_dev_rewinddir(void *dir) __attribute__((weak));
extern int hontoh_dev_dirfd(void *dir, int *out) __attribute__((weak));
extern int hontoh_dev_fdopendir(int fd, void **out) __attribute__((weak));

/*
 * Asset archive layer (rtos/src/fs/assetfs.c): read-only files under the
 * HONTOHAS1 NAND archive prefix (/usr/resource by default).  Same hook
 * convention as the device layer, plus fd-level hooks for the reserved
 * descriptor range [HONTOH_ASSET_FD_BASE, .. + HONTOH_ASSET_MAX_FD)
 * (12288..12351; disjoint from device 64.., IPC 4096.. and net 8192..).
 * Weak so a VFS object without assetfs.c still links (then every path
 * falls through to FatFs exactly as before this layer existed).
 */
extern int  hontoh_assetfs_init(void) __attribute__((weak));
extern int  hontoh_assetfs_open(const char *path, int flags, int *out_fd)
	__attribute__((weak));
extern int  hontoh_assetfs_read(int fd, void *buf, size_t count, ssize_t *out)
	__attribute__((weak));
extern int  hontoh_assetfs_lseek(int fd, off_t offset, int whence, off_t *out)
	__attribute__((weak));
extern int  hontoh_assetfs_close(int fd, int *rc) __attribute__((weak));
extern int  hontoh_assetfs_fsync(int fd, int *rc) __attribute__((weak));
extern int  hontoh_assetfs_fstat(int fd, struct stat *st)
	__attribute__((weak));
extern int  hontoh_assetfs_stat(const char *path, struct stat *st)
	__attribute__((weak));
extern int  hontoh_assetfs_access(const char *path, int amode)
	__attribute__((weak));
extern int  hontoh_assetfs_opendir(const char *path, void **out)
	__attribute__((weak));
extern int  hontoh_assetfs_readdir(void *dir, struct dirent **out)
	__attribute__((weak));
extern int  hontoh_assetfs_rewinddir(void *dir) __attribute__((weak));
extern int  hontoh_assetfs_closedir(void *dir, int *rc)
	__attribute__((weak));

/* 1 when fd belongs to the assetfs reserved range. */
static int vfs_is_asset_fd(int fd)
{
	return fd >= HONTOH_ASSET_FD_BASE &&
	       fd < HONTOH_ASSET_FD_BASE + HONTOH_ASSET_MAX_FD;
}

/* ---- File / directory tables -------------------------------------------- */

struct vfs_file {
	uint8_t used;		/* slot allocated                             */
	uint8_t is_dir;		/* fd refers to an open()ed directory         */
	uint8_t readable;
	uint8_t writable;
	uint8_t append;		/* O_APPEND: writes always go to the end      */
	FIL fil;		/* FatFs file object (is_dir == 0)            */
	char ffpath[HONTOH_FS_MAX_PATH]; /* "0:..." for fstat()             */
};

struct vfs_dir {
	uint32_t magic;		/* VFS_DIR_MAGIC when in use                  */
	uint8_t used;
	uint8_t owned_fd_valid;	/* fdopendir(): close owned_fd on closedir    */
	int owned_fd;		/* the fd the stream was created from         */
	FF_DIR d;		/* FatFs directory object                     */
	struct dirent ent;	/* stable storage returned by readdir()       */
};

#define VFS_DIR_MAGIC 0x46535644u /* "FSVD" */

static struct vfs_file g_files[HONTOH_FS_MAX_FD];
static struct vfs_dir g_dirs[16];
static uint32_t g_ino_ctr;	/* synthetic inode counter for readdir()     */

/* ---- Volume / mount state ------------------------------------------------ */

static FATFS g_fatfs_tf;	/* logical drive "0:" = X1600_SD_TF          */
static int g_mounted;		/* 1 after a successful hontoh_fs_init()     */
static int g_mounted_stale;	/* card vanished since the last mount       */

extern int x1600_sd_card_present(int slot) __attribute__((weak));

static int vfs_card_present(void)
{
	return !x1600_sd_card_present || x1600_sd_card_present(0);
}

/* Writable data root as a VFS path; "/usr/data" and "/data" map here. */
static char g_data_root[HONTOH_FS_MAX_PATH] = HONTOH_FS_DATA_DEFAULT;

/* Process current directory (normalized absolute VFS path). */
static char g_cwd[HONTOH_FS_MAX_PATH] = "/";

/* ---- Locking (recursive priority-inheritance µITRON mutex) --------------- */

static ID g_fs_mtx;		/* 0 until created */

static void vfs_lock(void)
{
	if (!g_fs_mtx) {
		T_CMTX cm;

		memset(&cm, 0, sizeof(cm));
		cm.mtxatr = 0;		/* priority inheritance, no ceiling */
		g_fs_mtx = tk_cre_mtx(&cm);
		if (g_fs_mtx <= 0) {
			g_fs_mtx = 0;
			return;	/* not created: run unlocked (early boot) */
		}
	}
	tk_loc_mtx(g_fs_mtx, TMO_FEVR);	/* recursive in the kernel */
}

static void vfs_unlock(void)
{
	if (g_fs_mtx > 0)
		tk_unl_mtx(g_fs_mtx);
}

/* ---- FRESULT -> POSIX errno ---------------------------------------------- */

static int vfs_fresult(FRESULT res)
{
	switch (res) {
	case FR_OK:			return 0;
	case FR_DISK_ERR:		errno = EIO; break;
	case FR_INT_ERR:		errno = EIO; break;
	case FR_NOT_READY:		errno = EIO; break;
	case FR_NO_FILE:		errno = ENOENT; break;
	case FR_NO_PATH:		errno = ENOENT; break;
	case FR_INVALID_NAME:		errno = EINVAL; break;
	case FR_DENIED:			errno = EACCES; break;
	case FR_EXIST:			errno = EEXIST; break;
	case FR_INVALID_OBJECT:		errno = EBADF; break;
	case FR_WRITE_PROTECTED:	errno = EROFS; break;
	case FR_INVALID_DRIVE:		errno = ENODEV; break;
	case FR_NOT_ENABLED:		errno = ENODEV; break;
	case FR_NO_FILESYSTEM:		errno = ENODEV; break;
	case FR_MKFS_ABORTED:		errno = EIO; break;
	case FR_TIMEOUT:		errno = EBUSY; break;
	case FR_LOCKED:			errno = EBUSY; break;
	case FR_NOT_ENOUGH_CORE:	errno = ENOMEM; break;
	case FR_TOO_MANY_OPEN_FILES:	errno = EMFILE; break;
	case FR_INVALID_PARAMETER:	errno = EINVAL; break;
	default:			errno = EIO; break;
	}
	return -1;
}

/* ---- Path normalization / translation ------------------------------------- */

/*
 * Normalize an absolute path: collapse duplicate slashes, drop "." and
 * resolve ".." lexically.  `in` must start with '/'; in == out is safe
 * (the write cursor never overtakes the read cursor).
 */
static int vfs_normalize(const char *in, char *out, size_t cap)
{
	size_t olen = 0;
	const char *p = in;

	if (*p != '/') {
		errno = EINVAL;
		return -1;
	}
	out[olen++] = '/';
	while (*p) {
		const char *start;
		size_t clen;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		start = p;
		while (*p && *p != '/')
			p++;
		clen = (size_t)(p - start);

		if (clen == 1 && start[0] == '.')
			continue;
		if (clen == 2 && start[0] == '.' && start[1] == '.') {
			/* Pop the last component (stay at "/" at the root). */
			while (olen > 1 && out[olen - 1] != '/')
				olen--;
			if (olen > 1)
				olen--;
			continue;
		}
		if (olen + 1 + clen + 1 > cap) {
			errno = ENAMETOOLONG;
			return -1;
		}
		if (olen > 1)
			out[olen++] = '/';
		memcpy(out + olen, start, clen);
		olen += clen;
	}
	out[olen] = '\0';
	return 0;
}

/* Resolve any path (relative or absolute) into a normalized absolute one. */
static int vfs_resolve(const char *path, char *abs, size_t cap)
{
	size_t plen, cl;

	if (!path || !path[0]) {
		errno = EINVAL;
		return -1;
	}
	if (path[0] == '/')
		return vfs_normalize(path, abs, cap);

	plen = strlen(path);
	cl = strlen(g_cwd);
	if (cl + 1 + plen + 1 > cap) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(abs, g_cwd, cl);
	if (cl == 0 || g_cwd[cl - 1] != '/')
		abs[cl++] = '/';
	memcpy(abs + cl, path, plen + 1);
	return vfs_normalize(abs, abs, cap);
}

/*
 * Prefix translation rules, longest first.  is_data rules re-map onto the
 * configured data root (itself a VFS path, typically under /mnt/sd_0).
 */
static const struct {
	const char *prefix;
	int is_data;
} vfs_map_rules[] = {
	{ HONTOH_FS_DATA_ALIAS_1 "/mnt/sd_0", 0 },	/* /usr/data/mnt/sd_0 */
	{ HONTOH_FS_DATA_ALIAS_2 "/mnt/sd_0", 0 },	/* /data/mnt/sd_0     */
	{ HONTOH_FS_MOUNT_SD, 0 },			/* /mnt/sd_0          */
	{ HONTOH_FS_MOUNT_SD_ALT, 0 },			/* /sd                */
	{ HONTOH_FS_DATA_ALIAS_1, 1 },			/* /usr/data          */
	{ HONTOH_FS_DATA_ALIAS_2, 1 },			/* /data              */
};

/* True when the FatFs path names the volume root ("0:" or "0:/"). */
static int vfs_ff_is_root(const char *ffpath)
{
	return ffpath[2] == '\0' || (ffpath[2] == '/' && ffpath[3] == '\0');
}

/*
 * Translate a normalized absolute VFS path into a FatFs path on logical
 * drive "0:".  Returns 0 and fills ff_path ("0:" + volume-relative path,
 * "0:" alone for the root), -1 with errno on failure.
 */
static int vfs_map(const char *vfs, char *ff_path, size_t cap, int depth)
{
	size_t i, plen, rlen;

	if (depth > 3) {		/* data-root indirection loop guard */
		errno = EINVAL;
		return -1;
	}

	for (i = 0; i < sizeof(vfs_map_rules) / sizeof(vfs_map_rules[0]); i++) {
		plen = strlen(vfs_map_rules[i].prefix);
		if (strncmp(vfs, vfs_map_rules[i].prefix, plen) != 0)
			continue;
		if (vfs[plen] != '\0' && vfs[plen] != '/')
			continue;	/* e.g. /dataxyz is not /data */

		rlen = strlen(vfs + plen);
		if (!vfs_map_rules[i].is_data) {
			if (2 + rlen + 1 > cap) {
				errno = ENAMETOOLONG;
				return -1;
			}
			ff_path[0] = '0';
			ff_path[1] = ':';
			memcpy(ff_path + 2, vfs + plen, rlen + 1);
			return 0;
		}
		/* data alias: <data_root><rest>, then map that again */
		{
			char tmp[HONTOH_FS_MAX_PATH];
			size_t dlen = strlen(g_data_root);

			if (dlen + rlen + 1 > sizeof(tmp)) {
				errno = ENAMETOOLONG;
				return -1;
			}
			memcpy(tmp, g_data_root, dlen);
			memcpy(tmp + dlen, vfs + plen, rlen + 1);
			return vfs_map(tmp, ff_path, cap, depth + 1);
		}
	}

	/* Anything else under / is the card volume root namespace. */
	if (2 + strlen(vfs) + 1 > cap) {
		errno = ENAMETOOLONG;
		return -1;
	}
	ff_path[0] = '0';
	ff_path[1] = ':';
	strcpy(ff_path + 2, vfs);
	return 0;
}

/* resolve + map in one step (call with the VFS mutex held). */
static int vfs_translate(const char *path, char *ff_path, size_t cap)
{
	char abs[HONTOH_FS_MAX_PATH];

	if (vfs_resolve(path, abs, sizeof(abs)) != 0)
		return -1;
	return vfs_map(abs, ff_path, cap, 0);
}

/* ---- struct stat / statvfs helpers ---------------------------------------- */

/* Days since 1970-01-01 for a proleptic-Gregorian date (no libc needed). */
static long vfs_days_from_civil(long y, unsigned m, unsigned d)
{
	long era;
	unsigned yoe, doy, doe;

	y -= (m <= 2);
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = (unsigned)(y - era * 400);
	doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
	doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
	return era * 146097L + (long)doe - 719468L;
}

static time_t vfs_dos_time(WORD fdate, WORD ftime)
{
	long y = 1980 + (long)(fdate >> 9);
	unsigned mo = (fdate >> 5) & 0x0F;
	unsigned d = fdate & 0x1F;
	unsigned h = ftime >> 11;
	unsigned mi = (ftime >> 5) & 0x3F;
	unsigned s = (ftime & 0x1F) * 2u;

	if (mo < 1) mo = 1;
	if (mo > 12) mo = 12;
	if (d < 1) d = 1;
	if (d > 31) d = 31;
	return (time_t)(vfs_days_from_civil(y, mo, d) * 86400L) +
	       (time_t)(h * 3600 + mi * 60 + s);
}

static void vfs_fill_stat(struct stat *st, const FILINFO *fno, int is_root)
{
	memset(st, 0, sizeof(*st));

	if (is_root || (fno && (fno->fattrib & AM_DIR))) {
		st->st_mode = S_IFDIR | 0777;
		st->st_size = 0;
	} else {
		st->st_mode = S_IFREG | ((fno && (fno->fattrib & AM_RDO)) ?
					 0555 : 0777);
		st->st_size = (fno && fno->fsize <= (FSIZE_t)0x7FFFFFFF) ?
			      (off_t)fno->fsize : (off_t)0x7FFFFFFF;
	}
	if (fno)
		st->st_mtime = vfs_dos_time(fno->fdate, fno->ftime);
	st->st_ctime = st->st_mtime;
	st->st_atime = st->st_mtime;
	st->st_blksize = 512;
	st->st_blocks = (long)(((uint64_t)st->st_size + 511u) / 512u);
	st->st_nlink = 1;
	st->st_uid = 0;
	st->st_gid = 0;
}

static uint64_t vfs_clamp_ulong(uint64_t v)
{
	return v > (uint64_t)0xFFFFFFFFu ? (uint64_t)0xFFFFFFFFu : v;
}

/* ---- fd / directory slot helpers (mutex held) ------------------------------ */

static int vfs_fd_alloc(void)
{
	int i;

	for (i = 3; i < HONTOH_FS_MAX_FD; i++) {	/* 0..2: stdio reserved */
		if (!g_files[i].used) {
			memset(&g_files[i], 0, sizeof(g_files[i]));
			g_files[i].used = 1;
			return i;
		}
	}
	errno = EMFILE;
	return -1;
}

static struct vfs_file *vfs_fd_get(int fd)
{
	if (fd < 3 || fd >= HONTOH_FS_MAX_FD || !g_files[fd].used) {
		errno = EBADF;
		return NULL;
	}
	return &g_files[fd];
}

static struct vfs_dir *vfs_dir_get(DIR *dir)
{
	struct vfs_dir *sd = (struct vfs_dir *)dir;

	if (!sd || sd->magic != VFS_DIR_MAGIC || !sd->used) {
		errno = EBADF;
		return NULL;
	}
	return sd;
}

/* Create each component of an absolute VFS path (mkdir -p).  FR_EXIST is
 * fine for intermediate parts.  Mutex held. */
static int vfs_mkdir_p(const char *vfs)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	char tmp[HONTOH_FS_MAX_PATH];
	size_t plen = 0;		/* current prefix length in tmp */
	const char *p = vfs + 1;	/* skip leading '/' */

	while (*p) {
		const char *end = strchr(p, '/');
		size_t clen = end ? (size_t)(end - p) : strlen(p);
		FRESULT res;

		if (plen + 1 + clen + 1 > sizeof(tmp)) {
			errno = ENAMETOOLONG;
			return -1;
		}
		if (plen > 1)
			tmp[plen++] = '/';
		memcpy(tmp + plen, p, clen);
		plen += clen;
		tmp[plen] = '\0';

		if (vfs_map(tmp, ff_path, sizeof(ff_path), 0) != 0)
			return -1;
		res = f_mkdir(ff_path);
		if (res != FR_OK && res != FR_EXIST)
			return vfs_fresult(res);
		if (!end)
			break;
		p = end + 1;
	}
	return 0;
}

/* Ensure the data root exists (called from init and set_data_root). */
static int vfs_ensure_data_root(void)
{
	if (!g_mounted)
		return 0;
	return vfs_mkdir_p(g_data_root);
}

/* ---- Init / mount --------------------------------------------------------- */

/*
 * Mount the NAND asset archive (HONTOHAS1) if one is present.  Weak
 * hook: assetfs.c may be absent (stub builds).  Independent of the SD
 * card - attempted even when the volume mount failed - and idempotent.
 */
static void vfs_assetfs_try_mount(void)
{
	if (hontoh_assetfs_init)
		(void)hontoh_assetfs_init();
}

int hontoh_fs_init(void)
{
	FRESULT res;
	int i;

	vfs_lock();

	if (g_mounted) {
		if (!g_mounted_stale && vfs_card_present()) {
			vfs_ensure_data_root();
			vfs_unlock();
			vfs_assetfs_try_mount();
			return 0;
		}
		/* The card vanished under the old mount (or was reinserted
		 * after it): drop every handle and release FatFs before
		 * probing again. */
		for (i = 0; i < HONTOH_FS_MAX_FD; i++) {
			if (g_files[i].used) {
				if (!g_files[i].is_dir)
					(void)f_close(&g_files[i].fil);
				g_files[i].used = 0;
			}
		}
		for (i = 0; i < 16; i++) {
			if (g_dirs[i].used) {
				(void)f_closedir(&g_dirs[i].d);
				g_dirs[i].used = 0;
			}
		}
		(void)f_mount(0, "0:", 0);
		g_mounted = 0;
		g_mounted_stale = 0;
	}

	/* Mount the NAND asset archive first: the UI fonts/languages are on
	 * NAND and must be available even if the SD card is absent/slow. */
	vfs_assetfs_try_mount();

	/* f_mount with opt=1 forces immediate mount: this runs
	 * disk_initialize(0) and reads the boot sector. */
	res = f_mount(&g_fatfs_tf, "0:", 1);
	if (res != FR_OK) {
		g_mounted = 0;
		vfs_unlock();
		return -1;		/* no card / no FAT volume */
	}
	g_mounted = 1;

	/* Create the data root (/usr/data alias target) if missing. */
	vfs_ensure_data_root();

	vfs_unlock();
	return 0;
}

int hontoh_fs_unmount(void)
{
	int i;

	vfs_lock();
	for (i = 0; i < HONTOH_FS_MAX_FD; i++) {
		if (g_files[i].used) {
			if (!g_files[i].is_dir)
				(void)f_close(&g_files[i].fil);
			g_files[i].used = 0;
		}
	}
	for (i = 0; i < 16; i++) {
		if (g_dirs[i].used) {
			(void)f_closedir(&g_dirs[i].d);
			g_dirs[i].used = 0;
		}
	}
	(void)f_mount(0, "0:", 0);
	g_mounted = 0;
	g_mounted_stale = 0;
	vfs_unlock();
	return 0;
}

void hontoh_fs_set_data_root(const char *path)
{
	vfs_lock();
	if (!path || !path[0])
		strcpy(g_data_root, HONTOH_FS_DATA_DEFAULT);
	else if (path[0] == '/' && strlen(path) < sizeof(g_data_root))
		strcpy(g_data_root, path);
	vfs_ensure_data_root();
	vfs_unlock();
}

int hontoh_fs_is_mounted(void)
{
	if (!g_mounted)
		return 0;
	if (!vfs_card_present()) {
		g_mounted_stale = 1;
		return 0;
	}
	/* The card was absent at least once since this mount: report it
	 * unmounted until hontoh_fs_init() tears the old FatFs state down
	 * and mounts the card anew. */
	return g_mounted_stale ? 0 : 1;
}

char *hontoh_fs_get_data_root(char *buf, size_t size)
{
	size_t len;

	vfs_lock();
	len = strlen(g_data_root);
	if (!buf || size < len + 1) {
		vfs_unlock();
		errno = ERANGE;
		return NULL;
	}
	memcpy(buf, g_data_root, len + 1);
	vfs_unlock();
	return buf;
}

/*
 * Flush every open file back to the card (the sync(2) equivalent).  FatFs
 * keeps no global write cache; per-file f_sync() covers everything dirty.
 * Used by the player glue's sync() and reboot() paths.
 */
int hontoh_fs_sync_all(void)
{
	int i;

	vfs_lock();
	for (i = 0; i < HONTOH_FS_MAX_FD; i++) {
		if (g_files[i].used && !g_files[i].is_dir)
			(void)f_sync(&g_files[i].fil);
	}
	vfs_unlock();
	return 0;
}

/* ---- open / creat / close -------------------------------------------------- */

int open(const char *path, int flags, ...)
{
	va_list ap;
	int accmode, fd, is_dir = 0, append;
	mode_t open_mode = 0;
	BYTE famode;
	char ff_path[HONTOH_FS_MAX_PATH];
	FILINFO fno;
	FRESULT res;

	accmode = flags & O_ACCMODE;
	if (accmode == O_ACCMODE) {		/* 3 is not a valid access mode */
		errno = EINVAL;
		return -1;
	}
	if (flags & O_CREAT) {
		va_start(ap, flags);
		open_mode = va_arg(ap, mode_t);
		va_end(ap);
		/* FAT has no permission bits; the value is only forwarded to
		 * the device layer (which ignores it too). */
	}
	append = (flags & O_APPEND) != 0;

	/* Virtual devices first: /dev, /sys and /proc never reach FatFs. */
	if (hontoh_dev_open) {
		int dev_fd = -1;

		if (hontoh_dev_open(path, flags, (int)open_mode, &dev_fd) == 1)
			return dev_fd;
	}

	vfs_lock();

	/* Asset archive next (works with or without the SD card): plain
	 * read requests for paths inside the HONTOHAS1 archive are served
	 * from NAND; anything else falls through to FatFs. */
	if (hontoh_assetfs_open) {
		char abs[HONTOH_FS_MAX_PATH];
		int afd = -1;

		if (vfs_resolve(path, abs, sizeof(abs)) == 0) {
			int arc = hontoh_assetfs_open(abs, flags, &afd);

			if (arc == 1) {
				vfs_unlock();
				return afd;
			}
			if (arc < 0) {
				vfs_unlock();
				return -1;
			}
		}
	}

	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;

	/* Pre-stat: detects directories (open(dir) only allows reading) and
	 * gives POSIX-exact ENOENT for O_TRUNC without O_CREAT. */
	if (vfs_ff_is_root(ff_path)) {
		if (accmode != O_RDONLY || (flags & (O_TRUNC | O_CREAT))) {
			errno = EISDIR;		/* the volume root is a directory */
			goto fail;
		}
		is_dir = 1;
	} else {
		res = f_stat(ff_path, &fno);
		if (res == FR_OK && (fno.fattrib & AM_DIR)) {
			if (accmode != O_RDONLY || (flags & O_TRUNC)) {
				errno = EISDIR;
				goto fail;
			}
			is_dir = 1;
		} else if (res == FR_OK) {
			if (flags & O_DIRECTORY) {
				errno = ENOTDIR;
				goto fail;
			}
		} else if (res != FR_OK) {
			if (!(flags & O_CREAT) || res == FR_INVALID_NAME) {
				vfs_fresult(res);
				goto fail;
			}
		}
	}

	fd = vfs_fd_alloc();
	if (fd < 0)
		goto fail;

	if (is_dir) {
		struct vfs_file *f = &g_files[fd];

		f->is_dir = 1;
		f->readable = 1;
		f->writable = 0;
		f->append = 0;
		strncpy(f->ffpath, ff_path, sizeof(f->ffpath) - 1);
		f->ffpath[sizeof(f->ffpath) - 1] = '\0';
		vfs_unlock();
		return fd;
	}

	famode = FA_READ;
	if (accmode != O_RDONLY)
		famode |= FA_WRITE;
	if (flags & O_CREAT) {
		if (flags & O_EXCL)
			famode |= FA_CREATE_NEW;
		else if (flags & O_TRUNC)
			famode |= FA_CREATE_ALWAYS;
		else
			famode |= FA_OPEN_ALWAYS;
	}
	if (append)
		famode |= FA_OPEN_APPEND;	/* open + seek to end */

	res = f_open(&g_files[fd].fil, ff_path, famode);
	if (res != FR_OK) {
		g_files[fd].used = 0;
		vfs_fresult(res);
		goto fail;
	}
	{
		struct vfs_file *f = &g_files[fd];

		f->is_dir = 0;
		f->readable = (accmode != O_WRONLY);
		f->writable = (accmode != O_RDONLY);
		f->append = (uint8_t)append;
		strncpy(f->ffpath, ff_path, sizeof(f->ffpath) - 1);
		f->ffpath[sizeof(f->ffpath) - 1] = '\0';
	}
	vfs_unlock();
	return fd;

fail:
	vfs_unlock();
	return -1;
}

int creat(const char *path, mode_t mode)
{
	return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int close(int fd)
{
	struct vfs_file *f;
	FRESULT res;

	if (hontoh_dev_close) {
		int rc = -1;

		if (hontoh_dev_close(fd, &rc) == 1)
			return rc;
	}
	vfs_lock();
	if (vfs_is_asset_fd(fd)) {
		int arc, arc_rc = 0;

		arc = hontoh_assetfs_close ?
		      hontoh_assetfs_close(fd, &arc_rc) : 0;
		vfs_unlock();
		if (arc == 1)
			return arc_rc;
		if (arc == 0)
			errno = EBADF;
		return -1;
	}
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f->is_dir) {
		f->used = 0;		/* nothing to release for a dir fd */
		vfs_unlock();
		return 0;
	}
	res = f_close(&f->fil);
	f->used = 0;
	vfs_unlock();
	return vfs_fresult(res);
}

/* ---- read / write ----------------------------------------------------------- */

ssize_t read(int fd, void *buf, size_t count)
{
	struct vfs_file *f;
	UINT br = 0;
	FRESULT res;

	if (!buf && count > 0) {
		errno = EFAULT;
		return -1;
	}
	if (hontoh_dev_read) {
		ssize_t dev_ret = -1;

		if (hontoh_dev_read(fd, buf, count, &dev_ret) == 1)
			return dev_ret;
	}
	vfs_lock();
	if (vfs_is_asset_fd(fd)) {
		ssize_t aout = -1;
		int arc = hontoh_assetfs_read ?
			  hontoh_assetfs_read(fd, buf, count, &aout) : 0;

		vfs_unlock();
		if (arc == 1)
			return aout;
		if (arc == 0)
			errno = EBADF;
		return -1;
	}
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f->is_dir) {
		errno = EISDIR;
		vfs_unlock();
		return -1;
	}
	if (!f->readable) {
		errno = EBADF;
		vfs_unlock();
		return -1;
	}
	if (count == 0) {
		vfs_unlock();
		return 0;
	}
	if (count > VFS_IO_MAX)
		count = VFS_IO_MAX;
	res = f_read(&f->fil, buf, (UINT)count, &br);
	vfs_unlock();
	if (res != FR_OK) {
		vfs_fresult(res);
		return -1;
	}
	return (ssize_t)br;
}

ssize_t write(int fd, const void *buf, size_t count)
{
	struct vfs_file *f;
	UINT bw = 0;
	FRESULT res;

	if (!buf && count > 0) {
		errno = EFAULT;
		return -1;
	}
	if (hontoh_dev_write) {
		ssize_t dev_ret = -1;

		if (hontoh_dev_write(fd, buf, count, &dev_ret) == 1)
			return dev_ret;
	}
	vfs_lock();
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f->is_dir || !f->writable) {
		errno = EBADF;
		vfs_unlock();
		return -1;
	}
	if (count == 0) {
		vfs_unlock();
		return 0;
	}
	if (count > VFS_IO_MAX)
		count = VFS_IO_MAX;
	if (f->append) {
		/* POSIX O_APPEND: every write goes to the current end. */
		if (f_lseek(&f->fil, f_size(&f->fil)) != FR_OK) {
			vfs_unlock();
			errno = EIO;
			return -1;
		}
	}
	res = f_write(&f->fil, buf, (UINT)count, &bw);
	vfs_unlock();
	if (res != FR_OK) {
		vfs_fresult(res);
		return -1;
	}
	return (ssize_t)bw;
}

/* ---- lseek / fsync / ftruncate ----------------------------------------------- */

off_t lseek(int fd, off_t offset, int whence)
{
	struct vfs_file *f;
	uint64_t base;
	int64_t target;
	FRESULT res;

	if (hontoh_dev_lseek) {
		off_t dev_ret = -1;

		if (hontoh_dev_lseek(fd, offset, whence, &dev_ret) == 1)
			return dev_ret;
	}
	vfs_lock();
	if (vfs_is_asset_fd(fd)) {
		off_t aout = -1;
		int arc = hontoh_assetfs_lseek ?
			  hontoh_assetfs_lseek(fd, offset, whence, &aout) : 0;

		vfs_unlock();
		if (arc == 1)
			return aout;
		if (arc == 0)
			errno = EBADF;
		return -1;
	}
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f->is_dir) {
		errno = ESPIPE;
		vfs_unlock();
		return -1;
	}
	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = (uint64_t)f->fil.fptr;
		break;
	case SEEK_END:
		base = (uint64_t)f->fil.obj.objsize;
		break;
	default:
		errno = EINVAL;
		vfs_unlock();
		return -1;
	}
	/* Signed math so SEEK_CUR/SEEK_END with a negative offset work and
	 * undershoots (target < 0) turn into EINVAL. */
	target = (int64_t)base + (int64_t)offset;
	if (target < 0) {
		errno = EINVAL;
		vfs_unlock();
		return -1;
	}
	if (target > 0x7FFFFFFF) {	/* off_t is 32-bit in this toolchain */
		errno = EOVERFLOW;
		vfs_unlock();
		return -1;
	}
	res = f_lseek(&f->fil, (FSIZE_t)target);
	if (res != FR_OK) {
		vfs_unlock();
		vfs_fresult(res);
		return -1;
	}
	vfs_unlock();
	return (off_t)f->fil.fptr;
}

int fsync(int fd)
{
	struct vfs_file *f;
	FRESULT res;

	if (hontoh_dev_fsync) {
		int rc = -1;

		if (hontoh_dev_fsync(fd, &rc) == 1)
			return rc;
	}
	vfs_lock();
	if (vfs_is_asset_fd(fd)) {
		int arc, arc_rc = 0;

		arc = hontoh_assetfs_fsync ?
		      hontoh_assetfs_fsync(fd, &arc_rc) : 0;
		vfs_unlock();
		if (arc == 1)
			return arc_rc;
		if (arc == 0)
			errno = EBADF;
		return -1;
	}
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f->is_dir) {
		errno = EINVAL;
		vfs_unlock();
		return -1;
	}
	res = f_sync(&f->fil);
	vfs_unlock();
	return vfs_fresult(res);
}

int ftruncate(int fd, off_t length)
{
	struct vfs_file *f;
	FRESULT res;

	if (length < 0) {
		errno = EINVAL;
		return -1;
	}
	vfs_lock();
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f->is_dir) {
		errno = EINVAL;
		vfs_unlock();
		return -1;
	}
	if (!f->writable) {
		errno = EINVAL;	/* POSIX: fd not open for writing */
		vfs_unlock();
		return -1;
	}
	res = f_lseek(&f->fil, (FSIZE_t)length);
	if (res == FR_OK)
		res = f_truncate(&f->fil);
	vfs_unlock();
	return vfs_fresult(res);
}

/* ---- stat / fstat / statvfs ------------------------------------------------- */

int stat(const char *path, struct stat *st)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	FILINFO fno;
	FRESULT res;

	if (hontoh_dev_stat && hontoh_dev_stat(path, st) == 1)
		return 0;
	vfs_lock();
	/* Asset archive first: files/dirs inside the archive prefix are
	 * served from NAND (stat falls through for unknown paths). */
	if (hontoh_assetfs_stat) {
		char abs[HONTOH_FS_MAX_PATH];
		int arc;

		if (vfs_resolve(path, abs, sizeof(abs)) == 0) {
			arc = hontoh_assetfs_stat(abs, st);
			if (arc == 1) {
				vfs_unlock();
				return 0;
			}
			if (arc < 0) {
				vfs_unlock();
				return -1;
			}
		}
	}
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path)) {
		vfs_fill_stat(st, NULL, 1);
		vfs_unlock();
		return 0;
	}
	res = f_stat(ff_path, &fno);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	vfs_fill_stat(st, &fno, 0);
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

int fstat(int fd, struct stat *st)
{
	struct vfs_file *f;
	FILINFO fno;

	if (hontoh_dev_fstat && hontoh_dev_fstat(fd, st) == 1)
		return 0;
	vfs_lock();
	if (vfs_is_asset_fd(fd)) {
		int arc = hontoh_assetfs_fstat ?
			  hontoh_assetfs_fstat(fd, st) : 0;

		vfs_unlock();
		if (arc == 1)
			return 0;
		if (arc == 0)
			errno = EBADF;
		return -1;
	}
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return -1;
	}
	if (f_stat(f->ffpath, &fno) == FR_OK) {
		vfs_fill_stat(st, &fno, 0);
	} else if (f->is_dir) {
		vfs_fill_stat(st, NULL, 1);
	} else {
		/* Path renamed/deleted since open: fall back to the live
		 * file object (size only, timestamp unknown). */
		FILINFO zero;

		memset(&zero, 0, sizeof(zero));
		zero.fsize = f->fil.obj.objsize;
		vfs_fill_stat(st, &zero, 0);
	}
	vfs_unlock();
	return 0;
}

int statvfs(const char *path, struct statvfs *st)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	FILINFO fno;
	FRESULT res;
	DWORD nclst;
	FATFS *fs;
	uint64_t total_blocks, free_blocks;

	(void)path;			/* only one volume: any path maps there */
	vfs_lock();
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (!vfs_ff_is_root(ff_path) && f_stat(ff_path, &fno) != FR_OK) {
		errno = ENOENT;		/* path must exist per POSIX */
		goto fail;
	}
	res = f_getfree("0:", &nclst, &fs);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	/* Note: the first f_getfree on a FAT32/exFAT volume scans the whole
	 * allocation table - this call can take a while on big cards. */
	total_blocks = (uint64_t)(fs->n_fatent - 2) * fs->csize;
	free_blocks = (uint64_t)nclst * fs->csize;

	memset(st, 0, sizeof(*st));
	st->f_frsize = 512;
	st->f_bsize = (unsigned long)fs->csize * 512u;
	st->f_blocks = (unsigned long)vfs_clamp_ulong(total_blocks);
	st->f_bfree = (unsigned long)vfs_clamp_ulong(free_blocks);
	st->f_bavail = st->f_bfree;
	st->f_files = 0;
	st->f_ffree = 0;
	st->f_favail = 0;
	st->f_fsid = 0;
	st->f_flag = 0;
	st->f_namemax = 255;
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

/* ---- unlink / rename / mkdir / rmdir ------------------------------------------ */

int unlink(const char *path)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	FILINFO fno;
	FRESULT res;

	vfs_lock();
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path)) {
		errno = EPERM;
		goto fail;
	}
	res = f_stat(ff_path, &fno);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	if (fno.fattrib & AM_DIR) {
		errno = EISDIR;		/* Linux behaviour */
		goto fail;
	}
	if (fno.fattrib & AM_RDO) {
		errno = EACCES;
		goto fail;
	}
	res = f_unlink(ff_path);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

int rename(const char *oldpath, const char *newpath)
{
	char old_ff[HONTOH_FS_MAX_PATH], new_ff[HONTOH_FS_MAX_PATH];
	FRESULT res;

	vfs_lock();
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(oldpath, old_ff, sizeof(old_ff)) != 0)
		goto fail;
	if (vfs_translate(newpath, new_ff, sizeof(new_ff)) != 0)
		goto fail;
	if (vfs_ff_is_root(old_ff) || vfs_ff_is_root(new_ff)) {
		errno = EPERM;
		goto fail;
	}
	res = f_rename(old_ff, new_ff);
	if (res != FR_OK) {
		/* FR_EXIST -> new path already exists; FR_DENIED covers a
		 * directory rename across a full disk. */
		vfs_fresult(res);
		goto fail;
	}
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

int mkdir(const char *path, mode_t mode)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	FRESULT res;

	(void)mode;			/* FAT has no permission bits */
	vfs_lock();
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path)) {
		errno = EEXIST;
		goto fail;
	}
	res = f_mkdir(ff_path);
	if (res != FR_OK) {
		/* FR_DENIED from f_mkdir means no free cluster (or the
		 * directory is full), not a permission problem. */
		if (res == FR_DENIED) {
			errno = ENOSPC;
		} else {
			vfs_fresult(res);
		}
		goto fail;
	}
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

int rmdir(const char *path)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	FILINFO fno;
	FRESULT res;

	vfs_lock();
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path)) {
		errno = EPERM;
		goto fail;
	}
	res = f_stat(ff_path, &fno);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	if (!(fno.fattrib & AM_DIR)) {
		errno = ENOTDIR;
		goto fail;
	}
	res = f_unlink(ff_path);
	if (res != FR_OK) {
		/* FR_DENIED is FatFs' "directory not empty" here. */
		if (res == FR_DENIED) {
			errno = ENOTEMPTY;
		} else {
			vfs_fresult(res);
		}
		goto fail;
	}
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

/* ---- access / cwd -------------------------------------------------------------- */

int access(const char *path, int amode)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	FILINFO fno;
	FRESULT res;

	if (amode & ~(int)(F_OK | R_OK | W_OK | X_OK)) {
		errno = EINVAL;
		return -1;
	}
	if (hontoh_dev_access) {
		int darc = hontoh_dev_access(path, amode);

		if (darc == 1)
			return 0;
		if (darc < 0)
			return -1;
	}
	vfs_lock();
	/* Asset archive first (read-only: W_OK fails for archive files). */
	if (hontoh_assetfs_access) {
		char abs[HONTOH_FS_MAX_PATH];
		int arc;

		if (vfs_resolve(path, abs, sizeof(abs)) == 0) {
			arc = hontoh_assetfs_access(abs, amode);
			if (arc == 1) {
				vfs_unlock();
				return 0;
			}
			if (arc < 0) {
				vfs_unlock();
				return -1;
			}
		}
	}
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path)) {
		vfs_unlock();
		return 0;
	}
	res = f_stat(ff_path, &fno);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	if ((amode & W_OK) &&
	    (fno.fattrib & (AM_RDO | AM_DIR)) == AM_RDO) {
		errno = EACCES;
		goto fail;
	}
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

char *getcwd(char *buf, size_t size)
{
	size_t len;

	vfs_lock();
	len = strlen(g_cwd);
	if (!buf) {
		size_t alloc = size ? size : len + 1;
		char *heap_buf;

		if (alloc < len + 1) {
			errno = ERANGE;
			vfs_unlock();
			return NULL;
		}
		heap_buf = malloc(alloc);
		if (!heap_buf) {
			errno = ENOMEM;
			vfs_unlock();
			return NULL;
		}
		memcpy(heap_buf, g_cwd, len + 1);
		vfs_unlock();
		return heap_buf;
	}
	if (size < len + 1) {
		errno = ERANGE;
		vfs_unlock();
		return NULL;
	}
	memcpy(buf, g_cwd, len + 1);
	vfs_unlock();
	return buf;
}

int chdir(const char *path)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	char abs[HONTOH_FS_MAX_PATH];
	FILINFO fno;

	vfs_lock();
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_resolve(path, abs, sizeof(abs)) != 0)
		goto fail;
	if (strcmp(abs, "/") == 0) {
		strcpy(g_cwd, "/");
		vfs_unlock();
		return 0;
	}
	if (vfs_map(abs, ff_path, sizeof(ff_path), 0) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path)) {
		strcpy(g_cwd, "/");
		vfs_unlock();
		return 0;
	}
	if (f_stat(ff_path, &fno) != FR_OK || !(fno.fattrib & AM_DIR)) {
		errno = ENOENT;
		goto fail;
	}
	strcpy(g_cwd, abs);
	vfs_unlock();
	return 0;

fail:
	vfs_unlock();
	return -1;
}

/* ---- directory streams ----------------------------------------------------------- */

DIR *opendir(const char *path)
{
	char ff_path[HONTOH_FS_MAX_PATH];
	struct vfs_dir *sd = NULL;
	FRESULT res;
	int i;

	/* Synthesized device directories (/dev, /proc, /sys trees). */
	if (hontoh_dev_opendir) {
		void *dev_dir = NULL;

		if (hontoh_dev_opendir(path, &dev_dir) == 1)
			return (DIR *)dev_dir;
	}

	vfs_lock();
	/* Asset archive directories (fonts/languages scans) come next. */
	if (hontoh_assetfs_opendir) {
		char abs[HONTOH_FS_MAX_PATH];
		void *adir = NULL;

		if (vfs_resolve(path, abs, sizeof(abs)) == 0) {
			int arc = hontoh_assetfs_opendir(abs, &adir);

			if (arc == 1) {
				vfs_unlock();
				return (DIR *)adir;
			}
			if (arc < 0) {
				vfs_unlock();
				return NULL;
			}
		}
	}
	if (!g_mounted) {
		errno = ENODEV;
		goto fail;
	}
	if (vfs_translate(path, ff_path, sizeof(ff_path)) != 0)
		goto fail;
	if (vfs_ff_is_root(ff_path))
		strcpy(ff_path, "0:/");	/* explicit root for f_opendir */

	for (i = 0; i < (int)(sizeof(g_dirs) / sizeof(g_dirs[0])); i++) {
		if (!g_dirs[i].used) {
			sd = &g_dirs[i];
			break;
		}
	}
	if (!sd) {
		errno = EMFILE;
		goto fail;
	}
	memset(sd, 0, sizeof(*sd));
	res = f_opendir(&sd->d, ff_path);
	if (res != FR_OK) {
		vfs_fresult(res);
		goto fail;
	}
	sd->magic = VFS_DIR_MAGIC;
	sd->used = 1;
	vfs_unlock();
	return (DIR *)sd;

fail:
	vfs_unlock();
	return NULL;
}

struct dirent *readdir(DIR *dir)
{
	struct vfs_dir *sd;
	FILINFO fno;
	int saved_errno;
	struct dirent *ent = NULL;

	saved_errno = errno;

	/* Device-synthesized streams first (their errno semantics match). */
	if (hontoh_dev_readdir &&
	    hontoh_dev_readdir(dir, &ent) == 1) {
		if (ent)
			errno = saved_errno;
		return ent;
	}

	/* Asset archive streams next (same hook convention). */
	if (hontoh_assetfs_readdir &&
	    hontoh_assetfs_readdir(dir, &ent) == 1) {
		if (ent)
			errno = saved_errno;
		return ent;
	}

	errno = 0;

	vfs_lock();
	sd = vfs_dir_get(dir);
	if (!sd)
		goto fail;

	if (f_readdir(&sd->d, &fno) != FR_OK) {
		errno = EIO;
		goto fail;
	}
	if (fno.fname[0] == '\0') {	/* end of directory */
		vfs_unlock();
		errno = saved_errno;
		return NULL;
	}

	memset(&sd->ent, 0, sizeof(sd->ent));
	sd->ent.d_ino = ++g_ino_ctr;
	sd->ent.d_off = (long)sd->d.dptr;
	sd->ent.d_reclen = (unsigned short)sizeof(struct dirent);
	sd->ent.d_type = (fno.fattrib & AM_DIR) ? DT_DIR : DT_REG;
	strncpy(sd->ent.d_name, fno.fname, sizeof(sd->ent.d_name) - 1);
	sd->ent.d_name[sizeof(sd->ent.d_name) - 1] = '\0';
	ent = &sd->ent;

	vfs_unlock();
	errno = saved_errno;
	return ent;

fail:
	vfs_unlock();
	return NULL;
}

int closedir(DIR *dir)
{
	struct vfs_dir *sd;
	FRESULT res;

	if (hontoh_dev_closedir) {
		int rc = -1;

		if (hontoh_dev_closedir(dir, &rc) == 1)
			return rc;
	}
	if (hontoh_assetfs_closedir) {
		int rc = -1;

		if (hontoh_assetfs_closedir(dir, &rc) == 1)
			return rc;
	}
	vfs_lock();
	sd = vfs_dir_get(dir);
	if (!sd) {
		vfs_unlock();
		return -1;
	}
	res = f_closedir(&sd->d);
	sd->magic = 0;
	sd->used = 0;
	if (res == FR_OK && sd->owned_fd_valid) {
		/* fdopendir(): POSIX says closedir() closes the fd.  close()
		 * re-enters the recursive VFS mutex, which is safe. */
		int owned = sd->owned_fd;

		vfs_unlock();
		return close(owned);
	}
	vfs_unlock();
	return vfs_fresult(res);
}

/* rewinddir(): the FatFs directory read pointer restarts from the top
 * (f_readdir with a NULL entry).  Previously unresolved in the player. */
void rewinddir(DIR *dir)
{
	if (hontoh_dev_rewinddir &&
	    hontoh_dev_rewinddir(dir) == 1)
		return;

	if (hontoh_assetfs_rewinddir &&
	    hontoh_assetfs_rewinddir(dir) == 1)
		return;

	vfs_lock();
	{
		struct vfs_dir *sd = vfs_dir_get(dir);

		if (sd)
			(void)f_readdir(&sd->d, NULL);
	}
	vfs_unlock();
}

/* dirfd(): the descriptor a directory stream was fdopendir()ed from.
 * Streams made with opendir() have no user-visible descriptor here. */
int dirfd(DIR *dir)
{
	int out = -1;

	if (hontoh_dev_dirfd && hontoh_dev_dirfd(dir, &out) == 1)
		return out;

	vfs_lock();
	{
		struct vfs_dir *sd = vfs_dir_get(dir);

		if (sd && sd->owned_fd_valid) {
			out = sd->owned_fd;
		} else {
			errno = ENOTSUP;
			out = -1;
		}
	}
	vfs_unlock();
	return out;
}

/* fdopendir(): wrap an open directory descriptor without consuming it.
 * closedir() on the returned stream closes the descriptor (POSIX). */
DIR *fdopendir(int fd)
{
	struct vfs_file *f;
	struct vfs_dir *sd = NULL;
	FRESULT res;
	int i;

	if (hontoh_dev_fdopendir) {
		void *dev_dir = NULL;

		if (hontoh_dev_fdopendir(fd, &dev_dir) == 1)
			return (DIR *)dev_dir;
	}

	vfs_lock();
	f = vfs_fd_get(fd);
	if (!f) {
		vfs_unlock();
		return NULL;
	}
	if (!f->is_dir) {
		errno = ENOTDIR;
		vfs_unlock();
		return NULL;
	}
	for (i = 0; i < (int)(sizeof(g_dirs) / sizeof(g_dirs[0])); i++) {
		if (!g_dirs[i].used) {
			sd = &g_dirs[i];
			break;
		}
	}
	if (!sd) {
		errno = EMFILE;
		vfs_unlock();
		return NULL;
	}
	memset(sd, 0, sizeof(*sd));
	res = f_opendir(&sd->d, vfs_ff_is_root(f->ffpath) ? "0:/" : f->ffpath);
	if (res != FR_OK) {
		vfs_fresult(res);
		vfs_unlock();
		return NULL;
	}
	sd->magic = VFS_DIR_MAGIC;
	sd->used = 1;
	sd->owned_fd_valid = 1;
	sd->owned_fd = fd;
	vfs_unlock();
	return (DIR *)sd;
}
