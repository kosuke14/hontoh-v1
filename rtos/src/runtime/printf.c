/* Freestanding formatted output for Hontoh RTOS. */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "hontoh/platform.h"

uint64_t __udivdi3(uint64_t n, uint64_t d);
uint64_t __umoddi3(uint64_t n, uint64_t d);

struct out_ctx {
	char *buf;
	size_t cap;
	size_t len;
	void (*put)(void *ctx, char c);
	void *put_ctx;
};

static void out_char(struct out_ctx *o, char c)
{
	if (o->put) {
		o->put(o->put_ctx, c);
		o->len++;
	} else if (o->buf && o->len + 1 < o->cap) {
		o->buf[o->len] = c;
		o->len++;
	} else {
		o->len++;
	}
}

static void out_str(struct out_ctx *o, const char *s, int width, char pad, int left)
{
	size_t n = 0;
	if (!s)
		s = "(null)";
	while (s[n])
		n++;
	if (!left && width > (int)n)
		while (width-- > (int)n)
			out_char(o, pad);
	while (*s)
		out_char(o, *s++);
	if (left && width > (int)n)
		while (width-- > (int)n)
			out_char(o, ' ');
}

static void out_num(struct out_ctx *o, uint64_t v, int base, int upper,
		    int width, int zero, int left, int neg, int sign)
{
	char tmp[32];
	const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	int n = 0, pad, i;

	if (v == 0)
		tmp[n++] = '0';
	else
		while (v) {
			tmp[n++] = digits[(unsigned)(v % (unsigned)base)];
			v /= (unsigned)base;
		}
	pad = width - n;
	if (neg || sign)
		pad--;
	if (!left && !zero)
		for (i = 0; i < pad; i++)
			out_char(o, ' ');
	if (neg)
		out_char(o, '-');
	else if (sign)
		out_char(o, '+');
	if (!left && zero)
		for (i = 0; i < pad; i++)
			out_char(o, '0');
	while (n--)
		out_char(o, tmp[n]);
	if (left)
		for (i = 0; i < pad; i++)
			out_char(o, ' ');
}

static int vformat(struct out_ctx *o, const char *fmt, va_list ap)
{
	while (*fmt) {
		int left = 0, zero = 0, sign = 0, width = 0, upper = 0;
		int lng = 0;
		char c;

		if (*fmt != '%') {
			out_char(o, *fmt++);
			continue;
		}
		fmt++;
		for (;;) {
			if (*fmt == '-') { left = 1; fmt++; }
			else if (*fmt == '0') { zero = 1; fmt++; }
			else if (*fmt == '+') { sign = 1; fmt++; }
			else break;
		}
		while (*fmt >= '0' && *fmt <= '9') {
			width = width * 10 + (*fmt - '0');
			fmt++;
		}
		if (*fmt == '.') {
			int prec = 0;
			fmt++;
			while (*fmt >= '0' && *fmt <= '9') {
				prec = prec * 10 + (*fmt - '0');
				fmt++;
			}
			width = prec;
		}
		for (;;) {
			if (*fmt == 'l') { lng++; fmt++; }
			/* size_t/ssize_t are 32-bit on this o32 MIPS ABI:
			 * consume one 4-byte vararg slot, like int/long,
			 * not an 8-byte long long. */
			else if (*fmt == 'z') { lng = 1; fmt++; }
			else break;
		}
		c = *fmt++;
		if (!c)
			break;
		switch (c) {
		case 'c': {
			char ch = (char)va_arg(ap, int);
			out_char(o, ch);
			break;
		}
		case 's':
			out_str(o, va_arg(ap, const char *), width,
				zero ? '0' : ' ', left);
			break;
		case 'd':
		case 'i': {
			int64_t sv;
			if (lng >= 2)
				sv = va_arg(ap, long long);
			else if (lng == 1)
				sv = va_arg(ap, long);
			else
				sv = va_arg(ap, int);
			if (sv < 0) {
				out_num(o, (uint64_t)(-sv), 10, 0, width,
					zero, left, 1, 0);
			} else {
				out_num(o, (uint64_t)sv, 10, 0, width,
					zero, left, 0, sign);
			}
			break;
		}
		case 'u':
		case 'x':
		case 'X':
		case 'o':
		case 'p': {
			uint64_t uv;
			int base = c == 'o' ? 8 : (c == 'u' ? 10 : 16);
			if (c == 'p') {
				uv = (uintptr_t)va_arg(ap, void *);
				width = 8;
				zero = 1;
			} else if (lng >= 2)
				uv = va_arg(ap, unsigned long long);
			else if (lng == 1)
				uv = va_arg(ap, unsigned long);
			else
				uv = va_arg(ap, unsigned int);
			upper = (c == 'X');
			out_num(o, uv, base, upper, width, zero, left, 0, 0);
			break;
		}
		case '%':
			out_char(o, '%');
			break;
		default:
			out_char(o, '%');
			out_char(o, c);
			break;
		}
	}
	if (o->buf && o->cap) {
		size_t at = o->len < o->cap ? o->len : o->cap - 1;
		o->buf[at] = '\0';
	}
	return (int)o->len;
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
	struct out_ctx o;
	o.buf = buf;
	o.cap = cap;
	o.len = 0;
	o.put = NULL;
	o.put_ctx = NULL;
	return vformat(&o, fmt, ap);
}

int snprintf(char *buf, size_t cap, const char *fmt, ...)
{
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsnprintf(buf, cap, fmt, ap);
	va_end(ap);
	return n;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
	return vsnprintf(buf, (size_t)-1, fmt, ap);
}

int sprintf(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsprintf(buf, fmt, ap);
	va_end(ap);
	return n;
}

static void con_out(void *ctx, char c)
{
	(void)ctx;
	if (c == '\n')
		x1600_uart_putc('\r');
	x1600_uart_putc(c);
}

int vprintf(const char *fmt, va_list ap)
{
	struct out_ctx o;
	o.buf = NULL;
	o.cap = 0;
	o.len = 0;
	o.put = con_out;
	o.put_ctx = NULL;
	return vformat(&o, fmt, ap);
}

int printf(const char *fmt, ...)
{
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

int puts(const char *s)
{
	while (s && *s) {
		if (*s == '\n')
			x1600_uart_putc('\r');
		x1600_uart_putc(*s++);
	}
	x1600_uart_putc('\r');
	x1600_uart_putc('\n');
	return 0;
}

int putchar(int c)
{
	if (c == '\n')
		x1600_uart_putc('\r');
	x1600_uart_putc((char)c);
	return c;
}
