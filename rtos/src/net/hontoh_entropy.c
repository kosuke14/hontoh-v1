/*
 * Hontoh RTOS - native entropy source for the vendored mbedTLS.
 *
 * The bare-metal image has no /dev/urandom, no RTC and (so far) no TRNG
 * driver: MBEDTLS_NO_PLATFORM_ENTROPY + MBEDTLS_ENTROPY_HARDWARE_ALT make
 * mbedtls_hardware_poll() the one source mbedtls_entropy_func() gathers
 * from, and mbedtls_ctr_drbg_seed()/psa_crypto_init() pull from that pool.
 *
 * What is actually mixed in:
 *
 *   - x1600_ost_now_us(): the free-running 64-bit microsecond OS timer.
 *     Its low bits at the moment of a call are jitter the code does not
 *     control: poll() wakeups, network interrupt arrival, user input and
 *     other tasks' scheduling all land between our calls, so consecutive
 *     deltas carry real unpredictability once anything asynchronous is
 *     running.
 *   - CP0 Count: the MIPS core counter (half the CPU clock), a second
 *     oscillator phase unrelated to the OST prescaler chain.
 *   - a splitmix64 state that re-mixes every sample into a full 64-bit
 *     avalanche, so the DRBG sees well-distributed words even when a source
 *     has structure (e.g. long runs of identical OST upper words).
 *
 * SECURITY LIMITATION (documented, deliberate): this is timer-jitter
 * entropy, not a hardware RNG.  At the very first boot, before any network
 * or user activity, the pool's true entropy may be small (the seed is taken
 * from a boot-relative counter whose starting phase an attacker with the
 * firmware image can guess to within minutes).  Handshakes at that moment
 * must be treated as encrypted but not strongly authenticated-random:
 * session keys could in principle be narrowed by a local observer.  The
 * X1600 has a digital TRNG; wiring a dtrng driver into the platform layer
 * and mixing (or replacing) this source is the planned follow-up -- see
 * rtos/docs/TLS.md.  Everything downstream (CTR-DRBG reseeding every
 * mbedtls CTR_DRBG_RESEED_INTERVAL calls, PSA key slots) already treats the
 * input as an entropy SOURCE, so swapping in dtrng is a one-file change.
 */
#include <stddef.h>
#include <stdint.h>

#include <mbedtls/entropy.h>

#include "hontoh/platform.h"

/* CP0 Count (register 9, select 0): free-running at CPU clock / 2.  Readable
 * from the privilege mode the RTOS runs in; no kernel call needed. */
static inline uint32_t cp0_count(void)
{
	uint32_t v;

	__asm__ __volatile__("mfc0 %0, $9" : "=r"(v));
	return v;
}

/* splitmix64: 64-bit to 64-bit mixer with full avalanche. */
static uint64_t mix64(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ULL;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
	return x ^ (x >> 31);
}

static uint64_t g_prng_state;
static uint32_t g_poll_count;

static uint64_t prng_next(void)
{
	g_prng_state = mix64(g_prng_state);
	return g_prng_state;
}

static void prng_stir(uint64_t sample)
{
	g_prng_state ^= mix64(sample);
}

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len,
			  size_t *olen)
{
	uint64_t t0, t1;

	(void)data;
	if (!olen)
		return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;

	t0 = x1600_ost_now_us();

	if (g_poll_count == 0) {
		/* First call: seed purely from timer phases.  See the
		 * security note above for what this is and is not. */
		g_prng_state = t0;
	}
	prng_stir(((uint64_t)cp0_count() << 32) ^ t0 ^ g_poll_count);

	{
		/* Jitter: anything the scheduler/interrupts did between t0
		 * and here shows up in t1. */
		volatile int spin;

		for (spin = 0; spin < 64; spin++)
			__asm__ __volatile__("");
		t1 = x1600_ost_now_us();
	}
	prng_stir(t1 ^ ((uint64_t)cp0_count() << 17));
	g_poll_count++;

	if (output) {
		size_t i = 0;

		while (i < len) {
			uint64_t word = prng_next();
			size_t n = len - i < 8 ? len - i : 8;
			size_t b;

			for (b = 0; b < n; b++)
				output[i + b] =
					(unsigned char)(word >> (8 * b));
			i += n;
		}
	}
	*olen = len;
	return 0;
}
