/*
 * Hontoh RTOS - minimal FILE-based stdio over the FatFs VFS.
 *
 * Thin wrappers for the subset of <stdio.h> the ported player code uses:
 * fopen/fclose/fread/fwrite/fseek/ftell/feof/ferror/fflush/remove (rename
 * and stat already live in rtos/src/fs/vfs.c).  Streams are unbuffered:
 * fread()/fwrite() pass straight through to read()/write(), so fflush() is
 * a no-op and data always hits the card immediately.
 *
 * FILE is an opaque type in the toolchain headers; like opendir(), we hand
 * out pointers into a private static table and never touch FILE internals.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>

#include "hontoh/fs.h"

#define VFS_FILE_MAGIC 0x46535444u /* "FSTD" */
#define VFS_STDIO_SLOTS 64

struct vfs_FILE {
	uint32_t magic;
	uint8_t used;
	int fd;
	int eof;
	int err;
};

static struct vfs_FILE g_std[VFS_STDIO_SLOTS];

/* ---- mode string -> open flags ------------------------------------------- */

static int vfs_stdio_mode(const char *mode, int *oflags)
{
	int plus = 0;
	int binary = 0;

	if (!mode || !mode[0]) {
		errno = EINVAL;
		return -1;
	}
	for (; *mode; mode++) {
		switch (*mode) {
		case 'r':
			*oflags = O_RDONLY;
			break;
		case 'w':
			*oflags = O_WRONLY | O_CREAT | O_TRUNC;
			break;
		case 'a':
			*oflags = O_WRONLY | O_CREAT | O_APPEND;
			break;
		case '+':
			plus = 1;
			break;
		case 'b':
			binary = 1;
			break;
		case 'e':
		case 'x':
		case 'c':
			/* e/x/c GNU extensions: ignored */
			break;
		case ',':		/* ",ccs=..." is not supported */
			if (!binary && !plus) {
				errno = EINVAL;
				return -1;
			}
			return 0;
		default:
			errno = EINVAL;
			return -1;
		}
	}
	if (plus) {
		*oflags &= ~(O_RDONLY | O_WRONLY);
		*oflags |= O_RDWR;
	}
	return 0;
}

/* ---- stream table ---------------------------------------------------------- */

static struct vfs_FILE *vfs_stdio_alloc(void)
{
	int i;

	for (i = 0; i < VFS_STDIO_SLOTS; i++) {
		if (!g_std[i].used) {
			memset(&g_std[i], 0, sizeof(g_std[i]));
			g_std[i].magic = VFS_FILE_MAGIC;
			g_std[i].used = 1;
			return &g_std[i];
		}
	}
	errno = EMFILE;
	return NULL;
}

static struct vfs_FILE *vfs_stdio_get(FILE *fp)
{
	struct vfs_FILE *s = (struct vfs_FILE *)fp;

	if (!s || s->magic != VFS_FILE_MAGIC || !s->used) {
		errno = EBADF;
		return NULL;
	}
	return s;
}

/* ---- public API ------------------------------------------------------------- */

FILE *fopen(const char *path, const char *mode)
{
	struct vfs_FILE *s;
	int oflags = O_RDONLY;
	int fd;

	if (vfs_stdio_mode(mode, &oflags) != 0)
		return NULL;
	fd = open(path, oflags, 0600);
	if (fd < 0)
		return NULL;
	s = vfs_stdio_alloc();
	if (!s) {
		close(fd);
		return NULL;
	}
	s->fd = fd;
	return (FILE *)s;
}

int fclose(FILE *fp)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);
	int rc;

	if (!s)
		return -1;
	rc = close(s->fd);
	s->magic = 0;
	s->used = 0;
	return rc;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *fp)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);
	unsigned char *p = (unsigned char *)ptr;
	size_t total, done = 0;

	if (!s || !ptr)
		return 0;
	if (size == 0 || nmemb == 0)
		return 0;
	if (size > (size_t)-1 / nmemb) {
		s->err = 1;
		errno = EINVAL;
		return 0;
	}
	total = size * nmemb;
	while (done < total) {
		ssize_t r = read(s->fd, p + done, total - done);

		if (r < 0) {
			s->err = 1;
			return done / size;
		}
		if (r == 0) {
			s->eof = 1;
			break;
		}
		done += (size_t)r;
	}
	return done / size;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *fp)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);
	const unsigned char *p = (const unsigned char *)ptr;
	size_t total, done = 0;

	if (!s || !ptr)
		return 0;
	if (size == 0 || nmemb == 0)
		return 0;
	if (size > (size_t)-1 / nmemb) {
		s->err = 1;
		errno = EINVAL;
		return 0;
	}
	total = size * nmemb;
	while (done < total) {
		ssize_t w = write(s->fd, p + done, total - done);

		if (w < 0) {
			s->err = 1;
			return done / size;
		}
		done += (size_t)w;
	}
	return done / size;
}

int fseek(FILE *fp, long offset, int whence)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);

	if (!s)
		return -1;
	s->eof = 0;
	if (lseek(s->fd, (off_t)offset, whence) < 0)
		return -1;
	return 0;
}

long ftell(FILE *fp)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);

	if (!s)
		return -1L;
	return (long)lseek(s->fd, 0, SEEK_CUR);
}

int feof(FILE *fp)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);

	return s ? s->eof : 0;
}

int ferror(FILE *fp)
{
	struct vfs_FILE *s = vfs_stdio_get(fp);

	return s ? s->err : 0;
}

void clearerr(FILE *fp)
{
	struct vfs_FILE *s = (struct vfs_FILE *)fp;

	if (s && s->magic == VFS_FILE_MAGIC && s->used) {
		s->eof = 0;
		s->err = 0;
	}
}

int fflush(FILE *fp)
{
	/* Streams are unbuffered: everything already reached the card. */
	if (fp) {
		struct vfs_FILE *s = vfs_stdio_get(fp);

		if (!s)
			return -1;
		if (fsync(s->fd) < 0)
			return -1;
	}
	return 0;
}

int remove(const char *path)
{
	return unlink(path);
}
