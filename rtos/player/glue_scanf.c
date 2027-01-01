/*
 * Hontoh RTOS player glue - scanf family over the glue stdio.
 *
 * A real (if compact) subset: conversions %d %i %u %o %x %X %c %s %[set]
 * %n %%, float %a %e %f %g with width and the h/l/ll/z length modifiers.
 * What is deliberately absent: allocation (%m), wide conversions and
 * locale grouping - none of the player's parsing needs them; anything
 * else degrades to a conversion failure, not a wrong value.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

struct scn_ctx {
	FILE *fp;
	const char *str;	/* NULL when reading from a stream */
	int peeked;
	int peek;
	int nread;
};

static int scn_get(struct scn_ctx *c)
{
	int ch;

	if (c->peeked) {
		c->peeked = 0;
		c->nread++;
		return c->peek;
	}
	if (c->str) {
		ch = (unsigned char)*c->str;
		if (ch == '\0')
			return -1;
		c->str++;
		c->nread++;
		return ch;
	}
	ch = fgetc(c->fp);
	if (ch >= 0)
		c->nread++;
	return ch;
}

static void scn_unget(struct scn_ctx *c, int ch)
{
	if (ch < 0)
		return;
	if (c->str) {
		c->str--;
	} else {
		ungetc(ch, c->fp);	/* glue pushback, see glue_stdio.c */
	}
	c->nread--;
}

static long long scan_int(struct scn_ctx *c, int base, int unsign, int lmod,
			  int width, int *ok)
{
	unsigned long long v = 0;
	int neg = 0, any = 0, ch, ndig = 0;

	while (width != 0 && (ch = scn_get(c)) >= 0 && isspace(ch))
		width -= (width > 0);
	if (ch >= 0)
		scn_unget(c, ch);

	if (width != 0) {
		ch = scn_get(c);
		if (ch == '+' || ch == '-') {
			neg = (ch == '-');
			width -= (width > 0);
		} else {
			scn_unget(c, ch);
		}
	}
	if ((base == 16 || base == 0) && width != 0) {
		ch = scn_get(c);
		if (ch == '0') {
			any = 1;
			width -= (width > 0);
			ch = scn_get(c);
			if (ch == 'x' || ch == 'X') {
				base = 16;
				width -= (width > 0);
			} else {
				scn_unget(c, ch);
				if (base == 0)
					base = 8;
			}
			ndig = 1;
		} else {
			scn_unget(c, ch);
		}
	}
	if (base == 0)
		base = 10;

	for (;;) {
		int d;

		if (width == 0)
			break;
		ch = scn_get(c);
		if (ch < 0)
			break;
		if (ch >= '0' && ch <= '9')
			d = ch - '0';
		else if (ch >= 'a' && ch <= 'z')
			d = ch - 'a' + 10;
		else if (ch >= 'A' && ch <= 'Z')
			d = ch - 'A' + 10;
		else
			d = 99;
		if (d >= base) {
			scn_unget(c, ch);
			break;
		}
		v = v * (unsigned)base + (unsigned)d;
		any = 1;
		ndig++;
		width -= (width > 0);
	}
	if (!any && !ndig) {
		*ok = 0;
		return 0;
	}
	*ok = 1;
	if (unsign)
		return (long long)v;
	return neg ? -(long long)v : (long long)v;
}

static double scan_float(struct scn_ctx *c, int width, int *ok)
{
	char buf[128];
	int i = 0, ch;

	while (width != 0 && (ch = scn_get(c)) >= 0 && isspace(ch))
		width -= (width > 0);
	if (ch >= 0)
		scn_unget(c, ch);

	while (width != 0 && i < (int)sizeof(buf) - 1) {
		ch = scn_get(c);
		if (ch < 0)
			break;
		if (!isdigit(ch) && ch != '.' && ch != '+' && ch != '-' &&
		    ch != 'e' && ch != 'E' && !(ch == 'x' || ch == 'X') &&
		    !(ch >= 'a' && ch <= 'f') && !(ch >= 'A' && ch <= 'F') &&
		    ch != 'p' && ch != 'P' && ch != 'n' && ch != 'N' &&
		    ch != 'i' && ch != 'I' && ch != 'f' && ch != 'F') {
			scn_unget(c, ch);
			break;
		}
		buf[i++] = (char)ch;
		width -= (width > 0);
	}
	buf[i] = '\0';
	/* strtod is implemented in glue_misc.c over the toolchain's double */
	{
		char *end;
		double v = strtod(buf, &end);
		*ok = end != buf;
		return v;
	}
}

static int vscan(const char *fmt, va_list ap, FILE *fp, const char *str)
{
	struct scn_ctx c;
	int assigned = 0, suppressed, lmod, width, ch;
	const char *p = fmt;

	c.fp = fp;
	c.str = str;
	c.peeked = 0;
	c.peek = 0;
	c.nread = 0;

	for (; *p; p++) {
		if (isspace((unsigned char)*p)) {
			while (isspace((unsigned char)*p))
				p++;
			if (!c.str) {
				/* skip whitespace in the stream */
				int w;
				while ((w = scn_get(&c)) >= 0 && isspace(w))
					;
				scn_unget(&c, w);
			}
			if (!*p)
				break;
			continue;
		}
		if (*p != '%') {
			int w = scn_get(&c);

			if (w < 0)
				return assigned ? assigned : -1;
			if (w != (unsigned char)*p) {
				scn_unget(&c, w);
				return assigned;
			}
			continue;
		}
		p++;
		suppressed = 0;
		if (*p == '*') {
			suppressed = 1;
			p++;
		}
		width = 0;
		while (*p >= '0' && *p <= '9')
			width = width * 10 + (*p++ - '0');
		lmod = 0;
		if (*p == 'h') {
			lmod = -1;
			p++;
			if (*p == 'h') { lmod = -2; p++; }
		} else if (*p == 'l') {
			lmod = 1;
			p++;
			if (*p == 'l') { lmod = 2; p++; }
		} else if (*p == 'z' || *p == 'j' || *p == 't') {
			lmod = 1;
			p++;
		} else if (*p == 'L') {
			lmod = 2;
			p++;
		}
		if (!*p)
			break;

		switch (*p) {
		case '%': {
			int w = scn_get(&c);

			if (w < 0)
				return assigned ? assigned : -1;
			if (w != '%') {
				scn_unget(&c, w);
				return assigned;
			}
			break;
		}
		case 'n':
			if (!suppressed) {
				if (lmod == 2) *va_arg(ap, long long *) = c.nread;
				else if (lmod == 1) *va_arg(ap, long *) = c.nread;
				else *va_arg(ap, int *) = c.nread;
			}
			break;
		case 'c': {
			char *s = suppressed ? NULL : va_arg(ap, char *);
			int n = width ? width : 1, i, got = 0;

			for (i = 0; i < n; i++) {
				int w = scn_get(&c);

				if (w < 0)
					break;
				if (s)
					s[i] = (char)w;
				got++;
			}
			if (got < n && !suppressed)
				return assigned ? assigned : -1;
			if (!suppressed)
				assigned++;
			break;
		}
		case 's': {
			char *s = suppressed ? NULL : va_arg(ap, char *);
			int i = 0, got = 0, w;

			while (width != 0 && (w = scn_get(&c)) >= 0 &&
			       !isspace(w)) {
				if (s)
					s[i++] = (char)w;
				got++;
				width -= (width > 0);
			}
			if (w >= 0)
				scn_unget(&c, w);
			if (got == 0)
				return assigned ? assigned : -1;
			if (s)
				s[i] = '\0';
			assigned++;
			break;
		}
		case '[': {
			char set[256];
			int invert = 0, i, got = 0, w;
			char *s = suppressed ? NULL : va_arg(ap, char *);

			memset(set, 0, sizeof(set));
			p++;
			if (*p == '^') {
				invert = 1;
				p++;
			}
			if (*p == ']') {
				set[(unsigned char)']'] = 1;
				p++;
			}
			for (; *p && *p != ']'; p++) {
				if (p[0] == '-' && p[1] && p[1] != ']' && p[-1] != '[') {
					unsigned char lo = (unsigned char)p[-1];
					unsigned char hi = (unsigned char)p[1];
					while (lo <= hi)
						set[lo++] = 1;
					p++;
				} else {
					set[(unsigned char)*p] = 1;
				}
			}
			i = 0;
			while (width != 0 && (w = scn_get(&c)) >= 0) {
				int in = set[(unsigned char)w] != 0;

				if (invert ? in : !in) {
					scn_unget(&c, w);
					break;
				}
				if (s)
					s[i++] = (char)w;
				got++;
				width -= (width > 0);
			}
			if (got == 0)
				return assigned ? assigned : -1;
			if (s)
				s[i] = '\0';
			assigned++;
			break;
		}
		case 'd':
		case 'u':
		case 'o':
		case 'x':
		case 'X':
		case 'i': {
			int base = (*p == 'd' || *p == 'u') ? 10 :
				   (*p == 'o') ? 8 :
				   (*p == 'i') ? 0 : 16;
			int unsign = (*p == 'u' || *p == 'o' ||
				      *p == 'x' || *p == 'X');
			int ok = 0;
			long long v = scan_int(&c, base, unsign, lmod, width, &ok);

			if (!ok)
				return assigned ? assigned : -1;
			if (!suppressed) {
				if (lmod == 2) *va_arg(ap, long long *) = v;
				else if (lmod == 1) *va_arg(ap, long *) = (long)v;
				else if (lmod == -2) *va_arg(ap, char *) = (char)v;
				else if (lmod == -1) *va_arg(ap, short *) = (short)v;
				else *va_arg(ap, int *) = (int)v;
				assigned++;
			}
			break;
		}
		case 'a': case 'A': case 'e': case 'E':
		case 'f': case 'F': case 'g': case 'G': {
			int ok = 0;
			double v = scan_float(&c, width, &ok);

			if (!ok)
				return assigned ? assigned : -1;
			if (!suppressed) {
				if (lmod >= 2) *va_arg(ap, double *) = v;
				else *va_arg(ap, float *) = (float)v;
				assigned++;
			}
			break;
		}
		default:
			errno = EINVAL;
			return assigned ? assigned : -1;
		}
	}
	return assigned;
}

int vsscanf(const char *s, const char *fmt, va_list ap)
{
	return vscan(fmt, ap, NULL, s);
}

int sscanf(const char *s, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsscanf(s, fmt, ap);
	va_end(ap);
	return n;
}

int __isoc99_sscanf(const char *s, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsscanf(s, fmt, ap);
	va_end(ap);
	return n;
}

int vfscanf(FILE *fp, const char *fmt, va_list ap)
{
	return vscan(fmt, ap, fp, NULL);
}

int fscanf(FILE *fp, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vfscanf(fp, fmt, ap);
	va_end(ap);
	return n;
}

int __isoc99_fscanf(FILE *fp, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vfscanf(fp, fmt, ap);
	va_end(ap);
	return n;
}
