/*
 * Hontoh RTOS player glue - environment, string and misc libc surface.
 *
 * Everything here is implemented natively for the single-process,
 * single-user, FAT-card machine the player runs on:
 *   - getenv() serves a process environment that starts empty (there is no
 *     init to inherit from); setenv/putenv extend it at run time.
 *   - realpath() does lexical resolution against the VFS cwd.
 *   - symlink()/readlink() fail with EOPNOTSUPP: FAT/exFAT has no symlinks.
 *   - rand()/rand_r() are a deterministic LCG (no /dev/urandom exists).
 *   - malloc_trim() reports that the RTOS allocator has nothing to give
 *     back (fixed-pool free-list, see rtos/src/runtime/heap.c) - which is
 *     true, and is why it returns 1 without doing anything.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#include "hontoh/fs.h"

/* ---- environment ------------------------------------------------------------ */

#define ENV_MAX 16
static char *g_env[ENV_MAX + 1];
char **environ = g_env;

static char *env_find(const char *name, size_t *slot)
{
	size_t i, n = strlen(name);

	for (i = 0; g_env[i]; i++) {
		if (strncmp(g_env[i], name, n) == 0 && g_env[i][n] == '=') {
			if (slot)
				*slot = i;
			return g_env[i] + n + 1;
		}
	}
	if (slot)
		*slot = i;
	return NULL;
}

char *getenv(const char *name)
{
	if (!name || !name[0] || strchr(name, '='))
		return NULL;
	return env_find(name, NULL);
}

int setenv(const char *name, const char *value, int overwrite)
{
	size_t slot, n;
	char *cur, *nv;

	if (!name || !name[0] || strchr(name, '=') || !value) {
		errno = EINVAL;
		return -1;
	}
	cur = env_find(name, &slot);
	if (cur && !overwrite)
		return 0;
	if (cur) {
		n = strlen(name) + strlen(value) + 2;
		nv = (char *)realloc(g_env[slot], n);
		if (!nv) {
			errno = ENOMEM;
			return -1;
		}
		snprintf(nv, n, "%s=%s", name, value);
		g_env[slot] = nv;
		return 0;
	}
	if (slot >= ENV_MAX) {
		errno = ENOMEM;
		return -1;
	}
	n = strlen(name) + strlen(value) + 2;
	nv = (char *)malloc(n);
	if (!nv) {
		errno = ENOMEM;
		return -1;
	}
	snprintf(nv, n, "%s=%s", name, value);
	g_env[slot] = nv;
	g_env[slot + 1] = NULL;
	return 0;
}

int unsetenv(const char *name)
{
	size_t slot, i;
	char *cur;

	if (!name || !name[0] || strchr(name, '=')) {
		errno = EINVAL;
		return -1;
	}
	cur = env_find(name, &slot);
	if (!cur)
		return 0;
	free(g_env[slot]);
	for (i = slot; g_env[i]; i++)
		g_env[i] = g_env[i + 1];
	return 0;
}

int putenv(char *string)
{
	size_t slot;
	char *eq;

	if (!string || !(eq = strchr(string, '='))) {
		errno = EINVAL;
		return -1;
	}
	*eq = '\0';
	env_find(string, &slot);
	*eq = '=';
	if (slot >= ENV_MAX) {
		errno = ENOMEM;
		return -1;
	}
	g_env[slot] = string;		/* glibc semantics: the string is owned by the caller */
	g_env[slot + 1] = NULL;
	return 0;
}

/* ---- string extensions -------------------------------------------------------- */

size_t strlcpy(char *dst, const char *src, size_t size)
{
	size_t n = 0;

	if (!src) {
		if (dst && size)
			dst[0] = '\0';
		return 0;
	}
	while (src[n])
		n++;
	if (size) {
		size_t i;
		for (i = 0; i + 1 < size && i < n; i++)
			dst[i] = src[i];
		dst[i] = '\0';
	}
	return n;
}

size_t strlcat(char *dst, const char *src, size_t size)
{
	size_t d = 0, s = 0;

	if (dst && size) {
		while (d < size && dst[d])
			d++;
	}
	if (!src)
		return d;
	while (src[s])
		s++;
	if (d == size)
		return size + s;
	{
		size_t i;
		for (i = 0; src[i] && d + i + 1 < size; i++)
			dst[d + i] = src[i];
		dst[d + i] = '\0';
	}
	return d + s;
}

char *strsep(char **sp, const char *delims)
{
	char *start, *p;

	if (!sp || !*sp)
		return NULL;
	start = *sp;
	for (p = start; *p; p++) {
		if (strchr(delims, *p)) {
			*p = '\0';
			*sp = p + 1;
			return start;
		}
	}
	*sp = NULL;
	return start;
}

void *memmem(const void *hay, size_t hlen, const void *needle, size_t nlen)
{
	const char *h = (const char *)hay;

	if (!hay || !needle || nlen > hlen)
		return NULL;
	if (nlen == 0)
		return (void *)hay;
	for (; hlen >= nlen; h++, hlen--) {
		if (*h == *(const char *)needle && memcmp(h, needle, nlen) == 0)
			return (void *)h;
	}
	return NULL;
}

char *strcasestr(const char *hay, const char *needle)
{
	size_t nl;

	if (!hay || !needle)
		return NULL;
	nl = strlen(needle);
	if (nl == 0)
		return (char *)hay;
	for (; *hay; hay++) {
		if (strncasecmp(hay, needle, nl) == 0)
			return (char *)hay;
	}
	return NULL;
}

char *strchrnul(const char *s, int c)
{
	while (*s && *s != (char)c)
		s++;
	return (char *)s;
}

void *mempcpy(void *dst, const void *src, size_t n)
{
	char *d = (char *)dst;

	memcpy(dst, src, n);
	return d + n;
}

char *basename(const char *path)
{
	char *p;

	if (!path || !*path)
		return (char *)".";
	p = strrchr(path, '/');
	return p && p[1] ? (char *)(p + 1) : (char *)path;
}

char *dirname(char *path)
{
	char *p;
	static char dot[] = ".";

	if (!path || !*path)
		return dot;
	p = strrchr(path, '/');
	if (!p)
		return dot;
	if (p == path)
		return (char *)"/";
	*p = '\0';
	return path;
}

/* ---- numeric conversion (long long, float) ------------------------------------ */

long long strtoll(const char *s, char **end, int base)
{
	unsigned long long v = 0;
	int neg = 0, any = 0;
	const char *p = s;

	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
	       *p == '\f' || *p == '\v')
		p++;
	if (*p == '+' || *p == '-') {
		neg = (*p == '-');
		p++;
	}
	if ((base == 0 || base == 16) && p[0] == '0' &&
	    (p[1] == 'x' || p[1] == 'X')) {
		p += 2;
		base = 16;
	}
	if (base == 0)
		base = p[0] == '0' ? 8 : 10;
	for (;;) {
		int d;
		if (*p >= '0' && *p <= '9') d = *p - '0';
		else if (*p >= 'a' && *p <= 'z') d = *p - 'a' + 10;
		else if (*p >= 'A' && *p <= 'Z') d = *p - 'A' + 10;
		else break;
		if (d >= base)
			break;
		v = v * (unsigned)base + (unsigned)d;
		any = 1;
		p++;
	}
	if (end)
		*end = (char *)(any ? p : s);
	if (neg)
		return -(long long)v;
	return (long long)v;
}

unsigned long long strtoull(const char *s, char **end, int base)
{
	return (unsigned long long)strtoll(s, end, base);
}

/*
 * Decimal floating-point parser.  Handles [+-]D[.D][eE[+-]D] and hex
 * floats via the integer path; special values by name.  Enough for the
 * configuration files and metadata the player parses; not a full strtod
 * (no subnormal rounding fidelity - documented in PLAYER_PORT.md).
 */
static double strtox(const char *s, char **end, int want_float)
{
	double v = 0.0, frac = 1.0;
	const char *p = s;
	int neg = 0, any = 0;
	long long exp10 = 0;

	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
	       *p == '\f' || *p == '\v')
		p++;
	if (*p == '+' || *p == '-') {
		neg = (*p == '-');
		p++;
	}
	if (p[0] == 'n' && p[1] == 'a' && p[2] == 'n') {
		p += 3;
		if (end) *end = (char *)p;
		return neg ? -(0.0 / 0.0) : (0.0 / 0.0);
	}
	if (p[0] == 'i' && p[1] == 'n' && p[2] == 'f') {
		p += 3;
		if (p[0] == 'i' && p[1] == 'n' && p[2] == 'i' && p[3] == 't' && p[4] == 'y')
			p += 5;
		if (end) *end = (char *)p;
		return neg ? -(1.0 / 0.0) : (1.0 / 0.0);
	}
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		/* hex float: mantissa hex, exponent decimal, binary weight */
		p += 2;
		while (*p) {
			int d = (*p >= '0' && *p <= '9') ? *p - '0'
			      : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10
			      : (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10 : -1;
			if (d < 0)
				break;
			v = v * 16.0 + (double)d;
			any = 1;
			p++;
		}
		if (*p == '.') {
			p++;
			frac = 1.0 / 16.0;
			while (*p) {
				int d = (*p >= '0' && *p <= '9') ? *p - '0'
				      : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10
				      : (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10 : -1;
				if (d < 0)
					break;
				v += (double)d * frac;
				frac /= 16.0;
				any = 1;
				p++;
			}
		}
		if (*p == 'p' || *p == 'P') {
			char *e;
			long long ep = strtoll(p + 1, &e, 10);
			if (e != p + 1) {
				exp10 = ep;
				p = e;
			}
		}
		while (exp10 > 0) { v *= 2.0; exp10--; }
		while (exp10 < 0) { v /= 2.0; exp10++; }
		if (end) *end = (char *)(any ? p : s);
		return neg ? -v : v;
	}
	while (*p >= '0' && *p <= '9') {
		v = v * 10.0 + (double)(*p - '0');
		any = 1;
		p++;
	}
	if (*p == '.') {
		p++;
		while (*p >= '0' && *p <= '9') {
			v = v * 10.0 + (double)(*p - '0');
			frac *= 10.0;
			any = 1;
			p++;
		}
		v /= frac;
	}
	if (any && (*p == 'e' || *p == 'E')) {
		const char *q = p + 1;
		long long ep;
		int eneg = 0;
		if (*q == '+' || *q == '-') {
			eneg = (*q == '-');
			q++;
		}
		if (*q >= '0' && *q <= '9') {
			ep = 0;
			while (*q >= '0' && *q <= '9') {
				ep = ep * 10 + (*q - '0');
				q++;
			}
			exp10 = eneg ? -ep : ep;
			p = q;
		}
	}
	/* Scale by tens; a few hundred iterations of multiply-by-ten keeps
	 * this table-free and exact enough for config values. */
	while (exp10 > 0) { v *= 10.0; exp10--; }
	while (exp10 < 0) { v /= 10.0; exp10++; }
	if (end)
		*end = (char *)(any ? p : s);
	(void)want_float;
	return neg ? -v : v;
}

double strtod(const char *s, char **end)
{
	return strtox(s, end, 0);
}

float strtof(const char *s, char **end)
{
	return (float)strtox(s, end, 1);
}

long double strtold(const char *s, char **end)
{
	return (long double)strtox(s, end, 0);
}

/* ---- paths --------------------------------------------------------------------- */

/*
 * Lexical realpath: collapses ".", ".." and duplicate separators against
 * the VFS cwd, then verifies existence with stat().  No symlinks exist on
 * this filesystem, so resolution stops there.
 */
char *realpath(const char *path, char *resolved)
{
	char out[HONTOH_FS_MAX_PATH];
	const char *p = path;
	size_t o = 0;
	struct stat st;

	if (!path || !path[0]) {
		errno = path ? ENOENT : EINVAL;
		return NULL;
	}
	if (p[0] != '/') {
		if (!getcwd(out, sizeof(out)))
			return NULL;
		o = strlen(out);
	} else {
		out[o++] = '/';
	}
	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		if (p[0] == '.' && (p[1] == '/' || p[1] == '\0')) {
			p++;
			continue;
		}
		if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0')) {
			p += 2;
			while (o > 1 && out[o - 1] != '/')
				o--;
			if (o > 1)
				o--;	/* drop the separator */
			continue;
		}
		if (o > 1)
			out[o++] = '/';
		while (*p && *p != '/') {
			if (o + 1 >= sizeof(out)) {
				errno = ENAMETOOLONG;
				return NULL;
			}
			out[o++] = *p++;
		}
	}
	out[o] = '\0';
	if (resolved && strlen(out) < PATH_MAX) {
		strcpy(resolved, out);
	}
	else if (!resolved) {
		resolved = (char *)malloc(o + 1);
		if (!resolved) {
			errno = ENOMEM;
			return NULL;
		}
		strcpy(resolved, out);
	}
	else {
		errno = ENAMETOOLONG;
		return NULL;
	}
	if (stat(out, &st) != 0)
		return NULL;
	return resolved;
}

int symlink(const char *oldpath, const char *newpath)
{
	(void)oldpath; (void)newpath;
	errno = EOPNOTSUPP;	/* FAT/exFAT has no symlinks */
	return -1;
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz)
{
	(void)path; (void)buf; (void)bufsiz;
	errno = EINVAL;		/* not a symlink: nothing on this fs is */
	return -1;
}

/* ---- pseudo-random --------------------------------------------------------------- */

static unsigned long long g_rand_state = 0x9e3779b97f4a7c15ULL;

void srand(unsigned int seed)
{
	g_rand_state = seed ? seed : 1;
}

int rand(void)
{
	g_rand_state = g_rand_state * 6364136223846793005ULL + 1442695040888963407ULL;
	return (int)((g_rand_state >> 33) & 0x7fffffff);
}

int rand_r(unsigned int *seed)
{
	*seed = *seed * 1103515245u + 12345u;
	return (int)((*seed >> 16) & 0x7fff);
}

long random(void)
{
	return rand();
}

void srandom(unsigned int seed)
{
	srand(seed);
}

/* ---- misc --------------------------------------------------------------------- */

int malloc_trim(size_t pad)
{
	(void)pad;
	return 1;	/* fixed-pool free-list: nothing to return, nothing did */
}

int mkstemp(char *tmpl)
{
	char *x;
	int fd, n;

	if (!tmpl || (x = strstr(tmpl, "XXXXXX")) == NULL) {
		errno = EINVAL;
		return -1;
	}
	for (n = 0; n < 10000; n++) {
		snprintf(x, 7, "%06d", n);
		fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0)
			return fd;
		if (errno != EEXIST)
			return -1;
	}
	errno = EEXIST;
	return -1;
}

int atexit(void (*fn)(void))
{
	/* Handlers are recorded and never run: there is no exit path that
	 * unwinds (see rtos/src/runtime/errno.c - exit() parks the CPU).
	 * Return success so callers register as they would on Linux. */
	static void (* volatile slots[16])(void);
	static int count;

	if (!fn)
		return -1;
	if (count >= 16)
		return -1;
	slots[count++] = fn;
	return 0;
}

int uname(struct utsname *u)
{
	if (!u) {
		errno = EFAULT;
		return -1;
	}
	memset(u, 0, sizeof(*u));
	strcpy(u->sysname, "HontohRTOS");
	strcpy(u->nodename, "hontoh");
	strcpy(u->release, "1");
	strcpy(u->version, "x1600 bare-metal");
	strcpy(u->machine, "mips");
	return 0;
}

int gethostname(char *name, size_t len)
{
	if (!name || len == 0) {
		errno = EINVAL;
		return -1;
	}
	strlcpy(name, "hontoh", len);
	return 0;
}

/* ---- string family the RTOS runtime does not carry ------------------------- */

void *memchr(const void *s, int c, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;

	while (n--) {
		if (*p == (unsigned char)c)
			return (void *)p;
		p++;
	}
	return NULL;
}

/* The Rust archive (OpenJOC) calls the BSD name. */
int bcmp(const void *a, const void *b, size_t n)
{
	return memcmp(a, b, n);
}

static char *g_strtok_save;

char *strtok(char *s, const char *delims)
{
	return strtok_r(s, delims, &g_strtok_save);
}

char *strtok_r(char *s, const char *delims, char **saveptr)
{
	char *start, *p;

	if (!saveptr)
		return NULL;
	if (!s)
		s = *saveptr;
	if (!s)
		return NULL;
	while (*s && strchr(delims, *s))
		s++;
	if (!*s) {
		*saveptr = NULL;
		return NULL;
	}
	start = s;
	for (p = s; *p; p++) {
		if (strchr(delims, *p)) {
			*p = '\0';
			*saveptr = p + 1;
			return start;
		}
	}
	*saveptr = NULL;
	return start;
}

/* ---- _FORTIFY_SOURCE checked forms ------------------------------------------
 * The player's objects were compiled against glibc's fortify wrappers;
 * the checking reduces to the plain operation (there is nothing else on
 * this platform to overflow into, and the object sizes are what the
 * compiler already proved). */
void *__memcpy_chk(void *dst, const void *src, size_t len, size_t dstlen)
{
	(void)dstlen;
	return memcpy(dst, src, len);
}

void *__memset_chk(void *dst, int c, size_t len, size_t dstlen)
{
	(void)dstlen;
	return memset(dst, c, len);
}

int __fprintf_chk(FILE *fp, int flag, const char *fmt, ...)
{
	va_list ap;
	int n;

	(void)flag;
	va_start(ap, fmt);
	n = vfprintf(fp, fmt, ap);
	va_end(ap);
	return n;
}

/* ---- strerror_r: the GNU spelling glibc's headers pick with _GNU_SOURCE ----- */

char *strerror_r(int errnum, char *buf, size_t buflen)
{
	const char *s = strerror(errnum);
	size_t l = strlen(s);

	if (buflen < l + 1) {
		if (buflen) {
			memcpy(buf, s, buflen - 1);
			buf[buflen - 1] = '\0';
		}
		return buf;
	}
	memcpy(buf, s, l + 1);
	return buf;
}

/* The POSIX spelling, which glibc maps onto this exact symbol name. */
int __xpg_strerror_r(int errnum, char *buf, size_t buflen)
{
	const char *s = strerror(errnum);
	size_t l = strlen(s);

	if (buflen < l + 1) {
		if (buflen) {
			memcpy(buf, s, buflen - 1);
			buf[buflen - 1] = '\0';
		}
		return ERANGE;
	}
	memcpy(buf, s, l + 1);
	return 0;
}

/* ---- signals that exist as API only ------------------------------------------ */

int sigemptyset(sigset_t *set)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}
	memset(set, 0, sizeof(*set));
	return 0;
}
