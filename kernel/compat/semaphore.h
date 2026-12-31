/* Hontoh µITRON compatibility layer: POSIX semaphores on µITRON semaphores. */
#ifndef TRON_COMPAT_SEMAPHORE_H
#define TRON_COMPAT_SEMAPHORE_H
#include <time.h>

typedef struct tron_sem_compat {
	volatile int _state;
	int _semid;
	unsigned int _value;
} sem_t;

#ifdef __cplusplus
extern "C" {
#endif
int tron_sem_init(sem_t *sem, int pshared, unsigned int value);
int tron_sem_destroy(sem_t *sem);
int tron_sem_wait(sem_t *sem);
int tron_sem_trywait(sem_t *sem);
int tron_sem_timedwait(sem_t *sem, const struct timespec *abstime);
int tron_sem_post(sem_t *sem);
int tron_sem_getvalue(sem_t *sem, int *sval);
#ifdef __cplusplus
}
#endif


#ifndef TRON_SEM_IMPL
#define sem_destroy tron_sem_destroy
#define sem_getvalue tron_sem_getvalue
#define sem_init tron_sem_init
#define sem_post tron_sem_post
#define sem_timedwait tron_sem_timedwait
#define sem_trywait tron_sem_trywait
#define sem_wait tron_sem_wait
#endif

#endif
