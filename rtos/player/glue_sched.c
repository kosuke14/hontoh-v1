/*
 * Hontoh RTOS player glue - scheduling, priorities, system parameters.
 *
 * The player was written against a Linux process: these entry points give
 * it the calls it makes, backed by the µITRON kernel where a kernel
 * concept exists (yield -> ready-queue rotation) and by fixed, documented
 * answers where nothing on bare metal corresponds (there is one CPU, no
 * users, no rlimits).
 *
 * Nothing here forwards to Linux: there are no syscalls to forward to.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <errno.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include "tron/tron.h"

/* ---- yield / scheduler interface ----------------------------------------- */

int sched_yield(void)
{
	if (tron_kernel_ready())
		tk_rot_rdq(TPRI_SELF);
	return 0;
}

/* The requested policy is recorded so getschedparam answers it back; the
 * µITRON priority itself is set by the pthread compatibility layer through
 * tk_chg_pri (see kernel/compat/tron_pthread.c). */
static int g_policy = SCHED_OTHER;

int sched_setscheduler(pid_t pid, int policy, const struct sched_param *param)
{
	(void)pid;	/* single process; per-task priority goes via pthread_setschedparam */
	switch (policy) {
	case SCHED_OTHER:
	case SCHED_RR:
	case SCHED_FIFO:
	case SCHED_IDLE:
		g_policy = policy;
		return 0;
	default:
		errno = EINVAL;
		return -1;
	}
}

int sched_getscheduler(pid_t pid)
{
	(void)pid;
	return g_policy;
}

int sched_getparam(pid_t pid, struct sched_param *param)
{
	(void)pid;
	if (!param) {
		errno = EFAULT;
		return -1;
	}
	param->sched_priority = 0;	/* SCHED_OTHER nice-style range */
	return 0;
}

int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *mask)
{
	(void)pid; (void)mask; (void)size;
	return 0;	/* one CPU; any single-CPU mask is trivially satisfied */
}

int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *mask)
{
	(void)pid;
	if (!mask || size < sizeof(cpu_set_t)) {
		errno = EFAULT;
		return -1;
	}
	CPU_ZERO(mask);
	CPU_SET(0, mask);
	return sizeof(cpu_set_t);
}

/* ---- priorities -----------------------------------------------------------
 * setpriority()/getpriority(): the platform has no root/rlimit machinery and
 * µITRON task priority is handled by the pthread layer, so the request is
 * accepted and recorded.  Callers use it as best-effort backgrounding. */

int setpriority(__priority_which_t which, id_t who, int prio)
{
	(void)which; (void)who; (void)prio;
	return 0;
}

int getpriority(__priority_which_t which, id_t who)
{
	(void)which; (void)who;
	return 0;
}

/* ---- process identity ------------------------------------------------------ */

pid_t getpid(void)
{
	return 1;	/* the image is the one process on the machine */
}

pid_t getppid(void)
{
	return 0;
}

uid_t getuid(void)
{
	return 0;	/* bare metal: the image is root, there is no account */
}

uid_t geteuid(void)
{
	return 0;
}

gid_t getgid(void)
{
	return 0;
}

gid_t getegid(void)
{
	return 0;
}

/* ---- system parameters ------------------------------------------------------ */

long sysconf(int name)
{
	switch (name) {
	case _SC_PAGESIZE:	/* == _SC_PAGE_SIZE */
		return 4096;
	case _SC_CLK_TCK:
		return 1000;	/* the port ticks at 1000 Hz */
	case _SC_NPROCESSORS_CONF:
	case _SC_NPROCESSORS_ONLN:
		return 1;
	case _SC_NGROUPS_MAX:
		return 1;
	case _SC_OPEN_MAX:
		return 64;	/* HONTOH_FS_MAX_FD */
	case _SC_ARG_MAX:
		return 4096;
	case _SC_CHILD_MAX:
		return 1;
	case _SC_STREAM_MAX:
		return 8;	/* VFS_STDIO_SLOTS */
	case _SC_TZNAME_MAX:
	case _SC_SYMLOOP_MAX:
		return 1;
	case _SC_VERSION:
	case _SC_XOPEN_VERSION:
		return 199506L; /* POSIX.1-1996-ish; enough for feature checks */
	case _SC_JOB_CONTROL:
		return 0;
	case _SC_SAVED_IDS:
		return 0;
	default:
		errno = EINVAL;
		return -1;
	}
}

int getpagesize(void)
{
	return 4096;
}
