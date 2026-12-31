/* Host self-test for the Hontoh pthread/semaphore compatibility runtime. */
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <stdatomic.h>
#include <unistd.h>
#include "tron/tron.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static int g_counter;
static int g_ready;
static atomic_int g_once_count;

static void once_fn(void) { atomic_fetch_add(&g_once_count, 1); }

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void *worker(void *arg) {
	int id = (int)(intptr_t)arg;
	pthread_once(&g_once, once_fn);
	for (int i = 0; i < 500; i++) {
		pthread_mutex_lock(&g_lock);
		g_counter++;
		pthread_mutex_unlock(&g_lock);
	}
	return (void *)(intptr_t)(id + 100);
}

static void *waiter(void *arg) {
	(void)arg;
	pthread_mutex_lock(&g_lock);
	while (!g_ready) pthread_cond_wait(&g_cond, &g_lock);
	pthread_mutex_unlock(&g_lock);
	return (void *)42;
}

static void *timed_waiter(void *arg) {
	(void)arg;
	pthread_mutex_lock(&g_lock);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50000000L;
	if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
	int rc = pthread_cond_timedwait(&g_cond, &g_lock, &ts);
	pthread_mutex_unlock(&g_lock);
	return (void *)(intptr_t)rc;
}

static pthread_mutex_t g_rec = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static sem_t g_sem;
static void *sem_user(void *arg) {
	(void)arg;
	CHECK(sem_wait(&g_sem) == 0);
	return (void *)7;
}

static pthread_key_t g_key;
static void tls_dtor(void *p) { free(p); }
static void *tls_user(void *arg) {
	(void)arg;
	CHECK(pthread_key_create(&g_key, tls_dtor) == 0);
	/* Only first thread creates; key is shared; set specific on each. */
	pthread_setspecific(g_key, malloc(8));
	CHECK(pthread_getspecific(g_key) != NULL);
	return (void *)9;
}

static void *storm_worker(void *arg) {
	atomic_int *count = (atomic_int *)arg;
	atomic_fetch_add(count, 1);
	return NULL;
}

static void *big_stack_worker(void *arg) {
	(void)arg;
	volatile unsigned char buf[120 * 1024];
	for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (unsigned char)(i * 31u);
	unsigned sum = 0;
	for (size_t i = 0; i < sizeof(buf); i += 97) sum += buf[i];
	return (void *)(intptr_t)(sum ? 42 : 0);
}

int main(void) {
	CHECK(tron_kernel_init() == E_OK);
	CHECK(tk_get_tid() == 1);
	CHECK(pthread_self() != NULL);
	CHECK(pthread_equal(pthread_self(), pthread_self()));

	/* recursive mutex */
	CHECK(pthread_mutex_lock(&g_rec) == 0);
	CHECK(pthread_mutex_lock(&g_rec) == 0);
	CHECK(pthread_mutex_unlock(&g_rec) == 0);
	CHECK(pthread_mutex_unlock(&g_rec) == 0);

	/* workers + join + once */
	pthread_t th[4];
	for (int i = 0; i < 4; i++) CHECK(pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i) == 0);
	for (int i = 0; i < 4; i++) {
		void *rv = NULL;
		CHECK(pthread_join(th[i], &rv) == 0);
		CHECK(rv == (void *)(intptr_t)(i + 100));
	}
	CHECK(g_counter == 2000);
	CHECK(atomic_load(&g_once_count) == 1);

	/* cond signal */
	pthread_t w;
	CHECK(pthread_create(&w, NULL, waiter, NULL) == 0);
	usleep(30000);
	pthread_mutex_lock(&g_lock);
	g_ready = 1;
	pthread_cond_signal(&g_cond);
	pthread_mutex_unlock(&g_lock);
	void *rv = NULL;
	CHECK(pthread_join(w, &rv) == 0 && rv == (void *)42);

	/* cond timedwait timeout */
	g_ready = 1;
	CHECK(pthread_create(&w, NULL, timed_waiter, NULL) == 0);
	CHECK(pthread_join(w, &rv) == 0 && (int)(intptr_t)rv == ETIMEDOUT);

	/* cond timedwait with monotonic clock attr + broadcast */
	pthread_condattr_t ca;
	CHECK(pthread_condattr_init(&ca) == 0);
	CHECK(pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) == 0);
	pthread_cond_t mc;
	CHECK(pthread_cond_init(&mc, &ca) == 0);
	pthread_condattr_destroy(&ca);
	CHECK(pthread_mutex_lock(&g_lock) == 0);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += 1;
	CHECK(pthread_cond_timedwait(&mc, &g_lock, &ts) == ETIMEDOUT);
	CHECK(pthread_mutex_unlock(&g_lock) == 0);
	CHECK(pthread_cond_destroy(&mc) == 0);

	/* semaphore */
	CHECK(sem_init(&g_sem, 0, 0) == 0);
	CHECK(pthread_create(&w, NULL, sem_user, NULL) == 0);
	usleep(20000);
	CHECK(sem_post(&g_sem) == 0);
	CHECK(pthread_join(w, &rv) == 0 && rv == (void *)7);
	CHECK(sem_destroy(&g_sem) == 0);

	/* TLS */
	CHECK(pthread_create(&w, NULL, tls_user, NULL) == 0);
	CHECK(pthread_join(w, &rv) == 0 && rv == (void *)9);
	CHECK(pthread_key_delete(g_key) == 0);

	/* time helper */
	SYSTIM t0 = 0, t1 = 0;
	CHECK(tk_get_tim(&t0) == E_OK);
	CHECK(tron_sleep_us(5000) == 0);
	CHECK(tk_get_tim(&t1) == E_OK);
	CHECK(t1 - t0 >= 3);

	/* Resource-recycling stress: many detached workers over time must not
	 * exhaust task/flag tables, and requested stack sizes must be honoured. */
	static atomic_int storm_count;
	struct storm_arg { int id; };
	for (int i = 0; i < 320; i++) {
		pthread_attr_t da;
		CHECK(pthread_attr_init(&da) == 0);
		CHECK(pthread_attr_setdetachstate(&da, PTHREAD_CREATE_DETACHED) == 0);
		pthread_t dt;
		int rc = pthread_create(&dt, &da, storm_worker, (void *)(intptr_t)&storm_count);
		CHECK(rc == 0);
		pthread_attr_destroy(&da);
		for (int spin = 0; spin < 2000 && atomic_load(&storm_count) < i + 1; spin++)
			tk_dly_tsk(1);
		CHECK(atomic_load(&storm_count) == i + 1);
	}

	/* Concurrent mutex objects beyond the old 96-object ceiling. */
	static pthread_mutex_t many[200];
	for (int i = 0; i < 200; i++) {
		CHECK(pthread_mutex_init(&many[i], NULL) == 0);
		CHECK(pthread_mutex_lock(&many[i]) == 0);
		CHECK(pthread_mutex_unlock(&many[i]) == 0);
	}
	for (int i = 0; i < 200; i++) CHECK(pthread_mutex_destroy(&many[i]) == 0);

	/* A worker needing ~120 KB of stack must not overflow the old 64 KB
	 * kernel default. */
	pthread_t big;
	CHECK(pthread_create(&big, NULL, big_stack_worker, NULL) == 0);
	rv = NULL;
	CHECK(pthread_join(big, &rv) == 0 && (int)(intptr_t)rv == 42);

	printf(failures ? "pthread compat tests: %d FAILURE(S)\n" : "pthread compat tests: all passed\n", failures);
	return failures ? 1 : 0;
}
