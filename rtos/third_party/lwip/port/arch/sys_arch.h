/*
 * lwIP sys_arch types for the Hontoh RTOS.
 *
 * Every primitive is a µITRON kernel object ID (tk_cre_sem/tk_cre_mbx/
 * tk_cre_mtx/tk_cre_tsk).  µITRON IDs are >= 1, so a zeroed (invalid)
 * object is exactly "not created yet" - which is what lwIP's zeroed
 * static/stack variables expect before sys_*_new runs.
 */
#ifndef LWIP_ARCH_SYS_ARCH_H
#define LWIP_ARCH_SYS_ARCH_H

typedef struct { int32_t id; } sys_sem_t;
typedef struct { int32_t id; } sys_mbox_t;
typedef struct { int32_t id; } sys_mutex_t;
typedef int32_t sys_thread_t;		/* µITRON task id */

/* Nesting depth of sys_arch_protect() (tk_dis_dsp/tk_ena_dsp). */
typedef uint32_t sys_prot_t;

#endif /* LWIP_ARCH_SYS_ARCH_H */
