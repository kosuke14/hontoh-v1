/* Native C++ runtime for the bare-metal player (Gearboy pass).
 *
 * The player links -nostdlib with no libc/libstdc++; this object carries the
 * C++ ABI runtime that the compiled src/gb objects reference: operator
 * new/delete over the RTOS heap, __cxa_* registration, guard primitives for
 * function-local statics, and the standard error hooks.  Exception-driven
 * paths abort: every Gearboy translation unit is compiled -fno-exceptions,
 * which matches libstdc++'s own -fno-exceptions behaviour for these hooks.
 *
 * Global constructors (.init_array, placed by gb_cxx.ld) run on demand
 * before the first C++ allocation.  The image's C startup has no C++
 * awareness, and -nostdlib links no crtbegin, so nothing runs them for us:
 * cxx_wrap.c (linked with --wrap) calls hontoh_cxx_init() on entry into
 * every gb_core_* function. */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "new"

/* Runs the .init_array global constructors once (defined below, in the
 * extern "C" part). */
extern "C" void hontoh_cxx_init(void);

/* ---- allocation ---------------------------------------------------------- */

void *operator new(size_t size)
{
	hontoh_cxx_init();
	if (size == 0)
		size = 1;
	void *ptr = malloc(size);
	if (!ptr)
	{
		fprintf(stderr, "hontoh cxx: operator new(%lu) failed\n", (unsigned long)size);
		abort();
	}
	return ptr;
}

void *operator new[](size_t size)
{
	return operator new(size);
}

/* placement new: no storage management, used by the containers */
void *operator new(size_t, void *ptr) throw()
{
	return ptr;
}

void *operator new[](size_t, void *ptr) throw()
{
	return ptr;
}

void *operator new(size_t size, std::nothrow_t const&) throw()
{
	hontoh_cxx_init();
	if (size == 0)
		size = 1;
	return malloc(size);
}

void *operator new[](size_t size, std::nothrow_t const&) throw()
{
	return operator new(size, std::nothrow);
}

void operator delete(void *ptr) throw()
{
	if (ptr)
		free(ptr);
}

void operator delete[](void *ptr) throw()
{
	if (ptr)
		free(ptr);
}

void operator delete(void *ptr, size_t) throw()
{
	if (ptr)
		free(ptr);
}

void operator delete[](void *ptr, size_t) throw()
{
	if (ptr)
		free(ptr);
}

void operator delete(void *ptr, std::nothrow_t const&) throw()
{
	if (ptr)
		free(ptr);
}

void operator delete[](void *ptr, std::nothrow_t const&) throw()
{
	if (ptr)
		free(ptr);
}

/* ---- C-ABI runtime -------------------------------------------------------- */

extern "C" {

/* linker-provided boundaries from rtos/player/gb_cxx.ld */
typedef void (*init_fn)(void);
extern init_fn __init_array_start[];
extern init_fn __init_array_end[];

/* heap primitives from rtos/src/runtime/heap.c */
extern void *malloc(size_t size);
extern void free(void *ptr);

/* 0 = cold, 1 = constructors running, 2 = done.  The winner of the
 * 0 -> 1 exchange runs them.  A loser returns at once: it is either the
 * same call stack (a constructor allocating) or the one other C++ task in
 * this image, which only ever enters through cxx_wrap.c and therefore
 * after the constructors have finished.  This stays honest precisely
 * because every entry into C++-land is wrapped. */
static int hontoh_cxx_state = 0;

void hontoh_cxx_init(void)
{
	int expected = 0;
	if (__atomic_load_n(&hontoh_cxx_state, __ATOMIC_ACQUIRE) != 0)
		return;
	if (!__atomic_compare_exchange_n(&hontoh_cxx_state, &expected, 1, false,
		__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
	{
		return;
	}
	for (init_fn *fn = __init_array_start; fn != __init_array_end; fn++)
	{
		if (*fn)
			(*fn)();
	}
	__atomic_store_n(&hontoh_cxx_state, 2, __ATOMIC_RELEASE);
}

void __cxa_pure_virtual(void)
{
	fprintf(stderr, "hontoh cxx: pure virtual call\n");
	abort();
}

/* Lifetime-registered destructors are recorded and never run: exit() parks
 * the CPU in this image (glue_misc.c's atexit documents the same
 * behaviour), and there is no orderly shutdown path to deliver them.  256
 * slots is far above the number of static-duration objects in src/gb. */
#define HONTOH_CXA_ATEXIT_MAX 256
static struct
{
	void (*dtor)(void *);
	void *arg;
} hontoh_cxa_exit[HONTOH_CXA_ATEXIT_MAX];
static unsigned hontoh_cxa_exit_count = 0;

int __cxa_atexit(void (*dtor)(void *), void *arg, void *dso)
{
	(void)dso;
	hontoh_cxx_init();
	if (hontoh_cxa_exit_count >= HONTOH_CXA_ATEXIT_MAX)
		return -1;
	hontoh_cxa_exit[hontoh_cxa_exit_count].dtor = dtor;
	hontoh_cxa_exit[hontoh_cxa_exit_count].arg = arg;
	hontoh_cxa_exit_count++;
	return 0;
}

void __cxa_finalize(void *dso)
{
	(void)dso; /* destructors intentionally never run; see __cxa_atexit */
}

/* The runtime object itself is the sole "DSO" handle; Gearboy's global
 * constructors pass it straight back into __cxa_atexit, which ignores it. */
unsigned char __dso_handle[8] = {0};

/* ---- function-local static guards ----------------------------------------- */
/* States: 0 = not started, 1 = finished, k>1 = construction in progress
 * (2, then +1 per retry so two waiters can tell a stale claim from a new
 * one).  Single core: a waiter can only be waiting because the constructor
 * task was preempted between acquire and release, so spinning until the
 * state leaves k is safe (the owner will be scheduled again). */

int __cxa_guard_acquire(unsigned long long *guard)
{
	unsigned long long zero = 0;
	unsigned long long claim = 2;
	for (;;)
	{
		unsigned long long current = __atomic_load_n(guard, __ATOMIC_ACQUIRE);
		if (current == 1)
			return 0; /* already constructed */
		if (current >= 2)
		{
			/* construction in progress elsewhere: wait for it to end */
			while (__atomic_load_n(guard, __ATOMIC_ACQUIRE) >= 2)
				;
			continue;
		}
		if (__atomic_compare_exchange_n(guard, &zero, claim, false,
			__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		{
			return 1; /* we construct it */
		}
		zero = 0;
		claim = claim < 0xFFFFFFFFULL ? claim + 1 : 2;
	}
}

void __cxa_guard_release(unsigned long long *guard)
{
	__atomic_store_n(guard, (unsigned long long)1, __ATOMIC_RELEASE);
}

void __cxa_guard_abort(unsigned long long *guard)
{
	__atomic_store_n(guard, (unsigned long long)0, __ATOMIC_RELEASE);
}

} /* extern "C" */

/* ---- std:: objects and error hooks ---------------------------------------- */

namespace std
{

/* The nothrow tag object; declared in cxx/new. */
nothrow_t const nothrow = nothrow_t();

void __throw_length_error(char const *what)
{
	fprintf(stderr, "hontoh cxx: length_error: %s\n", what);
	abort();
}

void __throw_logic_error(char const *what)
{
	fprintf(stderr, "hontoh cxx: logic_error: %s\n", what);
	abort();
}

void __throw_out_of_range(char const *what)
{
	fprintf(stderr, "hontoh cxx: out_of_range: %s\n", what);
	abort();
}

void __throw_out_of_range_fmt(char const *fmt, ...)
{
	fprintf(stderr, "hontoh cxx: out_of_range: ");
	va_list args;
	va_start(args, fmt);
	vfprintf(stderr, fmt, args);
	va_end(args);
	fprintf(stderr, "\n");
	abort();
}

void __throw_bad_alloc(void)
{
	fprintf(stderr, "hontoh cxx: bad_alloc\n");
	abort();
}

}
