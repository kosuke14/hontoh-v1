/* Freestanding C runtime helpers for the Hontoh RTOS image.
 * No Linux/POSIX dependency: these symbols satisfy the portable kernel and
 * platform code under -ffreestanding -nostdlib. */
#include <stddef.h>
#include <stdint.h>

void *memset(void *dst, int value, size_t n) {
	unsigned char *p = (unsigned char *)dst;
	while (n--) *p++ = (unsigned char)value;
	return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	while (n--) *d++ = *s++;
	return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	if (d == s || n == 0) return dst;
	if (d < s) {
		while (n--) *d++ = *s++;
	} else {
		d += n;
		s += n;
		while (n--) *--d = *--s;
	}
	return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
	const unsigned char *pa = (const unsigned char *)a;
	const unsigned char *pb = (const unsigned char *)b;
	while (n--) {
		if (*pa != *pb) return (int)*pa - (int)*pb;
		pa++;
		pb++;
	}
	return 0;
}

size_t strlen(const char *s) {
	const char *p = s;
	while (*p) p++;
	return (size_t)(p - s);
}

char *strcpy(char *dst, const char *src) {
	char *d = dst;
	while ((*d++ = *src++) != '\0') {}
	return dst;
}

char *strncpy(char *dst, const char *src, size_t n) {
	size_t i = 0;
	for (; i < n && src[i]; i++) dst[i] = src[i];
	for (; i < n; i++) dst[i] = '\0';
	return dst;
}

int strcmp(const char *a, const char *b) {
	while (*a && *a == *b) { a++; b++; }
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
	while (n && *a && *a == *b) { a++; b++; n--; }
	return n ? (int)(unsigned char)*a - (int)(unsigned char)*b : 0;
}

void *malloc(size_t size) { (void)size; return NULL; }
void free(void *ptr) { (void)ptr; }
