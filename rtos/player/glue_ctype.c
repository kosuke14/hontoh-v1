/*
 * Hontoh RTOS player glue - C-locale ctype tables.
 *
 * The toolchain's <ctype.h> maps isalpha(c) & co onto glibc's
 * (*__ctype_b_loc())[c] table protocol instead of functions, and with
 * -nostdlib nothing supplies those tables.  These are the genuine C-locale
 * tables, built from the bit macros the mipsel sysroot header itself
 * defines (_ISbit: high byte for bit<8, low byte otherwise), so every
 * is*() inline in player code keeps its exact semantics:
 *
 *   0x0100 upper   0x0200 lower   0x0400 alpha   0x0800 digit
 *   0x1000 xdigit  0x2000 space   0x4000 print   0x0080 graph
 *   0x0001 blank   0x0002 cntrl   0x0004 punct
 *
 * Bytes 0x80..0xFF are control characters, as in the C locale of the
 * device's glibc 2.22; the negative-index region (EOF and sign-extended
 * high bytes) carries no class.
 */
#include <stdint.h>
#include <ctype.h>

#define IS_UPPER 0x0100u
#define IS_LOWER 0x0200u
#define IS_ALPHA 0x0400u
#define IS_DIGIT 0x0800u
#define IS_XDIGIT 0x1000u
#define IS_SPACE 0x2000u
#define IS_PRINT 0x4000u
#define IS_GRAPH 0x0080u
#define IS_BLANK 0x0001u
#define IS_CNTRL 0x0002u
#define IS_PUNCT 0x0004u

/* 384 entries cover indices -128..255; the public pointer sits at index 0. */
static const unsigned short ctype_b_table[384] = {
	[-128 + 128 ... 0 + 128 - 1] = 0,			/* -128..-1 */
	[0 + 128 ... 8 + 128] = IS_CNTRL,			/* 0..8     */
	[9 + 128 ... 13 + 128] = IS_CNTRL | IS_SPACE,		/* \t\n\v\f\r */
	[14 + 128 ... 31 + 128] = IS_CNTRL,
	[32 + 128] = IS_SPACE | IS_PRINT | IS_BLANK,
	[33 + 128 ... 47 + 128] = IS_PRINT | IS_GRAPH | IS_PUNCT,
	[48 + 128 ... 57 + 128] = IS_DIGIT | IS_XDIGIT | IS_PRINT | IS_GRAPH | IS_BLANK,
	[58 + 128 ... 64 + 128] = IS_PRINT | IS_GRAPH | IS_PUNCT,
	[65 + 128 ... 70 + 128] = IS_UPPER | IS_ALPHA | IS_XDIGIT | IS_PRINT | IS_GRAPH | IS_BLANK,
	[71 + 128 ... 90 + 128] = IS_UPPER | IS_ALPHA | IS_PRINT | IS_GRAPH | IS_BLANK,
	[91 + 128 ... 96 + 128] = IS_PRINT | IS_GRAPH | IS_PUNCT,
	[97 + 128 ... 102 + 128] = IS_LOWER | IS_ALPHA | IS_XDIGIT | IS_PRINT | IS_GRAPH | IS_BLANK,
	[103 + 128 ... 122 + 128] = IS_LOWER | IS_ALPHA | IS_PRINT | IS_GRAPH | IS_BLANK,
	[123 + 128 ... 126 + 128] = IS_PRINT | IS_GRAPH | IS_PUNCT,
	[127 + 128] = IS_CNTRL,
	[128 + 128 ... 255 + 128] = IS_CNTRL,			/* C locale, glibc 2.22 */
};

const unsigned short **__ctype_b_loc(void)
{
	static const unsigned short * volatile loc = ctype_b_table + 128;
	return (const unsigned short **)&loc;
}

static int32_t ctype_tolower_table[384] = {
	[-128 + 128 ... 0 + 128 - 1] = -1,
	[1 + 128 ... 255 + 128] = 0,	/* patched below */
};
static int32_t ctype_toupper_table[384] = {
	[-128 + 128 ... 0 + 128 - 1] = -1,
	[1 + 128 ... 255 + 128] = 0,	/* patched below */
};

/* The identity mapping with case flips cannot be spelled as a static
 * initializer; fill it lazily (there is no .init_array machinery under
 * -nostdlib, so constructors never run). */
static void ctype_case_init(void)
{
	int c;
	for (c = -128; c < 256; c++) {
		if (c >= 'A' && c <= 'Z') ctype_tolower_table[c + 128] = c + 32;
		else if (c >= 'a' && c <= 'z') ctype_tolower_table[c + 128] = c;
		else ctype_tolower_table[c + 128] = c;
		if (c >= 'a' && c <= 'z') ctype_toupper_table[c + 128] = c - 32;
		else if (c >= 'A' && c <= 'Z') ctype_toupper_table[c + 128] = c;
		else ctype_toupper_table[c + 128] = c;
	}
}

const int32_t **__ctype_tolower_loc(void)
{
	static int32_t *loc;
	if (!loc) {
		ctype_case_init();
		loc = ctype_tolower_table + 128;
	}
	return (const int32_t **)&loc;
}

const int32_t **__ctype_toupper_loc(void)
{
	static int32_t *loc;
	if (!loc) {
		ctype_case_init();
		loc = ctype_toupper_table + 128;
	}
	return (const int32_t **)&loc;
}

/* ---- plain function forms (declared by ctype.h beside the macros) -------- */

/* isalnum/isalpha/iscntrl/isdigit/islower/isprint/ispunct/isspace/
 * isupper/isxdigit/tolower/toupper come from the RTOS runtime
 * (rtos/src/runtime/stdlib2.c); only the rest are here. */
#undef isgraph
#undef isblank
#undef isascii
#undef toascii

int isgraph(int c)  { return c > 32 && c < 127; }
int isblank(int c)  { return c == ' ' || c == '\t'; }
int isascii(int c)  { return !(c & ~0x7f); }
int toascii(int c)  { return c & 0x7f; }
