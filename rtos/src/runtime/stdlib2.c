/* Freestanding stdlib/ctype helpers. */
#include <stddef.h>
#include <stdint.h>

void *malloc(size_t size);
void free(void *ptr);

char *strdup(const char *s)
{
	size_t n = 0;
	char *p;
	if (!s) return NULL;
	while (s[n]) n++;
	p = (char *)malloc(n + 1);
	if (!p) return NULL;
	for (size_t i = 0; i <= n; i++) p[i] = s[i];
	return p;
}

char *strndup(const char *s, size_t max)
{
	size_t n = 0;
	char *p;
	if (!s) return NULL;
	while (n < max && s[n]) n++;
	p = (char *)malloc(n + 1);
	if (!p) return NULL;
	for (size_t i = 0; i < n; i++) p[i] = s[i];
	p[n] = '\0';
	return p;
}

int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }

static int digit_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'z') return c - 'a' + 10;
	if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
	return -1;
}

long strtol(const char *s, char **end, int base)
{
	const char *p = s;
	unsigned long v = 0;
	int neg = 0, any = 0, d;

	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
	       *p == '\f' || *p == '\v')
		p++;
	if (*p == '+' || *p == '-') {
		if (*p == '-') neg = 1;
		p++;
	}
	if ((base == 0 || base == 16) && p[0] == '0' &&
	    (p[1] == 'x' || p[1] == 'X')) {
		p += 2;
		base = 16;
	} else if (base == 0 && p[0] == '0') {
		base = 8;
	} else if (base == 0) {
		base = 10;
	}
	while ((d = digit_val(*p)) >= 0 && d < base) {
		v = v * (unsigned long)base + (unsigned long)d;
		any = 1;
		p++;
	}
	if (end)
		*end = (char *)(any ? p : s);
	return neg ? -(long)v : (long)v;
}

unsigned long strtoul(const char *s, char **end, int base)
{
	return (unsigned long)strtol(s, end, base);
}

int atoi(const char *s)
{
	return (int)strtol(s, NULL, 10);
}

long atol(const char *s)
{
	return strtol(s, NULL, 10);
}

static void swap_bytes(unsigned char *a, unsigned char *b, size_t n)
{
	while (n--) {
		unsigned char t = *a;
		*a++ = *b;
		*b++ = t;
	}
}

void qsort(void *base, size_t nmemb, size_t size,
	   int (*cmp)(const void *, const void *))
{
	unsigned char *a = (unsigned char *)base;
	for (size_t i = 0; i + 1 < nmemb; i++) {
		for (size_t j = 0; j + 1 < nmemb - i; j++) {
			if (cmp(a + j * size, a + (j + 1) * size) > 0)
				swap_bytes(a + j * size, a + (j + 1) * size, size);
		}
	}
}

void *bsearch(const void *key, const void *base, size_t nmemb, size_t size,
	      int (*cmp)(const void *, const void *))
{
	const unsigned char *a = (const unsigned char *)base;
	size_t lo = 0, hi = nmemb;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int c = cmp(key, a + mid * size);
		if (c == 0)
			return (void *)(a + mid * size);
		if (c < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return NULL;
}

/* ctype */
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int isalpha(int c) { return islower(c) || isupper(c); }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
int isprint(int c) { return c >= 0x20 && c < 0x7f; }
int iscntrl(int c) { return (c >= 0 && c < 0x20) || c == 0x7f; }
int ispunct(int c) { return isprint(c) && !isalnum(c) && c != ' '; }
int tolower(int c) { return isupper(c) ? c + ('a' - 'A') : c; }
int toupper(int c) { return islower(c) ? c - ('a' - 'A') : c; }
