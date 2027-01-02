/*
 * Hontoh RTOS - genuine bare-metal µITRON port for the Ingenic X1600E.
 *
 * Single MIPS32r2 core, no Linux/POSIX anything:
 *
 *   - Kernel lock = CP0 interrupt-mask critical section with a nesting
 *     counter.  Depth 0 -> IE restored to 1; depth > 0 -> IE forced to 0.
 *     Interrupts are therefore never delivered while a task holds the
 *     kernel lock, and the tick ISR can only preempt lock-free tasks.
 *
 *   - Context switch: every switch-out (voluntary or by the tick ISR) goes
 *     through a MIPS exception.  Voluntary switches execute `syscall`
 *     (tron_port_syscall_switch in vector.S); the trap handler saves the
 *     full register frame on the current task's own stack, so ISR-saved and
 *     voluntarily-saved contexts are the same shape.  The C dispatcher
 *     picks the next task, and the assembler restores its frame and eret's.
 *
 *   - Priorities: µITRON rule, 1 = highest .. 63 = lowest.  The dispatcher
 *     picks the lowest-numbered LIVE task; ties go round-robin by a
 *     "last scheduled" sequence number (tick timeslicing).  A dedicated
 *     idle context (prio 63) runs `wait` with interrupts enabled whenever
 *     nothing else is runnable.
 *
 *   - Blocking: tron_port_block() records an absolute deadline (0 =
 *     forever) in the task, marks it BLOCKED and switches away.  The tick
 *     ISR expires deadlines (real wakes win - a woken task is no longer
 *     BLOCKED and is skipped by the expiry scan).  block() returns with
 *     the kernel lock re-held: the dispatcher restores the incoming
 *     task's lock depth and forces Status.IE accordingly.
 *
 *   - Reschedule points: the dispatcher after every trap, and
 *     tron_port_unlock() when a wake/spawn/priority change raised
 *     g_need_resched (voluntary preemption on lock release).  No POSIX
 *     threads, no syscalls.
 *
 *   - Task stacks come from the freestanding heap (heap.c malloc, which
 *     nests tron_port_lock inside the kernel lock by design): the 64 KiB
 *     static pool of the early port did not scale to the player (128
 *     slots, default pthread stacks of 256 KiB).  A dead task's stack and
 *     its TLS block cannot be freed while its context (and this trap
 *     frame) may still live on them, so they are parked on a deferred
 *     reclaim list and free()d at the next trap or spawn - both run from
 *     a live task.
 *
 *   - Per-task TLS (MIPS32r2 local-exec): the link script lays out the
 *     .tdata/.tbss template and exports _tls_start/_tls_filesz/
 *     _tls_memsz.  Every task gets a heap block copying the .tdata bytes
 *     and zero-filling the rest; the dispatcher writes CP0 UserLocal
 *     (reg 4 sel 2) = block + 0x7000 on every switch-in.  The +0x7000
 *     bias matches the ABI's tprel encoding (verified against
 *     mipsel-rockbox ld: variable at template offset K is accessed at
 *     TP + K - 0x7000), so `rdhwr $3,$29`-based accesses land inside the
 *     block.  rdhwr $29 needs HWREna bit 29 (CP0 reg 7); the whole
 *     UserLocal path is self-validated by a pattern round-trip at init
 *     and disabled (old no-TLS behavior) on CPUs without the register.
 */

#include "tron_port.h"
#include "hontoh/platform.h"
#include "hontoh/irq.h"		/* x1600_irq_dispatch: INTC cascade on IP2 */

#include <string.h>	/* memset/strncpy: libc_min.c (freestanding) */

/* Freestanding heap (rtos/src/runtime/heap.c): task stacks and TLS blocks.
 * heap.c nests tron_port_lock inside our kernel lock by design, so taking
 * it here (spawn runs under the kernel lock) is expected and safe. */
void *malloc(size_t n);
void free(void *p);

/* Validation aid for host emulators (QEMU Malta fires the CP0 timer on
 * IP7, real X1600E OST hardware uses IP4).  Never defined for hardware
 * builds; see rtos/docs/PORT.md. */
#ifdef PORT_TICK_IP7
#define CAUSE_TICK_IP	(CAUSE_IP4 | CAUSE_IP7)
#else
#define CAUSE_TICK_IP	(CAUSE_IP4)
#endif

/* ---- CP0 bits ------------------------------------------------------ */
#define SR_IE		0x00000001u
#define SR_EXL		0x00000002u
#define SR_ERL		0x00000004u
#define SR_CU0		0x10000000u
#define SR_CU1		0x20000000u	/* CP1 usable in kernel mode (hard-float player) */
#define SR_IM4		0x00001000u	/* OST timer -> IP4 */
#define SR_IM2		0x00000400u	/* INTC cascade -> IP2 */
#define SR_BEV		0x00400000u
#define SR_IRQ_MASK	0x0000ff00u	/* IM7..IM0 */
#define CAUSE_IP4	0x00001000u
#define CAUSE_IP7	0x00008000u
#define CAUSE_IP2	0x00000400u
#define EXC_INT		0
#define EXC_SYS		8

/* TLS hardware: CP0 UserLocal (reg 4 sel 2); rdhwr $29 executes only with
 * HWREna.ULR (reg 7 sel 0, bit 29) enabled. */
#define HWRENA_ULR	(1u << 29)

/* Exception frame as laid out by vector.S (offsets 4*i for r[i]).
 * The player is hard-float: the frame also holds the complete MIPS32r2 CP1
 * state (32 x 32-bit FPRs with FR=0, plus FCSR), saved and restored on
 * every trap/context switch. */
struct port_frame {
	uint32_t r[32];
	uint32_t hi;
	uint32_t lo;
	uint32_t pc;
	uint32_t sr;
	uint32_t cause;
	uint32_t badv;
	uint32_t pad0, pad1;	/* offsets 152/156, keep FPR block at 160 */
	uint32_t fpr[32];	/* $f0..$f31, 32-bit FPRs (FR=0)            */
	uint32_t fcsr;		/* CP1 control/status register (reg 31)     */
	uint32_t pad2, pad3, pad4; /* keep FRAME_SZ (304, 16-byte) in step */
};
_Static_assert(sizeof(struct port_frame) == 304,
	       "port_frame layout must match vector.S");

/* ---- port task states / switch kinds -------------------------------- */
#define PRT_LIVE	1	/* runnable: on CPU or with a saved frame */
#define PRT_BLOCKED	2	/* waiting for wake or deadline */
#define PRT_DEAD	3	/* exited, context gone */
#define SW_SWITCH	0	/* syscall: keep caller LIVE (yield/preempt) */
#define SW_BLOCK	1	/* syscall: mark caller BLOCKED */
#define SW_EXIT		2	/* syscall: mark caller DEAD */

#define PORT_MAX_TASKS	128	/* slots 0=main, 1=idle, 2.. application */
#define PORT_MIN_STACK	1024u

/* TLS template exported by link.x1600.ld / link.player.ld: .tdata bytes at
 * _tls_start, file size and full memory size as absolute symbols (read via
 * the address-as-value idiom). */
extern char _tls_start[];
extern char _tls_filesz[];
extern char _tls_memsz[];

/* MIPS TLS ABI tprel bias: the linker encodes variable accesses as
 * TP + (template offset - 0x7000), so the thread pointer written into
 * CP0 UserLocal is the block base plus 0x7000 (verified against the
 * mipsel-rockbox ld: template offset 0 -> `lw -28672($tp)`).  The block
 * itself only needs _tls_memsz bytes; nothing ever dereferences the TP
 * value itself. */
#define TLS_TP_OFFSET	0x7000u

struct tron_port_task {
	void		*owner;		/* kernel tron_task_t *, NULL on idle */
	char		name[16];
	int		prio;		/* 1 highest .. 63 lowest */
	volatile int	state;
	volatile int	wakeup_rc;	/* 0 = woken, 1 = timed out */
	uint64_t	deadline_us;	/* absolute, 0 = forever */
	int		lock_depth;	/* kernel lock depth at switch-out */
	uint32_t	run_seq;	/* RR timeslice ordering */
	int		has_tcb_frame;	/* 1 = never ran: context is `frame` */
	uint32_t	*saved;		/* frame saved on the task stack by trap */
	void		*stack_base;	/* malloc'd stack (free()), NULL = static */
	size_t		stack_size;	/* usable bytes at the 16-aligned payload */
	void		*tls_block;	/* per-task TLS block (free()), NULL = none */
	struct port_frame frame;	/* manufactured initial context */
};

static struct tron_port_task g_port_tasks[PORT_MAX_TASKS];
static uint8_t g_idle_stack[2048] __attribute__((aligned(16)));

/* Deferred reclaim list for dead tasks' stacks + TLS blocks: they cannot
 * be free()d from the exit path itself (the exiting frame - and possibly
 * this dispatcher - still runs on that stack), so a later trap or spawn
 * reclaims them.  Each dead task parks at most one entry and both reclaim
 * points run between two exits, so the list never grows deep. */
struct port_dead_res {
	void	*stack_base;
	void	*tls_block;
};
static struct port_dead_res g_dead_res[16];
static volatile int g_dead_n;

static struct tron_port_task * volatile g_current;
static volatile int g_lock_depth;
static int g_saved_ie;
static volatile int g_in_trap;
static volatile int g_need_resched;
static volatile int g_switch_kind = SW_SWITCH;
static void (*g_tick_cb)(uint32_t);
static uint32_t g_tick_ms = 1;
static uint32_t g_run_seq;
static int g_port_ready;
static int g_tls_hw;			/* 1 = UserLocal round-trip verified */
static size_t g_tls_copy_sz;		/* bytes copied from .tdata */
static size_t g_tls_alloc_sz;		/* heap block size, 0 = no TLS */

void tron_port_syscall_switch(void);	/* vector.S */
uint32_t *tron_port_trap(uint32_t *frame);
extern char _exception_vector[];	/* link.x1600.ld */
static struct tron_port_task *pick_next(struct tron_port_task *cur);
static void port_flush_dead(void);
static int tls_block_new(void **out);
static void tls_tp_set(struct tron_port_task *t);
static void put_hex32(uint32_t v);

/* Runtime TLS hardware capability (UserLocal round-trip verified): for
 * the selftest and platform bring-up diagnostics. */
int tron_port_tls_hw(void) { return g_tls_hw; }

/* ------------------------------------------------------------------ */
/* CP0 helpers                                                          */
/* ------------------------------------------------------------------ */
static inline uint32_t rd_status(void)
{
	uint32_t v;
	__asm__ volatile ("mfc0 %0, $12" : "=r"(v));
	return v;
}

static inline void wr_status(uint32_t v)
{
	__asm__ volatile ("mtc0 %0, $12" :: "r"(v));
	__asm__ volatile ("ehb");
}

/* Only ever set/clear IE.  In particular irq_enable must NOT clear EXL:
 * the lock is taken and released inside the trap handler (kernel tick
 * hook), and wiping EXL there would unmask interrupts in the middle of
 * the trap, allowing a nested tick to corrupt the outer restore. */
static inline void irq_enable(void)
{
	wr_status(rd_status() | SR_IE);
}

static inline void irq_disable(void)
{
	wr_status(rd_status() & ~SR_IE);
}

static inline uint32_t rd_hwrena(void)
{
	uint32_t v;
	__asm__ volatile ("mfc0 %0, $7, 0" : "=r"(v));
	return v;
}

static inline void wr_hwrena(uint32_t v)
{
	__asm__ volatile ("mtc0 %0, $7, 0" :: "r"(v));
	__asm__ volatile ("ehb");
}

static inline uint32_t rd_userlocal(void)
{
	uint32_t v;
	__asm__ volatile ("mfc0 %0, $4, 2" : "=r"(v));
	return v;
}

static inline void wr_userlocal(uint32_t v)
{
	__asm__ volatile ("mtc0 %0, $4, 2" :: "r"(v));
	__asm__ volatile ("ehb");
}

static inline uint32_t rd_hwr_ulr(void)
{
	uint32_t v;
	__asm__ volatile ("rdhwr %0, $29" : "=r"(v));
	return v;
}

/* ------------------------------------------------------------------ */
/* Tiny 64-bit divide helpers (avoid libgcc; no 64-bit division in the  */
/* kernel hot path - these are only for time conversions/printf-land)   */
/* ------------------------------------------------------------------ */
uint64_t __udivdi3(uint64_t n, uint64_t d)
{
	uint64_t q = 0, r = 0;
	int i;

	if (d == 0) return 0;
	for (i = 63; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1u);
		if (r >= d) { r -= d; q |= (uint64_t)1 << i; }
	}
	return q;
}

uint64_t __umoddi3(uint64_t n, uint64_t d)
{
	uint64_t q = __udivdi3(n, d);
	return n - q * d;
}

/* ------------------------------------------------------------------ */
/* Per-task TLS (MIPS32r2 local-exec)                                   */
/* ------------------------------------------------------------------ */
static void tls_sizes_init(void)
{
	size_t memsz = (size_t)(unsigned long)_tls_memsz;
	size_t filesz = (size_t)(unsigned long)_tls_filesz;

	if (filesz > memsz)
		filesz = memsz;		/* paranoid: bad script geometry */
	if (memsz == 0) {
		g_tls_copy_sz = 0;
		g_tls_alloc_sz = 0;	/* image carries no __thread data */
		return;
	}
	g_tls_copy_sz = filesz;
	g_tls_alloc_sz = (memsz + 15u) & ~(size_t)15u;
	if (g_tls_alloc_sz < 16u)
		g_tls_alloc_sz = 16u;
}

/* Allocate + fill one task's TLS block from the template.  Returns 0 with
 * *out = NULL when the image has no TLS at all; returns -1 only on heap
 * exhaustion (callers turn that into a spawn failure). */
static int tls_block_new(void **out)
{
	uint8_t *blk;

	*out = NULL;
	if (!g_tls_alloc_sz)
		return 0;
	blk = malloc(g_tls_alloc_sz);
	if (!blk)
		return -1;
	memcpy(blk, _tls_start, g_tls_copy_sz);
	memset(blk + g_tls_copy_sz, 0, g_tls_alloc_sz - g_tls_copy_sz);
	*out = blk;
	return 0;
}

/* Write the thread pointer for `t` into CP0 UserLocal.  Called on every
 * switch-in from the dispatcher (and once at main attach): always set
 * from the incoming task, so no save/restore bookkeeping is needed.  A
 * NULL block (idle, or no-TLS image) leaves UserLocal at 0 - nothing in
 * those contexts reads TLS. */
static void tls_tp_set(struct tron_port_task *t)
{
	uint32_t tp = 0;

	if (g_tls_hw && t->tls_block)
		tp = (uint32_t)(unsigned long)t->tls_block + TLS_TP_OFFSET;
	wr_userlocal(tp);
}

static void port_dead_push(void *stack_base, void *tls_block)
{
	if (g_dead_n < (int)(sizeof(g_dead_res) / sizeof(g_dead_res[0]))) {
		g_dead_res[g_dead_n].stack_base = stack_base;
		g_dead_res[g_dead_n].tls_block = tls_block;
		g_dead_n++;
	}
}

/* Reclaim dead tasks' stacks + TLS blocks.  Callers: the trap dispatcher
 * (before the exception is handled - the current task is LIVE there, so
 * its stack is never on the list) and tron_port_spawn (runs from a live
 * task under the kernel lock).  Single core + kernel lock: nothing can
 * run between a push and the next flush. */
static void port_flush_dead(void)
{
	while (g_dead_n > 0) {
		struct port_dead_res *r = &g_dead_res[--g_dead_n];

		free(r->tls_block);	/* free(NULL) is a no-op */
		free(r->stack_base);
	}
}

/* ------------------------------------------------------------------ */
/* Port init / main attach                                              */
/* ------------------------------------------------------------------ */
static void port_frame_init(struct port_frame *f, void *pc, void *sp,
			    void *arg, void *ra)
{
	memset(f, 0, sizeof(*f));
	f->r[4] = (uint32_t)arg;	/* a0 */
	f->r[25] = (uint32_t)pc;	/* t9 */
	f->r[29] = (uint32_t)sp;
	f->r[31] = (uint32_t)ra;
	f->pc = (uint32_t)pc;
	/* Kernel mode, IE=1, CU0 kept, EXL=1 so the mtc0..eret window stays
	 * interrupt-safe (eret itself drops it).  The IM mask is system-wide
	 * in this port (the tick source), not per-task: the dispatcher
	 * refreshes it from the live Status on every switch-in, so a frame
	 * manufactured before tron_port_timer_start() still runs with the
	 * correct mask once the tick is on. */
	f->sr = (rd_status() & (SR_CU0 | SR_CU1)) | SR_IE | SR_EXL;
}

static void port_task_death_guard(void)
{
	/* ra for freshly manufactured contexts: if a trampoline ever
	 * returns, turn that into a normal task exit. */
	tron_port_task_exit();
	for (;;)
		__asm__ volatile ("wait");
}

static void port_idle_body(void *arg)
{
	(void)arg;
	/* Runs with depth 0 -> IE=1 (dispatcher normalization), so the
	 * tick keeps firing and the scheduler keeps working. */
	for (;;)
		__asm__ volatile ("wait");
}

/*
 * Install the full 1 KiB vector page at the X1600E's *current* CP0 EBase.
 * Stock Linux never writes EBase on this SoC (it reads it in trap_init and
 * copies its handlers there), so the loader/player must not assume EBase is
 * writable or lives at its own link address.  The reset value is normally
 * 0x80000000; if it is 0x80010000 on some variants, reading it and copying
 * the page there covers both.  A second copy at 0x80000000 is harmless and
 * protects against an ignored EBase read.
 */
static void port_flush_caches_16k(void)
{
	uint32_t a;

	__asm__ volatile ("mtc0 $0, $28" ::: "memory");
	for (a = 0x80000000u; a < 0x80000000u + 16384u; a += 32u)
		__asm__ volatile (".set mips32\n\tcache 0x01, 0(%0)\n\t.set mips0"
				  :: "r"(a) : "memory");
	for (a = 0x80000000u; a < 0x80000000u + 16384u; a += 32u)
		__asm__ volatile (".set mips32\n\tcache 0x08, 0(%0)\n\t.set mips0"
				  :: "r"(a) : "memory");
	/* Invalidate the branch target buffer (SDK cache.h). */
	__asm__ volatile (".set mips32\n\t"
			  "mfc0 $26, $16, 7\n\t"
			  "nop\n\t"
			  "ori $26, $26, 2\n\t"
			  "mtc0 $26, $16, 7\n\t"
			  "nop\n\t"
			  ".set mips0\n\t" ::: "memory");
	__asm__ volatile ("sync\n\tlw $0, 0(%0)" :: "r"(0xa0000000u) : "memory");
}

static void port_install_vectors(void)
{
	uint32_t raw_eb, eb;

	__asm__ volatile ("mfc0 %0, $15, 1" : "=r"(raw_eb));
	eb = 0x80000000u + (raw_eb & 0x3ffff000u);
	/* Only accept RAM regions below our image (loader starts 0x80F00000). */
	if (eb < 0x80000000u || eb + 0x400u > 0x80f00000u)
		eb = 0x80000000u;

	memcpy((void *)(uintptr_t)eb, _exception_vector, 0x400u);
	if (eb != 0x80000000u)
		memcpy((void *)(uintptr_t)0x80000000u, _exception_vector, 0x400u);
	port_flush_caches_16k();
}

void tron_port_init(void)
{
	struct tron_port_task *idle;
	int i;

	if (g_port_ready) return;
	port_install_vectors();
	for (i = 0; i < PORT_MAX_TASKS; i++)
		g_port_tasks[i].state = PRT_DEAD;
	g_lock_depth = 0;
	g_saved_ie = 1;
	g_in_trap = 0;
	g_need_resched = 0;
	g_switch_kind = SW_SWITCH;
	g_current = NULL;
	g_run_seq = 0;
	g_dead_n = 0;

	/* TLS hardware: enable rdhwr $29 (HWREna.ULR), then validate the
	 * UserLocal register by round-tripping a pattern through mtc0/mfc0
	 * and - only if the write took - rdhwr $29.  CPUs without the
	 * register (e.g. QEMU's Malta 24Kf/34Kf: mtc0 $4,2 is dropped)
	 * leave g_tls_hw = 0 and the port runs exactly like the old no-TLS
	 * image; real X1600E (MIPS32r2, glibc-class TLS) round-trips fine. */
	wr_hwrena(rd_hwrena() | HWRENA_ULR);
	{
		const uint32_t magic = 0x7a5a5a7au;

		wr_userlocal(magic);
		g_tls_hw = 0;
		if (rd_userlocal() == magic)
			g_tls_hw = (rd_hwr_ulr() == magic);
		wr_userlocal(0);
	}
	tls_sizes_init();

	/* Slot 1: the idle context.  prio 63 = lowest; owner NULL.  Static
	 * stack (never reclaimed); no TLS block - the idle body reads none. */
	idle = &g_port_tasks[1];
	idle->owner = NULL;
	strncpy(idle->name, "idle", sizeof(idle->name) - 1);
	idle->prio = 63;
	idle->state = PRT_LIVE;
	idle->wakeup_rc = 0;
	idle->deadline_us = 0;
	idle->lock_depth = 0;
	idle->run_seq = ++g_run_seq;
	idle->has_tcb_frame = 1;
	idle->saved = NULL;
	idle->stack_base = NULL;
	idle->stack_size = sizeof(g_idle_stack);
	idle->tls_block = NULL;
	port_frame_init(&idle->frame, (void *)port_idle_body,
			g_idle_stack + sizeof(g_idle_stack), NULL,
			(void *)port_task_death_guard);

	g_port_ready = 1;
}

tron_port_task_t *tron_port_attach_main(void *self)
{
	struct tron_port_task *t = &g_port_tasks[0];

	tron_port_init();
	t->owner = self;
	strncpy(t->name, "main", sizeof(t->name) - 1);
	t->prio = 10;
	t->state = PRT_LIVE;
	t->wakeup_rc = 0;
	t->deadline_us = 0;
	t->lock_depth = g_lock_depth;
	t->run_seq = ++g_run_seq;
	t->has_tcb_frame = 0;	/* live in the CPU right now */
	t->saved = NULL;
	t->stack_base = NULL;	/* the boot stack at _stack_top, never freed */
	t->stack_size = 0;
	t->tls_block = NULL;
	if (tls_block_new(&t->tls_block) != 0) {
		t->tls_block = NULL;
		x1600_uart_puts("port: main TLS alloc failed, TLS off\n");
	}
	g_current = t;
	/* The main task runs before its first trap, so arm its thread
	 * pointer right here (HWREna was set up by tron_port_init). */
	tls_tp_set(t);
	return t;
}

void *tron_port_self(void)
{
	struct tron_port_task *t = g_current;
	return t ? t->owner : NULL;
}

/* ------------------------------------------------------------------ */
/* Kernel lock: interrupt-mask critical section with nesting            */
/* ------------------------------------------------------------------ */
void tron_port_lock(void)
{
	/* Read Status BEFORE bumping the depth: if the tick fires in this
	 * window (depth still 0, IE still 1), the dispatcher's switch-in
	 * normalization rewrites the live IE bit, and re-reading it after
	 * the fact would poison g_saved_ie with 0 and leave the CPU with
	 * interrupts permanently masked.  The pre-read value is the truth
	 * about the task's own interrupt state. */
	uint32_t sr = rd_status();

	if (g_lock_depth++ == 0) {
		g_saved_ie = (sr & SR_IE) ? 1 : 0;
		irq_disable();
	}
}

void tron_port_unlock(void)
{
	if (--g_lock_depth > 0) return;
	if (g_in_trap) return;		/* tick ISR: dispatcher reschedules */
	if (g_saved_ie) irq_enable();
	if (!g_need_resched) return;
	g_need_resched = 0;

	/* Voluntary preemption on lock release: switch unless the current
	 * task is still the best pick. */
	{
		struct tron_port_task *cur = g_current;
		struct tron_port_task *best = cur ? pick_next(cur) : NULL;

		if (cur && best && best != cur) {
			g_switch_kind = SW_SWITCH;
			tron_port_syscall_switch();
		}
	}
}

/* ------------------------------------------------------------------ */
/* Time                                                                 */
/* ------------------------------------------------------------------ */
uint64_t tron_port_now_us(void)
{
	return x1600_ost_now_us();
}

uint64_t tron_port_now_ms(void)
{
	return __udivdi3(x1600_ost_now_us(), 1000u);
}

int tron_port_timer_start(void (*tick)(uint32_t elapsed_ms), uint32_t period_ms)
{
	uint32_t hz;

	if (!tick) return -1;
	g_tick_cb = tick;
	g_tick_ms = period_ms ? period_ms : 1;
	hz = 1000u / g_tick_ms;
	if (hz == 0) hz = 1;

	/* Vectors live at the hardware EBase (copied by port_install_vectors),
	 * not at our link-address .vector page.  Clear BEV/ERL/EXL and
	 * Cause.IV so interrupts use the general vector slot at EBase+0x180,
	 * then unmask IP4 (+IP2 for INTC) and enable interrupts. */
	port_install_vectors();
	wr_status(rd_status() & ~(SR_BEV | SR_ERL | SR_EXL | SR_IRQ_MASK | SR_IE));
	__asm__ volatile ("ehb");
	{
		uint32_t cause;

		__asm__ volatile ("mfc0 %0, $13" : "=r"(cause));
		cause &= ~0x00800000u;	/* CAUSEF_IV */
		__asm__ volatile ("mtc0 %0, $13" :: "r"(cause));
		__asm__ volatile ("ehb");
	}
	x1600_ost_tick_init(hz);
#ifndef PORT_TICK_IP7
	wr_status((rd_status() | SR_CU0 | SR_CU1 | SR_IM4 | SR_IM2 | SR_IE));
#else
	wr_status((rd_status() | SR_CU0 | SR_CU1 | SR_IM4 | SR_IE));
#endif
	return 0;
}

/* ------------------------------------------------------------------ */
/* Task contexts                                                        */
/* ------------------------------------------------------------------ */
tron_port_task_t *tron_port_spawn(void *owner, void (*trampoline)(void *),
				  void *arg, size_t stack_size)
{
	struct tron_port_task *t;
	uint8_t *sp, *base;
	void *tls_blk = NULL;
	size_t sz = stack_size < PORT_MIN_STACK ? PORT_MIN_STACK : stack_size;
	int i;

	/* Reclaim dead tasks' stacks/TLS first so repeated spawn/exit cycles
	 * reuse the same heap instead of draining it. */
	port_flush_dead();

	for (i = 2; i < PORT_MAX_TASKS; i++)
		if (g_port_tasks[i].state == PRT_DEAD) break;
	if (i == PORT_MAX_TASKS) return NULL;

	/* Heap-allocated stack: 16-aligned payload, `base` kept for free().
	 * Called with the kernel lock held (tk_sta_tsk); malloc nests the
	 * port lock inside it, which is supported.  Returns NULL cleanly on
	 * exhaustion (heap or slots). */
	sz = (sz + 15u) & ~(size_t)15u;
	base = malloc(sz + 15u);
	if (!base) return NULL;
	sp = (uint8_t *)(((uintptr_t)base + 15u) & ~(uintptr_t)15u);

	if (tls_block_new(&tls_blk) != 0) {
		free(base);
		return NULL;
	}

	t = &g_port_tasks[i];
	t->owner = owner;
	t->name[0] = '\0';
	t->prio = 10;			/* kernel applies the real one */
	t->state = PRT_LIVE;
	t->wakeup_rc = 0;
	t->deadline_us = 0;
	t->lock_depth = 0;
	t->run_seq = ++g_run_seq;
	t->has_tcb_frame = 1;
	t->saved = NULL;
	t->stack_base = base;
	t->stack_size = sz;
	t->tls_block = tls_blk;
	port_frame_init(&t->frame, (void *)trampoline,
			sp + sz, arg, (void *)port_task_death_guard);

	/* A fresh runnable task must be considered by the next reschedule
	 * point (unlock / trap dispatcher). */
	g_need_resched = 1;
	return t;
}

void tron_port_task_name(tron_port_task_t *t, const char *name)
{
	if (!t || !name) return;
	strncpy(t->name, name, sizeof(t->name) - 1);
	t->name[sizeof(t->name) - 1] = '\0';
}

int tron_port_set_prio(tron_port_task_t *t, int prio)
{
	if (!t) return -1;
	if (prio < 1) prio = 1;
	if (prio > 63) prio = 63;
	t->prio = prio;
	g_need_resched = 1;	/* may have created a preemption condition */
	return 0;
}

/* ------------------------------------------------------------------ */
/* Blocking / waking / exit / yield                                     */
/* ------------------------------------------------------------------ */
int tron_port_block(tron_port_task_t *t, uint64_t deadline_us)
{
	if (!t || t != g_current || g_lock_depth == 0) return 1;

	t->deadline_us = deadline_us;
	t->wakeup_rc = 1;	/* timeout unless someone really wakes us */
	g_switch_kind = SW_BLOCK;
	tron_port_syscall_switch();
	/* Back: the dispatcher restored our lock depth and IE state. */
	return t->wakeup_rc;
}

void tron_port_wake(tron_port_task_t *t)
{
	if (!t) return;
	t->wakeup_rc = 0;		/* a real wake always wins */
	if (t->state == PRT_BLOCKED) t->state = PRT_LIVE;
	g_need_resched = 1;
}

void tron_port_task_exit(void)
{
	g_switch_kind = SW_EXIT;
	tron_port_syscall_switch();
	for (;;)
		__asm__ volatile ("wait");	/* never reached */
}

void tron_port_yield(void)
{
	g_switch_kind = SW_SWITCH;
	tron_port_syscall_switch();
}

/* ------------------------------------------------------------------ */
/* Dispatcher (called from vector.S with EXL=1)                         */
/* ------------------------------------------------------------------ */
static struct tron_port_task *pick_next(struct tron_port_task *cur)
{
	struct tron_port_task *best = NULL;
	int i;

	(void)cur;
	for (i = 0; i < PORT_MAX_TASKS; i++) {
		struct tron_port_task *t = &g_port_tasks[i];
		if (t->state != PRT_LIVE) continue;
		if (!best || t->prio < best->prio ||
		    (t->prio == best->prio && t->run_seq < best->run_seq))
			best = t;
	}
	/* idle (slot 1) is always LIVE, so best != NULL here */
	best->run_seq = ++g_run_seq;
	return best;
}

static void expire_timeouts(void)
{
	uint64_t now = x1600_ost_now_us();
	int i;

	for (i = 0; i < PORT_MAX_TASKS; i++) {
		struct tron_port_task *t = &g_port_tasks[i];
		if (t->state != PRT_BLOCKED || t->deadline_us == 0) continue;
		if (now >= t->deadline_us) {
			t->wakeup_rc = 1;
			t->state = PRT_LIVE;
			g_need_resched = 1;
		}
	}
}

static void put_hex32(uint32_t v)
{
	static const char hex[] = "0123456789abcdef";
	char buf[11];
	int i;

	buf[0] = '0'; buf[1] = 'x';
	for (i = 0; i < 8; i++)
		buf[2 + i] = hex[(v >> (28 - 4 * i)) & 0xf];
	buf[10] = '\0';
	x1600_uart_puts(buf);
}

static void trap_panic(struct port_frame *f, const char *why)
{
	irq_disable();
	x1600_uart_puts("\nRTOS PANIC: ");
	x1600_uart_puts(why);
	x1600_uart_puts(" cause=");
	put_hex32(f->cause);
	x1600_uart_puts(" epc=");
	put_hex32(f->pc);
	x1600_uart_puts(" sr=");
	put_hex32(f->sr);
	x1600_uart_puts(" badv=");
	put_hex32(f->badv);
	x1600_uart_puts("\n");
	for (;;)
		__asm__ volatile ("wait");
}

uint32_t *tron_port_trap(uint32_t *raw)
{
	struct port_frame *f = (struct port_frame *)raw;
	struct tron_port_task *cur = g_current;
	struct tron_port_task *next;
	int exc = (int)((f->cause >> 2) & 0x1f);

	if (!cur) trap_panic(f, "trap with no current task");

	g_in_trap++;
	/* Reclaim dead tasks' stacks + TLS blocks.  The current task is LIVE
	 * here, so nothing on the reclaim list is in use - in particular the
	 * stack this very trap frame was saved on (a just-exited task is
	 * only parked on the list in the SW_EXIT branch below and reclaimed
	 * by a *later* trap or spawn). */
	port_flush_dead();
	cur->saved = raw;		/* context lives on the task's stack */
	cur->lock_depth = g_lock_depth;

	if (exc == EXC_SYS) {
		int kind = g_switch_kind;
		f->pc += 4;		/* resume after the syscall */
		g_switch_kind = SW_SWITCH;
		if (kind == SW_BLOCK) {
			cur->state = PRT_BLOCKED;
		} else if (kind == SW_EXIT) {
			cur->state = PRT_DEAD;
			/* Park the exiting task's resources; free()d by the
			 * next trap/spawn (never here - we still execute on
			 * that stack until the eret below). */
			port_dead_push(cur->stack_base, cur->tls_block);
			cur->stack_base = NULL;
			cur->tls_block = NULL;
		}
		/* SW_SWITCH: caller stays LIVE (yield / preempt-on-unlock) */
	} else if (exc == EXC_INT) {
		int handled = 0;

		if (f->cause & CAUSE_TICK_IP) {
			handled = 1;
			x1600_ost_ack();
			if (g_tick_cb) g_tick_cb(g_tick_ms);	/* tick hook */
			expire_timeouts();
		}
#ifndef PORT_TICK_IP7
		/* The INTC cascade shares the trap: the OST tick (IP4)
		 * and SoC device irqs (IP2) can both be pending in the
		 * same Cause and are handled in this one trap.  The
		 * dispatcher runs with EXL=1 (interrupts masked), so
		 * handlers must be short. */
		if (f->cause & CAUSE_IP2) {
			handled = 1;
			x1600_irq_dispatch();
		}
#endif
		if (!handled) {
			g_in_trap--;
			trap_panic(f, "unexpected exception");
		}
	} else {
		g_in_trap--;
		trap_panic(f, "unexpected exception");
	}

	next = pick_next(cur);
	if (!next)
		trap_panic(f, "no runnable task");
	if (next != cur)
		g_current = next;

	/* Arm the incoming context's kernel-lock state: the global depth is
	 * restored from the task's snapshot and the frame's IE bit follows
	 * it, so a task resuming while holding the kernel lock comes back
	 * with interrupts masked and everyone else with them enabled. */
	g_lock_depth = next->lock_depth;
	g_need_resched = 0;
	g_in_trap--;

	/* Arm the incoming task's thread pointer (CP0 UserLocal), always
	 * from the task itself - including when next == cur - so every
	 * eret resumes with the right TLS base and no save/restore is
	 * needed. */
	tls_tp_set(next);

	{
		struct port_frame *out = next->has_tcb_frame
					 ? &next->frame
					 : (struct port_frame *)next->saved;
		if (next->has_tcb_frame)
			next->has_tcb_frame = 0;
		/* The interrupt mask belongs to the system (tick source),
		 * not to the task: refresh it from the live Status.  Then
		 * set IE per the incoming task's kernel-lock depth. */
		out->sr = (out->sr & ~SR_IRQ_MASK) | (rd_status() & SR_IRQ_MASK);
		if (g_lock_depth > 0)
			out->sr &= ~SR_IE;
		else
			out->sr |= SR_IE;
		return (uint32_t *)out;
	}
}
