/* Freestanding heap for the Hontoh RTOS runtime.
 *
 * First-fit free-list over the linker-defined region [_heap_start, _heap_end].
 * Protected by the kernel lock (interrupt masking), so it is safe from tasks
 * and from the timer/trap path (allocation there should still be avoided).
 * No Linux/POSIX: this is the only allocator in the bare-metal image. */
#include <stddef.h>
#include <stdint.h>
#include "tron_port.h"

extern char _heap_start[];
extern char _heap_end[];

struct heap_block {
	size_t size;                 /* payload bytes, excluding this header */
	struct heap_block *next;     /* next block in address order */
	uint32_t free;               /* 1 = available */
	uint32_t magic;
};

#define HEAP_MAGIC 0x48454150u
#define BLOCK_HDR  16u

static struct heap_block *g_first;
static struct heap_block *g_last;

static size_t align8(size_t n)
{
	return (n + 7u) & ~(size_t)7u;
}

static void heap_init_locked(void)
{
	uintptr_t start, end;
	struct heap_block *b;

	if (g_first)
		return;

	start = ((uintptr_t)_heap_start + 15u) & ~(uintptr_t)15u;
	end = (uintptr_t)_heap_end & ~(uintptr_t)15u;
	if (end <= start + sizeof(struct heap_block) + BLOCK_HDR)
		return;

	b = (struct heap_block *)start;
	b->size = end - start - sizeof(struct heap_block);
	b->next = NULL;
	b->free = 1;
	b->magic = HEAP_MAGIC;
	g_first = b;
	g_last = b;
}

static void split_block(struct heap_block *b, size_t want)
{
	size_t remain = b->size - want;
	struct heap_block *nb;

	if (remain < sizeof(struct heap_block) + 16u)
		return;
	nb = (struct heap_block *)((char *)(b + 1) + want);
	nb->size = remain - sizeof(struct heap_block);
	nb->next = b->next;
	nb->free = 1;
	nb->magic = HEAP_MAGIC;
	b->size = want;
	b->next = nb;
	if (g_last == b)
		g_last = nb;
}

void *malloc(size_t size)
{
	struct heap_block *b, *best = NULL;
	size_t want;
	void *ret = NULL;

	if (size == 0)
		return NULL;
	want = align8(size);
	if (want < size)
		return NULL;

	tron_port_lock();
	heap_init_locked();
	for (b = g_first; b; b = b->next) {
		if (!b->free || b->size < want)
			continue;
		if (!best || b->size < best->size)
			best = b;
	}
	if (best) {
		split_block(best, want);
		best->free = 0;
		ret = (void *)(best + 1);
	}
	tron_port_unlock();
	return ret;
}

void free(void *ptr)
{
	struct heap_block *b, *it;

	if (!ptr)
		return;

	tron_port_lock();
	heap_init_locked();
	b = ((struct heap_block *)ptr) - 1;
	if (b->magic != HEAP_MAGIC || b->free) {
		tron_port_unlock();
		return;
	}
	b->free = 1;
	/* Coalesce adjacent free blocks (address order list). */
	it = g_first;
	while (it && it->next) {
		if (it->free && it->next->free) {
			struct heap_block *nx = it->next;
			it->size += sizeof(struct heap_block) + nx->size;
			it->next = nx->next;
			nx->magic = 0;
			if (g_last == nx)
				g_last = it;
		} else {
			it = it->next;
		}
	}
	tron_port_unlock();
}

void *calloc(size_t nmemb, size_t size)
{
	size_t total;
	void *p;

	if (nmemb && size > (size_t)-1 / nmemb)
		return NULL;
	total = nmemb * size;
	p = malloc(total);
	if (p) {
		unsigned char *q = (unsigned char *)p;
		while (total--)
			*q++ = 0;
	}
	return p;
}

void *realloc(void *ptr, size_t size)
{
	struct heap_block *b;
	void *np;
	size_t copy;

	if (!ptr)
		return malloc(size);
	if (size == 0) {
		free(ptr);
		return NULL;
	}
	b = ((struct heap_block *)ptr) - 1;
	if (b->magic != HEAP_MAGIC)
		return NULL;
	if (b->size >= size)
		return ptr;
	np = malloc(size);
	if (!np)
		return NULL;
	copy = b->size;
	{
		unsigned char *d = (unsigned char *)np;
		const unsigned char *s = (const unsigned char *)ptr;
		while (copy--)
			*d++ = *s++;
	}
	free(ptr);
	return np;
}

size_t malloc_usable_size(void *ptr)
{
	struct heap_block *b;
	if (!ptr)
		return 0;
	b = ((struct heap_block *)ptr) - 1;
	return b->magic == HEAP_MAGIC ? b->size : 0;
}
