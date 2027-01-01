/*
 * Hontoh RTOS player glue - signal API.
 *
 * There are no asynchronous signals on bare metal: nothing can interrupt a
 * task out of nowhere.  What the player needs (and what this file
 * provides) is the synchronous half of the POSIX surface:
 *
 *   - sigaction()/signal(): a per-task-independent handler table (the RTOS
 *     runs one player, so one table serves all tasks).  Handlers installed
 *     with SA_SIGINFO receive a synthesized siginfo_t (SI_USER, the
 *     player's own pid, si_addr 0 - which matches the stock kernel, whose
 *     si_addr was 0 too).
 *   - raise()/kill(): delivery to the calling task (kill() to any other
 *     pid answers ESRCH - there are no other processes).  Delivery runs
 *     the handler on the caller's stack, synchronously.
 *   - Default actions for the fatal signals (SIGSEGV, SIGBUS, SIGILL,
 *     SIGFPE, SIGABRT, SIGTERM, SIGINT, SIGQUIT, SIGHUP, SIGPIPE...) end
 *     the calling task with a console note, which is what the player's
 *     crash handler asks for with its signal(sig, SIG_DFL); raise(sig)
 *     tail.  SIGKILL cannot be caught and always terminates.
 *   - pause(): blocks the task forever - the player's crash path parks
 *     itself exactly this way ("staying alive so the device does not
 *     reboot").
 *   - sigaltstack(): recorded per call, reported as "no stack" on query;
 *     no alternate stack is ever used (handlers run synchronously on the
 *     caller's stack).
 *   - sigprocmask()/sigemptyset() companions: sigemptyset() lives in
 *     glue_misc.c; here are sigaddset/sigdelset/sigfillset/sigismember and
 *     sigprocmask (masks are stored and ignored - with no asynchronous
 *     delivery there is nothing to mask).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <signal.h>

#include "tron/tron.h"
#include "hontoh/platform.h"

#define NSIG_MAX 64

/* glibc's struct sigaction layout, stored verbatim. */
struct sig_entry {
	uint8_t used;
	uint8_t sa_flags_hi;		/* unused, keeps the struct simple    */
	struct sigaction sa;
};

static struct sig_entry g_handlers[NSIG_MAX];
static sigset_t g_blocked;		/* recorded, not enforced */

static int sig_index(int sig)
{
	if (sig <= 0 || sig >= NSIG_MAX) {
		errno = EINVAL;
		return -1;
	}
	return sig;
}

/* 1 when the signal's default action ends the task. */
static int sig_default_fatal(int sig)
{
	switch (sig) {
	case SIGSEGV:
	case SIGBUS:
	case SIGILL:
	case SIGFPE:
	case SIGABRT:
	case SIGTERM:
	case SIGINT:
	case SIGQUIT:
	case SIGHUP:
	case SIGPIPE:
	case SIGALRM:
	case SIGUSR1:
	case SIGUSR2:
	case SIGXCPU:
	case SIGXFSZ:
	case SIGVTALRM:
	case SIGPROF:
	case SIGIO:			/* == SIGPOLL */
	case SIGSYS:
	case SIGTRAP:
		return 1;
	case SIGKILL:
		return 2;		/* cannot be caught, cannot return */
	default:
		return 0;		/* ignored by default (SIGCHLD etc.) */
	}
}

static const char *sig_name(int sig)
{
	switch (sig) {
	case SIGSEGV:	return "SIGSEGV";
	case SIGBUS:	return "SIGBUS";
	case SIGILL:	return "SIGILL";
	case SIGFPE:	return "SIGFPE";
	case SIGABRT:	return "SIGABRT";
	case SIGTERM:	return "SIGTERM";
	case SIGINT:	return "SIGINT";
	case SIGQUIT:	return "SIGQUIT";
	case SIGHUP:	return "SIGHUP";
	case SIGKILL:	return "SIGKILL";
	case SIGPIPE:	return "SIGPIPE";
	default:	return "signal";
	}
}

/* Run the default action: a console note, then the task ends. */
static void signal_default_run(int sig)
{
	char msg[64];

	snprintf(msg, sizeof(msg), "\ndev: %s: default action: task %d ends\n",
		 sig_name(sig), (int)tk_get_tid());
	x1600_uart_puts(msg);
	tk_ext_tsk();
	for (;;)
		__asm__ volatile ("wait");
}

static void signal_deliver(int sig)
{
	struct sig_entry *e = &g_handlers[sig];
	siginfo_t info;

	if (e->used) {
		if (e->sa.sa_flags & SA_SIGINFO) {
			sighandler_t h = (sighandler_t)e->sa.sa_sigaction;

			if (h == SIG_DFL) {
				signal_default_run(sig);
				return;
			}
			if (h == SIG_IGN)
				return;
			memset(&info, 0, sizeof(info));
			info.si_signo = sig;
			info.si_code = SI_USER;
			info.si_pid = 1;	/* this player is pid 1 here */
			info.si_uid = 0;
			info.si_addr = NULL;
			e->sa.sa_sigaction(sig, &info, NULL);
		} else {
			if (e->sa.sa_handler == SIG_DFL) {
				signal_default_run(sig);
				return;
			}
			if (e->sa.sa_handler == SIG_IGN)
				return;
			e->sa.sa_handler(sig);
		}
		/* A handler that returns from a normally-fatal signal is
		 * accepted (the player's handlers exit or park themselves);
		 * SIGKILL (flag 2) still terminates. */
		if (sig_default_fatal(sig) == 2)
			signal_default_run(sig);
		return;
	}
	if (sig_default_fatal(sig))
		signal_default_run(sig);
	/* default-ignored signals vanish */
}

/* ---- install / query ---------------------------------------------------------- */

int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact)
{
	struct sig_entry *e;
	int i = sig_index(signum);

	if (i < 0)
		return -1;
	if (signum == SIGKILL || signum == SIGSTOP) {
		errno = EINVAL;
		return -1;
	}
	e = &g_handlers[i];
	if (oldact) {
		if (e->used)
			*oldact = e->sa;
		else
			memset(oldact, 0, sizeof(*oldact));
	}
	if (act) {
		e->sa = *act;
		e->used = 1;
	}
	return 0;
}

sighandler_t signal(int signum, sighandler_t handler)
{
	struct sigaction act, old;
	sighandler_t prev;

	memset(&act, 0, sizeof(act));
	act.sa_handler = handler;
	act.sa_flags = SA_RESTART;	/* BSD semantics, like glibc's */
	if (sigaction(signum, &act, &old) != 0)
		return SIG_ERR;
	if (old.sa_flags & SA_SIGINFO)
		prev = SIG_DFL;		/* cannot reconstruct the union */
	else
		prev = old.sa_handler;
	if (prev == SIG_ERR)
		prev = SIG_DFL;
	return prev;
}

/* ---- delivery ------------------------------------------------------------------ */

int raise(int sig)
{
	int i = sig_index(sig);

	if (i < 0)
		return -1;
	signal_deliver(sig);
	return 0;
}

int kill(pid_t pid, int sig)
{
	if (pid == 0 || pid == -1 || pid == 1)
		return raise(sig);
	errno = ESRCH;		/* no other process exists to signal */
	return -1;
}

int pause(void)
{
	/* Blocks until a signal handler runs - and nothing asynchronous
	 * ever runs here, so this parks the calling task, which is exactly
	 * what the crash path wants. */
	for (;;)
		tk_sleep_us(1000000);
	return -1;		/* unreachable */
}

/* ---- masks / alternate stacks ---------------------------------------------------- */

int sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
	size_t w, n = sizeof(sigset_t) / sizeof(unsigned long);

	if (oldset)
		memcpy(oldset, &g_blocked, sizeof(g_blocked));
	if (set) {
		switch (how) {
		case SIG_BLOCK:
			for (w = 0; w < n; w++)
				g_blocked.__val[w] |= set->__val[w];
			break;
		case SIG_UNBLOCK:
			for (w = 0; w < n; w++)
				g_blocked.__val[w] &= ~set->__val[w];
			break;
		case SIG_SETMASK:
			memcpy(&g_blocked, set, sizeof(g_blocked));
			break;
		default:
			errno = EINVAL;
			return -1;
		}
	}
	return 0;
}

int sigaddset(sigset_t *set, int signum)
{
	if (sig_index(signum) < 0 || signum > (int)(8 * sizeof(sigset_t))) {
		errno = EINVAL;
		return -1;
	}
	set->__val[(signum - 1) / (8 * sizeof(unsigned long))] |=
		1UL << ((signum - 1) % (8 * sizeof(unsigned long)));
	return 0;
}

int sigdelset(sigset_t *set, int signum)
{
	if (sig_index(signum) < 0 || signum > (int)(8 * sizeof(sigset_t))) {
		errno = EINVAL;
		return -1;
	}
	set->__val[(signum - 1) / (8 * sizeof(unsigned long))] &=
		~(1UL << ((signum - 1) % (8 * sizeof(unsigned long))));
	return 0;
}

int sigfillset(sigset_t *set)
{
	memset(set, 0xff, sizeof(*set));
	return 0;
}

int sigismember(const sigset_t *set, int signum)
{
	if (sig_index(signum) < 0 || signum > (int)(8 * sizeof(sigset_t))) {
		errno = EINVAL;
		return -1;
	}
	return (int)((set->__val[(signum - 1) / (8 * sizeof(unsigned long))] >>
		      ((signum - 1) % (8 * sizeof(unsigned long)))) & 1UL);
}

int sigaltstack(const stack_t *ss, stack_t *old_ss)
{
	if (old_ss) {
		/* Handlers run on the caller's stack: report "no alternate
		 * stack installed", which is what thread_signal_stack()
		 * checks for before installing its own. */
		memset(old_ss, 0, sizeof(*old_ss));
		old_ss->ss_flags = SS_DISABLE;
	}
	if (ss && ss->ss_flags & ~SS_DISABLE) {
		errno = EINVAL;
		return -1;
	}
	return 0;		/* recorded, never used (no async delivery) */
}
