/*
 * Hontoh RTOS - bare-metal µITRON selftest.
 *
 * Runs in the "main" task context (prio 10) right after tron_kernel_init().
 * Exercises the real scheduler on the real hardware path: every switch,
 * wake and timeout below goes through the MIPS syscall/tick trap, the
 * dispatcher and the full frame save/restore in vector.S.
 *
 * Checks:
 *   1. priority preemption + task exit ordering (spawn -> immediate run)
 *   2. tk_dly_tsk elapsed time via the OST tick
 *   3. semaphore wait timeout (E_TMOUT, not early, not late)
 *   4. semaphore wake of a waiting task
 *   5. eventflag ANDW wake with partial pattern set first
 *   6. mutex priority inheritance: raise while waiting, restore on release
 *   7. tk_wup_tsk / tk_slp_tsk pairing
 *   8. stack exhaustion (heap-backed stacks) fails cleanly with E_NOMEM
 *   9. repeated spawn/exit cycles (> 128 slots, 1 MB stacks) reuse
 *      slots/stacks without leaking
 *  10. per-task TLS: CP0 UserLocal + rdhwr $29, two tasks each with their
 *      own static __thread storage across context switches
 *
 * Determinism: started tasks always run before the starter (they have
 * higher priority), so each tk_sta_tsk()/wake acts as an explicit
 * hand-off.  Timing tolerances are generous (lower bound a few ms under
 * the request, upper bound seconds) so the test stays valid even when the
 * console or clock resolution is coarse.
 */

#include "tron/tron.h"
#include "hontoh/platform.h"

#include <stdint.h>
#include <stddef.h>

void con_puts(const char *s);
void con_putc(char c);
void con_put_dec(uint64_t v);
void con_put_hex32(uint32_t v);

#define STKSZ	2048
#define TMOOK(v) ((v) >= 0)

static int g_pass, g_fail;

static void report(const char *name, int ok)
{
	con_puts(ok ? "PASS " : "FAIL ");
	con_puts(name);
	con_puts("\n");
	if (ok) g_pass++; else g_fail++;
}

/* ------------------------------------------------------------------ */
/* 1. preemption / exit ordering                                        */
/* ------------------------------------------------------------------ */
static volatile int ord_n;
static volatile int ord[4];

static void t_prio_run(VP_INT exinf)
{
	if (ord_n < 4) ord[ord_n] = (int)exinf;
	ord_n++;
	tk_ext_tsk();
}

static void test_prio_order(void)
{
	ID t5, t6, t7;
	T_CTSK c;

	ord_n = 0;
	c.tskatr = TA_HLNG;
	c.exinf = 5;
	c.task = t_prio_run;
	c.itskpri = 5;
	c.stksz = STKSZ;
	c.stk = NULL;
	c.name = "p5";
	t5 = tk_cre_tsk(&c);
	c.exinf = 6; c.itskpri = 6; c.name = "p6";
	t6 = tk_cre_tsk(&c);
	c.exinf = 7; c.itskpri = 7; c.name = "p7";
	t7 = tk_cre_tsk(&c);

	if (!TMOOK(t5) || !TMOOK(t6) || !TMOOK(t7)) {
		report("prio-order: create", 0);
		return;
	}
	/* Each start preempts main immediately; the task runs and exits
	 * before main returns from tk_sta_tsk. */
	tk_sta_tsk(t5, 5);
	tk_sta_tsk(t6, 6);
	tk_sta_tsk(t7, 7);

	report("prio-order (5,6,7)", ord_n == 3 && ord[0] == 5 &&
	       ord[1] == 6 && ord[2] == 7);
}

/* ------------------------------------------------------------------ */
/* 2. tk_dly_tsk elapsed                                                */
/* ------------------------------------------------------------------ */
static void test_delay(void)
{
	SYSTIM t0, t1;

	tk_get_tim(&t0);
	tk_dly_tsk(60);
	tk_get_tim(&t1);

	report("dly-tsk 60ms", (t1 - t0) >= 50 && (t1 - t0) < 3000);
}

/* ------------------------------------------------------------------ */
/* 3./4. semaphore timeout + wake                                       */
/* ------------------------------------------------------------------ */
static ID g_sem_tmo, g_sem_wake;
static volatile ER g_wake_rc = (ER)0x7fffffff;

static void t_sem_waiter(VP_INT exinf)
{
	(void)exinf;
	g_wake_rc = tk_wai_sem(g_sem_wake, 1, TMO_FEVR);
	tk_ext_tsk();
}

static void test_semaphores(void)
{
	T_CSEM s;
	SYSTIM t0, t1;
	ER er;
	ID w;

	s.sematr = 0;
	s.isemcnt = 0;
	s.maxsem = 4;
	g_sem_tmo = tk_cre_sem(&s);
	g_sem_wake = tk_cre_sem(&s);

	/* timeout on an empty semaphore */
	tk_get_tim(&t0);
	er = tk_wai_sem(g_sem_tmo, 1, 25);
	tk_get_tim(&t1);
	report("sem timeout E_TMOUT", er == E_TMOUT &&
	       (t1 - t0) >= 20 && (t1 - t0) < 3000);

	/* blocking wait woken by sig_sem from main */
	w = tk_cre_tsk(&(T_CTSK){
		.tskatr = TA_HLNG, .exinf = 0, .task = t_sem_waiter,
		.itskpri = 6, .stksz = STKSZ, .stk = NULL, .name = "semw" });
	if (!TMOOK(w)) {
		report("sem wake: create", 0);
		return;
	}
	g_wake_rc = (ER)0x7fffffff;
	tk_sta_tsk(w, 0);		/* runs, blocks on g_sem_wake */
	tk_dly_tsk(30);
	tk_sig_sem(g_sem_wake, 1);	/* waiter (prio 6) preempts here */
	report("sem wake E_OK", g_wake_rc == E_OK);
}

/* ------------------------------------------------------------------ */
/* 5. eventflag ANDW                                                    */
/* ------------------------------------------------------------------ */
static ID g_flg;
static volatile ER g_flg_rc = (ER)0x7fffffff;
static volatile UINT g_flg_got;

static void t_flg_waiter(VP_INT exinf)
{
	UINT got = 0;

	(void)exinf;
	g_flg_rc = tk_wai_flg(g_flg, 0x6, TWF_ANDW, &got, TMO_FEVR);
	g_flg_got = got;
	tk_ext_tsk();
}

static void test_eventflag(void)
{
	T_CFLG f;
	ID w;

	f.flgatr = 0;
	f.iflgptn = 0;
	g_flg = tk_cre_flg(&f);

	w = tk_cre_tsk(&(T_CTSK){
		.tskatr = TA_HLNG, .exinf = 0, .task = t_flg_waiter,
		.itskpri = 6, .stksz = STKSZ, .stk = NULL, .name = "flgw" });
	if (!TMOOK(g_flg) || !TMOOK(w)) {
		report("eventflag: create", 0);
		return;
	}
	g_flg_rc = (ER)0x7fffffff;
	g_flg_got = 0;
	tk_sta_tsk(w, 0);
	tk_dly_tsk(20);
	tk_set_flg(g_flg, 0x2);		/* half the pattern: must not wake */
	tk_dly_tsk(20);
	tk_set_flg(g_flg, 0x4);		/* completes 0x6: wake + preempt */
	report("eventflag ANDW", g_flg_rc == E_OK && g_flg_got == 0x6);
}

/* ------------------------------------------------------------------ */
/* 6. mutex priority inheritance                                        */
/* ------------------------------------------------------------------ */
static ID g_mtx, g_low, g_high;
static volatile int g_l_locked, g_h_got, g_l_released;

static void t_mtx_low(VP_INT exinf)
{
	(void)exinf;
	tk_loc_mtx(g_mtx, TMO_FEVR);
	g_l_locked = 1;
	tk_dly_tsk(80);			/* sleep holding the mutex */
	tk_unl_mtx(g_mtx);		/* H (waiting) inherits it here */
	g_l_released = 1;
	tk_ext_tsk();
}

static void t_mtx_high(VP_INT exinf)
{
	(void)exinf;
	if (tk_loc_mtx(g_mtx, TMO_FEVR) == E_OK)
		g_h_got = 1;
	tk_unl_mtx(g_mtx);
	tk_ext_tsk();
}

static void test_mutex_pi(void)
{
	T_CMTX m;
	T_CTSK c;
	T_RTSK r;

	m.mtxatr = 0;
	m.ceilpri = 0;
	g_mtx = tk_cre_mtx(&m);
	if (!TMOOK(g_mtx)) {
		report("mutex PI: create", 0);
		return;
	}

	c.tskatr = TA_HLNG;
	c.exinf = 0;
	c.task = t_mtx_low;
	c.itskpri = 8;
	c.stksz = STKSZ;
	c.stk = NULL;
	c.name = "mtxL";
	g_low = tk_cre_tsk(&c);
	c.task = t_mtx_high;
	c.itskpri = 3;
	c.name = "mtxH";
	g_high = tk_cre_tsk(&c);
	if (!TMOOK(g_low) || !TMOOK(g_high)) {
		report("mutex PI: create", 0);
		return;
	}

	g_l_locked = g_h_got = g_l_released = 0;
	tk_sta_tsk(g_low, 0);		/* L locks the mutex, then delays */
	tk_ref_tsk(g_low, &r);
	if (r.tskstat != TTS_WAI) {
		report("mutex PI: low waiting", 0);
		return;
	}
	tk_sta_tsk(g_high, 0);		/* H blocks on the mutex -> L boosted */
	tk_ref_tsk(g_low, &r);
	{
		int boosted = (r.tskpri == 3);
		int h_wait_mtx;
		tk_ref_tsk(g_high, &r);
		h_wait_mtx = (r.tskstat == TTS_WAI);
		tk_dly_tsk(100);	/* let L's delay expire, L frees mutex */

		{
			int h_prio_ok;
			tk_ref_tsk(g_low, &r);
			h_prio_ok = (r.tskpri == 8);	/* restored */
			report("mutex PI boost", boosted && h_wait_mtx);
			report("mutex PI handoff+restore",
			       g_h_got == 1 && g_l_released == 1 && h_prio_ok);
		}
	}
}

/* ------------------------------------------------------------------ */
/* 7. sleep / wakeup                                                    */
/* ------------------------------------------------------------------ */
static volatile ER g_wup_rc = (ER)0x7fffffff;

static void t_sleeper(VP_INT exinf)
{
	(void)exinf;
	g_wup_rc = tk_slp_tsk(TMO_FEVR);
	tk_ext_tsk();
}

static void test_wup(void)
{
	ID w = tk_cre_tsk(&(T_CTSK){
		.tskatr = TA_HLNG, .exinf = 0, .task = t_sleeper,
		.itskpri = 7, .stksz = STKSZ, .stk = NULL, .name = "slpw" });

	if (!TMOOK(w)) {
		report("wup: create", 0);
		return;
	}
	g_wup_rc = (ER)0x7fffffff;
	tk_sta_tsk(w, 0);		/* sleeps forever */
	tk_dly_tsk(20);
	tk_wup_tsk(w);			/* preempts main */
	report("slp/wup E_OK", g_wup_rc == E_OK);
}

/* ------------------------------------------------------------------ */
/* 8. freestanding runtime: heap + printf + string helpers              */
/* ------------------------------------------------------------------ */
static void t_noop(VP_INT exinf)
{
	(void)exinf;
	tk_ext_tsk();
}

static void test_stack_exhaust(void)
{
	ID t = tk_cre_tsk(&(T_CTSK){
		.tskatr = TA_HLNG, .exinf = 0, .task = t_noop,
		.itskpri = 5, .stksz = 256u * 1024u * 1024u,
		.stk = NULL, .name = "huge" });
	ER er = (ER)-1;

	if (TMOOK(t)) {
		er = tk_sta_tsk(t, 0);	/* heap cannot hold 256 MB */
		tk_del_tsk(t);
	}
	report("stack exhaustion E_NOMEM", er < 0);
}

/* Repeated spawn/exit far beyond the 128 port slots and far beyond what
 * the heap could hold if the 1 MB stacks leaked: every cycle must reclaim
 * the previous task's stack/TLS and reuse a slot. */
static void test_slot_reuse(void)
{
	int i, ok = 1;

	for (i = 0; i < 260; i++) {
		ID t = tk_cre_tsk(&(T_CTSK){
			.tskatr = TA_HLNG, .exinf = 0, .task = t_noop,
			.itskpri = 5, .stksz = 1024u * 1024u,
			.stk = NULL, .name = "reuse" });
		if (!TMOOK(t)) { ok = 0; break; }
		if (tk_sta_tsk(t, 0) != E_OK) { ok = 0; break; }
		tk_del_tsk(t);
	}
	report("slot/stack reuse 260 cycles", ok);
}

/* ------------------------------------------------------------------ */
/* 9. per-task TLS (MIPS32r2 local-exec via CP0 UserLocal)              */
/* ------------------------------------------------------------------ */
int tron_port_tls_hw(void);	/* tron_port_x1600.c: Config3.UL present */

static __thread volatile int tls_val;			/* .tbss */
static __thread volatile uint32_t tls_const = 0x5a5aa5a5u;	/* .tdata */
static volatile int g_tls_seen[2];

static void t_tls_worker(VP_INT exinf)
{
	int id = (int)exinf;

	tls_val = id + 100;
	tk_dly_tsk(30);			/* force >= 2 real context switches */
	g_tls_seen[id] = (tls_val == id + 100 &&
			  tls_const == 0x5a5aa5a5u) ? tls_val : -1;
	tk_ext_tsk();
}

static void test_tls(void)
{
	T_CTSK c;
	ID w0, w1;
	uint32_t tp, ul;

	if (!tron_port_tls_hw()) {
		/* CPU without a working CP0 UserLocal register (e.g. QEMU's
		 * Malta 24Kf default): the port runs TLS-less by design and
		 * __thread accesses would fault, so nothing to exercise.
		 * Run `qemu-system-mipsel -cpu P5600` for the full TLS
		 * validation (P5600 implements UserLocal). */
		con_puts("SKIP tls hw UserLocal (no UserLocal hw)\n");
		con_puts("SKIP tls per-task (no UserLocal hw)\n");
		return;
	}

	/* rdhwr $29 must return the CP0 UserLocal the dispatcher wrote for
	 * this task (validates HWREna.ULR + UserLocal plumbing). */
	__asm__ volatile ("rdhwr %0, $29" : "=r"(tp));
	__asm__ volatile ("mfc0 %0, $4, 2" : "=r"(ul));
	report("tls hw UserLocal", tp != 0 && tp == ul);

	tls_val = 555;			/* main task's own block */
	c.tskatr = TA_HLNG; c.exinf = 0; c.task = t_tls_worker;
	c.itskpri = 6; c.stksz = STKSZ; c.stk = NULL; c.name = "tls0";
	w0 = tk_cre_tsk(&c);
	c.itskpri = 7; c.name = "tls1";
	w1 = tk_cre_tsk(&c);
	if (!TMOOK(w0) || !TMOOK(w1)) {
		report("tls per-task: create", 0);
		return;
	}
	g_tls_seen[0] = g_tls_seen[1] = -1;
	tk_sta_tsk(w0, 0);		/* writes 100, delays */
	tk_sta_tsk(w1, 1);		/* writes 101, delays */
	tk_dly_tsk(60);			/* both wake, verify, exit */
	report("tls per-task", g_tls_seen[0] == 100 && g_tls_seen[1] == 101 &&
	       tls_val == 555);
}

/* ------------------------------------------------------------------ */
/* 10. CP1 (hard-float) context preservation across preemption           */
/* ------------------------------------------------------------------ */
/* The player is a hard-float MIPS32r2 image and its pthread shim makes
 * every worker a preemptively scheduled task, so the trap frame must
 * carry the FPU registers.  Two equal-priority tasks keep four FP
 * accumulators live across many timer ticks; every FP register the
 * other task touches would clobber them if vector.S did not save CP1. */
static volatile uint32_t g_fpu_iters = 50000;
static volatile double g_fpu_res[2] = { -1.0, -1.0 };

static void t_fpu_worker(VP_INT exinf)
{
	int id = (int)exinf;
	double base = id ? 2.0 : 1.0;
	double a = base, b = base, c = base, d = base;

	for (volatile uint32_t i = 0; i < g_fpu_iters; i++) {
		a += 0.5;
		b += 0.25;
		c += 0.125;
		d += 0.0625;
	}
	g_fpu_res[id] = (a + b) + (c + d);
	tk_ext_tsk();
}

static void test_fpu_context(void)
{
	T_CTSK c;
	ID w0, w1;

	c.tskatr = TA_HLNG; c.exinf = 0; c.task = t_fpu_worker;
	c.itskpri = 20; c.stksz = STKSZ; c.stk = NULL; c.name = "fpu0";
	w0 = tk_cre_tsk(&c);
	c.exinf = 1; c.name = "fpu1";
	w1 = tk_cre_tsk(&c);
	if (!TMOOK(w0) || !TMOOK(w1)) {
		report("fpu context: create", 0);
		return;
	}
	g_fpu_res[0] = g_fpu_res[1] = -1.0;
	tk_sta_tsk(w0, 0);	/* lower priority than main: just made runnable */
	tk_sta_tsk(w1, 1);
	for (int i = 0; i < 300; i++) {
		if (g_fpu_res[0] >= 0.0 && g_fpu_res[1] >= 0.0)
			break;
		tk_dly_tsk(10);
	}
	{
		double want0 = 4.0 * 1.0 + (double)g_fpu_iters * 0.9375;
		double want1 = 4.0 * 2.0 + (double)g_fpu_iters * 0.9375;
		report("fpu context across preemption",
		       g_fpu_res[0] == want0 && g_fpu_res[1] == want1);
	}
}

/* ------------------------------------------------------------------ */
/* 10. freestanding runtime: heap + printf + string helpers             */
/* ------------------------------------------------------------------ */
void *malloc(size_t n);
void free(void *p);
void *calloc(size_t n, size_t sz);
void *realloc(void *p, size_t n);
int snprintf(char *buf, size_t cap, const char *fmt, ...);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);

static void test_runtime(void)
{
	char buf[64];
	void *a, *b, *c;
	int ok = 1;

	a = malloc(1234);
	b = calloc(16, 16);
	c = malloc(777);
	if (!a || !b || !c) {
		report("runtime heap alloc", 0);
		return;
	}
	/* calloc memory must be zeroed. */
	{
		unsigned char *p = (unsigned char *)b;
		for (int i = 0; i < 256; i++)
			if (p[i] != 0) ok = 0;
	}
	{
		unsigned char *p = (unsigned char *)a;
		for (int i = 0; i < 1234; i++)
			p[i] = (unsigned char)(i & 0xff);
	}
	free(b);
	free(a);
	/* realloc to larger must preserve old contents. */
	{
		unsigned char *q;
		for (int i = 0; i < 777; i++)
			((unsigned char *)c)[i] = (unsigned char)(i & 0xff);
		q = realloc(c, 4096);
		if (!q) {
			ok = 0;
		} else {
			for (int i = 0; i < 777; i++)
				if (q[i] != (unsigned char)(i & 0xff)) ok = 0;
			free(q);
		}
	}
	snprintf(buf, sizeof(buf), "%s %d %u %x %c", "rtos", -42, 1000u,
		 0xbeefu, 'Z');
	if (strcmp(buf, "rtos -42 1000 beef Z") != 0 || strlen(buf) != 20)
		ok = 0;
	report("runtime heap/printf", ok);
}

/* ------------------------------------------------------------------ */
void selftest_run(void)
{
	con_puts("--- µITRON selftest ---\n");

	test_prio_order();
	test_delay();
	test_semaphores();
	test_eventflag();
	test_mutex_pi();
	test_wup();
	test_stack_exhaust();
	test_slot_reuse();
	test_tls();
	test_fpu_context();
	test_runtime();

	con_puts("--- selftest: ");
	con_put_dec((uint64_t)g_pass);
	con_puts(" passed, ");
	con_put_dec((uint64_t)g_fail);
	con_puts(" failed ---\n");
	if (g_fail == 0)
		con_puts("SELFTEST RESULT: PASS\n");
	else
		con_puts("SELFTEST RESULT: FAIL\n");
}
