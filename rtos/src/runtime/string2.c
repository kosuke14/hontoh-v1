/* Extra freestanding string helpers. */
#include <stddef.h>
#include <stdint.h>

char *strcat(char *dst, const char *src)
{
	char *d = dst;
	while (*d) d++;
	while ((*d++ = *src++) != '\0') {}
	return dst;
}

char *strncat(char *dst, const char *src, size_t n)
{
	char *d = dst;
	while (*d) d++;
	while (n-- && *src) *d++ = *src++;
	*d = '\0';
	return dst;
}

char *strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c) return (char *)s;
		if (!*s) return NULL;
	}
}

char *strrchr(const char *s, int c)
{
	const char *last = NULL;
	for (;; s++) {
		if (*s == (char)c) last = s;
		if (!*s) return (char *)last;
	}
}

char *strstr(const char *hay, const char *needle)
{
	size_t n = 0;
	if (!*needle) return (char *)hay;
	while (needle[n]) n++;
	for (; *hay; hay++) {
		size_t i = 0;
		while (i < n && hay[i] == needle[i]) i++;
		if (i == n) return (char *)hay;
	}
	return NULL;
}

size_t strnlen(const char *s, size_t max)
{
	size_t n = 0;
	while (n < max && s[n]) n++;
	return n;
}

int strcasecmp(const char *a, const char *b)
{
	while (*a && *b) {
		int ca = *a, cb = *b;
		if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
		if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
		if (ca != cb) return ca - cb;
		a++; b++;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncasecmp(const char *a, const char *b, size_t n)
{
	while (n && *a && *b) {
		int ca = *a, cb = *b;
		if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
		if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
		if (ca != cb) return ca - cb;
		a++; b++; n--;
	}
	return n ? (int)(unsigned char)*a - (int)(unsigned char)*b : 0;
}

size_t strspn(const char *s, const char *accept)
{
	size_t n = 0;
	while (s[n]) {
		const char *a = accept;
		int ok = 0;
		while (*a) if (*a++ == s[n]) { ok = 1; break; }
		if (!ok) break;
		n++;
	}
	return n;
}

size_t strcspn(const char *s, const char *reject)
{
	size_t n = 0;
	while (s[n]) {
		const char *a = reject;
		while (*a) if (*a++ == s[n]) return n;
		n++;
	}
	return n;
}

char *strpbrk(const char *s, const char *accept)
{
	while (*s) {
		const char *a = accept;
		while (*a) if (*a++ == *s) return (char *)s;
		s++;
	}
	return NULL;
}

void bzero(void *p, size_t n)
{
	unsigned char *q = (unsigned char *)p;
	while (n--) *q++ = 0;
}
