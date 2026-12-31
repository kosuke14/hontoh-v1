/*
 * Hontoh board support port contract.
 *
 * The portable kernel in src/tron_kernel.c calls only the functions below.
 * A port supplies execution contexts, a mutex/condition wait primitive and
 * the periodic tick.  Two ports exist:
 *   port/tron_port_native.c   POSIX thread backed (V1 Linux BSP + host)
 */
#ifndef TRON_PORT_H
#define TRON_PORT_H

#include <stddef.h>
#include <stdint.h>

struct tron_task;
typedef struct tron_port_task tron_port_task_t;

void     tron_port_init(void);
void     tron_port_lock(void);
void     tron_port_unlock(void);
uint64_t tron_port_now_us(void);
uint64_t tron_port_now_ms(void);

/* Starts the periodic tick.  Calls `tick(elapsed_ms)` outside the kernel lock. */
int      tron_port_timer_start(void (*tick)(uint32_t elapsed_ms), uint32_t period_ms);

/* Current execution context. */
tron_port_task_t *tron_port_attach_main(void *self);
void    *tron_port_self(void);

/* Execution contexts for tasks.  `trampoline` receives `arg` verbatim. */
tron_port_task_t *tron_port_spawn(void *owner, void (*trampoline)(void *), void *arg, size_t stack_size);
void     tron_port_task_name(tron_port_task_t *t, const char *name);
int      tron_port_set_prio(tron_port_task_t *t, int prio);

/* Blocks the calling task until woken or until absolute monotonic deadline
 * (in microseconds; 0 means forever).  Called with the kernel lock held and
 * returns with it held.  0 = woken, 1 = timeout. */
int      tron_port_block(tron_port_task_t *t, uint64_t deadline_us);
void     tron_port_wake(tron_port_task_t *t);
void     tron_port_task_exit(void) __attribute__((noreturn));
void     tron_port_yield(void);

#endif /* TRON_PORT_H */
