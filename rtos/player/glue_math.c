/*
 * Hontoh RTOS player glue - the libm subset the player's own code calls.
 *
 * This machine has a hardware FPU (the stock player target build is
 * hard-float MIPS32r2), so the operations below are real single
 * instructions or short instruction sequences - no bit-level software
 * float, no libm.  Transcendental functions (sin/cos/exp/log/pow/atan2/
 * hypot and their float forms) are NOT here: they need a real libm port
 * (newlib/picolibc math) and are left unresolved on purpose, listed in
 * ../docs/PLAYER_PORT.md.
 */
#include <math.h>
#include <stdint.h>
#include <stddef.h>

/* ---- direct hardware ops ---------------------------------------------------- */

/* Inline asm rather than __builtin_sqrt: without -fno-math-errno the
 * builtin emits an error-path call to sqrt() itself, which would recurse
 * here.  These are the hardware instructions, all of them. */
double sqrt(double x)
{
	double r;
	__asm__("sqrt.d %0, %1" : "=f"(r) : "f"(x));
	return r;
}

float sqrtf(float x)
{
	float r;
	__asm__("sqrt.s %0, %1" : "=f"(r) : "f"(x));
	return r;
}

double fabs(double x)  { return __builtin_fabs(x); }
float fabsf(float x)   { return __builtin_fabsf(x); }

/* ---- rounding family --------------------------------------------------------- */

double floor(double x)
{
	if (x >= 0.0) {
		double t = (double)(long long)x;
		return t > x ? t - 1.0 : t;
	}
	{
		double t = (double)(long long)x;
		return t < x ? t - 1.0 : t;
	}
}

float floorf(float x)
{
	if (x >= 0.0f) {
		float t = (float)(long long)x;
		return t > x ? t - 1.0f : t;
	}
	{
		float t = (float)(long long)x;
		return t < x ? t - 1.0f : t;
	}
}

double ceil(double x)
{
	return -floor(-x);
}

float ceilf(float x)
{
	return -floorf(-x);
}

double trunc(double x)
{
	return x >= 0.0 ? floor(x) : ceil(x);
}

float truncf(float x)
{
	return x >= 0.0f ? floorf(x) : ceilf(x);
}

double round(double x)
{
	return x >= 0.0 ? floor(x + 0.5) : ceil(x - 0.5);
}

float roundf(float x)
{
	return x >= 0.0f ? floorf(x + 0.5f) : ceilf(x - 0.5f);
}

long lround(double x)  { return (long)round(x); }
long long llround(double x) { return (long long)round(x); }
long lroundf(float x)  { return (long)roundf(x); }
long long llroundf(float x) { return (long long)roundf(x); }

long lrint(double x)   { return (long)nearbyint(x); }
long long llrint(double x)  { return (long long)nearbyint(x); }
long lrintf(float x)   { return (long)nearbyintf(x); }
long long llrintf(float x)  { return (long long)nearbyintf(x); }

double nearbyint(double x)
{
	/* round-half-to-even, the default rounding mode */
	double t = round(x);
	if (fabs(x - t) == 0.5) {
		double even = 2.0 * floor(t / 2.0);
		if (fabs(t - even) == 1.0)
			t = even;
	}
	return t;
}

float nearbyintf(float x)
{
	return (float)nearbyint((double)x);
}

/* ---- min/max/power-of-two ------------------------------------------------------ */

double fmax(double a, double b)  { return a > b ? a : b; }
double fmin(double a, double b)  { return a < b ? a : b; }
float fmaxf(float a, float b)    { return a > b ? a : b; }
float fminf(float a, float b)    { return a < b ? a : b; }

double ldexp(double x, int n)
{
	double r = x;

	if (n >= 0)
		while (n--) r *= 2.0;
	else
		while (n++) r /= 2.0;
	return r;
}

double scalbn(double x, int n) { return ldexp(x, n); }

double fmod(double x, double y)
{
	double q;

	if (y == 0.0)
		return 0.0 / 0.0;
	q = trunc(x / y);
	return x - q * y;
}

float fmodf(float x, float y)
{
	return (float)fmod((double)x, (double)y);
}

/* ---- cube root (Newton, doubles only - cbrtf wraps) ----------------------------- */

double cbrt(double x)
{
	double v = x, prev;
	int i;

	if (x == 0.0)
		return 0.0;
	v = x < 0 ? -x : x;
	v = v > 1.0 ? v : 1.0;
	for (i = 0; i < 40; i++) {
		prev = v;
		v = (2.0 * v + x / (v * v)) / 3.0;
		if (fabs(v - prev) <= 1e-15 * fabs(v))
			break;
	}
	return x < 0 ? -v : v;
}

float cbrtf(float x)
{
	return (float)cbrt((double)x);
}
