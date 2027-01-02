/*
 * Hontoh RTOS player glue - stdio over the VFS and the UART console.
 *
 * The RTOS foundation (rtos/src/fs/stdio_fat.c) owns the core FILE
 * primitives (fopen/fclose/fread/fwrite/fseek/ftell/fflush, unbuffered,
 * over the FatFs VFS); this file provides everything else player code
 * calls - fprintf, fgets, getline, fopencookie/fdopen/fmemopen/
 * open_memstream, fileno, error strings and the console streams.
 *
 * Console: `stdout`/`stderr`/`stdin` are plain FILE* variables (POSIX says
 * they may be reassigned, and the player's logging.c does exactly that).
 * They start pointing at UART-backed console streams; writes through the
 * glue are unbuffered and go via printf.c's putchar() (which maps \n to
 * the terminal's \r\n).
 *
 * Known dead ends (documented in ../docs/PLAYER_PORT.md, not hidden):
 *   - write()/fwrite() to raw descriptors 1 and 2: the VFS reserves fds
 *     0-2 and refuses them, so code that writes to fd 1 directly (the
 *     crash handler, the logging stamp cookie's write callback) drops
 *     output until the VFS learns a console fd.
 *   - fread/fwrite/fclose/fflush/fseek on cookie/memory/fdopen streams:
 *     those primitives live in stdio_fat.c and only recognise its file
 *     streams; these custom streams work with the glue-level calls.
 *
 * struct glue_FILE mirrors the PRIVATE layout of stdio_fat.c's vfs_FILE so
 * glue code can find the fd of a stream stdio_fat.c handed out.  Both
 * files are in this repo; a change there must be mirrored here.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>

#include "hontoh/platform.h"

/* ---- stream identification ---------------------------------------------- */

#define VFS_FILE_MAGIC	0x46535444u	/* "FSTD" - stdio_fat.c file stream */
#define CONS_FILE_MAGIC	0x434F4E53u	/* "CONS" - UART console stream     */
#define COOKIE_MAGIC	0x434F4F4Bu	/* "COOK" - fopencookie stream      */
#define MEM_MAGIC	0x4D454D4Fu	/* "MEMO" - fmemopen/open_memstream */

struct glue_FILE {
	uint32_t magic;
	uint8_t used;
	int fd;			/* console: 0/1/2, file: real fd, else unused */
	int eof;
	int err;
};

_Static_assert(sizeof(struct glue_FILE) == 20,
	       "must match stdio_fat.c's private vfs_FILE layout");

/* ---- console streams ------------------------------------------------------ */

static struct glue_FILE cons_in  = { CONS_FILE_MAGIC, 1, 0, 0, 0 };
static struct glue_FILE cons_out = { CONS_FILE_MAGIC, 1, 1, 0, 0 };
static struct glue_FILE cons_err = { CONS_FILE_MAGIC, 1, 2, 0, 0 };

FILE *stdin  = (FILE *)&cons_in;
FILE *stdout = (FILE *)&cons_out;
FILE *stderr = (FILE *)&cons_err;

static void cons_write(const char *s, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		putchar((unsigned char)s[i]);
}

/* ---- stream dispatch ------------------------------------------------------- */

static struct glue_FILE *as_file(FILE *fp)
{
	struct glue_FILE *s = (struct glue_FILE *)fp;

	if (!s || !s->used) {
		errno = EBADF;
		return NULL;
	}
	return s;
}

static int is_real_file(FILE *fp)
{
	struct glue_FILE *s = (struct glue_FILE *)fp;
	return s && s->used && s->magic == VFS_FILE_MAGIC;
}

static int is_console(FILE *fp)
{
	struct glue_FILE *s = (struct glue_FILE *)fp;
	return s && s->used && s->magic == CONS_FILE_MAGIC;
}

static int pushback_get(FILE *fp);	/* defined with ungetc() below */
static int cookie_write_bytes(FILE *fp, const char *s, size_t n);

/* Push n bytes out of one stream; returns n or -1 with errno set. */
static int stream_write_bytes(FILE *fp, const char *s, size_t n)
{
	struct glue_FILE *g = as_file(fp);
	size_t done = 0;

	if (!g)
		return -1;
	if (g->magic == CONS_FILE_MAGIC) {
		cons_write(s, n);
		return (int)n;
	}
	if (g->magic == COOKIE_MAGIC)
		return cookie_write_bytes(fp, s, n);
	if (g->magic != VFS_FILE_MAGIC) {
		errno = EBADF;
		g->err = 1;
		return -1;
	}
	while (done < n) {
		ssize_t w = write(g->fd, s + done, n - done);

		if (w <= 0) {
			g->err = 1;
			return -1;
		}
		done += (size_t)w;
	}
	return (int)n;
}

/* ---- formatted output ------------------------------------------------------ */

int vfprintf(FILE *fp, const char *fmt, va_list ap)
{
	char stackbuf[1024];
	char *buf = stackbuf;
	va_list ap2;
	int n, rc;

	if (!as_file(fp))
		return -1;
	/* vsnprintf(NULL, 0) measures: rtos/src/runtime/printf.c counts into
	 * a NULL buffer, so long lines are never silently truncated. */
	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap2);
	va_end(ap2);
	if (n < 0)
		return -1;
	if ((size_t)n + 1 > sizeof(stackbuf)) {
		buf = (char *)malloc((size_t)n + 1);
		if (!buf) {
			errno = ENOMEM;
			return -1;
		}
	}
	vsnprintf(buf, (size_t)n + 1, fmt, ap);
	rc = stream_write_bytes(fp, buf, (size_t)n);
	if (buf != stackbuf)
		free(buf);
	return rc;
}

int fprintf(FILE *fp, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vfprintf(fp, fmt, ap);
	va_end(ap);
	return n;
}

int fputs(const char *s, FILE *fp)
{
	if (!as_file(fp) || !s)
		return -1;
	return stream_write_bytes(fp, s, strlen(s));
}

int fputc(int c, FILE *fp)
{
	char ch = (char)c;

	if (!as_file(fp))
		return -1;
	return stream_write_bytes(fp, &ch, 1) == 1 ? (unsigned char)c : -1;
}

/* ---- formatted input -------------------------------------------------------- */

int fgetc(FILE *fp)
{
	struct glue_FILE *g = as_file(fp);
	unsigned char ch;
	ssize_t r;
	int pb;

	if (!g)
		return -1;
	pb = pushback_get(fp);
	if (pb >= 0)
		return pb;
	if (g->magic == CONS_FILE_MAGIC) {
		int c;

		while ((c = x1600_uart_getc()) < 0)
			;	/* blocking console read */
		return c;
	}
	if (g->magic != VFS_FILE_MAGIC) {
		errno = EBADF;
		return -1;
	}
	r = read(g->fd, &ch, 1);
	if (r <= 0) {
		g->eof = 1;
		return -1;
	}
	return ch;
}

char *fgets(char *dst, int size, FILE *fp)
{
	int i = 0;
	int c;

	if (!dst || size < 1 || !as_file(fp))
		return NULL;
	while (i < size - 1) {
		c = fgetc(fp);
		if (c < 0)
			break;
		dst[i++] = (char)c;
		if (c == '\n')
			break;
	}
	if (i == 0)
		return NULL;
	dst[i] = '\0';
	return dst;
}

ssize_t getline(char **lineptr, size_t *n, FILE *fp)
{
	return __getdelim(lineptr, n, '\n', fp);
}

/*
 * The real worker behind glibc's inline getline(): grow the buffer as
 * needed and stop after delim or EOF.  Reads go through fgetc(), which
 * consults the glue pushback (ungetc) first.
 */
ssize_t __getdelim(char **lineptr, size_t *n, int delim, FILE *fp)
{
	size_t cap, len = 0;
	char *buf;
	int c;

	if (!lineptr || !n || !as_file(fp) || !*lineptr || *n == 0) {
		errno = EINVAL;
		return -1;
	}
	buf = *lineptr;
	cap = *n;
	for (;;) {
		c = fgetc(fp);
		if (c < 0)
			break;
		if (len + 2 > cap) {
			size_t ncap = cap < 64 ? 128 : cap * 2;
			char *nb = (char *)realloc(buf, ncap);

			if (!nb) {
				errno = ENOMEM;
				return -1;
			}
			buf = nb;
			cap = ncap;
		}
		buf[len++] = (char)c;
		if (c == delim)
			break;
	}
	if (len == 0)
		return -1;
	buf[len] = '\0';
	*lineptr = buf;
	*n = cap;
	return (ssize_t)len;
}

/* ---- handles ---------------------------------------------------------------- */

int fileno(FILE *fp)
{
	struct glue_FILE *s = (struct glue_FILE *)fp;

	if (!s || !s->used ||
	    (s->magic != VFS_FILE_MAGIC && s->magic != CONS_FILE_MAGIC)) {
		errno = EBADF;
		return -1;
	}
	return s->fd;
}

int setvbuf(FILE *fp, char *buf, int mode, size_t size)
{
	(void)fp; (void)buf; (void)mode; (void)size;
	return 0;	/* every stream is unbuffered (see stdio_fat.c) */
}

void setbuf(FILE *fp, char *buf)
{
	(void)buf;
	setvbuf(fp, NULL, buf ? _IOFBF : _IONBF, 0);
}

void rewind(FILE *fp)
{
	if (is_real_file(fp) || is_console(fp))
		fseek(fp, 0L, SEEK_SET);
}

int fseeko(FILE *fp, off_t offset, int whence)
{
	return fseek(fp, (long)offset, whence);
}

off_t ftello(FILE *fp)
{
	return (off_t)ftell(fp);
}

/* ---- putc/getc family ---------------------------------------------------------
 * glibc's headers turn putc/getc into macros calling these internal
 * symbols; provide them (plus the _unlocked spellings) on top of the
 * glue implementations above. */
#undef putc
#undef getc
#undef putchar
#undef _IO_putc
#undef _IO_getc
#undef putc_unlocked
#undef getc_unlocked

int putc(int c, FILE *fp) { return fputc(c, fp); }
int getc(FILE *fp) { return fgetc(fp); }
int _IO_putc(int c, FILE *fp) { return fputc(c, fp); }
int _IO_getc(FILE *fp) { return fgetc(fp); }
int putc_unlocked(int c, FILE *fp) { return fputc(c, fp); }
int getc_unlocked(FILE *fp) { return fgetc(fp); }
int putchar_unlocked(int c) { return putchar(c); }
int fputc_unlocked(int c, FILE *fp) { return fputc(c, fp); }
int feof_unlocked(FILE *fp) { return feof(fp); }

/* ---- 64-bit spellings (same 32-bit VFS; see glue_stat.c) ----------------------- */

FILE *fopen64(const char *path, const char *mode)
{
	return fopen(path, mode);
}

FILE *freopen(const char *path, const char *mode, FILE *fp)
{
	fclose(fp);
	return fopen(path, mode);
}

FILE *freopen64(const char *path, const char *mode, FILE *fp)
{
	return freopen(path, mode, fp);
}

int fseeko64(FILE *fp, off64_t offset, int whence)
{
	if (offset > (off64_t)0x7fffffff || offset < -(off64_t)0x80000000) {
		errno = EINVAL;
		return -1;
	}
	return fseek(fp, (long)offset, whence);
}

off64_t ftello64(FILE *fp)
{
	return (off64_t)ftell(fp);
}

/* glibc's stdio underflow entry point (reached by some inline getc uses). */
int __uflow(FILE *fp)
{
	return fgetc(fp);
}

/* ---- single-character pushback -------------------------------------------------
 * One byte per stream, honoured by fgetc/fgets/getline in this file.
 * fread() (stdio_fat.c) does not consult it - the single ungetc call
 * site in the player is followed by fgetc/fgets reads only. */
struct pushback {
	FILE *fp;
	int c;
};

static struct pushback g_push[8];

int ungetc(int c, FILE *fp)
{
	int i;

	if (!fp || c < 0) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i < 8; i++) {
		if (!g_push[i].fp || g_push[i].fp == fp) {
			g_push[i].fp = fp;
			g_push[i].c = c;
			return c;
		}
	}
	errno = ENOMEM;
	return -1;
}

static int pushback_get(FILE *fp)
{
	int i;

	for (i = 0; i < 8; i++) {
		if (g_push[i].fp == fp) {
			int c = g_push[i].c;

			g_push[i].fp = NULL;
			return c;
		}
	}
	return -1;
}

/* ---- custom / memory streams -------------------------------------------------
 * glibc's custom-stream API, implemented over the same glue_FILE shell with
 * a trailing payload.  Only glue-level calls reach these (see file header). */

typedef ssize_t (*cookie_read_t)(void *, char *, size_t);
typedef ssize_t (*cookie_write_t)(void *, const char *, size_t);
typedef int (*cookie_seek_t)(void *, off64_t *, int);
typedef int (*cookie_close_t)(void *);

typedef struct {
	struct glue_FILE head;
	void *cookie;
	cookie_read_t read;
	cookie_write_t write;
	cookie_seek_t seek;
	cookie_close_t close;
} cookie_stream_t;

static int cookie_write_bytes(FILE *fp, const char *s, size_t n)
{
	cookie_stream_t *c = (cookie_stream_t *)fp;
	ssize_t r;

	if (!c->write) {
		errno = EBADF;
		c->head.err = 1;
		return -1;
	}
	r = c->write(c->cookie, s, n);
	if (r < 0) {
		c->head.err = 1;
		return -1;
	}
	return (int)r;
}

typedef struct {
	struct glue_FILE head;
	char *base;
	size_t size;
	size_t cap;
	size_t pos;
	char **ptr;		/* open_memstream outputs */
	size_t *sizeloc;
	int owns;
} mem_stream_t;

FILE *fopencookie(void *cookie, const char *mode, cookie_io_functions_t io)
{
	cookie_stream_t *s = (cookie_stream_t *)calloc(1, sizeof(*s));

	(void)mode;
	if (!s) {
		errno = ENOMEM;
		return NULL;
	}
	s->head.magic = COOKIE_MAGIC;
	s->head.used = 1;
	s->head.fd = -1;
	s->cookie = cookie;
	s->read = io.read;
	s->write = io.write;
	s->seek = io.seek;
	s->close = io.close;
	return (FILE *)s;
}

FILE *fmemopen(void *buf, size_t size, const char *mode)
{
	mem_stream_t *s = (mem_stream_t *)calloc(1, sizeof(*s));

	(void)mode;
	if (!s) {
		errno = ENOMEM;
		return NULL;
	}
	s->head.magic = MEM_MAGIC;
	s->head.used = 1;
	s->head.fd = -1;
	s->base = (char *)buf;
	s->size = size;
	s->cap = size;
	return (FILE *)s;
}

FILE *open_memstream(char **ptr, size_t *sizeloc)
{
	mem_stream_t *s;

	if (!ptr || !sizeloc) {
		errno = EINVAL;
		return NULL;
	}
	s = (mem_stream_t *)calloc(1, sizeof(*s));
	if (!s) {
		errno = ENOMEM;
		return NULL;
	}
	s->head.magic = MEM_MAGIC;
	s->head.used = 1;
	s->head.fd = -1;
	s->ptr = ptr;
	s->sizeloc = sizeloc;
	s->owns = 1;
	return (FILE *)s;
}

FILE *fdopen(int fd, const char *mode)
{
	struct glue_FILE *s;

	(void)mode;	/* the VFS is unbuffered and fd-mode aware */
	if (fd < 0) {
		errno = EBADF;
		return NULL;
	}
	s = (struct glue_FILE *)calloc(1, sizeof(*s));
	if (!s) {
		errno = ENOMEM;
		return NULL;
	}
	s->magic = VFS_FILE_MAGIC;
	s->used = 1;
	s->fd = fd;
	return (FILE *)s;
}

/* ---- error strings ----------------------------------------------------------- */

static const char *err_name(int e)
{
	switch (e) {
	case 0: return "Success";
	case EPERM: return "Operation not permitted";
	case ENOENT: return "No such file or directory";
	case ESRCH: return "No such process";
	case EINTR: return "Interrupted system call";
	case EIO: return "I/O error";
	case ENXIO: return "No such device or address";
	case E2BIG: return "Argument list too long";
	case EBADF: return "Bad file descriptor";
	case EAGAIN: return "Resource temporarily unavailable";
	case ENOMEM: return "Out of memory";
	case EACCES: return "Permission denied";
	case EFAULT: return "Bad address";
	case EBUSY: return "Resource busy";
	case EEXIST: return "File exists";
	case EXDEV: return "Cross-device link";
	case ENODEV: return "No such device";
	case ENOTDIR: return "Not a directory";
	case EISDIR: return "Is a directory";
	case EINVAL: return "Invalid argument";
	case EMFILE: return "Too many open files";
	case ENOSPC: return "No space left on device";
	case ESPIPE: return "Invalid seek";
	case EROFS: return "Read-only file system";
	case EMLINK: return "Too many links";
	case ENAMETOOLONG: return "File name too long";
	case ENOSYS: return "Function not implemented";
	case ENOTEMPTY: return "Directory not empty";
	case ELOOP: return "Too many levels of symbolic links";
	case EOVERFLOW: return "Value too large for data type";
	case ETIMEDOUT: return "Connection timed out";
	case ECONNREFUSED: return "Connection refused";
	case EPIPE: return "Broken pipe";
	default: return NULL;
	}
}

char *strerror(int e)
{
	static char buf[64];
	const char *n = err_name(e);

	if (n)
		return (char *)n;
	snprintf(buf, sizeof(buf), "Unknown error %d", e);
	return buf;
}

void perror(const char *s)
{
	if (s && *s)
		fprintf(stderr, "%s: %s\n", s, strerror(errno));
	else
		fprintf(stderr, "%s\n", strerror(errno));
}
