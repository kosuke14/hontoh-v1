/*
 * Hontoh kernel core - portable µITRON 4.0 service call implementation.
 *
 * This file has no operating-system dependency beyond the board support port
 * declared in port/tron_port.h.  All mutable kernel state is protected by the
 * port lock; blocking service calls hand the caller to the port condition wait
 * with an absolute monotonic deadline.
 */
#include "tron/tron.h"
#include "tron_port.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define MAX_TASKS 256
#define MAX_SEM   512
#define MAX_FLG   512
#define MAX_MBX   128
#define MAX_MTX   384
#define MAX_MPL    32
#define MAX_MPF    16
#define MAX_MBF    16
#define MAX_CYC    64
#define MAX_ALM    64
#define MPL_MAX_BLOCKS 1024
#define TRON_NAME_LEN 20

typedef struct tron_waitq {
	struct tron_task *head;
} tron_waitq_t;

typedef struct tron_task {
	bool used;
	ID id;
	char name[TRON_NAME_LEN];
	PRI base_pri;
	PRI cur_pri;
	TSTAT state;             /* TTS_RUN / TTS_WAI / TTS_SUS / TTS_DMT */
	UINT wait_cause;
	ID wait_objid;
	tron_waitq_t *wait_wq;
	ER wait_result;
	UINT wait_need;
	UINT wait_flgptn;
	UINT wait_wfmode;
	T_MSG *wait_msg;
	VP wait_blk;
	void *port;
	TASK_ENTRY entry;
	VP_INT exinf;
	SZ stksz;
	UINT wupcnt;
	UINT suscnt;
	UINT actcnt;
	bool exit_requested;
	struct tron_task *next_all;
	struct tron_task *join_blocked;
} tron_task_t;

typedef struct tron_sem {
	bool used;
	ID id;
	UINT count;
	UINT max;
	tron_waitq_t waitq;
} tron_sem_t;

typedef struct tron_flg {
	bool used;
	ID id;
	UINT ptn;
	tron_waitq_t waitq;
} tron_flg_t;

typedef struct tron_mbx {
	bool used;
	ID id;
	T_MSG *head;
	T_MSG *tail;
	tron_waitq_t waitq;
} tron_mbx_t;

typedef struct tron_mtx {
	bool used;
	ID id;
	struct tron_task *owner;
	UINT count;
	tron_waitq_t waitq;
} tron_mtx_t;

typedef struct tron_mpl {
	bool used;
	ID id;
	uint8_t *base;
	SZ blksz;
	UINT blkcnt;
	uint8_t used_map[MPL_MAX_BLOCKS];
	UINT used_count;
	tron_waitq_t waitq;
} tron_mpl_t;

typedef struct tron_mpf {
	bool used;
	ID id;
	uint8_t *base;
	SZ size;
	tron_waitq_t waitq;
} tron_mpf_t;

typedef struct mpf_hdr {
	struct mpf_hdr *next;
	SZ size;      /* payload size */
	bool free;
} mpf_hdr_t;

typedef struct tron_mbf {
	bool used;
	ID id;
	uint8_t *buf;
	SZ bufsz;
	SZ maxmsz;
	SZ head;
	SZ tail;
	SZ used_bytes;
	tron_waitq_t waitq_snd;
	tron_waitq_t waitq_rcv;
} tron_mbf_t;

typedef struct tron_cyc {
	bool used;
	ID id;
	CYCHDR fn;
	VP_INT exinf;
	RELTIM period;
	RELTIM left;
	bool active;
} tron_cyc_t;

typedef struct tron_alm {
	bool used;
	ID id;
	ALMHDR fn;
	VP_INT exinf;
	TMO left;
	bool active;
} tron_alm_t;

static tron_task_t g_tasks[MAX_TASKS];
static tron_task_t *g_main_task;
static tron_task_t *g_all_tasks;
static tron_sem_t g_sems[MAX_SEM];
static tron_flg_t g_flgs[MAX_FLG];
static tron_mbx_t g_mbxs[MAX_MBX];
static tron_mtx_t g_mtxs[MAX_MTX];
static tron_mpl_t g_mpls[MAX_MPL];
static tron_mpf_t g_mpfs[MAX_MPF];
static tron_mbf_t g_mbfs[MAX_MBF];
static tron_cyc_t g_cycs[MAX_CYC];
static tron_alm_t g_alms[MAX_ALM];

static bool g_ready;
static volatile SYSTIM g_systim;
static int g_dis_dsp;
static int g_dis_int;
static ID g_cpu_owner;
static uint32_t g_tick_period_ms = 1;

/* ------------------------------------------------------------------ */
/* Initialization                                                      */
/* ------------------------------------------------------------------ */
ER tk_initialize(void) {
	if (g_ready) return E_OK;
	memset(g_tasks, 0, sizeof(g_tasks));
	memset(g_sems, 0, sizeof(g_sems));
	memset(g_flgs, 0, sizeof(g_flgs));
	memset(g_mbxs, 0, sizeof(g_mbxs));
	memset(g_mtxs, 0, sizeof(g_mtxs));
	memset(g_mpls, 0, sizeof(g_mpls));
	memset(g_mpfs, 0, sizeof(g_mpfs));
	memset(g_mbfs, 0, sizeof(g_mbfs));
	memset(g_cycs, 0, sizeof(g_cycs));
	memset(g_alms, 0, sizeof(g_alms));
	g_dis_dsp = 0;
	g_dis_int = 0;
	g_cpu_owner = 0;
	g_systim = 0;

	/* Task 1 is the boot/main task that is already executing. */
	g_main_task = &g_tasks[0];
	g_main_task->used = true;
	g_main_task->id = 1;
	strcpy(g_main_task->name, "main");
	g_main_task->base_pri = 10;
	g_main_task->cur_pri = 10;
	g_main_task->state = TTS_RUN;
	g_main_task->port = tron_port_attach_main(g_main_task);
	g_all_tasks = g_main_task;
	g_ready = true;
	return E_OK;
}

static void tron_ctor(void) __attribute__((constructor));
static void tron_ctor(void) {
	tron_port_init();
	tk_initialize();
}

ER tron_kernel_init(void) {
	tron_port_init();
	ER er = tk_initialize();
	if (er != E_OK) return er;
	/* Constructor already ran; start the periodic tick if not yet started.
	 * Port init is idempotent, so guard with a one-shot flag. */
	static bool timer_started;
	if (!timer_started) {
		timer_started = true;
		tron_port_timer_start(tron_tick_hook, g_tick_period_ms);
	}
	return E_OK;
}

bool tron_kernel_ready(void) { return g_ready; }
const char *tron_kernel_version(void) { return "Hontoh 1.0 (µITRON 4.0 profile)"; }

/* ------------------------------------------------------------------ */
/* Lock helpers                                                        */
/* ------------------------------------------------------------------ */
#define LOCK()   tron_port_lock()
#define UNLOCK() tron_port_unlock()

static tron_task_t *cur_task_locked(void) {
	return (tron_task_t *)tron_port_self();
}

static tron_task_t *find_task_locked(ID id) {
	if (id <= 0 || id > MAX_TASKS) return NULL;
	tron_task_t *t = &g_tasks[id - 1];
	return t->used ? t : NULL;
}

/* ------------------------------------------------------------------ */
/* Wait queues (highest priority first, FIFO within a priority)         */
/* ------------------------------------------------------------------ */
static void wq_insert_locked(tron_waitq_t *q, tron_task_t *t) {
	if (!q) return;
	tron_task_t **pp = &q->head;
	while (*pp && (*pp)->cur_pri <= t->cur_pri) pp = &(*pp)->join_blocked;
	t->join_blocked = *pp;
	*pp = t;
}

static void wq_remove_locked(tron_waitq_t *q, tron_task_t *t) {
	if (!q) return;
	tron_task_t **pp = &q->head;
	while (*pp) {
		if (*pp == t) {
			*pp = t->join_blocked;
			t->join_blocked = NULL;
			return;
		}
		pp = &(*pp)->join_blocked;
	}
}

static tron_task_t *wq_pop_locked(tron_waitq_t *q) {
	if (!q || !q->head) return NULL;
	tron_task_t *t = q->head;
	q->head = t->join_blocked;
	t->join_blocked = NULL;
	return t;
}

/* Block current task.  Returns wait_result set by the waker or E_TMOUT. */
static ER block_current_locked(tron_waitq_t *wq, UINT cause, TMO tmout, ID objid) {
	tron_task_t *me = cur_task_locked();
	if (!me) return E_CTX;
	if (tron_port_self() == NULL) return E_CTX;
	if (tmout == TMO_POL) return E_TMOUT;

	me->state = TTS_WAI;
	me->wait_cause = cause;
	me->wait_objid = objid;
	me->wait_wq = wq;
	me->wait_result = E_RLWAI;
	if (wq) wq_insert_locked(wq, me);

	uint64_t deadline = 0;
	if (tmout != TMO_FEVR) {
		uint64_t now = tron_port_now_us();
		deadline = now + (uint64_t)(uint32_t)tmout * 1000ULL;
	}
	int rc = tron_port_block(me->port, deadline);
	if (rc == 1) {
		/* Timed out: we still own the queue link unless a waker removed us. */
		if (me->wait_wq == wq) {
			if (wq) wq_remove_locked(wq, me);
			me->wait_wq = NULL;
			me->wait_result = E_TMOUT;
		}
		me->state = TTS_RUN;
		me->wait_cause = 0;
		me->wait_objid = 0;
	}
	return me->wait_result;
}

static void wake_waiter_locked(tron_task_t *t, ER result) {
	if (!t) return;
	t->wait_result = result;
	t->wait_wq = NULL;
	t->wait_cause = 0;
	t->wait_objid = 0;
	t->state = TTS_RUN;
	tron_port_wake(t->port);
}

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */
ER tk_get_tim(SYSTIM *pk_tim) {
	if (!pk_tim) return E_PAR;
	LOCK();
	*pk_tim = (SYSTIM)(tron_port_now_ms() & 0x7fffffff);
	UNLOCK();
	return E_OK;
}

ER tk_set_tim(SYSTIM tim) {
	if (tim < 0) return E_PAR;
	LOCK();
	g_systim = tim;
	UNLOCK();
	return E_OK;
}

ER tk_get_sytim(SYSTIM *pk_sytim) {
	if (!pk_sytim) return E_PAR;
	*pk_sytim = g_systim;
	return E_OK;
}

ER tk_dis_int(void) { LOCK(); g_dis_int++; UNLOCK(); return E_OK; }
ER tk_ena_int(void) { LOCK(); if (g_dis_int > 0) g_dis_int--; UNLOCK(); return E_OK; }
ER tk_dis_dsp(void) { LOCK(); g_dis_dsp++; UNLOCK(); return E_OK; }
ER tk_ena_dsp(void) { LOCK(); if (g_dis_dsp > 0) g_dis_dsp--; UNLOCK(); return E_OK; }
ER tk_loc_cpu(void) {
	LOCK(); tron_task_t *me = cur_task_locked();
	if (g_cpu_owner && g_cpu_owner != (me ? me->id : 0)) { UNLOCK(); return E_OBJ; }
	g_cpu_owner = me ? me->id : 0; UNLOCK(); return E_OK;
}
ER tk_unl_cpu(void) { LOCK(); g_cpu_owner = 0; UNLOCK(); return E_OK; }

/* ------------------------------------------------------------------ */
/* Task management                                                     */
/* ------------------------------------------------------------------ */
static ID alloc_task_id_locked(void) {
	for (int i = 1; i < MAX_TASKS; i++)
		if (!g_tasks[i].used) return i + 1;
	return E_NOID;
}

static void task_trampoline(void *arg) {
	tron_task_t *t = (tron_task_t *)arg;
	LOCK();
	t->state = TTS_RUN;
	t->actcnt++;
	UNLOCK();
	t->entry(t->exinf);
	LOCK();
	t->state = TTS_DMT;
	t->wait_cause = 0;
	t->wait_objid = 0;
	t->wait_wq = NULL;
	t->exit_requested = false;
	UNLOCK();
	tron_port_task_exit();
}

ID tk_cre_tsk(const T_CTSK *pk_ctsk) {
	if (!pk_ctsk || !pk_ctsk->task) return E_PAR;
	if (pk_ctsk->itskpri < TPRI_MIN || pk_ctsk->itskpri > TPRI_MAX) return E_PAR;
	if (pk_ctsk->stksz < 1024) return E_PAR;
	LOCK();
	ID id = alloc_task_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_task_t *t = &g_tasks[id - 1];
	memset(t, 0, sizeof(*t));
	t->used = true;
	t->id = id;
	t->base_pri = t->cur_pri = pk_ctsk->itskpri;
	t->state = TTS_DMT;
	t->entry = pk_ctsk->task;
	t->exinf = pk_ctsk->exinf;
	t->stksz = pk_ctsk->stksz;
	t->wait_result = E_OK;
	if (pk_ctsk->name) {
		strncpy(t->name, pk_ctsk->name, TRON_NAME_LEN - 1);
		t->name[TRON_NAME_LEN - 1] = '\0';
	}
	UNLOCK();
	return id;
}

ER tk_del_tsk(ID tskid) {
	LOCK();
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t == g_main_task) { UNLOCK(); return E_OBJ; }
	if (t->state != TTS_DMT) { UNLOCK(); return E_OBJ; }
	t->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_sta_tsk(ID tskid, VP_INT exinf) {
	LOCK();
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t->state != TTS_DMT) { UNLOCK(); return E_OBJ; }
	t->exinf = exinf;
	t->state = TTS_RUN;
	t->wupcnt = 0;
	size_t stksz = t->stksz ? (size_t)t->stksz : (256u * 1024u);
	if (!t->port) {
		t->port = tron_port_spawn(t, task_trampoline, t, stksz);
		if (!t->port) {
			t->state = TTS_DMT;
			UNLOCK();
			return E_NOMEM;
		}
		tron_port_task_name(t->port, t->name);
		tron_port_set_prio(t->port, t->cur_pri);
	} else {
		/* Re-starting an already spawned DORM task is not supported by the
		 * native port (its execution context ended); return E_OBJ. */
		t->state = TTS_DMT;
		UNLOCK();
		return E_OBJ;
	}
	UNLOCK();
	return E_OK;
}

static void do_task_exit(bool delete) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (me) {
		me->state = TTS_DMT;
		me->wait_cause = 0;
		me->wait_objid = 0;
		me->wait_wq = NULL;
		if (delete) me->exit_requested = true;
	}
	UNLOCK();
	tron_port_task_exit();
}

void tk_ext_tsk(void) { do_task_exit(false); }
void tk_exd_tsk(void) { do_task_exit(true); }

ER tk_ter_tsk(ID tskid) {
	LOCK();
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t == g_main_task) { UNLOCK(); return E_OBJ; }
	if (t->state == TTS_DMT) { UNLOCK(); return E_OBJ; }
	/* Execution contexts cannot be force-cancelled safely by the portable
	 * kernel; request termination at the next service call / exit. */
	t->exit_requested = true;
	if (t->state == TTS_WAI) {
		if (t->wait_wq) wq_remove_locked(t->wait_wq, t);
		wake_waiter_locked(t, E_DLT);
	}
	UNLOCK();
	return E_OK;
}

ER tk_chg_pri(ID tskid, PRI tskpri) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (tskid == TPRI_SELF && me) tskid = me->id;
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (tskpri == TPRI_SELF) {
		if (!me) { UNLOCK(); return E_CTX; }
		tskpri = me->base_pri;
	}
	if (tskpri < TPRI_MIN || tskpri > TPRI_MAX) { UNLOCK(); return E_PAR; }
	t->base_pri = tskpri;
	if (t->cur_pri != tskpri) {
		t->cur_pri = tskpri;
		if (t->port) tron_port_set_prio(t->port, t->cur_pri);
	}
	UNLOCK();
	return E_OK;
}

ER tk_get_tid(void) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	ID id = me ? me->id : 0;
	UNLOCK();
	return id;
}

ER tk_ref_tsk(ID tskid, T_RTSK *pk_rtsk) {
	if (!pk_rtsk) return E_PAR;
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (tskid == TPRI_SELF) tskid = me ? me->id : 0;
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	pk_rtsk->tskstat = t->state;
	pk_rtsk->tskpri = t->cur_pri;
	pk_rtsk->tskbpri = t->base_pri;
	pk_rtsk->tskwait = t->wait_cause;
	pk_rtsk->wobjid = t->wait_objid;
	pk_rtsk->lefttmo = TMO_FEVR;
	pk_rtsk->actcnt = t->actcnt;
	pk_rtsk->wupcnt = t->wupcnt;
	pk_rtsk->suscnt = t->suscnt;
	UNLOCK();
	return E_OK;
}

ER tk_slp_tsk(TMO tmout) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	if (me->wupcnt > 0) {
		me->wupcnt--;
		UNLOCK();
		return E_OK;
	}
	ER er = block_current_locked(NULL, TTW_SLP, tmout, 0);
	UNLOCK();
	return er;
}

ER tk_tslp_tsk(TMO tmout) {
	return tk_slp_tsk(tmout);
}

ER tk_wup_tsk(ID tskid) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (tskid == TPRI_SELF) tskid = me ? me->id : 0;
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t == me) {
		if (me->state == TTS_WAI && me->wait_cause == TTW_SLP) {
			wake_waiter_locked(me, E_OK);
		} else {
			me->wupcnt++;
		}
		UNLOCK();
		return E_OK;
	}
	if (t->state == TTS_WAI && t->wait_cause == TTW_SLP) {
		if (t->wait_wq) wq_remove_locked(t->wait_wq, t);
		wake_waiter_locked(t, E_OK);
	} else if (t->state == TTS_DMT) {
		UNLOCK();
		return E_OBJ;
	} else {
		t->wupcnt++;
	}
	UNLOCK();
	return E_OK;
}

ER tk_can_wup(ID tskid) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (tskid == TPRI_SELF) tskid = me ? me->id : 0;
	tron_task_t *t = find_task_locked(tskid);
	ER ret;
	if (!t) ret = E_NOEXS;
	else if (t->state == TTS_DMT) ret = E_OBJ;
	else ret = (ER)(t->wupcnt + 1);
	UNLOCK();
	return ret;
}

ER tk_rel_wai(ID tskid) {
	LOCK();
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t->state != TTS_WAI) { UNLOCK(); return E_OBJ; }
	if (t->wait_wq) wq_remove_locked(t->wait_wq, t);
	wake_waiter_locked(t, E_RLWAI);
	UNLOCK();
	return E_OK;
}

ER tk_sus_tsk(ID tskid) {
	LOCK();
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t->state == TTS_DMT) { UNLOCK(); return E_OBJ; }
	t->suscnt++;
	UNLOCK();
	return E_OK;
}

ER tk_rsm_tsk(ID tskid) {
	LOCK();
	tron_task_t *t = find_task_locked(tskid);
	if (!t) { UNLOCK(); return E_NOEXS; }
	if (t->suscnt == 0) { UNLOCK(); return E_OBJ; }
	t->suscnt--;
	UNLOCK();
	return E_OK;
}

ER tk_dly_tsk(RELTIM dlytim) {
	if (dlytim < 0) return E_PAR;
	if (dlytim == 0) return E_OK;
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	ER er = block_current_locked(NULL, TTW_DLY, dlytim, 0);
	UNLOCK();
	return er == E_TMOUT ? E_OK : er;
}

ER tk_sleep_us(uint32_t us) {
	uint64_t deadline;
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	deadline = tron_port_now_us() + us;
	me->state = TTS_WAI;
	me->wait_cause = TTW_DLY;
	me->wait_objid = 0;
	me->wait_wq = NULL;
	me->wait_result = E_OK;
	int rc = tron_port_block(me->port, deadline);
	(void)rc;
	me->state = TTS_RUN;
	me->wait_cause = 0;
	UNLOCK();
	return E_OK;
}

ER tk_rot_rdq(PRI tskpri) {
	LOCK();
	tron_task_t *me = cur_task_locked();
	if (tskpri == TPRI_SELF && me) tskpri = me->cur_pri;
	if (tskpri < TPRI_MIN || tskpri > TPRI_MAX) { UNLOCK(); return E_PAR; }
	/* Round-robin rotation is a hint to the BSP execution context. */
	tron_port_yield();
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Semaphores                                                          */
/* ------------------------------------------------------------------ */
static ID alloc_sem_id_locked(void) {
	for (int i = 0; i < MAX_SEM; i++) if (!g_sems[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_sem(const T_CSEM *pk_csem) {
	if (!pk_csem) return E_PAR;
	if (pk_csem->isemcnt > pk_csem->maxsem || pk_csem->maxsem == 0) return E_PAR;
	LOCK();
	ID id = alloc_sem_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_sem_t *s = &g_sems[id - 1];
	memset(s, 0, sizeof(*s));
	s->used = true;
	s->id = id;
	s->count = pk_csem->isemcnt;
	s->max = pk_csem->maxsem;
	UNLOCK();
	return id;
}

ER tk_del_sem(ID semid) {
	LOCK();
	if (semid <= 0 || semid > MAX_SEM || !g_sems[semid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_sem_t *s = &g_sems[semid - 1];
	tron_task_t *t;
	while ((t = wq_pop_locked(&s->waitq)) != NULL) wake_waiter_locked(t, E_DLT);
	s->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_sig_sem(ID semid, UINT cnt) {
	if (cnt == 0) return E_PAR;
	LOCK();
	if (semid <= 0 || semid > MAX_SEM || !g_sems[semid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_sem_t *s = &g_sems[semid - 1];
	if (s->count + cnt > s->max) { UNLOCK(); return E_QOVR; }
	s->count += cnt;
	/* Wake as many highest priority waiting tasks as the count allows. */
	for (;;) {
		tron_task_t *w = s->waitq.head;
		if (!w || s->count < w->wait_need) break;
		wq_remove_locked(&s->waitq, w);
		s->count -= w->wait_need;
		wake_waiter_locked(w, E_OK);
	}
	UNLOCK();
	return E_OK;
}

ER tk_wai_sem(ID semid, UINT cnt, TMO tmout) {
	if (cnt == 0) return E_PAR;
	LOCK();
	if (semid <= 0 || semid > MAX_SEM || !g_sems[semid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_sem_t *s = &g_sems[semid - 1];
	if (s->count >= cnt) {
		s->count -= cnt;
		UNLOCK();
		return E_OK;
	}
	if (tmout == TMO_POL) { UNLOCK(); return E_TMOUT; }
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	if (cnt > s->max) { UNLOCK(); return E_PAR; }
	me->wait_need = cnt;
	ER er = block_current_locked(&s->waitq, TTW_SEM, tmout, semid);
	UNLOCK();
	return er;
}

ER tk_pol_sem(ID semid) { return tk_wai_sem(semid, 1, TMO_POL); }

ER tk_ref_sem(ID semid, T_RSEM *pk_rsem) {
	if (!pk_rsem) return E_PAR;
	LOCK();
	if (semid <= 0 || semid > MAX_SEM || !g_sems[semid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_sem_t *s = &g_sems[semid - 1];
	pk_rsem->semcnt = s->count;
	pk_rsem->wtskid = s->waitq.head ? s->waitq.head->id : 0;
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Event flags                                                         */
/* ------------------------------------------------------------------ */
static ID alloc_flg_id_locked(void) {
	for (int i = 0; i < MAX_FLG; i++) if (!g_flgs[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_flg(const T_CFLG *pk_cflg) {
	if (!pk_cflg) return E_PAR;
	LOCK();
	ID id = alloc_flg_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_flg_t *f = &g_flgs[id - 1];
	memset(f, 0, sizeof(*f));
	f->used = true;
	f->id = id;
	f->ptn = pk_cflg->iflgptn;
	UNLOCK();
	return id;
}

ER tk_del_flg(ID flgid) {
	LOCK();
	if (flgid <= 0 || flgid > MAX_FLG || !g_flgs[flgid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_flg_t *f = &g_flgs[flgid - 1];
	tron_task_t *t;
	while ((t = wq_pop_locked(&f->waitq)) != NULL) wake_waiter_locked(t, E_DLT);
	f->used = false;
	UNLOCK();
	return E_OK;
}

static bool flg_condition(UINT ptn, UINT waiptn, UINT mode) {
	if ((mode & 0x0f) == TWF_ORW) return (ptn & waiptn) != 0;
	return (ptn & waiptn) == waiptn;
}

static void flg_consume(tron_flg_t *f, UINT waiptn, UINT mode) {
	if (mode & TWF_CLR) f->ptn = 0;
	else if (mode & TWF_BITCLR) f->ptn &= ~waiptn;
}

ER tk_set_flg(ID flgid, UINT setptn) {
	LOCK();
	if (flgid <= 0 || flgid > MAX_FLG || !g_flgs[flgid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_flg_t *f = &g_flgs[flgid - 1];
	f->ptn |= setptn;
	for (;;) {
		tron_task_t *best = NULL;
		for (tron_task_t *p = f->waitq.head; p; p = p->join_blocked) {
			if (flg_condition(f->ptn, p->wait_flgptn, p->wait_wfmode)) {
				if (!best || p->cur_pri < best->cur_pri) best = p;
			}
		}
		if (!best) break;
		UINT out = f->ptn;
		flg_consume(f, best->wait_flgptn, best->wait_wfmode);
		best->wait_flgptn = out; /* return pattern via task field */
		wq_remove_locked(&f->waitq, best);
		wake_waiter_locked(best, E_OK);
	}
	UNLOCK();
	return E_OK;
}

ER tk_clr_flg(ID flgid, UINT clrptn) {
	LOCK();
	if (flgid <= 0 || flgid > MAX_FLG || !g_flgs[flgid - 1].used) { UNLOCK(); return E_NOEXS; }
	g_flgs[flgid - 1].ptn &= clrptn; /* µITRON: clears bits where clrptn is 0 */
	UNLOCK();
	return E_OK;
}

ER tk_wai_flg(ID flgid, UINT waiptn, UINT wfmode, UINT *p_flgptn, TMO tmout) {
	if (waiptn == 0) return E_PAR;
	LOCK();
	if (flgid <= 0 || flgid > MAX_FLG || !g_flgs[flgid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_flg_t *f = &g_flgs[flgid - 1];
	if (flg_condition(f->ptn, waiptn, wfmode)) {
		if (p_flgptn) *p_flgptn = f->ptn;
		flg_consume(f, waiptn, wfmode);
		UNLOCK();
		return E_OK;
	}
	if (tmout == TMO_POL) { UNLOCK(); return E_TMOUT; }
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	me->wait_flgptn = waiptn;
	me->wait_wfmode = wfmode;
	ER er = block_current_locked(&f->waitq, TTW_FLG, tmout, flgid);
	if (er == E_OK && p_flgptn) *p_flgptn = me->wait_flgptn;
	UNLOCK();
	return er;
}

ER tk_pol_flg(ID flgid, UINT waiptn, UINT wfmode, UINT *p_flgptn) {
	return tk_wai_flg(flgid, waiptn, wfmode, p_flgptn, TMO_POL);
}

ER tk_ref_flg(ID flgid, T_RFLG *pk_rflg) {
	if (!pk_rflg) return E_PAR;
	LOCK();
	if (flgid <= 0 || flgid > MAX_FLG || !g_flgs[flgid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_flg_t *f = &g_flgs[flgid - 1];
	pk_rflg->flgptn = f->ptn;
	pk_rflg->wtskid = f->waitq.head ? f->waitq.head->id : 0;
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Mailboxes                                                           */
/* ------------------------------------------------------------------ */
static ID alloc_mbx_id_locked(void) {
	for (int i = 0; i < MAX_MBX; i++) if (!g_mbxs[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_mbx(const T_CMBX *pk_cmbx) {
	(void)pk_cmbx;
	LOCK();
	ID id = alloc_mbx_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_mbx_t *m = &g_mbxs[id - 1];
	memset(m, 0, sizeof(*m));
	m->used = true;
	m->id = id;
	UNLOCK();
	return id;
}

ER tk_del_mbx(ID mbxid) {
	LOCK();
	if (mbxid <= 0 || mbxid > MAX_MBX || !g_mbxs[mbxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbx_t *m = &g_mbxs[mbxid - 1];
	tron_task_t *t;
	while ((t = wq_pop_locked(&m->waitq)) != NULL) wake_waiter_locked(t, E_DLT);
	m->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_snd_mbx(ID mbxid, T_MSG *pk_msg) {
	if (!pk_msg) return E_PAR;
	LOCK();
	if (mbxid <= 0 || mbxid > MAX_MBX || !g_mbxs[mbxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbx_t *m = &g_mbxs[mbxid - 1];
	tron_task_t *w = m->waitq.head;
	if (w) {
		wq_remove_locked(&m->waitq, w);
		w->wait_msg = pk_msg;
		wake_waiter_locked(w, E_OK);
		UNLOCK();
		return E_OK;
	}
	/* Priority queue: higher msgpri first, FIFO among equals. */
	pk_msg->next = NULL;
	if (!m->head) {
		m->head = m->tail = pk_msg;
	} else {
		T_MSG **pp = &m->head;
		T_MSG *prev = NULL;
		while (*pp && (*pp)->msgpri >= pk_msg->msgpri) { prev = *pp; pp = &(*pp)->next; }
		pk_msg->next = *pp;
		*pp = pk_msg;
		if (!pk_msg->next) m->tail = pk_msg;
		(void)prev;
	}
	UNLOCK();
	return E_OK;
}

ER tk_rcv_mbx(ID mbxid, T_MSG **ppk_msg, TMO tmout) {
	if (!ppk_msg) return E_PAR;
	LOCK();
	if (mbxid <= 0 || mbxid > MAX_MBX || !g_mbxs[mbxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbx_t *m = &g_mbxs[mbxid - 1];
	if (m->head) {
		T_MSG *msg = m->head;
		m->head = msg->next;
		if (!m->head) m->tail = NULL;
		msg->next = NULL;
		*ppk_msg = msg;
		UNLOCK();
		return E_OK;
	}
	if (tmout == TMO_POL) { *ppk_msg = NULL; UNLOCK(); return E_TMOUT; }
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	me->wait_msg = NULL;
	ER er = block_current_locked(&m->waitq, TTW_MBX, tmout, mbxid);
	if (er == E_OK) *ppk_msg = me->wait_msg;
	else *ppk_msg = NULL;
	UNLOCK();
	return er;
}

ER tk_ref_mbx(ID mbxid, T_RMBX *pk_rmbx) {
	if (!pk_rmbx) return E_PAR;
	LOCK();
	if (mbxid <= 0 || mbxid > MAX_MBX || !g_mbxs[mbxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbx_t *m = &g_mbxs[mbxid - 1];
	pk_rmbx->pk_msg = m->head;
	pk_rmbx->wtskid = m->waitq.head ? m->waitq.head->id : 0;
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Mutexes with priority inheritance                                   */
/* ------------------------------------------------------------------ */
static ID alloc_mtx_id_locked(void) {
	for (int i = 0; i < MAX_MTX; i++) if (!g_mtxs[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_mtx(const T_CMTX *pk_cmtx) {
	LOCK();
	ID id = alloc_mtx_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_mtx_t *m = &g_mtxs[id - 1];
	memset(m, 0, sizeof(*m));
	m->used = true;
	m->id = id;
	(void)pk_cmtx;
	UNLOCK();
	return id;
}

static void mtx_recalc_pri_locked(tron_task_t *owner) {
	if (!owner || !owner->used) return;
	PRI best = owner->base_pri;
	for (int i = 0; i < MAX_MTX; i++) {
		tron_mtx_t *m = &g_mtxs[i];
		if (!m->used || m->owner != owner) continue;
		for (tron_task_t *w = m->waitq.head; w; w = w->join_blocked)
			if (w->cur_pri < best) best = w->cur_pri;
	}
	if (best != owner->cur_pri) {
		owner->cur_pri = best;
		if (owner->port) tron_port_set_prio(owner->port, best);
	}
}

ER tk_del_mtx(ID mtxid) {
	LOCK();
	if (mtxid <= 0 || mtxid > MAX_MTX || !g_mtxs[mtxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mtx_t *m = &g_mtxs[mtxid - 1];
	if (m->owner) { UNLOCK(); return E_OBJ; }
	tron_task_t *t;
	while ((t = wq_pop_locked(&m->waitq)) != NULL) wake_waiter_locked(t, E_DLT);
	m->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_loc_mtx(ID mtxid, TMO tmout) {
	LOCK();
	if (mtxid <= 0 || mtxid > MAX_MTX || !g_mtxs[mtxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mtx_t *m = &g_mtxs[mtxid - 1];
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	if (!m->owner) {
		m->owner = me;
		m->count = 1;
		UNLOCK();
		return E_OK;
	}
	if (m->owner == me) {
		m->count++;
		UNLOCK();
		return E_OK;
	}
	if (tmout == TMO_POL) { UNLOCK(); return E_TMOUT; }
	/* Priority inheritance: the owner runs at the waiter's priority. */
	PRI saved_owner_cur = m->owner->cur_pri;
	if (me->cur_pri < m->owner->cur_pri) {
		m->owner->cur_pri = me->cur_pri;
		if (m->owner->port) tron_port_set_prio(m->owner->port, m->owner->cur_pri);
	}
	ER er = block_current_locked(&m->waitq, TTW_MTX, tmout, mtxid);
	if (er != E_OK) {
		/* Timeout / release: drop this task's inheritance pressure. */
		if (m->owner && m->owner->cur_pri == saved_owner_cur)
			mtx_recalc_pri_locked(m->owner);
		else if (m->owner)
			mtx_recalc_pri_locked(m->owner);
	}
	UNLOCK();
	return er;
}

ER tk_unl_mtx(ID mtxid) {
	LOCK();
	if (mtxid <= 0 || mtxid > MAX_MTX || !g_mtxs[mtxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mtx_t *m = &g_mtxs[mtxid - 1];
	tron_task_t *me = cur_task_locked();
	if (!me || m->owner != me) { UNLOCK(); return E_OBJ; }
	if (--m->count > 0) { UNLOCK(); return E_OK; }
	tron_task_t *old_owner = me;
	tron_task_t *w = wq_pop_locked(&m->waitq);
	if (w) {
		m->owner = w;
		m->count = 1;
		wake_waiter_locked(w, E_OK);
	}
	if (!w) m->owner = NULL;
	/* Recompute the releasing task's effective priority. */
	old_owner->cur_pri = old_owner->base_pri;
	if (old_owner->port) tron_port_set_prio(old_owner->port, old_owner->cur_pri);
	mtx_recalc_pri_locked(old_owner);
	UNLOCK();
	return E_OK;
}

ER tk_ref_mtx(ID mtxid, T_RMTX *pk_rmtx) {
	if (!pk_rmtx) return E_PAR;
	LOCK();
	if (mtxid <= 0 || mtxid > MAX_MTX || !g_mtxs[mtxid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mtx_t *m = &g_mtxs[mtxid - 1];
	pk_rmtx->htskid = m->owner ? m->owner->id : 0;
	pk_rmtx->wtskid = m->waitq.head ? m->waitq.head->id : 0;
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Fixed-size memory pools                                             */
/* ------------------------------------------------------------------ */
static ID alloc_mpl_id_locked(void) {
	for (int i = 0; i < MAX_MPL; i++) if (!g_mpls[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_mpl(const T_CMPL *pk_cmpl) {
	if (!pk_cmpl || !pk_cmpl->mpl || pk_cmpl->blksz < sizeof(void *)) return E_PAR;
	if (pk_cmpl->blkcnt == 0 || pk_cmpl->blkcnt > MPL_MAX_BLOCKS) return E_PAR;
	LOCK();
	ID id = alloc_mpl_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_mpl_t *p = &g_mpls[id - 1];
	memset(p, 0, sizeof(*p));
	p->used = true;
	p->id = id;
	p->base = (uint8_t *)pk_cmpl->mpl;
	p->blksz = (SZ)((pk_cmpl->blksz + 7u) & ~7u);
	p->blkcnt = pk_cmpl->blkcnt;
	UNLOCK();
	return id;
}

ER tk_del_mpl(ID mplid) {
	LOCK();
	if (mplid <= 0 || mplid > MAX_MPL || !g_mpls[mplid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpl_t *p = &g_mpls[mplid - 1];
	tron_task_t *t;
	while ((t = wq_pop_locked(&p->waitq)) != NULL) wake_waiter_locked(t, E_DLT);
	p->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_get_blk(ID mplid, VP *p_blk, TMO tmout) {
	if (!p_blk) return E_PAR;
	LOCK();
	if (mplid <= 0 || mplid > MAX_MPL || !g_mpls[mplid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpl_t *p = &g_mpls[mplid - 1];
	for (UINT i = 0; i < p->blkcnt; i++) {
		if (!p->used_map[i]) {
			p->used_map[i] = 1;
			p->used_count++;
			*p_blk = p->base + (size_t)i * p->blksz;
			UNLOCK();
			return E_OK;
		}
	}
	if (tmout == TMO_POL) { *p_blk = NULL; UNLOCK(); return E_TMOUT; }
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	ER er = block_current_locked(&p->waitq, TTW_MPL, tmout, mplid);
	if (er == E_OK) *p_blk = me->wait_blk;
	else *p_blk = NULL;
	UNLOCK();
	return er;
}

ER tk_rel_blk(ID mplid, VP blk) {
	LOCK();
	if (mplid <= 0 || mplid > MAX_MPL || !g_mpls[mplid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpl_t *p = &g_mpls[mplid - 1];
	if (!blk || (uint8_t *)blk < p->base) { UNLOCK(); return E_PAR; }
	size_t off = (size_t)((uint8_t *)blk - p->base);
	if (off % p->blksz) { UNLOCK(); return E_PAR; }
	size_t idx = off / p->blksz;
	if (idx >= p->blkcnt || !p->used_map[idx]) { UNLOCK(); return E_PAR; }
	p->used_map[idx] = 0;
	p->used_count--;
	tron_task_t *w = wq_pop_locked(&p->waitq);
	if (w) {
		w->wait_blk = blk;
		p->used_map[idx] = 1;
		p->used_count++;
		wake_waiter_locked(w, E_OK);
	}
	UNLOCK();
	return E_OK;
}

ER tk_ref_mpl(ID mplid, T_RMPL *pk_rmpl) {
	if (!pk_rmpl) return E_PAR;
	LOCK();
	if (mplid <= 0 || mplid > MAX_MPL || !g_mpls[mplid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpl_t *p = &g_mpls[mplid - 1];
	pk_rmpl->blkcnt = p->blkcnt - p->used_count;
	pk_rmpl->wtskid = p->waitq.head ? p->waitq.head->id : 0;
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Variable-size memory pools                                          */
/* ------------------------------------------------------------------ */
static ID alloc_mpf_id_locked(void) {
	for (int i = 0; i < MAX_MPF; i++) if (!g_mpfs[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_mpf(const T_CMPF *pk_cmpf) {
	if (!pk_cmpf || !pk_cmpf->mpf || pk_cmpf->siz == 0) return E_PAR;
	LOCK();
	ID id = alloc_mpf_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_mpf_t *p = &g_mpfs[id - 1];
	memset(p, 0, sizeof(*p));
	p->used = true;
	p->id = id;
	p->base = (uint8_t *)pk_cmpf->mpf;
	p->size = pk_cmpf->siz;
	mpf_hdr_t *h = (mpf_hdr_t *)(void *)p->base;
	h->next = NULL;
	h->size = p->size - sizeof(mpf_hdr_t);
	h->free = true;
	UNLOCK();
	return id;
}

ER tk_del_mpf(ID mpfid) {
	LOCK();
	if (mpfid <= 0 || mpfid > MAX_MPF || !g_mpfs[mpfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpf_t *p = &g_mpfs[mpfid - 1];
	tron_task_t *t;
	while ((t = wq_pop_locked(&p->waitq)) != NULL) wake_waiter_locked(t, E_DLT);
	p->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_get_blk_mpf(ID mpfid, VP *p_blk, SZ blksz, TMO tmout) {
	if (!p_blk || blksz == 0) return E_PAR;
	LOCK();
	if (mpfid <= 0 || mpfid > MAX_MPF || !g_mpfs[mpfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpf_t *p = &g_mpfs[mpfid - 1];
	SZ need = (SZ)((blksz + 15u) & ~15u);
	mpf_hdr_t *h = (mpf_hdr_t *)(void *)p->base;
	while (h) {
		if (h->free && h->size >= need) {
			if (h->size >= need + sizeof(mpf_hdr_t) + 16) {
				mpf_hdr_t *nh = (mpf_hdr_t *)(void *)((uint8_t *)(h + 1) + need);
				nh->size = h->size - need - sizeof(mpf_hdr_t);
				nh->free = true;
				nh->next = h->next;
				h->next = nh;
				h->size = need;
			}
			h->free = false;
			*p_blk = (void *)(h + 1);
			UNLOCK();
			return E_OK;
		}
		h = h->next;
	}
	if (tmout == TMO_POL) { *p_blk = NULL; UNLOCK(); return E_TMOUT; }
	tron_task_t *me = cur_task_locked();
	if (!me) { UNLOCK(); return E_CTX; }
	ER er = block_current_locked(&p->waitq, TTW_MPF, tmout, mpfid);
	if (er == E_OK) *p_blk = me->wait_blk;
	else *p_blk = NULL;
	UNLOCK();
	return er;
}

ER tk_rel_blk_mpf(ID mpfid, VP blk) {
	LOCK();
	if (mpfid <= 0 || mpfid > MAX_MPF || !g_mpfs[mpfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpf_t *p = &g_mpfs[mpfid - 1];
	if (!blk) { UNLOCK(); return E_PAR; }
	mpf_hdr_t *h = ((mpf_hdr_t *)blk) - 1;
	if ((uint8_t *)h < p->base || (uint8_t *)h >= p->base + p->size) { UNLOCK(); return E_PAR; }
	h->free = true;
	/* Coalesce adjacent free blocks. */
	mpf_hdr_t *it = (mpf_hdr_t *)(void *)p->base;
	while (it && it->next) {
		if (it->free && it->next->free &&
			(uint8_t *)(it + 1) + it->size == (uint8_t *)it->next) {
			it->size += sizeof(mpf_hdr_t) + it->next->size;
			it->next = it->next->next;
		} else {
			it = it->next;
		}
	}
	/* Wake the first waiter that can be satisfied. */
	for (tron_task_t *w = p->waitq.head; w; w = w->join_blocked) {
		/* Waiters carry no size request in this compact profile; hand the
		 * largest free block if it exists. */
		for (it = (mpf_hdr_t *)(void *)p->base; it; it = it->next) {
			if (it->free && it->size >= 16) {
				wq_remove_locked(&p->waitq, w);
				it->free = false;
				w->wait_blk = (void *)(it + 1);
				wake_waiter_locked(w, E_OK);
				break;
			}
		}
	}
	UNLOCK();
	return E_OK;
}

ER tk_ref_mpf(ID mpfid, T_RMPF *pk_rmpf) {
	if (!pk_rmpf) return E_PAR;
	LOCK();
	if (mpfid <= 0 || mpfid > MAX_MPF || !g_mpfs[mpfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mpf_t *p = &g_mpfs[mpfid - 1];
	mpf_hdr_t *h = (mpf_hdr_t *)(void *)p->base;
	SZ largest = 0;
	while (h) { if (h->free && h->size > largest) largest = h->size; h = h->next; }
	pk_rmpf->fblksz = largest;
	pk_rmpf->blkcnt = 0;
	pk_rmpf->wtskid = p->waitq.head ? p->waitq.head->id : 0;
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Message buffers                                                     */
/* ------------------------------------------------------------------ */
static ID alloc_mbf_id_locked(void) {
	for (int i = 0; i < MAX_MBF; i++) if (!g_mbfs[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_mbf(const T_CMBF *pk_cmbf) {
	if (!pk_cmbf || !pk_cmbf->buf || pk_cmbf->bufsz < sizeof(SZ)) return E_PAR;
	if (pk_cmbf->maxsz == 0 || pk_cmbf->maxsz > pk_cmbf->bufsz) return E_PAR;
	LOCK();
	ID id = alloc_mbf_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_mbf_t *m = &g_mbfs[id - 1];
	memset(m, 0, sizeof(*m));
	m->used = true;
	m->id = id;
	m->buf = (uint8_t *)pk_cmbf->buf;
	m->bufsz = pk_cmbf->bufsz;
	m->maxmsz = pk_cmbf->maxsz;
	UNLOCK();
	return id;
}

ER tk_del_mbf(ID mbfid) {
	LOCK();
	if (mbfid <= 0 || mbfid > MAX_MBF || !g_mbfs[mbfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbf_t *m = &g_mbfs[mbfid - 1];
	tron_task_t *t;
	while ((t = wq_pop_locked(&m->waitq_snd)) != NULL) wake_waiter_locked(t, E_DLT);
	while ((t = wq_pop_locked(&m->waitq_rcv)) != NULL) wake_waiter_locked(t, E_DLT);
	m->used = false;
	UNLOCK();
	return E_OK;
}

ER tk_snd_mbf(ID mbfid, const void *msg, SZ msgsz, TMO tmout) {
	if (!msg || msgsz == 0) return E_PAR;
	LOCK();
	if (mbfid <= 0 || mbfid > MAX_MBF || !g_mbfs[mbfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbf_t *m = &g_mbfs[mbfid - 1];
	if (msgsz > m->maxmsz) { UNLOCK(); return E_PAR; }
	SZ need = sizeof(SZ) + msgsz;
	if (m->bufsz - m->used_bytes < need) {
		if (tmout == TMO_POL) { UNLOCK(); return E_TMOUT; }
		tron_task_t *me = cur_task_locked();
		if (!me) { UNLOCK(); return E_CTX; }
		/* Wait for space; the message payload pointer is kept in wait_blk. */
		me->wait_blk = (VP)msg;
		me->wait_need = msgsz;
		ER er = block_current_locked(&m->waitq_snd, TTW_MBF, tmout, mbfid);
		if (er != E_OK) { UNLOCK(); return er; }
		msg = me->wait_blk;
	}
	/* Ring write: length then payload (wrap handled per byte). */
	uint8_t *raw = (uint8_t *)&msgsz;
	for (SZ i = 0; i < sizeof(SZ); i++) { m->buf[m->tail] = raw[i]; m->tail = (m->tail + 1) % m->bufsz; }
	const uint8_t *src = (const uint8_t *)msg;
	for (SZ i = 0; i < msgsz; i++) { m->buf[m->tail] = src[i]; m->tail = (m->tail + 1) % m->bufsz; }
	m->used_bytes += need;
	/* Wake one receiver. */
	tron_task_t *w = wq_pop_locked(&m->waitq_rcv);
	if (w) wake_waiter_locked(w, E_OK);
	UNLOCK();
	return E_OK;
}

ER tk_rcv_mbf(ID mbfid, void *msg, SZ *p_msgsz, TMO tmout) {
	if (!msg || !p_msgsz) return E_PAR;
	LOCK();
	if (mbfid <= 0 || mbfid > MAX_MBF || !g_mbfs[mbfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbf_t *m = &g_mbfs[mbfid - 1];
	if (m->used_bytes < sizeof(SZ)) {
		if (tmout == TMO_POL) { UNLOCK(); return E_TMOUT; }
		tron_task_t *me = cur_task_locked();
		if (!me) { UNLOCK(); return E_CTX; }
		me->wait_blk = msg;
		me->wait_need = 0;
		ER er = block_current_locked(&m->waitq_rcv, TTW_MBF, tmout, mbfid);
		if (er != E_OK) { UNLOCK(); return er; }
		msg = me->wait_blk;
	}
	SZ sz;
	uint8_t *raw = (uint8_t *)&sz;
	for (SZ i = 0; i < sizeof(SZ); i++) { raw[i] = m->buf[m->head]; m->head = (m->head + 1) % m->bufsz; }
	if (sz > m->maxmsz) sz = m->maxmsz;
	uint8_t *dst = (uint8_t *)msg;
	for (SZ i = 0; i < sz; i++) { dst[i] = m->buf[m->head]; m->head = (m->head + 1) % m->bufsz; }
	m->used_bytes -= sizeof(SZ) + sz;
	*p_msgsz = sz;
	/* Wake one blocked sender if the space now permits. */
	tron_task_t *w = m->waitq_snd.head;
	if (w && m->bufsz - m->used_bytes >= sizeof(SZ) + w->wait_need) {
		wq_remove_locked(&m->waitq_snd, w);
		/* Sender continues to write its message after waking. */
		wake_waiter_locked(w, E_OK);
	}
	UNLOCK();
	return E_OK;
}

ER tk_ref_mbf(ID mbfid, T_RMBF *pk_rmbf) {
	if (!pk_rmbf) return E_PAR;
	LOCK();
	if (mbfid <= 0 || mbfid > MAX_MBF || !g_mbfs[mbfid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_mbf_t *m = &g_mbfs[mbfid - 1];
	pk_rmbf->bufsz = m->bufsz - m->used_bytes;
	pk_rmbf->maxmsz = m->maxmsz;
	pk_rmbf->wtskid = (m->waitq_snd.head ? m->waitq_snd.head->id :
					   (m->waitq_rcv.head ? m->waitq_rcv.head->id : 0));
	UNLOCK();
	return E_OK;
}

/* ------------------------------------------------------------------ */
/* Cyclic / alarm handlers and tick                                    */
/* ------------------------------------------------------------------ */
static ID alloc_cyc_id_locked(void) {
	for (int i = 0; i < MAX_CYC; i++) if (!g_cycs[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_cyc(const T_CCYC *pk_ccyc) {
	if (!pk_ccyc || !pk_ccyc->cychdr || pk_ccyc->cyctim <= 0) return E_PAR;
	LOCK();
	ID id = alloc_cyc_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_cyc_t *c = &g_cycs[id - 1];
	memset(c, 0, sizeof(*c));
	c->used = true;
	c->id = id;
	c->fn = pk_ccyc->cychdr;
	c->exinf = pk_ccyc->exinf;
	c->period = pk_ccyc->cyctim;
	c->left = pk_ccyc->cyctim;
	c->active = false;
	UNLOCK();
	return id;
}

ER tk_del_cyc(ID cycid) {
	LOCK();
	if (cycid <= 0 || cycid > MAX_CYC || !g_cycs[cycid - 1].used) { UNLOCK(); return E_NOEXS; }
	if (g_cycs[cycid - 1].active) { UNLOCK(); return E_OBJ; }
	g_cycs[cycid - 1].used = false;
	UNLOCK();
	return E_OK;
}

ER tk_sta_cyc(ID cycid) {
	LOCK();
	if (cycid <= 0 || cycid > MAX_CYC || !g_cycs[cycid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_cyc_t *c = &g_cycs[cycid - 1];
	c->active = true;
	c->left = c->period;
	UNLOCK();
	return E_OK;
}

ER tk_stp_cyc(ID cycid) {
	LOCK();
	if (cycid <= 0 || cycid > MAX_CYC || !g_cycs[cycid - 1].used) { UNLOCK(); return E_NOEXS; }
	g_cycs[cycid - 1].active = false;
	UNLOCK();
	return E_OK;
}

ER tk_ref_cyc(ID cycid, T_RCYC *pk_rcyc) {
	if (!pk_rcyc) return E_PAR;
	LOCK();
	if (cycid <= 0 || cycid > MAX_CYC || !g_cycs[cycid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_cyc_t *c = &g_cycs[cycid - 1];
	pk_rcyc->cycstat = c->active ? 1 : 0;
	pk_rcyc->lefttim = c->left;
	UNLOCK();
	return E_OK;
}

static ID alloc_alm_id_locked(void) {
	for (int i = 0; i < MAX_ALM; i++) if (!g_alms[i].used) return i + 1;
	return E_NOID;
}

ID tk_cre_alm(const T_CALM *pk_calm) {
	if (!pk_calm || !pk_calm->almhdr) return E_PAR;
	LOCK();
	ID id = alloc_alm_id_locked();
	if (id < 0) { UNLOCK(); return id; }
	tron_alm_t *a = &g_alms[id - 1];
	memset(a, 0, sizeof(*a));
	a->used = true;
	a->id = id;
	a->fn = pk_calm->almhdr;
	a->exinf = pk_calm->exinf;
	UNLOCK();
	return id;
}

ER tk_del_alm(ID almid) {
	LOCK();
	if (almid <= 0 || almid > MAX_ALM || !g_alms[almid - 1].used) { UNLOCK(); return E_NOEXS; }
	if (g_alms[almid - 1].active) { UNLOCK(); return E_OBJ; }
	g_alms[almid - 1].used = false;
	UNLOCK();
	return E_OK;
}

ER tk_sta_alm(ID almid, RELTIM almtim) {
	if (almtim < 0) return E_PAR;
	LOCK();
	if (almid <= 0 || almid > MAX_ALM || !g_alms[almid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_alm_t *a = &g_alms[almid - 1];
	a->left = almtim;
	a->active = true;
	UNLOCK();
	return E_OK;
}

ER tk_stp_alm(ID almid) {
	LOCK();
	if (almid <= 0 || almid > MAX_ALM || !g_alms[almid - 1].used) { UNLOCK(); return E_NOEXS; }
	g_alms[almid - 1].active = false;
	UNLOCK();
	return E_OK;
}

ER tk_ref_alm(ID almid, T_RALM *pk_ralm) {
	if (!pk_ralm) return E_PAR;
	LOCK();
	if (almid <= 0 || almid > MAX_ALM || !g_alms[almid - 1].used) { UNLOCK(); return E_NOEXS; }
	tron_alm_t *a = &g_alms[almid - 1];
	pk_ralm->almstat = a->active ? 1 : 0;
	pk_ralm->lefttim = a->left;
	UNLOCK();
	return E_OK;
}

#define TICK_DUE_MAX 32
typedef struct { void (*fn)(VP_INT); VP_INT exinf; } due_ev_t;

void tron_tick_hook(uint32_t elapsed_ms) {
	if (elapsed_ms == 0) elapsed_ms = 1;
	due_ev_t due[TICK_DUE_MAX];
	int ndue = 0;
	LOCK();
	g_systim += (SYSTIM)elapsed_ms;
	for (int i = 0; i < MAX_CYC; i++) {
		tron_cyc_t *c = &g_cycs[i];
		if (!c->used || !c->active) continue;
		if (c->left <= (RELTIM)elapsed_ms) {
			RELTIM over = (RELTIM)elapsed_ms - c->left;
			c->left = c->period - (over % c->period);
			if (c->left <= 0) c->left = c->period;
			if (ndue < TICK_DUE_MAX) { due[ndue].fn = c->fn; due[ndue].exinf = c->exinf; ndue++; }
		} else {
			c->left -= (RELTIM)elapsed_ms;
		}
	}
	for (int i = 0; i < MAX_ALM; i++) {
		tron_alm_t *a = &g_alms[i];
		if (!a->used || !a->active) continue;
		a->left -= (TMO)elapsed_ms;
		if (a->left <= 0) {
			a->active = false;
			a->left = 0;
			if (ndue < TICK_DUE_MAX) { due[ndue].fn = a->fn; due[ndue].exinf = a->exinf; ndue++; }
		}
	}
	UNLOCK();
	for (int i = 0; i < ndue; i++) {
		tron_isr_enter();
		due[i].fn(due[i].exinf);
		tron_isr_exit();
	}
}

void tron_isr_enter(void) { LOCK(); g_dis_dsp++; UNLOCK(); }
void tron_isr_exit(void) { LOCK(); if (g_dis_dsp > 0) g_dis_dsp--; UNLOCK(); }
