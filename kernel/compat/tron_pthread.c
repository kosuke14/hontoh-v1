/*
 * Hontoh µITRON compatibility runtime (pthread + semaphore API).
 *
 * All application threads become µITRON tasks; mutexes become priority-
 * inheriting µITRON mutexes; condition variables are built from µITRON
 * semaphores and wait queues; join/once use µITRON event flags and atomic
 * state.  The implementation is portable across the V1 target and host build.
 */
#define _GNU_SOURCE
#define TRON_PTHREAD_IMPL 1
#define TRON_SEM_IMPL 1
#include "pthread.h"
#include "semaphore.h"
#include "tron/tron.h"

#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define TLS_KEYS 8

struct tron_pthread {
	ID tskid;
	ID done_flg;
	void *(*start)(void *);
	void *arg;
	void *ret;
	volatile int detached;
	volatile int done;
	struct tron_pthread *next_det;
	int on_det_list;
	void *tls[TLS_KEYS];
};

static struct tron_pthread g_main_handle;
static volatile int g_main_ready;
#ifdef HONTOH_RTOS
/*
 * Bare-metal image: there is no ELF TLS machinery (no .tdata/.tbss
 * handling, no thread-pointer register setup) under -nostdlib, so the
 * per-thread `__thread` cache becomes a per-µITRON-task slot table keyed
 * by tk_get_tid().  Same semantics, no TP register needed: every reader
 * here runs in task context and the trampoline installs its handle for
 * its own task id.  The kernel supports MAX_TASKS (256) task objects.
 */
#define TRON_SELF_SLOTS 256
static struct tron_pthread *g_self_slots[TRON_SELF_SLOTS];
static struct tron_pthread *g_self_fallback;
static struct tron_pthread **self_slot(void) {
	ER id = tk_get_tid();
	if (id >= 1 && id <= TRON_SELF_SLOTS)
		return &g_self_slots[id - 1];
	return &g_self_fallback;
}
#define g_self (*self_slot())
#else
static __thread struct tron_pthread *g_self;
#endif
static pthread_key_t g_next_key;
static void (*g_key_dtor[TLS_KEYS])(void *);
static volatile int g_key_lock;
static struct tron_pthread *g_det_head;
static volatile int g_det_lock;

static void spin_lock(volatile int *l) {
	while (__atomic_test_and_set(l, __ATOMIC_ACQUIRE)) sched_yield();
}
static void spin_unlock(volatile int *l) {
	__atomic_clear(l, __ATOMIC_RELEASE);
}

static void ensure_kernel(void) {
	if (!tron_kernel_ready()) tron_kernel_init();
}

static struct tron_pthread *self_handle(void) {
	if (g_self) return g_self;
	ensure_kernel();
	spin_lock(&g_key_lock);
	if (!g_main_ready) {
		memset(&g_main_handle, 0, sizeof(g_main_handle));
		g_main_handle.tskid = tk_get_tid();
		g_main_handle.detached = 1;
		g_main_ready = 1;
	}
	spin_unlock(&g_key_lock);
	g_self = &g_main_handle;
	return g_self;
}

/* ------------------------------------------------------------------ */
/* Threads                                                             */
/* ------------------------------------------------------------------ */
static void det_list_add(struct tron_pthread *th) {
	spin_lock(&g_det_lock);
	if (!th->on_det_list) {
		th->next_det = g_det_head;
		g_det_head = th;
		th->on_det_list = 1;
	}
	spin_unlock(&g_det_lock);
}

// Recycle µITRON tasks and event flags of finished detached threads. Without
// this every detached worker (library scans, art/cover jobs, Apple Music
// streaming and sign-in workers) permanently consumes a task ID and event-flag
// object, and after enough work pthread_create starts failing.
static void reap_detached(void) {
	struct tron_pthread *victims = NULL;
	spin_lock(&g_det_lock);
	struct tron_pthread **pp = &g_det_head;
	while (*pp) {
		struct tron_pthread *th = *pp;
		bool finished = th->done != 0;
		if (finished) {
			T_RTSK r;
			if (tk_ref_tsk(th->tskid, &r) == E_OK && r.tskstat != TTS_DMT) finished = false;
		}
		if (finished) {
			*pp = th->next_det;
			th->next_det = victims;
			victims = th;
			th->on_det_list = 0;
		} else {
			pp = &th->next_det;
		}
	}
	spin_unlock(&g_det_lock);
	while (victims) {
		struct tron_pthread *th = victims;
		victims = th->next_det;
		if (th->done_flg > 0) tk_del_flg(th->done_flg);
		tk_del_tsk(th->tskid);
		free(th);
	}
}

static void run_tls_destructors(struct tron_pthread *th) {
	for (int i = 0; i < TLS_KEYS; i++) {
		void *val = th->tls[i];
		if (val && g_key_dtor[i]) {
			th->tls[i] = NULL;
			g_key_dtor[i](val);
		}
	}
}

static void tron_thread_trampoline(VP_INT exinf) {
	struct tron_pthread *th = (struct tron_pthread *)(uintptr_t)exinf;
	g_self = th;
	if (th->start) th->ret = th->start(th->arg);
	run_tls_destructors(th);
	th->done = 1;
	if (th->done_flg > 0) tk_set_flg(th->done_flg, 1);
	g_self = NULL;
}

int tron_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
				   void *(*start_routine)(void *), void *arg) {
	if (!thread || !start_routine) return EINVAL;
	ensure_kernel();
	reap_detached();
	struct tron_pthread *th = calloc(1, sizeof(*th));
	if (!th) return ENOMEM;
	bool detached = attr && attr->a.detachstate == PTHREAD_CREATE_DETACHED;
	th->detached = detached ? 1 : 0;
	if (!detached) {
		T_CFLG cflg = {.iflgptn = 0};
		th->done_flg = tk_cre_flg(&cflg);
		if (th->done_flg < 0) {
			reap_detached();
			th->done_flg = tk_cre_flg(&cflg);
		}
		if (th->done_flg < 0) { free(th); return EAGAIN; }
	}
	th->start = start_routine;
	th->arg = arg;
	size_t stksz = TRON_THREAD_STACK_DEFAULT;
	if (attr && attr->a.stacksize >= TRON_THREAD_STACK_MIN) stksz = attr->a.stacksize;
	T_CTSK ctsk = {
		.tskatr = TA_HLNG,
		.exinf = (VP_INT)(uintptr_t)th,
		.task = tron_thread_trampoline,
		.itskpri = 20,
		.stksz = (SZ)stksz,
		.name = "worker",
	};
	th->tskid = tk_cre_tsk(&ctsk);
	if (th->tskid < 0) {
		if (th->done_flg > 0) tk_del_flg(th->done_flg);
		free(th);
		return EAGAIN;
	}
	if (detached) det_list_add(th);
	ER er = tk_sta_tsk(th->tskid, (VP_INT)(uintptr_t)th);
	if (er != E_OK) {
		if (detached) {
			spin_lock(&g_det_lock);
			struct tron_pthread **pp = &g_det_head;
			while (*pp) { if (*pp == th) { *pp = th->next_det; break; } pp = &(*pp)->next_det; }
			spin_unlock(&g_det_lock);
		}
		tk_del_tsk(th->tskid);
		if (th->done_flg > 0) tk_del_flg(th->done_flg);
		free(th);
		return EAGAIN;
	}
	*thread = th;
	return 0;
}

int tron_pthread_join(pthread_t thread, void **retval) {
	if (!thread) return EINVAL;
	if (thread->detached) return EINVAL;
	if (thread == self_handle()) return EDEADLK;
	ER er = tk_wai_flg(thread->done_flg, 1, TWF_ANDW | TWF_CLR, NULL, TMO_FEVR);
	if (er != E_OK) return EINVAL;
	/* Wait until the kernel task has really entered DORM. */
	for (int i = 0; i < 200; i++) {
		T_RTSK r;
		if (tk_ref_tsk(thread->tskid, &r) != E_OK || r.tskstat == TTS_DMT) break;
		tk_dly_tsk(1);
	}
	if (retval) *retval = thread->ret;
	tk_del_flg(thread->done_flg);
	tk_del_tsk(thread->tskid);
	free(thread);
	return 0;
}

int tron_pthread_detach(pthread_t thread) {
	if (!thread) return EINVAL;
	if (thread == &g_main_handle) return 0;
	thread->detached = 1;
	det_list_add(thread);
	reap_detached();
	return 0;
}

void tron_pthread_exit(void *retval) {
	struct tron_pthread *th = self_handle();
	th->ret = retval;
	run_tls_destructors(th);
	th->done = 1;
	if (th->done_flg > 0) tk_set_flg(th->done_flg, 1);
	tk_ext_tsk();
	__builtin_unreachable();
}

pthread_t tron_pthread_self(void) { return self_handle(); }

int tron_pthread_equal(pthread_t t1, pthread_t t2) { return t1 == t2; }

/* ------------------------------------------------------------------ */
/* Attributes                                                          */
/* ------------------------------------------------------------------ */
int tron_pthread_attr_init(pthread_attr_t *attr) {
	if (!attr) return EINVAL;
	attr->a.detachstate = PTHREAD_CREATE_JOINABLE;
	attr->a.stacksize = TRON_THREAD_STACK_DEFAULT;
	attr->a.stackaddr = NULL;
	return 0;
}
int tron_pthread_attr_destroy(pthread_attr_t *attr) { (void)attr; return 0; }
int tron_pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate) {
	if (!attr) return EINVAL;
	attr->a.detachstate = detachstate;
	return 0;
}
int tron_pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate) {
	if (!attr || !detachstate) return EINVAL;
	*detachstate = attr->a.detachstate;
	return 0;
}
int tron_pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize) {
	if (!attr || stacksize < TRON_THREAD_STACK_MIN) return EINVAL;
	attr->a.stacksize = stacksize;
	return 0;
}
int tron_pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize) {
	if (!attr || !stacksize) return EINVAL;
	*stacksize = attr->a.stacksize;
	return 0;
}
int tron_pthread_attr_setstack(pthread_attr_t *attr, void *stackaddr, size_t stacksize) {
	if (!attr) return EINVAL;
	attr->a.stackaddr = stackaddr;
	attr->a.stacksize = stacksize;
	return 0;
}
int tron_pthread_attr_getstack(const pthread_attr_t *attr, void **stackaddr, size_t *stacksize) {
	if (!attr || !stackaddr || !stacksize) return EINVAL;
	*stackaddr = attr->a.stackaddr;
	*stacksize = attr->a.stacksize;
	return attr->a.stackaddr ? 0 : EINVAL;
}
int tron_pthread_getattr_np(pthread_t thread, pthread_attr_t *attr) {
	(void)thread;
	if (!attr) return EINVAL;
	tron_pthread_attr_init(attr);
	attr->a.stackaddr = NULL;
	return ENOSYS; /* stack bounds reporting falls back cleanly */
}

/* ------------------------------------------------------------------ */
/* Mutexes                                                             */
/* ------------------------------------------------------------------ */
static void mutex_ensure(pthread_mutex_t *m) {
	if (__atomic_load_n(&m->_state, __ATOMIC_ACQUIRE) == 2) return;
	int expected = 0;
	if (__atomic_compare_exchange_n(&m->_state, &expected, 1, 0,
									__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		ensure_kernel();
		int type = m->_type;
		T_CMTX cmtx = {.mtxatr = 0};
		int id = tk_cre_mtx(&cmtx);
		if (id <= 0) {
			// Out of kernel mutex objects: leave the mutex uninitialised so a
			// later attempt can succeed instead of locking a dead handle.
			m->_mtxid = 0;
			__atomic_store_n(&m->_state, 0, __ATOMIC_RELEASE);
			return;
		}
		m->_mtxid = id;
		m->_type = type;
		m->_owner = 0;
		m->_recursion = 0;
		__atomic_store_n(&m->_state, 2, __ATOMIC_RELEASE);
		return;
	}
	while (__atomic_load_n(&m->_state, __ATOMIC_ACQUIRE) != 2) sched_yield();
}

int tron_pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr) {
	if (!m) return EINVAL;
	memset(m, 0, sizeof(*m));
	m->_type = attr ? attr->type : PTHREAD_MUTEX_NORMAL;
	m->_protocol = attr ? attr->protocol : PTHREAD_PRIO_INHERIT;
	mutex_ensure(m);
	return m->_mtxid > 0 ? 0 : ENOMEM;
}

int tron_pthread_mutex_destroy(pthread_mutex_t *m) {
	if (!m) return EINVAL;
	if (__atomic_load_n(&m->_state, __ATOMIC_ACQUIRE) == 2) {
		if (m->_owner != 0) return EBUSY;
		tk_del_mtx(m->_mtxid);
		m->_mtxid = 0;
		__atomic_store_n(&m->_state, 0, __ATOMIC_RELEASE);
	}
	return 0;
}

static int mutex_lock_common(pthread_mutex_t *m, TMO tmo) {
	if (!m) return EINVAL;
	mutex_ensure(m);
	if (m->_mtxid <= 0) return ENOMEM;
	ID self = tk_get_tid();
	if (m->_owner == self) {
		if (m->_type == PTHREAD_MUTEX_RECURSIVE) {
			ER er = tk_loc_mtx(m->_mtxid, tmo);
			if (er != E_OK) return er == E_TMOUT ? ETIMEDOUT : EINVAL;
			m->_recursion++;
			return 0;
		}
		return m->_type == PTHREAD_MUTEX_ERRORCHECK ? EDEADLK : EDEADLK;
	}
	ER er = tk_loc_mtx(m->_mtxid, tmo);
	if (er != E_OK) {
		if (er == E_TMOUT) return ETIMEDOUT;
		if (er == E_DLT) return EOWNERDEAD;
		return EINVAL;
	}
	m->_owner = self;
	m->_recursion = 1;
	return 0;
}

int tron_pthread_mutex_lock(pthread_mutex_t *m) { return mutex_lock_common(m, TMO_FEVR); }
int tron_pthread_mutex_trylock(pthread_mutex_t *m) { return mutex_lock_common(m, TMO_POL); }
int tron_pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime) {
	if (!abstime) return EINVAL;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	long long ms = (long long)(abstime->tv_sec - now.tv_sec) * 1000LL +
				   (long long)(abstime->tv_nsec - now.tv_nsec + 999999) / 1000000LL;
	if (ms <= 0) return ETIMEDOUT;
	if (ms > INT_MAX) ms = INT_MAX;
	return mutex_lock_common(m, (TMO)ms);
}
int tron_pthread_mutex_unlock(pthread_mutex_t *m) {
	if (!m) return EINVAL;
	mutex_ensure(m);
	if (m->_mtxid <= 0) return ENOMEM;
	ID self = tk_get_tid();
	if (m->_owner != self) return EPERM;
	if (m->_type == PTHREAD_MUTEX_RECURSIVE && m->_recursion > 1) {
		m->_recursion--;
		return tk_unl_mtx(m->_mtxid) == E_OK ? 0 : EINVAL;
	}
	m->_owner = 0;
	m->_recursion = 0;
	ER er = tk_unl_mtx(m->_mtxid);
	return er == E_OK ? 0 : EPERM;
}

int tron_pthread_mutexattr_init(pthread_mutexattr_t *attr) {
	if (!attr) return EINVAL;
	attr->type = PTHREAD_MUTEX_NORMAL;
	attr->protocol = PTHREAD_PRIO_INHERIT;
	attr->pshared = 0;
	return 0;
}
int tron_pthread_mutexattr_destroy(pthread_mutexattr_t *attr) { (void)attr; return 0; }
int tron_pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type) {
	if (!attr) return EINVAL;
	attr->type = type;
	return 0;
}
int tron_pthread_mutexattr_gettype(const pthread_mutexattr_t *attr, int *type) {
	if (!attr || !type) return EINVAL;
	*type = attr->type;
	return 0;
}
int tron_pthread_mutexattr_setprotocol(pthread_mutexattr_t *attr, int protocol) {
	if (!attr) return EINVAL;
	attr->protocol = protocol;
	return 0;
}
int tron_pthread_mutexattr_setpshared(pthread_mutexattr_t *attr, int pshared) {
	if (!attr) return EINVAL;
	attr->pshared = pshared;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Condition variables (µITRON semaphore per waiting task)              */
/* ------------------------------------------------------------------ */
typedef struct cond_waiter {
	struct cond_waiter *next;
	ID semid;
	int linked;
} cond_waiter_t;

typedef struct cond_impl {
	volatile int lock;
	int clock;
	cond_waiter_t *head;
	cond_waiter_t *tail;
} cond_impl_t;

static cond_impl_t *cond_ensure(pthread_cond_t *c) {
	if (__atomic_load_n(&c->_state, __ATOMIC_ACQUIRE) == 2 && c->_impl)
		return (cond_impl_t *)c->_impl;
	int expected = 0;
	if (__atomic_compare_exchange_n(&c->_state, &expected, 1, 0,
									__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		cond_impl_t *impl = calloc(1, sizeof(*impl));
		if (!impl) {
			__atomic_store_n(&c->_state, 0, __ATOMIC_RELEASE);
			return NULL;
		}
		impl->clock = c->_clock ? (int)c->_clock : CLOCK_REALTIME;
		c->_impl = impl;
		__atomic_store_n(&c->_state, 2, __ATOMIC_RELEASE);
		return impl;
	}
	while (__atomic_load_n(&c->_state, __ATOMIC_ACQUIRE) != 2) sched_yield();
	return (cond_impl_t *)c->_impl;
}

int tron_pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr) {
	if (!c) return EINVAL;
	memset(c, 0, sizeof(*c));
	c->_clock = attr ? attr->clock : CLOCK_REALTIME;
	if (!cond_ensure(c)) return ENOMEM;
	return 0;
}
int tron_pthread_cond_destroy(pthread_cond_t *c) {
	if (!c) return EINVAL;
	if (__atomic_load_n(&c->_state, __ATOMIC_ACQUIRE) == 2) {
		cond_impl_t *impl = (cond_impl_t *)c->_impl;
		if (impl->head) return EBUSY;
		free(impl);
		c->_impl = NULL;
		__atomic_store_n(&c->_state, 0, __ATOMIC_RELEASE);
	}
	return 0;
}
int tron_pthread_condattr_init(pthread_condattr_t *attr) {
	if (!attr) return EINVAL;
	attr->clock = CLOCK_REALTIME;
	attr->pshared = 0;
	return 0;
}
int tron_pthread_condattr_destroy(pthread_condattr_t *attr) { (void)attr; return 0; }
int tron_pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock_id) {
	if (!attr) return EINVAL;
	if (clock_id != CLOCK_MONOTONIC && clock_id != CLOCK_REALTIME) return EINVAL;
	attr->clock = (int)clock_id;
	return 0;
}
int tron_pthread_condattr_getclock(const pthread_condattr_t *attr, clockid_t *clock_id) {
	if (!attr || !clock_id) return EINVAL;
	*clock_id = attr->clock;
	return 0;
}

static int cond_wait_common(pthread_cond_t *c, pthread_mutex_t *m,
							const struct timespec *abstime) {
	if (!c || !m) return EINVAL;
	cond_impl_t *impl = cond_ensure(c);
	if (!impl) return ENOMEM;
	ensure_kernel();
	T_CSEM csem = {.sematr = 0, .isemcnt = 0, .maxsem = 1};
	ID semid = tk_cre_sem(&csem);
	if (semid < 0) return ENOMEM;

	TMO tmo = TMO_FEVR;
	int immediate_timeout = 0;
	if (abstime) {
		if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L) {
			tk_del_sem(semid);
			return EINVAL;
		}
		struct timespec now;
		clock_gettime((clockid_t)impl->clock, &now);
		long long ms = (long long)(abstime->tv_sec - now.tv_sec) * 1000LL +
					   (long long)(abstime->tv_nsec - now.tv_nsec + 999999LL) / 1000000LL;
		if (ms <= 0) immediate_timeout = 1;
		else if (ms > INT_MAX) tmo = INT_MAX;
		else tmo = (TMO)ms;
	}

	cond_waiter_t w = {.next = NULL, .semid = semid, .linked = 1};
	spin_lock(&impl->lock);
	if (impl->tail) impl->tail->next = &w;
	else impl->head = &w;
	impl->tail = &w;
	spin_unlock(&impl->lock);

	int mrc = tron_pthread_mutex_unlock(m);
	if (mrc != 0) {
		spin_lock(&impl->lock);
		/* unlink safely */
		cond_waiter_t **pp = &impl->head;
		cond_waiter_t *prev = NULL;
		while (*pp) {
			if (*pp == &w) { *pp = w.next; if (impl->tail == &w) impl->tail = prev; break; }
			prev = *pp; pp = &(*pp)->next;
		}
		spin_unlock(&impl->lock);
		tk_del_sem(semid);
		return mrc;
	}

	int signaled = 0;
	int timedout = 0;
	if (immediate_timeout) {
		timedout = 1;
	} else {
		ER er = tk_wai_sem(semid, 1, tmo);
		if (er == E_OK) signaled = 1;
		else timedout = 1;
	}

	spin_lock(&impl->lock);
	if (w.linked) {
		/* Still queued: timeout or signal not delivered. */
		cond_waiter_t **pp = &impl->head;
		cond_waiter_t *prev = NULL;
		while (*pp) {
			if (*pp == &w) { *pp = w.next; if (impl->tail == &w) impl->tail = prev; break; }
			prev = *pp; pp = &(*pp)->next;
		}
		w.linked = 0;
	}
	spin_unlock(&impl->lock);
	tk_del_sem(semid);
	tron_pthread_mutex_lock(m);

	if (signaled) return 0;
	if (timedout) return ETIMEDOUT;
	return 0;
}

int tron_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
	return cond_wait_common(c, m, NULL);
}
int tron_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m,
						   const struct timespec *abstime) {
	if (!abstime) return EINVAL;
	return cond_wait_common(c, m, abstime);
}

static int cond_signal_internal(pthread_cond_t *c, int broadcast) {
	if (!c) return EINVAL;
	cond_impl_t *impl = cond_ensure(c);
	if (!impl) return ENOMEM;
	spin_lock(&impl->lock);
	for (;;) {
		cond_waiter_t *w = impl->head;
		if (!w) break;
		impl->head = w->next;
		if (!impl->head) impl->tail = NULL;
		w->linked = 0;
		ID semid = w->semid;
		tk_sig_sem(semid, 1);
		if (!broadcast) break;
	}
	spin_unlock(&impl->lock);
	return 0;
}

int tron_pthread_cond_signal(pthread_cond_t *c) { return cond_signal_internal(c, 0); }
int tron_pthread_cond_broadcast(pthread_cond_t *c) { return cond_signal_internal(c, 1); }

/* ------------------------------------------------------------------ */
/* Once                                                                */
/* ------------------------------------------------------------------ */
int tron_pthread_once(pthread_once_t *once_control, void (*init_routine)(void)) {
	if (!once_control || !init_routine) return EINVAL;
	int expected = 0;
	if (__atomic_compare_exchange_n((int *)once_control, &expected, 1, 0,
									__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		init_routine();
		__atomic_store_n((int *)once_control, 2, __ATOMIC_RELEASE);
		return 0;
	}
	while (__atomic_load_n((int *)once_control, __ATOMIC_ACQUIRE) != 2) sched_yield();
	return 0;
}

/* ------------------------------------------------------------------ */
/* Thread-local storage                                                */
/* ------------------------------------------------------------------ */
int tron_pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
	if (!key) return EINVAL;
	spin_lock(&g_key_lock);
	if (g_next_key >= TLS_KEYS) {
		spin_unlock(&g_key_lock);
		return EAGAIN;
	}
	pthread_key_t k = g_next_key++;
	g_key_dtor[k] = destructor;
	spin_unlock(&g_key_lock);
	*key = k;
	return 0;
}
int tron_pthread_key_delete(pthread_key_t key) {
	if (key >= TLS_KEYS) return EINVAL;
	g_key_dtor[key] = NULL;
	return 0;
}
int tron_pthread_setspecific(pthread_key_t key, const void *value) {
	if (key >= TLS_KEYS) return EINVAL;
	self_handle()->tls[key] = (void *)value;
	return 0;
}
void *tron_pthread_getspecific(pthread_key_t key) {
	if (key >= TLS_KEYS) return NULL;
	return self_handle()->tls[key];
}

/* ------------------------------------------------------------------ */
/* Scheduling / naming / misc                                          */
/* ------------------------------------------------------------------ */
int tron_pthread_setschedparam(pthread_t thread, int policy, const struct sched_param *param) {
	if (!thread) return EINVAL;
	/* Translate the BSP scheduling request into a Hontoh task priority.
	 * SCHED_IDLE maps to the deepest application priority; SCHED_RR/FIFO map
	 * higher according to sched_priority (1..31). The µITRON priority alone
	 * only orders wait queues -- the port layer (tron_port_set_prio) turns it
	 * into a CFS nice for the OS thread as well. */
	PRI pri = 20;
	if (policy == SCHED_IDLE) {
		pri = 40;
	} else if (policy == SCHED_RR || policy == SCHED_FIFO) {
		int sp = param ? param->sched_priority : 0;
		if (sp < 1) sp = 1;
		if (sp > 31) sp = 31;
		pri = 25 - (sp * 20) / 31; /* sp31 -> 5, sp1 -> 25 */
	} else if (policy == SCHED_OTHER) {
		pri = 20;
	}
	if (thread->tskid > 0) tk_chg_pri(thread->tskid, pri);

	/* The native V1 port runs each µITRON task on a Linux BSP thread, so the
	 * priority has to reach that thread as well. Without this, background
	 * work and SCHED_RR playback both stayed CFS nice 0 and fought the
	 * interface on the single core (streaming made the UI sluggish).
	 * Apply the requested policy to this OS thread; callers in the player
	 * always schedule pthread_self(), and a failure is reported just as
	 * glibc pthread_setschedparam would so the existing nice fallbacks run.
	 *
	 * SCHED_IDLE is deliberately not passed on to Linux. That class only runs
	 * when nothing else wants the core, and on this single-core device
	 * something else always does: an idle-class worker gets under half a
	 * percent while the interface redraws, and every thread or daemon forked
	 * from it inherits the class too (which is how 1.0.10 starved the whole
	 * Bluetooth stack). A request for it lands on SCHED_OTHER at nice 19
	 * instead -- below everything else, still scheduled. */
#ifndef HONTOH_RTOS
	if (thread == self_handle()) {
		struct sched_param kp;
		memset(&kp, 0, sizeof(kp));
		int os_policy = policy;
		if (policy == SCHED_RR || policy == SCHED_FIFO) {
			kp.sched_priority = param ? param->sched_priority : 1;
			if (kp.sched_priority < 1) kp.sched_priority = 1;
			if (kp.sched_priority > 99) kp.sched_priority = 99;
		} else if (policy == SCHED_IDLE) {
			os_policy = SCHED_OTHER; /* kp.sched_priority stays 0 */
			setpriority(PRIO_PROCESS, 0, 19);
		}
		if (sched_setscheduler(0, os_policy, &kp) != 0) {
			int err = errno;
			if (policy == SCHED_IDLE) return 0; /* nice 19 was the request */
			return err ? err : EPERM;
		}
	}
#endif /* !HONTOH_RTOS */
	return 0;
}
int tron_pthread_getschedparam(pthread_t thread, int *policy, struct sched_param *param) {
	if (thread == self_handle()) {
		int pol = sched_getscheduler(0);
		if (pol >= 0) {
			if (policy) *policy = pol;
			if (param) (void)sched_getparam(0, param);
			return 0;
		}
	}
	if (policy) *policy = SCHED_OTHER;
	if (param) param->sched_priority = 0;
	return 0;
}
int tron_pthread_setname_np(pthread_t thread, const char *name) {
	(void)thread; (void)name;
	return 0;
}
int tron_pthread_set_name_np(pthread_t thread, const char *name) {
	(void)thread; (void)name;
	return 0;
}
int tron_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void)) {
	(void)prepare; (void)parent; (void)child;
	return 0;
}
int tron_pthread_cancel(pthread_t thread) {
	(void)thread;
	return 0;
}
int tron_pthread_kill(pthread_t thread, int sig) {
	(void)thread;
	return sig == 0 ? 0 : ENOSYS;
}

/* ------------------------------------------------------------------ */
/* Time helpers                                                        */
/* ------------------------------------------------------------------ */
int tron_sleep_us(unsigned int us) {
	if (!tron_kernel_ready()) {
		usleep(us);
		return 0;
	}
	/* Sub-millisecond calls keep high-resolution BSP timing; longer sleeps
	 * use the µITRON delay service and are therefore kernel-managed. */
	if (us < 2000) {
		struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)us * 1000L};
		nanosleep(&ts, NULL);
		return 0;
	}
	tk_sleep_us(us);
	return 0;
}

unsigned int tron_sleep_s(unsigned int s) {
	if (s == 0) return 0;
	if (!tron_kernel_ready()) { sleep(s); return 0; }
	while (s > 3600u) {
		tk_dly_tsk(3600 * 1000);
		s -= 3600u;
	}
	tk_dly_tsk((RELTIM)(s * 1000u));
	return 0;
}

/* ------------------------------------------------------------------ */
/* POSIX semaphores on µITRON semaphores                               */
/* ------------------------------------------------------------------ */
int tron_sem_init(sem_t *sem, int pshared, unsigned int value) {
	(void)pshared;
	if (!sem) return EINVAL;
	ensure_kernel();
	T_CSEM csem = {.sematr = 0, .isemcnt = value, .maxsem = 0x7fffffffU};
	int id = tk_cre_sem(&csem);
	if (id < 0) return ENOMEM;
	sem->_state = 2;
	sem->_semid = id;
	sem->_value = value;
	return 0;
}
int tron_sem_destroy(sem_t *sem) {
	if (!sem || sem->_state != 2) return EINVAL;
	tk_del_sem(sem->_semid);
	sem->_state = 0;
	return 0;
}
int tron_sem_wait(sem_t *sem) {
	if (!sem || sem->_state != 2) return EINVAL;
	ER er = tk_wai_sem(sem->_semid, 1, TMO_FEVR);
	return er == E_OK ? 0 : EINVAL;
}
int tron_sem_trywait(sem_t *sem) {
	if (!sem || sem->_state != 2) return EINVAL;
	ER er = tk_wai_sem(sem->_semid, 1, TMO_POL);
	if (er == E_OK) return 0;
	return er == E_TMOUT ? EAGAIN : EINVAL;
}
int tron_sem_timedwait(sem_t *sem, const struct timespec *abstime) {
	if (!sem || sem->_state != 2 || !abstime) return EINVAL;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	long long ms = (long long)(abstime->tv_sec - now.tv_sec) * 1000LL +
				   (long long)(abstime->tv_nsec - now.tv_nsec + 999999) / 1000000LL;
	if (ms <= 0) return ETIMEDOUT;
	if (ms > INT_MAX) ms = INT_MAX;
	ER er = tk_wai_sem(sem->_semid, 1, (TMO)ms);
	if (er == E_OK) return 0;
	return er == E_TMOUT ? ETIMEDOUT : EINVAL;
}
int tron_sem_post(sem_t *sem) {
	if (!sem || sem->_state != 2) return EINVAL;
	ER er = tk_sig_sem(sem->_semid, 1);
	return er == E_OK ? 0 : EOVERFLOW;
}
int tron_sem_getvalue(sem_t *sem, int *sval) {
	if (!sem || sem->_state != 2 || !sval) return EINVAL;
	T_RSEM r;
	if (tk_ref_sem(sem->_semid, &r) != E_OK) return EINVAL;
	*sval = (int)r.semcnt;
	return 0;
}
