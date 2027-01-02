/*
 * Hontoh RTOS player glue - time over the X1600 OS timer.
 *
 * No Linux, no RTC, no syscalls.  Every clock in this file is derived from
 * x1600_ost_now_us() (free-running 64-bit microsecond OST counter) and
 * delays go through the µITRON kernel (tk_sleep_us/tk_dly_tsk) so sleeping
 * tasks really block instead of spinning.
 *
 * Wall clock: there is no battery-backed RTC on this board, so CLOCK_
 * REALTIME starts at the same epoch the FatFs get_fattime() stamps files
 * with (2027-01-01 00:00:00 UTC, see rtos/src/fs/diskio.c) and advances
 * with the OST.  Every conversion function in here is UTC: localtime is
 * gmtime until an RTC or a timezone setting exists.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <sys/time.h>

#include "hontoh/platform.h"
#include "hontoh/rtc.h"
#include "tron/tron.h"

/* Fallback wall-clock base: 2027-01-01 00:00:00 UTC (FatFs epoch).  When the
 * battery-backed RTC holds a plausible time it replaces this on first use. */
#define WALL_BASE_S 1798761600ULL
#define US_PER_S    1000000ULL

static uint64_t g_wall_base_s = WALL_BASE_S;
static uint64_t g_wall_base_us;
static int g_wall_inited;

static uint64_t wall_now_us(void)
{
	if (!g_wall_inited) {
		uint32_t epoch;
		g_wall_inited = 1;
		if (hontoh_rtc_read(&epoch) == 0)
			g_wall_base_s = epoch;
		g_wall_base_us = x1600_ost_now_us();
	}
	return g_wall_base_s * US_PER_S + (x1600_ost_now_us() - g_wall_base_us);
}

void hontoh_time_set_epoch(time_t epoch)
{
	g_wall_inited = 1;
	g_wall_base_s = (uint64_t)epoch;
	g_wall_base_us = x1600_ost_now_us();
	(void)hontoh_rtc_write((uint32_t)epoch);
}

/* ---- helpers ------------------------------------------------------------ */


static int kernel_ready(void)
{
	return tron_kernel_ready();
}

/* Busy-wait short spans when called before the kernel is up. */
static void spin_until_us(uint64_t target_us)
{
	while (x1600_ost_now_us() < target_us)
		;
}

/* ---- sleeping ------------------------------------------------------------ */

int nanosleep(const struct timespec *req, struct timespec *rem)
{
	uint64_t start, target;

	if (!req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
		errno = EINVAL;
		return -1;
	}
	start = x1600_ost_now_us();
	target = start + (uint64_t)req->tv_sec * US_PER_S +
		 (uint64_t)req->tv_nsec / 1000ULL;

	if (kernel_ready())
		tk_sleep_us((uint32_t)(target - start));
	else
		spin_until_us(target);

	if (rem) {
		uint64_t left = x1600_ost_now_us();
		rem->tv_sec = 0;
		rem->tv_nsec = 0;
		if (left < target) {
			rem->tv_sec = (time_t)((target - left) / US_PER_S);
			rem->tv_nsec = (long)(((target - left) % US_PER_S) * 1000ULL);
		}
	}
	return 0;
}

int usleep(useconds_t us)
{
	if (kernel_ready())
		tk_sleep_us((uint32_t)us);
	else if (us)
		spin_until_us(x1600_ost_now_us() + us);
	return 0;
}

unsigned int sleep(unsigned int s)
{
	if (kernel_ready()) {
		while (s > 3600u) {
			tk_dly_tsk(3600 * 1000);
			s -= 3600u;
		}
		if (s)
			tk_dly_tsk((RELTIM)(s * 1000u));
	} else if (s) {
		spin_until_us(x1600_ost_now_us() + (uint64_t)s * US_PER_S);
	}
	return 0;
}

/* ---- clocks --------------------------------------------------------------- */

int clock_gettime(clockid_t clk, struct timespec *ts)
{
	uint64_t now;

	if (!ts) {
		errno = EFAULT;
		return -1;
	}
	switch (clk) {
	case CLOCK_REALTIME:
	case CLOCK_PROCESS_CPUTIME_ID:
	case CLOCK_THREAD_CPUTIME_ID:
		now = wall_now_us();
		break;
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_MONOTONIC_COARSE:
	case CLOCK_BOOTTIME:
	default:
		/* Anything not wall-clock is the free-running OST. */
		now = x1600_ost_now_us();
		break;
	}
	ts->tv_sec = (time_t)(now / US_PER_S);
	ts->tv_nsec = (long)((now % US_PER_S) * 1000ULL);
	return 0;
}

int clock_getres(clockid_t clk, struct timespec *res)
{
	(void)clk;
	if (res) {
		res->tv_sec = 0;
		res->tv_nsec = 1000;	/* OST resolution: 1 us */
	}
	return 0;
}

int gettimeofday(struct timeval *restrict tv, struct timezone *restrict tz)
{
	uint64_t now = wall_now_us();

	(void)tz;			/* struct timezone ignored, as POSIX allows */
	if (tv) {
		tv->tv_sec = (time_t)(now / US_PER_S);
		tv->tv_usec = (suseconds_t)(now % US_PER_S);
	}
	return 0;
}

time_t time(time_t *out)
{
	time_t t = (time_t)(wall_now_us() / US_PER_S);

	if (out)
		*out = t;
	return t;
}

/* ---- civil time (all UTC; see file header) -------------------------------- */

static int is_leap(long y)
{
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

struct tm *gmtime_r(const time_t *t, struct tm *tm)
{
	long long days, rem;
	long y;
	int i;

	if (!t || !tm) {
		errno = EFAULT;
		return NULL;
	}
	days = (long long)(*t) / 86400;
	rem = (long long)(*t) % 86400;
	if (rem < 0) {
		rem += 86400;
		days -= 1;
	}
	for (y = 1970; days >= (is_leap(y) ? 366 : 365); y++)
		days -= is_leap(y) ? 366 : 365;
	for (; days < 0; y--)
		days += is_leap(y - 1) ? 366 : 365;
	tm->tm_year = (int)(y - 1900);
	tm->tm_yday = (int)days;
	for (i = 0; i < 12; i++) {
		int md = mdays[i] + (i == 1 && is_leap(y));
		if (days < md)
			break;
		days -= md;
	}
	tm->tm_mon = i;
	tm->tm_mday = (int)days + 1;
	tm->tm_hour = (int)(rem / 3600);
	tm->tm_min = (int)((rem % 3600) / 60);
	tm->tm_sec = (int)(rem % 60);
	/* 1970-01-01 was a Thursday (tm_wday 4). */
	tm->tm_wday = (int)(((long long)(*t) / 86400 + 4) % 7);
	if (tm->tm_wday < 0)
		tm->tm_wday += 7;
	tm->tm_isdst = 0;
	tm->tm_gmtoff = 0;
	tm->tm_zone = "UTC";
	return tm;
}

struct tm *localtime_r(const time_t *t, struct tm *tm)
{
	/* No RTC/zone support yet: local time is UTC. */
	return gmtime_r(t, tm);
}

struct tm *gmtime(const time_t *t)
{
	static struct tm tm;
	return gmtime_r(t, &tm);
}

struct tm *localtime(const time_t *t)
{
	static struct tm tm;
	return gmtime_r(t, &tm);
}

time_t timegm(struct tm *tm)
{
	long long days;
	long y;
	int i;

	if (!tm) {
		errno = EFAULT;
		return (time_t)-1;
	}
	y = tm->tm_year + 1900L;
	days = 0;
	for (long yy = 1970; yy < y; yy++)
		days += is_leap(yy) ? 366 : 365;
	for (long yy = y; yy < 1970; yy++)
		days -= is_leap(yy) ? 366 : 365;
	for (i = 0; i < tm->tm_mon && i < 12; i++)
		days += mdays[i] + (i == 1 && is_leap(y));
	days += tm->tm_mday - 1;
	return (time_t)(days * 86400LL +
			tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec);
}

time_t mktime(struct tm *tm)
{
	/* struct tm is read as UTC (see file header); mktime normalises it. */
	time_t t = timegm(tm);
	struct tm chk;

	gmtime_r(&t, &chk);
	*tm = chk;
	return t;
}

double difftime(time_t a, time_t b)
{
	return (double)a - (double)b;
}

/* ---- formatting / parsing ------------------------------------------------------ */

size_t strftime(char *s, size_t max, const char *fmt, const struct tm *tm)
{
	size_t o = 0;
	char tmp[8];

	if (!s || !max)
		return 0;
	for (; *fmt && o < max; fmt++) {
		int n = 0;
		const char *ins = NULL;

		if (*fmt != '%') {
			s[o++] = *fmt;
			continue;
		}
		fmt++;
		switch (*fmt) {
		case 'Y': n = snprintf(tmp, sizeof(tmp), "%d", tm->tm_year + 1900); break;
		case 'm': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_mon + 1); break;
		case 'd': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_mday); break;
		case 'H': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_hour); break;
		case 'M': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_min); break;
		case 'S': n = snprintf(tmp, sizeof(tmp), "%02d", tm->tm_sec); break;
		case 'j': n = snprintf(tmp, sizeof(tmp), "%03d", tm->tm_yday + 1); break;
		case 'w': n = snprintf(tmp, sizeof(tmp), "%d", tm->tm_wday); break;
		case '%': tmp[0] = '%'; tmp[1] = '\0'; n = 1; break;
		case 'p': ins = tm->tm_hour < 12 ? "AM" : "PM"; n = 2; break;
		case 'T':
			n = snprintf(s + o, max - o, "%02d:%02d:%02d",
				     tm->tm_hour, tm->tm_min, tm->tm_sec);
			return n < 0 ? 0 : o + (size_t)n;
		case 'F':
			n = snprintf(s + o, max - o, "%d-%02d-%02d",
				     tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday);
			return n < 0 ? 0 : o + (size_t)n;
		default:
			s[o++] = '%';
			if (o < max)
				s[o++] = *fmt;
			continue;
		}
		if (ins) {
			size_t l = strlen(ins);

			if (o + l >= max)
				return 0;
			memcpy(s + o, ins, l);
			o += l;
		} else if (n > 0) {
			if (o + (size_t)n >= max)
				return 0;
			memcpy(s + o, tmp, (size_t)n);
			o += (size_t)n;
		} else if (n < 0) {
			return 0;
		}
	}
	if (o >= max)
		return 0;
	s[o] = '\0';
	return o;
}

static int two(const char **p, int hi)
{
	int v = 0, n = 0;

	while (n < 2 && **p >= '0' && **p <= '9') {
		v = v * 10 + (**p - '0');
		(*p)++;
		n++;
	}
	return n ? v : hi;
}

static int three(const char **p, int hi)
{
	int v = 0, n = 0;

	while (n < 3 && **p >= '0' && **p <= '9') {
		v = v * 10 + (**p - '0');
		(*p)++;
		n++;
	}
	return n ? v : hi;
}

char *strptime(const char *s, const char *fmt, struct tm *tm)
{
	const char *p = fmt;

	for (; *p; p++) {
		if (isspace((unsigned char)*p)) {
			while (isspace((unsigned char)*s))
				s++;
			continue;
		}
		if (*p != '%') {
			if (*s != *p)
				return NULL;
			s++;
			continue;
		}
		p++;
		switch (*p) {
		case 'Y': {
			int neg = 0, v = 0;

			if (*s == '-') { neg = 1; s++; }
			while (*s >= '0' && *s <= '9')
				v = v * 10 + (*s++ - '0');
			tm->tm_year = (neg ? -v : v) - 1900;
			break;
		}
		case 'y':
			tm->tm_year = two(&s, tm->tm_year);
			if (tm->tm_year < 100)
				tm->tm_year += tm->tm_year < 70 ? 100 : 0;
			break;
		case 'm': tm->tm_mon = two(&s, tm->tm_mon) - 1; break;
		case 'd': tm->tm_mday = two(&s, tm->tm_mday); break;
		case 'H': tm->tm_hour = two(&s, tm->tm_hour); break;
		case 'M': tm->tm_min = two(&s, tm->tm_min); break;
		case 'S': tm->tm_sec = two(&s, tm->tm_sec); break;
		case 'j': tm->tm_yday = three(&s, tm->tm_yday); break;
		case 'p':
			if ((s[0] == 'A' || s[0] == 'P') && s[1] == 'M') {
				if (s[0] == 'P' && tm->tm_hour < 12)
					tm->tm_hour += 12;
				if (s[0] == 'A' && tm->tm_hour == 12)
					tm->tm_hour = 0;
				s += 2;
			} else {
				return NULL;
			}
			break;
		case '%':
			if (*s != '%')
				return NULL;
			s++;
			break;
		default:
			return NULL;
		}
	}
	return (char *)s;
}

void tzset(void)
{
	/* UTC everywhere (see file header): nothing to compute. */
}
