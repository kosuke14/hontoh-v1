/*
 * Hontoh RTOS player glue - the raw syscall() surface, as a libc ABI shim.
 *
 * This is NOT Linux forwarding: there is no Linux kernel underneath.  The
 * player's objects (and the vendored OpenJOC Rust std, which calls the
 * glibc syscall() wrapper by name) expect the glibc syscall() ABI, and
 * this file re-spells the handful of calls they actually make onto the
 * RTOS services (µITRON kernel, OST timer, VFS) - a shim over RTOS
 * services, not an emulation of a kernel boundary.
 *
 * Numbers are the o32 MIPS numbers this toolchain's <sys/syscall.h>
 * spells (SYS_futex = 4238 etc., __NR_Linux + n).  Only the numbers the
 * player and OpenJOC actually use are implemented; everything else gets
 * the honest -1/ENOSYS, which is exactly what an old kernel would say:
 *
 *   SYS_getrandom     native PRNG (OST-seeded LCG - NOT cryptographic;
 *                     the same quality the /dev/urandom node has)
 *   SYS_gettid        the µITRON task id (tk_get_tid)
 *   SYS_ioprio_set    accepted no-op (single task, no I/O scheduler)
 *   SYS_delete_module -1/ENOENT: no modules ever loaded; led_i2c.c treats
 *                     ENOENT as "the module is already gone", which is
 *                     the bare-metal truth
 *   SYS_renameat2     RENAME_NOREPLACE via VFS stat+rename (the *at
 *                     dirfd arguments go through the glue_stat.c fd-path
 *                     resolution); RENAME_EXCHANGE/WHITEOUT are EINVAL so
 *                     callers take their documented fallback
 *   SYS_futex         WAIT/WAKE/WAIT_BITSET/WAKE_BITSET (with or without
 *                     FUTEX_PRIVATE_FLAG) over an address-keyed table of
 *                     µITRON event flags - one flag per contended word,
 *                     one bit per waiter, so a WAKE really unblocks the
 *                     sleeping task instead of polling.  WAIT_BITSET
 *                     timeouts are absolute CLOCK_MONOTONIC (Linux rule,
 *                     and what Rust std passes); FUTEX_WAIT is relative.
 *   SYS_statx         -1/ENOSYS: OpenJOC's try_statx falls back to
 *                     stat64, which the VFS provides
 *
 * Unknown numbers return -1 with ENOSYS.  Like glibc, errors are reported
 * as -1 with errno set (never as a negative errno in the return value).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>

#include "tron/tron.h"
#include "hontoh/platform.h"

/* glue_stat.c: resolve a *at() (dirfd, path) pair to an absolute VFS
 * path (AT_FDCWD, the tracked-dirfd registry, or the volume root). */
extern int hontoh_glue_fdpath(int dirfd, const char *path, char *out,
			      size_t cap);

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE	(1 << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE		(1 << 1)
#endif
#ifndef RENAME_WHITEOUT
#define RENAME_WHITEOUT		(1 << 2)
#endif

/* ---- futex over µITRON event flags ------------------------------------------ */

#define FUTEX_WAIT	0
#define FUTEX_WAKE	1
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_BITSET_ANY 0xffffffffu

#define FX_WORDS	16
#define FX_WAITERS	31		/* bits 0..30 of one event flag */
#define FX_BIT(clr)	(1u << (clr))

struct fx_word {
	void *addr;			/* the futex word this flag serves  */
	ID flg;				/* one event flag per word          */
	uint32_t wbits;			/* bit b = waiter slot b registered */
	uint32_t wbitsel[FX_WAITERS];	/* per-waiter futex bitset          */
};

static struct fx_word g_fx[FX_WORDS];
static ID g_fx_mtx;

static void fx_lock(void)
{
	if (!g_fx_mtx) {
		T_CMTX cm;

		memset(&cm, 0, sizeof(cm));
		cm.mtxatr = 0;
		g_fx_mtx = tk_cre_mtx(&cm);
		if (g_fx_mtx <= 0) {
			g_fx_mtx = 0;
			return;		/* early boot: run unlocked */
		}
	}
	tk_loc_mtx(g_fx_mtx, TMO_FEVR);
}

static void fx_unlock(void)
{
	if (g_fx_mtx > 0)
		tk_unl_mtx(g_fx_mtx);
}

static struct fx_word *fx_find(void *addr)
{
	int i;

	for (i = 0; i < FX_WORDS; i++)
		if (g_fx[i].addr == addr)
			return &g_fx[i];
	return NULL;
}

/* Find or create the word record for addr (mutex held). */
static struct fx_word *fx_word(void *addr)
{
	struct fx_word *w = fx_find(addr);
	int i;

	if (w)
		return w;
	for (i = 0; i < FX_WORDS; i++) {
		if (!g_fx[i].addr && !g_fx[i].wbits) {
			T_CFLG cf;

			if (g_fx[i].flg <= 0) {
				memset(&cf, 0, sizeof(cf));
				cf.flgatr = 0;
				cf.iflgptn = 0;
				g_fx[i].flg = tk_cre_flg(&cf);
				if (g_fx[i].flg <= 0)
					return NULL;
			}
			g_fx[i].addr = addr;
			return &g_fx[i];
		}
	}
	return NULL;
}

/* Register this task as waiter b for addr (mutex held); -1 when full. */
static int fx_register(struct fx_word *w, uint32_t bitset)
{
	int b;

	for (b = 0; b < FX_WAITERS; b++) {
		if (!(w->wbits & FX_BIT(b))) {
			w->wbits |= FX_BIT(b);
			w->wbitsel[b] = bitset;
			return b;
		}
	}
	return -1;
}

/* Drop waiter b (mutex held); frees the record when the last one leaves. */
static void fx_unregister(struct fx_word *w, int b)
{
	w->wbits &= ~FX_BIT(b);
	if (!w->wbits) {
		w->addr = NULL;
		/* The flag object stays for reuse (creating and deleting
		 * kernel objects on every contended lock is worse). */
	}
}

/* timespec -> TMO milliseconds.  relative != 0: the value is a relative
 * wait; otherwise it is an absolute CLOCK_MONOTONIC deadline (the
 * FUTEX_WAIT_BITSET rule). */
static long fx_tmo(const struct timespec *ts, int relative)
{
	uint64_t us;

	if (!ts)
		return TMO_FEVR;
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 ||
	    ts->tv_nsec >= 1000000000L)
		return TMO_POL;
	us = (uint64_t)ts->tv_sec * 1000000ULL +
	     (uint64_t)ts->tv_nsec / 1000u;
	if (!relative) {
		uint64_t now = x1600_ost_now_us();

		us = (us > now) ? us - now : 0;
	}
	if (us == 0)
		return TMO_POL;
	us = (us + 999) / 1000;
	if (us > (uint64_t)0x7fffff00)
		us = (uint64_t)0x7fffff00;	/* keep -1 reserved (FEVR) */
	return (long)us;
}

static int fx_wait(uint32_t *uaddr, uint32_t expected, const struct timespec *ts,
		   int relative, uint32_t bitset)
{
	struct fx_word *w;
	int slot;
	long tmo;
	ER er;

	if (!uaddr || ((uintptr_t)uaddr & 3u)) {
		errno = EINVAL;
		return -1;
	}
	if (!bitset) {
		errno = EINVAL;		/* Linux: bitset 0 is invalid */
		return -1;
	}
	fx_lock();
	w = fx_word(uaddr);
	if (!w) {
		fx_unlock();
		errno = ENOSPC;
		return -1;
	}
	slot = fx_register(w, bitset);
	if (slot < 0) {
		fx_unlock();
		errno = EAGAIN;
		return -1;
	}
	fx_unlock();

	/*
	 * Re-check under our own registration: closes the lost-wakeup
	 * window between the caller's atomic check and this wait for the
	 * common mutex hand-off (Rust holds its own lock around the
	 * state change that precedes the WAKE).
	 */
	if (*(volatile uint32_t *)uaddr != expected) {
		fx_lock();
		fx_unregister(w, slot);
		fx_unlock();
		errno = EAGAIN;
		return -1;
	}

	tmo = fx_tmo(ts, relative);
	er = tk_wai_flg(w->flg, FX_BIT(slot), TWF_ORW | TWF_BITCLR,
			&(UINT){ 0 }, tmo);

	fx_lock();
	fx_unregister(w, slot);
	fx_unlock();

	if (er == E_OK)
		return 0;
	errno = (er == E_TMOUT) ? ETIMEDOUT : EAGAIN;
	return -1;
}

static int fx_wake(uint32_t *uaddr, int val, uint32_t bitset)
{
	struct fx_word *w;
	int n = 0, b;

	if (!uaddr || ((uintptr_t)uaddr & 3u)) {
		errno = EINVAL;
		return -1;
	}
	if (val <= 0)
		return 0;
	fx_lock();
	w = fx_find(uaddr);
	if (w) {
		for (b = 0; b < FX_WAITERS && n < val; b++) {
			if ((w->wbits & FX_BIT(b)) &&
			    (w->wbitsel[b] & bitset)) {
				(void)tk_set_flg(w->flg, FX_BIT(b));
				n++;
			}
		}
	}
	fx_unlock();
	return n;
}

/* ---- getrandom ------------------------------------------------------------------ */

static uint64_t g_prng;

static long sys_getrandom(void *buf, size_t len, unsigned int flags)
{
	uint8_t *p = buf;
	size_t i;
	uint64_t s;

	if (!buf && len) {
		errno = EFAULT;
		return -1;
	}
	if (flags & ~(1u /*GRND_NONBLOCK*/ | 2u /*GRND_RANDOM*/)) {
		errno = EINVAL;
		return -1;
	}
	s = g_prng;
	if (!s)
		s = x1600_ost_now_us() ^ 0x9E3779B97F4A7C15ULL;
	/* Mix the OST once per call so back-to-back callers diverge. */
	s ^= x1600_ost_now_us() << 17;
	for (i = 0; i < len; i++) {
		s = s * 6364136223846793005ULL + 1442695040888963407ULL;
		p[i] = (uint8_t)(s >> 33);
	}
	g_prng = s ? s : 1;
	return (long)len;
}

/* ---- renameat2 (RENAME_NOREPLACE) ------------------------------------------------ */

static long sys_renameat2(long olddirfd, const char *oldpath, long newdirfd,
			  const char *newpath, unsigned int flags)
{
	char oldbuf[160], newbuf[160];
	const char *oldp = oldpath, *newp = newpath;
	struct stat st;

	if (!oldpath || !newpath) {
		errno = EFAULT;
		return -1;
	}
	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT)) {
		errno = EINVAL;
		return -1;
	}
	/* Only NOREPLACE is implementable over this VFS; the callers
	 * (networkmusic.c, tapestore.c) treat EINVAL/ENOSYS/EOPNOTSUPP as
	 * "use the fallback" and carry reserve names, so refusing the
	 * other flags is safe. */
	if (flags & (RENAME_EXCHANGE | RENAME_WHITEOUT)) {
		errno = EINVAL;
		return -1;
	}
	if (oldpath[0] != '/') {
		if (hontoh_glue_fdpath((int)olddirfd, oldpath, oldbuf,
				       sizeof(oldbuf)) != 0)
			return -1;
		oldp = oldbuf;
	}
	if (newpath[0] != '/') {
		if (hontoh_glue_fdpath((int)newdirfd, newpath, newbuf,
				       sizeof(newbuf)) != 0)
			return -1;
		newp = newbuf;
	}

	if (flags & RENAME_NOREPLACE) {
		if (stat(newp, &st) == 0) {
			errno = EEXIST;
			return -1;
		}
		if (errno != ENOENT)
			return -1;	/* real failure, not "free" */
	}
	return rename(oldp, newp);
}

/* ---- the shim ---------------------------------------------------------------------- */

long syscall(long number, ...)
{
	va_list ap;
	long a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0;

	/* All six argument slots are read, exactly as glibc's own mips
	 * syscall() does: unused slots read register/stack garbage that
	 * is never consulted afterwards. */
	va_start(ap, number);
	a1 = va_arg(ap, long);
	a2 = va_arg(ap, long);
	a3 = va_arg(ap, long);
	a4 = va_arg(ap, long);
	a5 = va_arg(ap, long);
	a6 = va_arg(ap, long);
	va_end(ap);

	switch (number) {
	case SYS_getrandom:
		return sys_getrandom((void *)a1, (size_t)a2, (unsigned)a3);

	case SYS_gettid:
		return (long)tk_get_tid();	/* the µITRON task id */

	case SYS_ioprio_set:
		return 0;	/* one task, no I/O scheduler to talk to */

	case SYS_delete_module:
		/* No modules were ever loaded here; ENOENT is what the one
		 * caller (led_i2c.c) wants to see. */
		errno = ENOENT;
		return -1;

	case SYS_renameat2:
		return sys_renameat2(a1, (const char *)a2, a3,
				     (const char *)a4, (unsigned)a5);

	case SYS_futex: {
		uint32_t *uaddr = (uint32_t *)a1;
		long op = a2;
		uint32_t val = (uint32_t)a3;
		const struct timespec *ts = (const struct timespec *)a4;
		uint32_t bitset = (uint32_t)a6;
		int priv = (op & FUTEX_PRIVATE_FLAG) != 0;

		(void)priv;	/* one address space: no flag to honour */
		switch (op & 0x7f) {
		case FUTEX_WAIT:
			return fx_wait(uaddr, val, ts, 1, FUTEX_BITSET_ANY);
		case FUTEX_WAIT_BITSET:
			return fx_wait(uaddr, val, ts, 0,
				       bitset ? bitset : FUTEX_BITSET_ANY);
		case FUTEX_WAKE:
			return fx_wake(uaddr, (int)val, FUTEX_BITSET_ANY);
		case FUTEX_WAKE_BITSET:
			return fx_wake(uaddr, (int)val,
				       bitset ? bitset : FUTEX_BITSET_ANY);
		default:
			errno = ENOSYS;	/* no PI/requeue users exist */
			return -1;
		}
	}

	case SYS_statx:
		/* OpenJOC's try_statx falls back to stat64 on ENOSYS. */
		errno = ENOSYS;
		return -1;

	default:
		errno = ENOSYS;
		return -1;
	}
}
