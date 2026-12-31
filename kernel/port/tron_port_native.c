/*
 * Hontoh native board support port.
 *
 * Each µITRON task is executed by a POSIX thread on the V1 Linux BSP (or the
 * host simulator).  The port provides the kernel lock, per-task condition
 * variables for blocking service calls, monotonic time and the periodic tick.
 * No application code uses this API directly.
 */
#define _GNU_SOURCE
#include "tron_port.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct tron_port_task {
	void *owner;
	pthread_cond_t cv;
	int woken;
	int prio;
	char name[20];
	pthread_t thread;
	int is_main;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_tick_cv;
static int g_initialized;
static int g_timer_running;
static void (*g_tick_cb)(uint32_t);
static uint32_t g_period_ms = 5;
static __thread void *tls_owner;
static __thread tron_port_task_t *tls_port;
static tron_port_task_t g_main_port;

static uint64_t now_ns(clockid_t clk) {
	struct timespec ts;
	clock_gettime(clk, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void tron_port_init(void) {
	if (g_initialized) return;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_tick_cv, &attr);
	pthread_condattr_destroy(&attr);
	g_initialized = 1;
}

void tron_port_lock(void) { pthread_mutex_lock(&g_lock); }
void tron_port_unlock(void) { pthread_mutex_unlock(&g_lock); }

uint64_t tron_port_now_us(void) { return now_ns(CLOCK_MONOTONIC) / 1000ULL; }
uint64_t tron_port_now_ms(void) { return now_ns(CLOCK_MONOTONIC) / 1000000ULL; }

tron_port_task_t *tron_port_attach_main(void *self) {
	tron_port_init();
	memset(&g_main_port, 0, sizeof(g_main_port));
	g_main_port.owner = self;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_main_port.cv, &attr);
	pthread_condattr_destroy(&attr);
	g_main_port.prio = 10;
	g_main_port.is_main = 1;
	strcpy(g_main_port.name, "main");
	tls_owner = self;
	tls_port = &g_main_port;
	return &g_main_port;
}

void *tron_port_self(void) { return tls_owner; }

static void *port_thread_start(void *arg) {
	(void)arg;
	return NULL;
}

struct spawn_arg {
	tron_port_task_t *pt;
	void (*trampoline)(void *);
	void *arg;
	void *owner;
};

static void spawn_cleanup(void *p) {
	struct spawn_arg *sa = (struct spawn_arg *)p;
	free(sa->pt);
	free(sa);
}

static void *port_thread_main(void *p) {
	struct spawn_arg *sa = (struct spawn_arg *)p;
	tron_port_task_t *pt = sa->pt;
	tls_owner = sa->owner;
	tls_port = pt;
	pthread_cleanup_push(spawn_cleanup, sa);
	sa->trampoline(sa->arg);
	pthread_cleanup_pop(1);
	return NULL;
}

tron_port_task_t *tron_port_spawn(void *owner, void (*trampoline)(void *), void *arg, size_t stack_size) {
	tron_port_init();
	struct spawn_arg *sa = calloc(1, sizeof(*sa));
	tron_port_task_t *pt = calloc(1, sizeof(*pt));
	if (!sa || !pt) { free(sa); free(pt); return NULL; }
	pt->owner = owner;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&pt->cv, &attr);
	pthread_condattr_destroy(&attr);
	sa->pt = pt;
	sa->trampoline = trampoline;
	sa->arg = arg;
	sa->owner = owner;
	pt->prio = 10;

	pthread_attr_t pa;
	pthread_attr_init(&pa);
	pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
	if (stack_size < 128 * 1024) stack_size = 128 * 1024;
	pthread_attr_setstacksize(&pa, stack_size);
	int rc = pthread_create(&pt->thread, &pa, port_thread_main, sa);
	pthread_attr_destroy(&pa);
	if (rc != 0) {
		free(pt); free(sa);
		return NULL;
	}
	return pt;
}

void tron_port_task_name(tron_port_task_t *t, const char *name) {
	if (!t || !name) return;
	strncpy(t->name, name, sizeof(t->name) - 1);
	t->name[sizeof(t->name) - 1] = '\0';
#ifndef __mips__
	{
		char shortname[16];
		strncpy(shortname, name, sizeof(shortname) - 1);
		shortname[sizeof(shortname) - 1] = '\0';
		pthread_setname_np(t->thread, shortname);
	}
#endif
}

int tron_port_set_prio(tron_port_task_t *t, int prio) {
	if (!t) return -1;
	t->prio = prio;
	return 0;
}

int tron_port_block(tron_port_task_t *t, uint64_t deadline_us) {
	if (!t) return 1;
	t->woken = 0;
	if (deadline_us == 0) {
		while (!t->woken)
			pthread_cond_wait(&t->cv, &g_lock);
		t->woken = 0;
		return 0;
	}
	struct timespec ts;
	ts.tv_sec = (time_t)(deadline_us / 1000000ULL);
	ts.tv_nsec = (long)((deadline_us % 1000000ULL) * 1000ULL);
	for (;;) {
		if (t->woken) { t->woken = 0; return 0; }
		int rc = pthread_cond_timedwait(&t->cv, &g_lock, &ts);
		if (t->woken) { t->woken = 0; return 0; }
		if (rc == ETIMEDOUT) return 1;
		if (rc != 0 && rc != EINTR) return 1;
	}
}

void tron_port_wake(tron_port_task_t *t) {
	if (!t) return;
	t->woken = 1;
	pthread_cond_signal(&t->cv);
}

void tron_port_task_exit(void) {
	pthread_exit(NULL);
	__builtin_unreachable();
}

void tron_port_yield(void) {
	sched_yield();
}

static void *timer_thread(void *arg) {
	(void)arg;
	struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)g_period_ms * 1000000L};
	for (;;) {
		nanosleep(&ts, NULL);
		if (g_tick_cb) g_tick_cb(g_period_ms);
	}
	return NULL;
}

int tron_port_timer_start(void (*tick)(uint32_t elapsed_ms), uint32_t period_ms) {
	if (!tick) return -1;
	if (period_ms == 0) period_ms = 1;
	tron_port_lock();
	if (g_timer_running) { tron_port_unlock(); return 0; }
	g_tick_cb = tick;
	g_period_ms = period_ms;
	g_timer_running = 1;
	tron_port_unlock();
	pthread_t th;
	pthread_attr_t pa;
	pthread_attr_init(&pa);
	pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
	int rc = pthread_create(&th, &pa, timer_thread, NULL);
	pthread_attr_destroy(&pa);
	(void)port_thread_start;
	return rc;
}
