/*
 * lwIP sys_arch layer for the Hontoh RTOS - the OS primitives over µITRON.
 *
 *   sys_sem_t    tk_cre_sem / tk_wai_sem / tk_sig_sem
 *   sys_mbox_t   tk_cre_mbx / tk_rcv_mbx / tk_snd_mbx (unbounded queue;
 *                a post allocates a message node from the RTOS heap, so a
 *                trypost only fails under real memory pressure)
 *   sys_mutex_t  tk_cre_mtx / tk_loc_mtx / tk_unl_mtx
 *   sys_thread_t tk_cre_tsk / tk_sta_tsk (stacks are heap-allocated by the
 *                port; lwIP's numeric priorities map above the player's
 *                default pthread priority (20) and below SCHED_IDLE (40))
 *   protect      tk_dis_dsp / tk_ena_dsp (nestable in this kernel)
 *   sys_now()    x1600_ost_now_us() / 1000
 *
 * Everything here runs in task context: the stack is fed by
 * hontoh_netif_rx() from driver bottom-half tasks, never from ISRs
 * (see rtos/docs/NETWORK.md).
 */
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "lwip/err.h"
#include "lwip/debug.h"
#include "lwip/mem.h"

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "tron/tron.h"
#include "hontoh/platform.h"

/* lwIP passes TCPIP_THREAD_PRIO (=1) and DEFAULT_THREAD_PRIO (=2); the
 * player's pthread layer occupies roughly 5..40 (default 20, SCHED_IDLE 40),
 * so lwIP threads run below the default workers but above idle. */
#define LWIP_BASE_PRI	34
#define LWIP_PRI_RANGE	(63 - LWIP_BASE_PRI)

static PRI map_prio(int prio)
{
	if (prio < 1)
		prio = 1;
	if (prio > LWIP_PRI_RANGE)
		prio = LWIP_PRI_RANGE;
	return (PRI)(LWIP_BASE_PRI + prio - 1);
}

/* lwIP timeouts are u32_t ms; TMO is a signed ms count with -1 reserved
 * for TMO_FEVR - clamp the same way the player's futex glue does. */
static TMO map_tmo(u32_t ms)
{
	if (ms == 0)
		return TMO_FEVR;
	if (ms > 0x7fffff00u)
		ms = 0x7fffff00u;
	return (TMO)ms;
}

/* ---- time ------------------------------------------------------------------ */

u32_t sys_now(void)
{
	return (u32_t)(x1600_ost_now_us() / 1000u);
}

u32_t sys_jiffies(void)
{
	return (u32_t)(x1600_ost_now_us() / 1000u);
}

void sys_init(void)
{
	/* Nothing to do: the kernel is up before any lwIP call (net_stack.c
	 * refuses to start the stack before tron_kernel_ready()). */
}

/* ---- protection ------------------------------------------------------------- */

static uint32_t g_prot_depth;

sys_prot_t sys_arch_protect(void)
{
	tk_dis_dsp();		/* nestable in the Hontoh kernel */
	g_prot_depth++;
	return (sys_prot_t)g_prot_depth;
}

void sys_arch_unprotect(sys_prot_t pval)
{
	if (g_prot_depth > 0)
		g_prot_depth--;
	if (g_prot_depth == 0)
		tk_ena_dsp();
	(void)pval;
}

/* ---- semaphores -------------------------------------------------------------- */

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
	T_CSEM cs;

	if (!sem)
		return ERR_ARG;
	sem->id = 0;
	memset(&cs, 0, sizeof(cs));
	cs.sematr = 0;			/* TA_TFIFO wait queue */
	cs.isemcnt = count;
	cs.maxsem = 0xffffu;
	sem->id = tk_cre_sem(&cs);
	return (sem->id > 0) ? ERR_OK : ERR_MEM;
}

void sys_sem_free(sys_sem_t *sem)
{
	if (sem && sem->id > 0) {
		tk_del_sem(sem->id);
		sem->id = 0;
	}
}

void sys_sem_signal(sys_sem_t *sem)
{
	if (sem && sem->id > 0)
		tk_sig_sem(sem->id, 1);
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
	u32_t start;
	ER er;

	if (!sem || sem->id <= 0)
		return SYS_ARCH_TIMEOUT;
	start = sys_now();
	er = tk_wai_sem(sem->id, 1, map_tmo(timeout));
	if (er != E_OK)
		return SYS_ARCH_TIMEOUT;
	return sys_now() - start;	/* 0 is a valid "waited nothing" */
}

int sys_sem_valid(sys_sem_t *sem)
{
	return sem && sem->id > 0;
}

void sys_sem_set_invalid(sys_sem_t *sem)
{
	if (sem)
		sem->id = 0;
}

/* ---- mutexes ------------------------------------------------------------------ */

err_t sys_mutex_new(sys_mutex_t *mutex)
{
	T_CMTX cm;

	if (!mutex)
		return ERR_ARG;
	mutex->id = 0;
	memset(&cm, 0, sizeof(cm));
	cm.mtxatr = 0;			/* no ceiling promotion */
	mutex->id = tk_cre_mtx(&cm);
	return (mutex->id > 0) ? ERR_OK : ERR_MEM;
}

void sys_mutex_free(sys_mutex_t *mutex)
{
	if (mutex && mutex->id > 0) {
		tk_del_mtx(mutex->id);
		mutex->id = 0;
	}
}

void sys_mutex_lock(sys_mutex_t *mutex)
{
	if (mutex && mutex->id > 0)
		tk_loc_mtx(mutex->id, TMO_FEVR);
}

void sys_mutex_unlock(sys_mutex_t *mutex)
{
	if (mutex && mutex->id > 0)
		tk_unl_mtx(mutex->id);
}

int sys_mutex_valid(sys_mutex_t *mutex)
{
	return mutex && mutex->id > 0;
}

void sys_mutex_set_invalid(sys_mutex_t *mutex)
{
	if (mutex)
		mutex->id = 0;
}

/* ---- mailboxes ------------------------------------------------------------------- */

/* µITRON mailboxes queue T_MSG pointers without ever blocking the sender
 * (unbounded depth); the carried value is a heap node holding the lwIP
 * message.  trypost fails only when the heap is exhausted. */
struct lwip_mbox_msg {
	T_MSG hdr;
	void *data;
	uint8_t pooled;		/* 1 = came from the emergency pool */
};

/* Emergency nodes keep sys_mbox_post() deliverable when the heap is gone;
 * losing an API message would deadlock the waiting task forever, which is
 * strictly worse than dipping into this 1 KB reserve. */
#define MBOX_SPARE_N	64
static struct lwip_mbox_msg g_mbox_spare[MBOX_SPARE_N];
static uint32_t g_mbox_spare_map[(MBOX_SPARE_N + 31) / 32];

static struct lwip_mbox_msg *mbox_msg_alloc(void)
{
	struct lwip_mbox_msg *m;
	int i;

	m = (struct lwip_mbox_msg *)malloc(sizeof(*m));
	if (m) {
		m->pooled = 0;
		return m;
	}
	for (i = 0; i < MBOX_SPARE_N; i++) {
		if (!(g_mbox_spare_map[i / 32] & (1u << (i % 32)))) {
			g_mbox_spare_map[i / 32] |= 1u << (i % 32);
			m = &g_mbox_spare[i];
			m->pooled = 1;
			return m;
		}
	}
	return NULL;
}

static void mbox_msg_free(struct lwip_mbox_msg *m)
{
	if (m->pooled) {
		int i = (int)(m - g_mbox_spare);

		g_mbox_spare_map[i / 32] &= ~(1u << (i % 32));
		return;
	}
	free(m);
}

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
	T_CMBX cm;

	(void)size;		/* advisory; the µITRON queue is unbounded */
	if (!mbox)
		return ERR_ARG;
	mbox->id = 0;
	memset(&cm, 0, sizeof(cm));
	cm.tmbxatr = 0;
	mbox->id = tk_cre_mbx(&cm);
	return (mbox->id > 0) ? ERR_OK : ERR_MEM;
}

void sys_mbox_free(sys_mbox_t *mbox)
{
	if (!mbox || mbox->id <= 0)
		return;
	/* Drain anything still queued so the nodes are returned. */
	for (;;) {
		T_MSG *msg = NULL;

		if (tk_rcv_mbx(mbox->id, &msg, TMO_POL) != E_OK || !msg)
			break;
		mbox_msg_free((struct lwip_mbox_msg *)
			      ((char *)msg - offsetof(struct lwip_mbox_msg,
						       hdr)));
	}
	tk_del_mbx(mbox->id);
	mbox->id = 0;
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
	struct lwip_mbox_msg *node;

	if (!mbox || mbox->id <= 0)
		return;
	node = mbox_msg_alloc();
	if (!node) {
		/* Heap and emergency pool both gone: an lwIP assert parks
		 * on the console instead of silently deadlocking a waiter. */
		LWIP_ASSERT("sys_mbox_post: out of message nodes", 0);
		return;
	}
	node->data = msg;
	tk_snd_mbx(mbox->id, &node->hdr);
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
	struct lwip_mbox_msg *node;

	if (!mbox || mbox->id <= 0)
		return ERR_ARG;
	node = mbox_msg_alloc();
	if (!node)
		return ERR_MEM;
	node->data = msg;
	tk_snd_mbx(mbox->id, &node->hdr);
	return ERR_OK;
}

/* Our RX path is task-context only (hontoh_netif_rx), so this is the same
 * code; a future driver that posts from a real ISR must call
 * tron_isr_enter()/tron_isr_exit() around it. */
err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
	return sys_mbox_trypost(mbox, msg);
}

static u32_t mbox_fetch_tmo(sys_mbox_t *mbox, void **msg, TMO tmo)
{
	u32_t start;
	T_MSG *raw = NULL;
	struct lwip_mbox_msg *node;
	ER er;

	if (!mbox || mbox->id <= 0) {
		if (msg)
			*msg = NULL;
		return SYS_ARCH_TIMEOUT;
	}
	start = sys_now();
	er = tk_rcv_mbx(mbox->id, &raw, tmo);
	if (er != E_OK || !raw) {
		if (msg)
			*msg = NULL;
		return SYS_ARCH_TIMEOUT;
	}
	node = (struct lwip_mbox_msg *)((char *)raw -
					offsetof(struct lwip_mbox_msg, hdr));
	if (msg)
		*msg = node->data;
	mbox_msg_free(node);
	return sys_now() - start;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
	return mbox_fetch_tmo(mbox, msg, map_tmo(timeout));
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg)
{
	u32_t r = mbox_fetch_tmo(mbox, msg, TMO_POL);

	return (r == SYS_ARCH_TIMEOUT) ? SYS_MBOX_EMPTY : r;
}

int sys_mbox_valid(sys_mbox_t *mbox)
{
	return mbox && mbox->id > 0;
}

void sys_mbox_set_invalid(sys_mbox_t *mbox)
{
	if (mbox)
		mbox->id = 0;
}

/* ---- threads ----------------------------------------------------------------------- */

struct lwip_thrarg {
	lwip_thread_fn fn;
	void *arg;
};

static void lwip_thread_trampoline(VP_INT exinf)
{
	struct lwip_thrarg *ta = (struct lwip_thrarg *)(void *)exinf;
	lwip_thread_fn fn = ta->fn;
	void *arg = ta->arg;

	free(ta);
	fn(arg);
	tk_ext_tsk();
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg,
			    int stacksize, int prio)
{
	struct lwip_thrarg *ta;
	T_CTSK ctsk;
	ID id;
	ER er;

	ta = (struct lwip_thrarg *)malloc(sizeof(*ta));
	if (!ta)
		return 0;
	ta->fn = thread;
	ta->arg = arg;
	memset(&ctsk, 0, sizeof(ctsk));
	ctsk.tskatr = TA_HLNG;
	ctsk.exinf = (VP_INT)(uintptr_t)ta;
	ctsk.task = lwip_thread_trampoline;
	ctsk.itskpri = map_prio(prio);
	ctsk.stksz = (SZ)(stacksize > 0 ? (SZ)stacksize : 8192);
	ctsk.name = name ? name : "lwip";
	id = tk_cre_tsk(&ctsk);
	if (id <= 0) {
		free(ta);
		return 0;
	}
	er = tk_sta_tsk(id, (VP_INT)(uintptr_t)ta);
	if (er != E_OK) {
		tk_del_tsk(id);
		free(ta);
		return 0;
	}
	return (sys_thread_t)id;
}
