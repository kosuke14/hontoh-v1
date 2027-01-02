/*
 * Host test for the HONTOHAS1 asset filesystem (rtos/src/fs/assetfs.c).
 *
 * NOT part of the firmware build (the rtos Makefile compiles only
 * tests/selftest.c).  Run on a POSIX host from the rtos/ directory:
 *
 *   python3 tools/mk_asset_image.py --selftest
 *   cc -O2 -Wall -Wextra -I include -o /tmp/assetfs_host_test \
 *      tests/assetfs_host_test.c src/fs/assetfs.c \
 *      ../sonix-player/src/system/image/tinfl.c
 *   /tmp/assetfs_host_test
 *
 * The test packs a small tree with the Python tool, emulates the
 * SPI-NAND driver (hontoh/nand.h hooks) over an in-memory chip, and
 * exercises the real C parser, lookup, read, seek and directory paths
 * through mini-dispatchers that mirror the vfs.c hook contract (1 =
 * served, 0 = fall through, -1 = error).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <dirent.h>
#include <sys/stat.h>

#include "hontoh/nand.h"
#include "hontoh/assetfs.h"

#define NEON_PAYLOAD "NEON-FONT-PAYLOAD-0123456789"
#define NEON_LEN (sizeof(NEON_PAYLOAD) - 1)

/* ---- fake SPI-NAND: one big in-memory chip ----------------------------- */

#define NAND_BLOCK 131072u
static uint8_t *nand_mem;
static uint64_t nand_size;

int x1600_nand_init(void) { return 0; }
int x1600_nand_ready(void) { return 1; }
uint32_t x1600_nand_page_size(void) { return 2048u; }
uint32_t x1600_nand_block_size(void) { return NAND_BLOCK; }
uint64_t x1600_nand_total_size(void) { return nand_size; }

int x1600_nand_read(uint32_t byte_off, void *buf, size_t len)
{
	if ((uint64_t)byte_off + len > nand_size)
		return XNAND_EINVAL;
	memcpy(buf, nand_mem + byte_off, len);
	return 0;
}

int x1600_nand_block_isbad(uint32_t byte_off)
{
	(void)byte_off;
	return 0;		/* all blocks good */
}

int x1600_nand_page_read(uint32_t page, void *main, void *oob)
{
	if (main)
		memcpy(main, nand_mem + page * 2048u, 2048u);
	if (oob)
		memset(oob, 0xff, 64u);
	return 0;
}

/* ---- mini-VFS dispatchers (mirror rtos/src/fs/vfs.c) -------------------- */

static int is_asset_fd(int fd)
{
	return fd >= HONTOH_ASSET_FD_BASE &&
	       fd < HONTOH_ASSET_FD_BASE + HONTOH_ASSET_MAX_FD;
}

int open(const char *path, int flags, ...);
int open(const char *path, int flags, ...)
{
	int afd = -1;

	if (hontoh_assetfs_open(path, flags, &afd) == 1)
		return afd;
	if (hontoh_assetfs_is_mounted()) {
		errno = EBADF;
		return -1;
	}
	{
		mode_t mode = 0;
		va_list ap;

		if (flags & O_CREAT) {
			__builtin_va_start(ap, flags);
			mode = __builtin_va_arg(ap, mode_t);
			__builtin_va_end(ap);
		}
		return (int)syscall(SYS_openat, (int)AT_FDCWD, path, flags,
				    (unsigned int)mode);
	}
}

ssize_t read(int fd, void *buf, size_t count);
ssize_t read(int fd, void *buf, size_t count)
{
	ssize_t out = -1;

	if (is_asset_fd(fd))
		return hontoh_assetfs_read(fd, buf, count, &out) == 1 ?
		       out : (ssize_t)-1;
	return (ssize_t)syscall(SYS_read, fd, buf, count);
}

off_t lseek(int fd, off_t offset, int whence);
off_t lseek(int fd, off_t offset, int whence)
{
	off_t out = -1;

	if (is_asset_fd(fd))
		return hontoh_assetfs_lseek(fd, offset, whence, &out) == 1 ?
		       out : (off_t)-1;
	return (off_t)syscall(SYS_lseek, fd, offset, whence);
}

int close(int fd);
int close(int fd)
{
	int rc = -1;

	if (is_asset_fd(fd))
		return hontoh_assetfs_close(fd, &rc) == 1 ? rc : -1;
	return (int)syscall(SYS_close, fd);
}

int fstat(int fd, struct stat *st);
int fstat(int fd, struct stat *st)
{
	if (is_asset_fd(fd))
		return hontoh_assetfs_fstat(fd, st) == 1 ? 0 : -1;
	return (int)syscall(SYS_fstat, fd, st);
}

/* stat/access come from assetfs.c (hook contract: 0 = fall through);
 * here the "fall through" ends at an empty card => ENOENT. */
int stat(const char *path, struct stat *st);
int stat(const char *path, struct stat *st)
{
	return hontoh_assetfs_stat(path, st) == 1 ? 0 : -1;
}

int access(const char *path, int amode);
int access(const char *path, int amode)
{
	return hontoh_assetfs_access(path, amode) == 1 ? 0 : -1;
}

DIR *opendir(const char *path);
DIR *opendir(const char *path)
{
	void *out = NULL;

	return hontoh_assetfs_opendir(path, &out) == 1 ? (DIR *)out : NULL;
}

/* directory streams: in the firmware these dispatch through vfs.c; here
 * every stream is an assetfs stream, so never fall back to libc (its
 * readdir would deref our static stream objects). */
struct dirent *readdir(DIR *dir);
struct dirent *readdir(DIR *dir)
{
	struct dirent *out = NULL;

	return hontoh_assetfs_readdir(dir, &out) == 1 ? out : NULL;
}

int closedir(DIR *dir);
int closedir(DIR *dir)
{
	int rc = -1;

	return hontoh_assetfs_closedir(dir, &rc) == 1 ? rc : -1;
}

/* ---- test scaffolding ---------------------------------------------------- */

static int fails;

static void check(const char *name, int cond)
{
	printf("  %-52s %s\n", name, cond ? "ok" : "FAIL");
	if (!cond)
		fails++;
}

static void write_file(const char *path, const char *data)
{
	FILE *f = fopen(path, "wb");

	if (!f) {
		perror(path);
		exit(2);
	}
	fwrite(data, 1, strlen(data), f);
	fclose(f);
}

static int read_all(int fd, size_t size, char *buf)
{
	size_t done = 0;

	while (done < size) {
		ssize_t r = read(fd, buf + done, size - done);

		if (r <= 0)
			return -1;
		done += (size_t)r;
	}
	return (done == size) ? 0 : -1;
}

int main(void)
{
	char cmd[512];
	char buf[4096];
	struct stat st;
	DIR *d;
	struct dirent *de;
	int fd, names_seen;
	FILE *imgf;
	long imglen;
	static uint8_t imgbuf[1 << 20];

	if (system("rm -rf /tmp/hontoh-assetfs-test && "
		   "mkdir -p /tmp/hontoh-assetfs-test/root/sonix/fonts "
		   "/tmp/hontoh-assetfs-test/root/sonix/languages") != 0)
		return 2;

	write_file("/tmp/hontoh-assetfs-test/root/sonix/fonts/Neon.ttf",
		   NEON_PAYLOAD);
	write_file("/tmp/hontoh-assetfs-test/root/sonix/fonts/Zig.ttf", "");
	write_file("/tmp/hontoh-assetfs-test/root/sonix/languages/en.json",
		   "{\"greeting\":\"hello\"}");
	write_file("/tmp/hontoh-assetfs-test/root/sonix/languages/ja.json",
		   "{\"greeting\":\"konnichiwa\"}");

	snprintf(cmd, sizeof(cmd),
		 "python3 tools/mk_asset_image.py --root "
		 "/tmp/hontoh-assetfs-test/root --prefix /usr/resource "
		 "--out /tmp/hontoh-assetfs-test/assets.img "
		 "--compress-max-size 1024 >/dev/null");
	if (system(cmd) != 0) {
		fprintf(stderr, "mk_asset_image failed (run from rtos/)\n");
		return 2;
	}

	imgf = fopen("/tmp/hontoh-assetfs-test/assets.img", "rb");
	if (!imgf) {
		perror("image");
		return 2;
	}
	imglen = (long)fread(imgbuf, 1, sizeof(imgbuf), imgf);
	fclose(imgf);
	if (imglen <= 0)
		return 2;

	/* Fake chip with the archive at the stock default base (start of
	 * the rootfs partition). */
	nand_size = HONTOH_ASSET_BASE_DEFAULT + NAND_BLOCK;
	nand_mem = calloc(1, nand_size);
	if (!nand_mem)
		return 2;
	memcpy(nand_mem + HONTOH_ASSET_BASE_DEFAULT, imgbuf, (size_t)imglen);
	printf("image: %ld bytes at 0x%08x of a %llu-byte fake NAND\n",
	       imglen, (unsigned)HONTOH_ASSET_BASE_DEFAULT,
	       (unsigned long long)nand_size);

	printf("init (default base):\n");
	check("mount at default base", hontoh_assetfs_init() == 0);
	check("is_mounted", hontoh_assetfs_is_mounted() == 1);
	check("base recorded",
	      hontoh_assetfs_get_base() == HONTOH_ASSET_BASE_DEFAULT);
	check("init is idempotent", hontoh_assetfs_init() == 0);

	printf("stat/access:\n");
	check("stat root dir",
	      stat("/usr/resource", &st) == 0 && S_ISDIR(st.st_mode));
	check("stat fonts dir",
	      stat("/usr/resource/sonix/fonts", &st) == 0 &&
	      S_ISDIR(st.st_mode));
	check("stat Neon.ttf",
	      stat("/usr/resource/sonix/fonts/Neon.ttf", &st) == 0 &&
	      S_ISREG(st.st_mode) && st.st_size == (off_t)NEON_LEN);
	check("stat empty file",
	      stat("/usr/resource/sonix/fonts/Zig.ttf", &st) == 0 &&
	      st.st_size == 0);
	check("stat missing under prefix",
	      stat("/usr/resource/nope.bin", &st) == -1);
	check("stat outside prefix not claimed",
	      stat("/somewhere/else.bin", &st) == -1);
	check("access F_OK",
	      access("/usr/resource/sonix/fonts/Neon.ttf", 0) == 0);
	check("access R_OK",
	      access("/usr/resource/sonix/fonts/Neon.ttf", 4) == 0);
	check("access W_OK denied",
	      access("/usr/resource/sonix/fonts/Neon.ttf", 2) == -1);

	printf("open/read/lseek/fstat:\n");
	fd = open("/usr/resource/sonix/fonts/Neon.ttf", O_RDONLY);
	check("open", fd >= 0);
	check("fd in asset range", fd >= HONTOH_ASSET_FD_BASE);
	memset(buf, 0, sizeof(buf));
	check("compressed read clamps to EOF",
	      read(fd, buf, 64) == (ssize_t)NEON_LEN &&
	      memcmp(buf, NEON_PAYLOAD, NEON_LEN) == 0);
	check("read at EOF", read(fd, buf, 1) == 0);
	check("seek back + read_all",
	      lseek(fd, 0, SEEK_SET) == 0 &&
	      read_all(fd, NEON_LEN, buf) == 0 &&
	      memcmp(buf, NEON_PAYLOAD, NEON_LEN) == 0);
	check("read at EOF after read_all", read(fd, buf, 1) == 0);
	check("lseek SEEK_SET + read",
	      lseek(fd, 5, SEEK_SET) == 5 && read(fd, buf, 4) == 4 &&
	      memcmp(buf, "FONT", 4) == 0);
	check("lseek SEEK_END", lseek(fd, 0, SEEK_END) == (off_t)NEON_LEN);
	check("lseek negative fails", lseek(fd, -1, SEEK_SET) == -1);
	check("fstat size",
	      fstat(fd, &st) == 0 && st.st_size == (off_t)NEON_LEN &&
	      S_ISREG(st.st_mode));
	check("close", close(fd) == 0);
	check("read on closed fd fails", read(fd, buf, 1) == -1);
	check("open without close is fine",
	      (fd = open("/usr/resource/sonix/languages/en.json",
			 O_RDONLY)) >= 0);
	check("small file roundtrip",
	      read_all(fd, 19, buf) == 0 &&
	      memcmp(buf, "{\"greeting\":\"hello\"}", 19) == 0);
	check("close second fd", close(fd) == 0);
	fd = open("/usr/resource/sonix/fonts", O_RDONLY);
	check("open dir fd", fd >= 0);
	check("read on dir fails EISDIR",
	      read(fd, buf, 1) == -1 && errno == EISDIR);
	check("lseek on dir fails ESPIPE", lseek(fd, 0, SEEK_SET) == -1);
	check("close dir fd", close(fd) == 0);

	printf("opendir/readdir:\n");
	d = opendir("/usr/resource/sonix/fonts");
	check("opendir fonts", d != NULL);
	names_seen = 0;
	while (d && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, "Neon.ttf") == 0 &&
		    de->d_type == DT_REG)
			names_seen |= 1;
		if (strcmp(de->d_name, "Zig.ttf") == 0 &&
		    de->d_type == DT_REG)
			names_seen |= 2;
	}
	check("fonts lists Neon.ttf + Zig.ttf", names_seen == 3);
	{
		int rc2 = -1;

		check("closedir", hontoh_assetfs_closedir(d, &rc2) == 1 &&
		      rc2 == 0);
	}
	/* hook contract on a closed stream: "not ours" (0) -> the VFS
	 * falls through and reports EBADF */
	{
		struct dirent *de2 = NULL;
		int rc2 = -1;

		check("readdir hook on closed stream",
		      hontoh_assetfs_readdir(d, &de2) == 0);
		check("closedir hook on closed stream",
		      hontoh_assetfs_closedir(d, &rc2) == 0);
	}

	d = opendir("/usr/resource");
	check("opendir prefix root", d != NULL);
	names_seen = 0;
	while (d && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, "sonix") == 0 && de->d_type == DT_DIR)
			names_seen = 1;
	}
	check("root lists sonix as dir", names_seen == 1);
	if (d) {
		int rc2 = -1;

		hontoh_assetfs_closedir(d, &rc2);
	}

	check("opendir of a file fails ENOTDIR",
	      opendir("/usr/resource/sonix/fonts/Neon.ttf") == NULL);

	/* mid-level listing: two implicit dirs, no files at this level */
	d = opendir("/usr/resource/sonix");
	check("opendir sonix", d != NULL);
	names_seen = 0;
	while (d && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, "fonts") == 0 && de->d_type == DT_DIR)
			names_seen |= 1;
		if (strcmp(de->d_name, "languages") == 0 &&
		    de->d_type == DT_DIR)
			names_seen |= 2;
	}
	check("sonix lists fonts + languages as dirs", names_seen == 3);
	if (d) {
		int rc2 = -1;

		hontoh_assetfs_closedir(d, &rc2);
	}
	check("rewinddir hook on fresh stream",
	      opendir("/usr/resource/sonix") != NULL);

	/* Second mount: archive moved to offset 0, base override points
	 * the scan there (set_base rounds to a block boundary). */
	printf("init (scan fallback):\n");
	hontoh_assetfs_shutdown();
	memcpy(nand_mem, imgbuf, (size_t)imglen);	/* now at offset 0 */
	hontoh_assetfs_set_base(1);			/* -> block 0 */
	check("mount from scan", hontoh_assetfs_init() == 0);
	check("base recorded", hontoh_assetfs_get_base() == 0);
	fd = open("/usr/resource/sonix/languages/ja.json", O_RDONLY);
	check("read after rescan",
	      fd >= 0 && read_all(fd, 25, buf) == 0 &&
	      memcmp(buf, "{\"greeting\":\"konnichiwa\"}", 25) == 0);
	if (fd >= 0)
		close(fd);

	printf("summary: %s (%d failures)\n", fails ? "FAILED" : "PASSED",
	       fails);
	hontoh_assetfs_shutdown();
	free(nand_mem);
	return fails ? 1 : 0;
}
