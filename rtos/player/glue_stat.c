/*
 * Hontoh RTOS player glue - stat family, *at() calls, 64-bit aliases,
 * anonymous mmap and allocator information.
 *
 * The VFS (rtos/src/fs/vfs.c) speaks 32-bit struct stat / off_t.  The
 * player's objects, compiled against glibc headers, emit the __xstat
 * versioned wrappers and the *64 / *at spellings; the 64-bit variants
 * translate glibc's struct stat64 into the VFS's struct stat field by
 * field.  Offsets are still clamped at 2 GiB-1 - that is a property of
 * this VFS (see rtos/docs/FS.md), surfaced here rather than hidden.
 *
 * mmap is implemented for anonymous mappings over the RTOS heap (what
 * sqlite3 and stb actually need) plus the one file-backed mapping this
 * platform can honour: /dev/fb0, through glue_dev.c's hontoh_dev_mmap
 * hook, which returns the panel's fixed RGB565 buffer (LVGL's fbdev
 * driver maps exactly smem_len of it).  Everything else fails with
 * ENODEV, which callers treat as a fallback trigger.
 *
 * The *at() family resolves (dirfd, path) pairs through a small fd-path
 * registry (hontoh_glue_fdpath, shared with glue_syscall.c's
 * SYS_renameat2): openat() records the absolute path of every fd it
 * creates, and a dirfd that was never recorded (the plain-open()ed card
 * root, which vfs.c's open() owns) resolves against "/" - on this
 * single-volume VFS any non-alias path maps onto the same card root, so
 * children of an untracked directory fd land on the same files.  Registry
 * entries are reused ring-style; a stale entry can only misdirect within
 * the tape-store paths that recreate their dirfds through openat(), and
 * the lookup re-checks that the fd still answers as a directory.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <ftw.h>

#include "hontoh/fs.h"

#define AT_FDCWD_	-100	/* <fcntl.h> in this sysroot may not spell it */

/* glue_dev.c: the only file-backed mapping this platform can honour
 * (the /dev/fb0 panel buffer).  Weak: glue_stat.c also compiles into
 * builds without the device layer. */
extern void *hontoh_dev_mmap(int fd, size_t length, uint32_t offset) __attribute__((weak));
extern int hontoh_dev_munmap(void *addr, size_t length) __attribute__((weak));

/* Shared with glue_syscall.c (SYS_renameat2); defined below. */
int hontoh_glue_fdpath(int dirfd, const char *path, char *out, size_t cap);

/* ---- glibc versioned stat wrappers --------------------------------------- */

int __xstat(int vers, const char *path, struct stat *st)
{
	(void)vers;	/* glibc _STAT_VER; the VFS layout is the sysroot's */
	return stat(path, st);
}

int __lxstat(int vers, const char *path, struct stat *st)
{
	(void)vers;
	/* No symlinks exist on FAT/exFAT: lstat IS stat here. */
	return stat(path, st);
}

int __fxstat(int vers, int fd, struct stat *st)
{
	(void)vers;
	return fstat(fd, st);
}

int __fxstatat(int vers, int fd, const char *path, struct stat *st, int flags)
{
	char joined[160];

	(void)vers;
	if (flags & AT_EMPTY_PATH)
		return fstat(fd, st);	/* fstatat(fd, "", AT_EMPTY_PATH) */
	if (fd != AT_FDCWD_ && fd != AT_FDCWD && path[0] != '/') {
		if (hontoh_glue_fdpath(fd, path, joined, sizeof(joined)) != 0)
			return -1;
		path = joined;
	}
	if (flags & AT_SYMLINK_NOFOLLOW)
		return __lxstat(0, path, st);
	return stat(path, st);
}

/* ---- dirfd path resolution (the *at family and SYS_renameat2) ---------------- */

#define FD_PATH_MAX 16
#define FD_PATH_LEN 96

static struct {
	int fd;				/* -1 = free slot */
	char path[FD_PATH_LEN];
} g_fdpath[FD_PATH_MAX];
static int g_fdpath_next;

/* Remember the absolute path an openat()ed fd came from (ring reuse). */
static void fdpath_record(int fd, const char *path)
{
	int slot = g_fdpath_next;

	g_fdpath_next = (g_fdpath_next + 1) % FD_PATH_MAX;
	g_fdpath[slot].fd = fd;
	snprintf(g_fdpath[slot].path, sizeof(g_fdpath[slot].path), "%s", path);
}

static int fdpath_lookup(int fd, char *out, size_t cap)
{
	int i;

	for (i = 0; i < FD_PATH_MAX; i++) {
		if (g_fdpath[i].fd == fd) {
			snprintf(out, cap, "%s", g_fdpath[i].path);
			return 1;
		}
	}
	return 0;
}

/*
 * Resolve a *at() (dirfd, name) pair to an absolute VFS path.  Absolute
 * names and AT_FDCWD pass straight through (the VFS resolves them
 * against the cwd); a real dirfd uses its recorded openat() path, or -
 * for fds the glue never saw - the volume root, which is where the
 * plain-open()ed card-root directory fds live on this single-volume VFS.
 */
int hontoh_glue_fdpath(int dirfd, const char *name, char *out, size_t cap)
{
	char base[FD_PATH_LEN];
	struct stat st;

	if (!name || !name[0]) {
		errno = name ? ENOENT : EINVAL;
		return -1;
	}
	if (name[0] == '/' || dirfd == AT_FDCWD_ || dirfd == AT_FDCWD) {
		snprintf(out, cap, "%s", name);
		return 0;
	}
	if (fdpath_lookup(dirfd, base, sizeof(base)) &&
	    fstat(dirfd, &st) == 0 && S_ISDIR(st.st_mode)) {
		/* recorded openat() directory */
	} else if (fstat(dirfd, &st) == 0 && S_ISDIR(st.st_mode)) {
		/* Untracked directory fd: the plain-open()ed card root.
		 * Children resolve against "/" - the flat single-volume
		 * mapping sends them to the same files (see file header). */
		base[0] = '/';
		base[1] = '\0';
	} else if (fstat(dirfd, &st) == 0) {
		errno = ENOTDIR;
		return -1;
	} else {
		return -1;		/* EBADF from fstat */
	}
	if (strcmp(base, "/") == 0)
		snprintf(out, cap, "/%s", name);
	else
		snprintf(out, cap, "%s/%s", base, name);
	return 0;
}

int __xmknod(int vers, const char *path, mode_t mode, dev_t *dev)
{
	(void)vers; (void)path; (void)mode; (void)dev;
	errno = ENOSYS;		/* no device nodes on FAT */
	return -1;
}

/* ---- *at family (dirfds resolved through hontoh_glue_fdpath) --------------- */

int openat(int fd, const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode = 0;
	char joined[160];
	const char *use = path;
	int r;

	if (path[0] != '/' && fd != AT_FDCWD_ && fd != AT_FDCWD) {
		if (hontoh_glue_fdpath(fd, path, joined, sizeof(joined)) != 0)
			return -1;
		use = joined;
	}
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_start(ap, flags);
		mode = va_arg(ap, mode_t);
		va_end(ap);
	}
	r = open(use, flags, mode);
	if (r >= 0 && fd != AT_FDCWD_ && fd != AT_FDCWD)
		fdpath_record(r, use);	/* children of this fd resolve here */
	return r;
}

int mkdirat(int fd, const char *path, mode_t mode)
{
	char joined[160];
	const char *use = path;

	(void)mode;
	if (path[0] != '/' && fd != AT_FDCWD_ && fd != AT_FDCWD) {
		if (hontoh_glue_fdpath(fd, path, joined, sizeof(joined)) != 0)
			return -1;
		use = joined;
	}
	return mkdir(use, 0777);
}

int unlinkat(int fd, const char *path, int flags)
{
	char joined[160];
	const char *use = path;

	if (path[0] != '/' && fd != AT_FDCWD_ && fd != AT_FDCWD) {
		if (hontoh_glue_fdpath(fd, path, joined, sizeof(joined)) != 0)
			return -1;
		use = joined;
	}
	if (flags & AT_REMOVEDIR)
		return rmdir(use);
	return unlink(use);
}

int renameat(int oldfd, const char *oldpath, int newfd, const char *newpath)
{
	char oldbuf[160], newbuf[160];
	const char *oldp = oldpath, *newp = newpath;

	if (oldpath[0] != '/' && oldfd != AT_FDCWD_ && oldfd != AT_FDCWD) {
		if (hontoh_glue_fdpath(oldfd, oldpath, oldbuf,
				       sizeof(oldbuf)) != 0)
			return -1;
		oldp = oldbuf;
	}
	if (newpath[0] != '/' && newfd != AT_FDCWD_ && newfd != AT_FDCWD) {
		if (hontoh_glue_fdpath(newfd, newpath, newbuf,
				       sizeof(newbuf)) != 0)
			return -1;
		newp = newbuf;
	}
	return rename(oldp, newp);
}

int linkat(int oldfd, const char *oldpath, int newfd, const char *newpath, int flags)
{
	(void)oldfd; (void)oldpath; (void)newfd; (void)newpath; (void)flags;
	errno = EOPNOTSUPP;	/* FAT has no hard links */
	return -1;
}

/* ---- 64-bit spellings (translate glibc struct stat64) ---------------------- */

static void stat_to_stat64(struct stat64 *o, const struct stat *i)
{
	memset(o, 0, sizeof(*o));
	o->st_dev = i->st_dev;
	o->st_ino = i->st_ino;
	o->st_mode = i->st_mode;
	o->st_nlink = i->st_nlink;
	o->st_uid = i->st_uid;
	o->st_gid = i->st_gid;
	o->st_rdev = i->st_rdev;
	o->st_size = i->st_size;
	o->st_blksize = i->st_blksize;
	o->st_blocks = i->st_blocks;
	o->st_atime = i->st_atime;
	o->st_mtime = i->st_mtime;
	o->st_ctime = i->st_ctime;
}

int stat64(const char *path, struct stat64 *st)
{
	struct stat tmp;

	if (stat(path, &tmp) != 0)
		return -1;
	stat_to_stat64(st, &tmp);
	return 0;
}

int lstat64(const char *path, struct stat64 *st)
{
	return stat64(path, st);	/* no symlinks on this filesystem */
}

int fstat64(int fd, struct stat64 *st)
{
	struct stat tmp;

	if (fstat(fd, &tmp) != 0)
		return -1;
	stat_to_stat64(st, &tmp);
	return 0;
}

int open64(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode = 0;

	if (flags & (O_CREAT | O_TMPFILE)) {
		va_start(ap, flags);
		mode = va_arg(ap, mode_t);
		va_end(ap);
	}
	return open(path, flags, mode);
}

int ftruncate64(int fd, off64_t length)
{
	if (length > (off64_t)0x7fffffff) {
		errno = EFBIG;	/* VFS offsets are 32-bit (rtos/docs/FS.md) */
		return -1;
	}
	return ftruncate(fd, (off_t)length);
}

ssize_t pread64(int fd, void *buf, size_t count, off64_t offset)
{
	return pread(fd, buf, count, (off_t)offset);
}

ssize_t pwrite64(int fd, const void *buf, size_t count, off64_t offset)
{
	return pwrite(fd, buf, count, (off_t)offset);
}

/*
 * pread/pwrite through lseek: not atomic against other users of the same
 * fd (POSIX would need a VFS pread).  Every player user touches its own
 * fd, so the window is theoretical; noted in PLAYER_PORT.md.
 */
ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
	off_t save = lseek(fd, 0, SEEK_CUR);
	ssize_t r;

	if (save < 0)
		return -1;
	if (lseek(fd, offset, SEEK_SET) < 0)
		return -1;
	r = read(fd, buf, count);
	lseek(fd, save, SEEK_SET);
	return r;
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
	off_t save = lseek(fd, 0, SEEK_CUR);
	ssize_t r;

	if (save < 0)
		return -1;
	if (lseek(fd, offset, SEEK_SET) < 0)
		return -1;
	r = write(fd, buf, count);
	lseek(fd, save, SEEK_SET);
	return r;
}

int fstatvfs(int fd, struct statvfs *buf)
{
	/* One volume exists (the card); its numbers are volume-wide. */
	(void)fd;
	return statvfs("/", buf);
}

/* ---- permissions / times ---------------------------------------------------- */

int chmod(const char *path, mode_t mode)
{
	(void)path; (void)mode;
	return 0;	/* FAT stores no permission bits (see hontoh/fs.h) */
}

int fchmod(int fd, mode_t mode)
{
	(void)fd; (void)mode;
	return 0;
}

int fchown(int fd, uid_t uid, gid_t gid)
{
	(void)fd; (void)uid; (void)gid;
	return 0;	/* single user, single group */
}

int fdatasync(int fd)
{
	/* The VFS is unbuffered; fsync is already a no-op at the FatFs
	 * layer for data that hit the card. */
	return fsync(fd);
}

int utime(const char *path, const struct utimbuf *times)
{
	(void)path; (void)times;
	errno = ENOSYS;	/* setting timestamps is not wired into this VFS */
	return -1;
}

int utimes(const char *path, const struct timeval times[2])
{
	(void)path; (void)times;
	errno = ENOSYS;
	return -1;
}

/* ---- anonymous mmap over the RTOS heap -------------------------------------- */

struct map_rec {
	void *ret;
	void *base;
	size_t len;
};

#define MAX_MAPPINGS 32
static struct map_rec g_maps[MAX_MAPPINGS];

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
	void *p;
	int i;

	(void)addr;
	if (length == 0) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	if (!(flags & MAP_ANONYMOUS) || fd != -1) {
		/*
		 * fd-backed: only /dev/fb0 can be mapped, through the
		 * device layer's hook.  It returns the panel's fixed
		 * buffer regardless of addr (no page tables exist here;
		 * the fb address is the only "mapping" there is), so a
		 * MAP_FIXED request for another address cannot be
		 * honoured and fails instead of being faked.
		 */
		if (flags & MAP_FIXED) {
			errno = ENODEV;
			return MAP_FAILED;
		}
		if (!hontoh_dev_mmap) {
			errno = ENODEV;
			return MAP_FAILED;
		}
		p = hontoh_dev_mmap(fd, length, (uint32_t)offset);
		if (p == MAP_FAILED) {
			if (errno == 0)
				errno = ENODEV;
			return MAP_FAILED;
		}
		for (i = 0; i < MAX_MAPPINGS; i++) {
			if (!g_maps[i].ret) {
				g_maps[i].ret = p;
				g_maps[i].base = p;
				g_maps[i].len = length;
				break;
			}
		}
		return p;
	}
	p = malloc(length);
	if (!p) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	memset(p, 0, length);
	for (i = 0; i < MAX_MAPPINGS; i++) {
		if (!g_maps[i].ret) {
			g_maps[i].ret = p;
			g_maps[i].base = p;
			g_maps[i].len = length;
			break;
		}
	}
	return p;
}

void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset)
{
	if (offset < 0 || offset > 0xffffffffLL) {
		errno = ENODEV;
		return MAP_FAILED;
	}
	return mmap(addr, length, prot, flags, fd, (off_t)offset);
}

int munmap(void *addr, size_t length)
{
	int i;

	for (i = 0; i < MAX_MAPPINGS; i++) {
		if (g_maps[i].ret == addr) {
			/* fd-backed mappings (the fb): the device layer
			 * owns them and nothing is freed; anonymous ones
			 * return to the heap. */
			if (!(hontoh_dev_munmap &&
			      hontoh_dev_munmap(addr, length) == 0))
				free(g_maps[i].base);
			g_maps[i].ret = NULL;
			return 0;
		}
	}
	errno = EINVAL;
	return -1;
}

void *mremap(void *old, size_t oldsz, size_t newsz, int flags, ...)
{
	(void)old; (void)oldsz; (void)newsz; (void)flags;
	errno = ENOSYS;	/* callers keep a realloc-based fallback */
	return MAP_FAILED;
}

int mlock(const void *addr, size_t len)
{
	(void)addr; (void)len;
	return 0;	/* nothing is paged; all RAM is locked by definition */
}

int mlockall(int flags)
{
	(void)flags;
	return 0;
}

int munlock(const void *addr, size_t len)
{
	(void)addr; (void)len;
	return 0;
}

/* ---- allocator information ---------------------------------------------------- */

struct mallinfo mallinfo(void)
{
	struct mallinfo m;

	memset(&m, 0, sizeof(m));
	/* The RTOS heap (rtos/src/runtime/heap.c) keeps no per-size stats;
	 * zeros mean "unknown", never "empty". */
	return m;
}

int mallopt(int param, int value)
{
	(void)param; (void)value;
	return 1;	/* knobs accepted, allocator has no tunables */
}

int posix_memalign(void **memptr, size_t alignment, size_t size)
{
	/* RTOS heap blocks are 8-aligned (rtos/src/runtime/heap.c); larger
	 * alignments are refused rather than silently faked. */
	if (!memptr || alignment == 0 || (alignment & (alignment - 1))) {
		errno = EINVAL;
		return EINVAL;
	}
	if (alignment <= 8) {
		void *p = malloc(size);

		if (!p)
			return ENOMEM;
		*memptr = p;
		return 0;
	}
	return ENOMEM;
}

int posix_fadvise(int fd, off_t offset, off_t len, int advice)
{
	(void)fd; (void)offset; (void)len; (void)advice;
	return 0;	/* readahead hints meaningless over FatFs's direct reads */
}

/* ---- process-level odds and ends ----------------------------------------------- */

extern int hontoh_dev_dup2(int oldfd, int newfd) __attribute__((weak));

int dup2(int oldfd, int newfd)
{
	if (hontoh_dev_dup2)
		return hontoh_dev_dup2(oldfd, newfd);
	/* No fd duplication in this VFS.  Callers (logging redirect, btlog)
	 * treat failure as "leave the streams where they are". */
	(void)oldfd; (void)newfd;
	errno = ENOSYS;
	return -1;
}

int __assert_fail(const char *assertion, const char *file, unsigned int line,
		  const char *function)
{
	printf("assert(%s) failed: %s:%u in %s\n", assertion, file, line,
	       function ? function : "?");
	abort();
	return 0;
}

/* ---- lstat: no symlinks on this filesystem ------------------------------------ */

int lstat(const char *path, struct stat *st)
{
	return stat(path, st);	/* FAT/exFAT has no symlinks (see hontoh/fs.h) */
}

/* ---- 64-bit offsets: same 32-bit VFS, clamped (rtos/docs/FS.md) ---------------- */

off64_t lseek64(int fd, off64_t offset, int whence)
{
	if (offset > (off64_t)0x7fffffff || offset < -(off64_t)0x80000000) {
		errno = EINVAL;
		return -1;
	}
	return (off64_t)lseek(fd, (off_t)offset, whence);
}

int __fxstat64(int vers, int fd, struct stat64 *st)
{
	(void)vers;
	return fstat64(fd, st);
}

int __lxstat64(int vers, const char *path, struct stat64 *st)
{
	(void)vers;
	return stat64(path, st);	/* no symlinks */
}

/* ---- nftw: recursive walk over the VFS ------------------------------------------ */

static int nftw_walk(const char *dir,
		     int (*fn)(const char *, const struct stat *, int, struct FTW *),
		     int depth_first)
{
	DIR *d;
	struct dirent *e;
	char path[HONTOH_FS_MAX_PATH];
	struct stat st;

	if (stat(dir, &st) != 0)
		return -1;
	if (!S_ISDIR(st.st_mode))
		return 0;
	d = opendir(dir);
	if (!d)
		return -1;
	while ((e = readdir(d)) != NULL) {
		size_t n = strlen(dir);

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (n + strlen(e->d_name) + 2 > sizeof(path))
			continue;
		if (n && dir[n - 1] == '/')
			snprintf(path, sizeof(path), "%s%s", dir, e->d_name);
		else
			snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (stat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode) && depth_first) {
			if (nftw_walk(path, fn, 1) != 0) {
				closedir(d);
				return -1;
			}
		}
		{
			struct FTW ftw;
			memset(&ftw, 0, sizeof(ftw));
			if (fn(path, &st, S_ISDIR(st.st_mode) ? FTW_D : FTW_F, &ftw) != 0) {
				closedir(d);
				return -1;
			}
		}
	}
	closedir(d);
	return 0;
}

/*
 * The subset factoryreset needs: full-tree traversal, depth-first with
 * FTW_DEPTH so children are removed before their parent directory.
 * No symlinks exist here, so FTW_PHYS is always honoured.
 */
int nftw(const char *path, int (*fn)(const char *, const struct stat *, int, struct FTW *),
	 int nopenfd, int flags)
{
	(void)nopenfd;
	return nftw_walk(path, fn, (flags & FTW_DEPTH) != 0);
}
