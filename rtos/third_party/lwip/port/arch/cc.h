/*
 * lwIP compiler/arch glue for the Hontoh RTOS (MIPS32r2 little-endian;
 * the /tmp host test build runs on x86-64, also little-endian).
 *
 * lwIP 2.2's lwip/arch.h provides workable defaults for the packed-struct
 * macros and the integer types; this file only fixes the endianness, the
 * diagnostics and the byte-swap builtins.
 */
#ifndef LWIP_ARCH_CC_H
#define LWIP_ARCH_CC_H

#include <stdint.h>
#include <sys/time.h>		/* struct timeval (LWIP_TIMEVAL_PRIVATE=0) */
#include <errno.h>		/* errno + E* values from the runtime */

/* The sysroot's <endian.h> (pulled in by stdlib.h etc.) may already have
 * defined BYTE_ORDER/LITTLE_ENDIAN/BIG_ENDIAN - only provide them when
 * the TU has not seen them (pure lwIP TUs). */
#ifndef BYTE_ORDER

#ifndef LITTLE_ENDIAN
#define LITTLE_ENDIAN 1234
#endif
#ifndef BIG_ENDIAN
#define BIG_ENDIAN 4321
#endif

#if defined(__MIPSEL) || defined(__MIPSEL__) || defined(_MIPSEL) || \
    defined(__i386__) || defined(__x86_64__) || defined(__arm__) || \
    defined(__aarch64__) || defined(__riscv)
#define BYTE_ORDER LITTLE_ENDIAN
#elif defined(__MIPSEB) || defined(__MIPSEB__) || defined(_MIPSEB)
#define BYTE_ORDER BIG_ENDIAN
#else
#error "hontoh lwIP port: unknown target endianness"
#endif

#endif /* BYTE_ORDER */

/* Diagnostics go to the RTOS console (glue_stdio printf on the player
 * build; plain printf in the host test). */
extern int printf(const char *fmt, ...);
#define LWIP_PLATFORM_DIAG(x)	do { printf x; } while (0)

/* An lwIP assertion is a bug we want to see on the console; park after. */
extern void abort(void);
#define LWIP_PLATFORM_ASSERT(x) do {					\
	printf("lwIP assert: %s at %s:%d\n", (char *)(x), __FILE__, __LINE__); \
	abort();							\
} while (0)

/* MIPS32r2 (and every little-endian target above) has single-instruction
 * byte swaps through the builtins; this skips the generic C loops in
 * lwip/def.c. */
#define LWIP_PLATFORM_BYTESWAP 1
#define LWIP_PLATFORM_HTONS(_x) ((uint16_t)__builtin_bswap16((uint16_t)(_x)))
#define LWIP_PLATFORM_HTONL(_x) ((uint32_t)__builtin_bswap32((uint32_t)(_x)))

#endif /* LWIP_ARCH_CC_H */
