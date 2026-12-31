/*
 * Hontoh µITRON compatibility layer: POSIX thread API mapped onto
 * µITRON tasks, mutexes, semaphores and event flags.
 *
 * This header shadows <pthread.h> for the player build (-Ikernel/compat).
 * Every translation unit that used pthreads now calls the Hontoh runtime.
 */
#ifndef TRON_COMPAT_PTHREAD_H
#define TRON_COMPAT_PTHREAD_H


#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <sched.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1

#define PTHREAD_MUTEX_NORMAL     0
#define PTHREAD_MUTEX_RECURSIVE  1
#define PTHREAD_MUTEX_ERRORCHECK 2
#define PTHREAD_MUTEX_DEFAULT    PTHREAD_MUTEX_NORMAL
#define PTHREAD_MUTEX_RECURSIVE_NP PTHREAD_MUTEX_RECURSIVE

#define PTHREAD_PRIO_NONE    0
#define PTHREAD_PRIO_INHERIT 1
#define PTHREAD_PRIO_PROTECT 2

#ifndef TRON_PTHREAD_T_DEFINED
#define TRON_PTHREAD_T_DEFINED 1
struct tron_pthread;
typedef struct tron_pthread *pthread_t;
#endif

/* glibc 2.22 forward-declares `union pthread_attr_t` in sigevent_t.h, so our
 * attribute type keeps that tag.  Fields live under `.a` and are only touched
 * by the compatibility runtime. */
#ifndef __have_pthread_attr_t
#define __have_pthread_attr_t 1
typedef union pthread_attr_t pthread_attr_t;
#endif
union pthread_attr_t {
	struct {
		int detachstate;
		size_t stacksize;
		void *stackaddr;
	} a;
	char __size[64];
};

typedef struct tron_pthread_mutex {
	volatile int _state; /* 0 uninitialised, 1 initialising, 2 ready */
	int _type;
	int _protocol;
	int _owner;          /* kernel task id of the owner */
	int _recursion;
	int _mtxid;          /* µITRON mutex object id */
	int _pad[8];
} pthread_mutex_t;

typedef struct tron_pthread_mutexattr {
	int type;
	int protocol;
	int pshared;
} pthread_mutexattr_t;

typedef struct tron_pthread_cond {
	volatile int _state;
	int _clock;          /* CLOCK_REALTIME or CLOCK_MONOTONIC */
	int _reserved;
	void *_impl;
} pthread_cond_t;

typedef struct tron_pthread_condattr {
	int clock;
	int pshared;
} pthread_condattr_t;

typedef volatile int pthread_once_t;
typedef unsigned int pthread_key_t;

#define PTHREAD_ONCE_INIT 0
#define PTHREAD_MUTEX_INITIALIZER {0}
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP {0, PTHREAD_MUTEX_RECURSIVE, 0, 0, 0, 0, {0}}
#define PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP {0, PTHREAD_MUTEX_ERRORCHECK, 0, 0, 0, 0, {0}}
#define PTHREAD_COND_INITIALIZER {0}
#define PTHREAD_NORET __attribute__((noreturn))

#define TRON_THREAD_STACK_DEFAULT (256u * 1024u)
#define TRON_THREAD_STACK_MIN     (128u * 1024u)

/* Threads */
int  tron_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
					void *(*start_routine)(void *), void *arg);
int  tron_pthread_join(pthread_t thread, void **retval);
int  tron_pthread_detach(pthread_t thread);
void tron_pthread_exit(void *retval) PTHREAD_NORET;
pthread_t tron_pthread_self(void);
int  tron_pthread_equal(pthread_t t1, pthread_t t2);

/* Attributes */
int  tron_pthread_attr_init(pthread_attr_t *attr);
int  tron_pthread_attr_destroy(pthread_attr_t *attr);
int  tron_pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate);
int  tron_pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate);
int  tron_pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize);
int  tron_pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize);
int  tron_pthread_attr_setstack(pthread_attr_t *attr, void *stackaddr, size_t stacksize);
int  tron_pthread_attr_getstack(const pthread_attr_t *attr, void **stackaddr, size_t *stacksize);
int  tron_pthread_getattr_np(pthread_t thread, pthread_attr_t *attr);

/* Mutexes */
int  tron_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr);
int  tron_pthread_mutex_destroy(pthread_mutex_t *mutex);
int  tron_pthread_mutex_lock(pthread_mutex_t *mutex);
int  tron_pthread_mutex_trylock(pthread_mutex_t *mutex);
int  tron_pthread_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *abstime);
int  tron_pthread_mutex_unlock(pthread_mutex_t *mutex);
int  tron_pthread_mutexattr_init(pthread_mutexattr_t *attr);
int  tron_pthread_mutexattr_destroy(pthread_mutexattr_t *attr);
int  tron_pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type);
int  tron_pthread_mutexattr_gettype(const pthread_mutexattr_t *attr, int *type);
int  tron_pthread_mutexattr_setprotocol(pthread_mutexattr_t *attr, int protocol);
int  tron_pthread_mutexattr_setpshared(pthread_mutexattr_t *attr, int pshared);

/* Condition variables */
int  tron_pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr);
int  tron_pthread_cond_destroy(pthread_cond_t *cond);
int  tron_pthread_cond_signal(pthread_cond_t *cond);
int  tron_pthread_cond_broadcast(pthread_cond_t *cond);
int  tron_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
int  tron_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
							const struct timespec *abstime);
int  tron_pthread_condattr_init(pthread_condattr_t *attr);
int  tron_pthread_condattr_destroy(pthread_condattr_t *attr);
int  tron_pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock_id);
int  tron_pthread_condattr_getclock(const pthread_condattr_t *attr, clockid_t *clock_id);

/* Once */
int  tron_pthread_once(pthread_once_t *once_control, void (*init_routine)(void));

/* Thread-local storage */
int  tron_pthread_key_create(pthread_key_t *key, void (*destructor)(void *));
int  tron_pthread_key_delete(pthread_key_t key);
int  tron_pthread_setspecific(pthread_key_t key, const void *value);
void *tron_pthread_getspecific(pthread_key_t key);

/* Scheduling / naming / misc (kernel task priority is authoritative) */
int  tron_pthread_setschedparam(pthread_t thread, int policy, const struct sched_param *param);
int  tron_pthread_getschedparam(pthread_t thread, int *policy, struct sched_param *param);
int  tron_pthread_setname_np(pthread_t thread, const char *name);
int  tron_pthread_set_name_np(pthread_t thread, const char *name);
int  tron_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void));
int  tron_pthread_kill(pthread_t thread, int sig);
int  tron_pthread_cancel(pthread_t thread);

/* Hontoh time helpers replacing libc sleep()/usleep() in player sources */
int  tron_sleep_us(unsigned int us);
unsigned int tron_sleep_s(unsigned int s);

#ifdef __cplusplus
}
#endif


/* Map application calls to the Hontoh µITRON runtime. */
#ifndef TRON_PTHREAD_IMPL
#define pthread_atfork tron_pthread_atfork
#define pthread_attr_destroy tron_pthread_attr_destroy
#define pthread_attr_getdetachstate tron_pthread_attr_getdetachstate
#define pthread_attr_getstack tron_pthread_attr_getstack
#define pthread_attr_getstacksize tron_pthread_attr_getstacksize
#define pthread_attr_init tron_pthread_attr_init
#define pthread_attr_setdetachstate tron_pthread_attr_setdetachstate
#define pthread_attr_setstack tron_pthread_attr_setstack
#define pthread_attr_setstacksize tron_pthread_attr_setstacksize
#define pthread_cond_broadcast tron_pthread_cond_broadcast
#define pthread_cond_destroy tron_pthread_cond_destroy
#define pthread_cond_init tron_pthread_cond_init
#define pthread_cond_signal tron_pthread_cond_signal
#define pthread_cond_timedwait tron_pthread_cond_timedwait
#define pthread_cond_wait tron_pthread_cond_wait
#define pthread_condattr_destroy tron_pthread_condattr_destroy
#define pthread_condattr_getclock tron_pthread_condattr_getclock
#define pthread_condattr_init tron_pthread_condattr_init
#define pthread_condattr_setclock tron_pthread_condattr_setclock
#define pthread_create tron_pthread_create
#define pthread_detach tron_pthread_detach
#define pthread_equal tron_pthread_equal
#define pthread_exit tron_pthread_exit
#define pthread_getattr_np tron_pthread_getattr_np
#define pthread_getschedparam tron_pthread_getschedparam
#define pthread_getspecific tron_pthread_getspecific
#define pthread_join tron_pthread_join
#define pthread_key_create tron_pthread_key_create
#define pthread_key_delete tron_pthread_key_delete
#define pthread_kill tron_pthread_kill
#define pthread_cancel tron_pthread_cancel
#define pthread_mutex_destroy tron_pthread_mutex_destroy
#define pthread_mutex_init tron_pthread_mutex_init
#define pthread_mutex_lock tron_pthread_mutex_lock
#define pthread_mutex_timedlock tron_pthread_mutex_timedlock
#define pthread_mutex_trylock tron_pthread_mutex_trylock
#define pthread_mutex_unlock tron_pthread_mutex_unlock
#define pthread_mutexattr_destroy tron_pthread_mutexattr_destroy
#define pthread_mutexattr_gettype tron_pthread_mutexattr_gettype
#define pthread_mutexattr_init tron_pthread_mutexattr_init
#define pthread_mutexattr_setprotocol tron_pthread_mutexattr_setprotocol
#define pthread_mutexattr_setpshared tron_pthread_mutexattr_setpshared
#define pthread_mutexattr_settype tron_pthread_mutexattr_settype
#define pthread_once tron_pthread_once
#define pthread_self tron_pthread_self
#define pthread_set_name_np tron_pthread_set_name_np
#define pthread_setname_np tron_pthread_setname_np
#define pthread_setschedparam tron_pthread_setschedparam
#define pthread_setspecific tron_pthread_setspecific
#endif

#endif /* TRON_COMPAT_PTHREAD_H */
