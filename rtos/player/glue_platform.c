/*
 * Hontoh RTOS player glue - platform, process and mount surface.
 *
 * The single-task, single-address-space truth of this platform, spelled in
 * POSIX names so the ported player links and degrades cleanly:
 *
 *   - mount()/umount()/umount2(): the FatFs VFS owns the card.  mount() on
 *     one of the card-root aliases runs hontoh_fs_init() (idempotent,
 *     re-probes) and answers success; other targets fail with EINVAL.
 *     umount() tears the card volume down (closing VFS handles and clearing
 *     the mount), so a card can be removed and reinserted; the NAND asset
 *     archive stays mounted.
 *   - sync(): hontoh_fs_sync_all() (every open file f_sync'ed under the
 *     VFS mutex).
 *   - reboot(): flushes, powers the SoC off through the AXP2101 for
 *     RB_POWER_OFF, and otherwise resets through the TCU watchdog.
 *   - fork(), the exec family, system(), popen(), waitpid() and setsid():
 *     there are no processes on bare metal.  They fail honestly
 *     (EAGAIN/ENOSYS/ECHILD) so every caller takes its documented
 *     "daemon absent" path: the Bluetooth, bluealsa and ADB integrations
 *     stay off, and the power menus fall through from system() to
 *     reboot().
 *   - prctl(): PR_SET_NAME/PR_GET_NAME work (the name shows up in
 *     /proc/self/comm); everything else is accepted as a no-op.
 *   - tcgetattr()/tcsetattr(): the console descriptors report a raw
 *     115200 8N1 line; anything else answers ENOTTY, like a regular file
 *     would.  No line discipline is emulated.
 *   - mntent (setmntent/getmntent_r/endmntent) parse /proc/mounts, which
 *     glue_dev.c synthesises with one line for the card.
 *   - klogctl()/settimeofday(): accepted no-ops - there is no kernel log
 *     ring and no writable RTC on this platform.
 *   - The pty family (posix_openpt/grantpt/unlockpt/ptsname_r) fails with
 *     ENOSYS: ADB's shell transport stays off, which is the only caller.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <mntent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/time.h>
#include <sys/klog.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/utsname.h>

#include "tron/tron.h"
#include "hontoh/fs.h"
#include "hontoh/nand.h"
#include "hontoh/platform.h"
#include "hontoh/power.h"
#include "hontoh/watchdog.h"

/* ---- mount family ---------------------------------------------------------- */

/* /proc/self/comm storage shared with glue_dev.c (see PR_SET_NAME). */
extern char g_comm[17];

static int is_card_root(const char *target)
{
	return target != NULL &&
	       (strcmp(target, "/mnt/sd_0") == 0 ||
		strcmp(target, "/sd") == 0 ||
		strcmp(target, "/usr/data/mnt/sd_0") == 0 ||
		strcmp(target, "/data/mnt/sd_0") == 0);
}

int mount(const char *source, const char *target, const char *filesystemtype,
	  unsigned long mountflags, const void *data)
{
	(void)source;
	(void)filesystemtype;
	(void)data;

	if (is_card_root(target)) {
		/* MS_REMOUNT arrives from the shutdown path (remount the card
		 * read-only); there is nothing to change on FatFs, and at
		 * shutdown the answer must be success either way. */
		if (mountflags & MS_REMOUNT)
			return 0;
		if (hontoh_fs_is_mounted() || hontoh_fs_init() == 0)
			return 0;
		return -1;	/* hontoh_fs_init set ENODEV (no card) */
	}
	if (mountflags & MS_REMOUNT) {
		errno = is_card_root(target) ? 0 : EINVAL;
		if (is_card_root(target))
			return 0;
		return -1;
	}
	errno = EINVAL;		/* nothing else is mountable here */
	return -1;
}

int umount(const char *target)
{
	if (is_card_root(target))
		return hontoh_fs_unmount();
	return 0;	/* nothing else is mounted here */
}

int umount2(const char *target, int flags)
{
	(void)flags;
	return umount(target);
}

/* ---- sync / reboot ---------------------------------------------------------- */

void sync(void)
{
	(void)hontoh_fs_sync_all();
}

static void park_after_flush(const char *why)
{
	x1600_uart_puts("\ndev: reboot(");
	x1600_uart_puts(why);
	x1600_uart_puts("): flushing and resetting via TCU watchdog\n");
	(void)hontoh_fs_sync_all();
	x1600_system_reset();
	for (;;)
		__asm__ volatile ("wait");
}

int reboot(int cmd)
{
	if (cmd == RB_POWER_OFF) {
		/* A real power-off: ask the AXP2101 to cut the rails, wait a
		 * short moment for it to happen, and only fall back to the TCU
		 * watchdog reset when the PMIC did not accept the command. */
		x1600_uart_puts("\ndev: power off via AXP2101\n");
		(void)hontoh_fs_sync_all();
		if (hontoh_power_off() == 0) {
			uint64_t t = x1600_ost_now_us();

			while (x1600_ost_now_us() - t < 500000u)
				;
		}
		park_after_flush("RB_POWER_OFF fallback");
		return -1;	/* unreachable */
	}
	park_after_flush(cmd == RB_AUTOBOOT ? "RB_AUTOBOOT" : "other");
	return -1;	/* unreachable */
}

/* ---- process family (bare metal: no processes) ------------------------------ */

pid_t fork(void)
{
	errno = EAGAIN;		/* the documented "no processes" failure */
	return -1;
}

int execl(const char *path, const char *arg0, ...)
{
	(void)path;
	(void)arg0;
	errno = ENOSYS;
	return -1;
}

int execlp(const char *file, const char *arg0, ...)
{
	(void)file;
	(void)arg0;
	errno = ENOSYS;
	return -1;
}

int execv(const char *path, char *const argv[])
{
	(void)path;
	(void)argv;
	errno = ENOSYS;
	return -1;
}

int execvp(const char *file, char *const argv[])
{
	(void)file;
	(void)argv;
	errno = ENOSYS;
	return -1;
}

pid_t waitpid(pid_t pid, int *status, int options)
{
	(void)pid;
	(void)options;
	if (status)
		*status = 0;
	errno = ECHILD;
	return -1;
}

static int last_word_is(const char *command, const char *word)
{
	const char *end, *start;
	size_t wlen = strlen(word);

	if (!command)
		return 0;
	end = command + strlen(command);
	while (end > command && (end[-1] == ' ' || end[-1] == '\t' ||
				 end[-1] == '\n' || end[-1] == '\r'))
		end--;
	start = end;
	while (start > command && start[-1] != ' ' && start[-1] != '\t' &&
	       start[-1] != ';' && start[-1] != '&' && start[-1] != '\n')
		start--;
	return (size_t)(end - start) == wlen && strncmp(start, word, wlen) == 0;
}

/* Write the V1 OTA slot selector on the ota partition (mtd5, 0x4f80000).
 * This is what /usr/bin/bootmode.sh does with nandwrite; the stock Recovery
 * OS on the other slot reads the SD update file after the reboot. */
static int v1_set_ota_marker(const char *marker)
{
	static const uint32_t ota_base = 0x04F80000u;
	char page16[256];
	char check[16];
	size_t mlen;

	if (x1600_nand_init() != 0 || !x1600_nand_ready())
		return -1;
	if (x1600_nand_erase_block(ota_base) != 0)
		return -1;
	memset(page16, ' ', sizeof(page16));
	mlen = strlen(marker);
	if (mlen > sizeof(page16))
		return -1;
	memcpy(page16, marker, mlen);
	if (x1600_nand_write_page(ota_base, page16, sizeof(page16)) != 0)
		return -1;
	if (x1600_nand_read(ota_base, check, sizeof(check)) != 0)
		return -1;
	return memcmp(check, marker, mlen) == 0 ? 0 : -1;
}

int system(const char *command)
{
	if (command) {
		if (strstr(command, "bootmode.sh")) {
			int rc = v1_set_ota_marker(strstr(command, "Recovery")
						   ? "ota:kernel2"
						   : "ota:kernel");

			if (rc == 0)
				return 0;
			errno = EIO;
			return -1;
		}
		if (last_word_is(command, "reboot")) {
			reboot(RB_AUTOBOOT);
			return 0;
		}
		if (last_word_is(command, "poweroff")) {
			reboot(RB_POWER_OFF);
			return 0;
		}
	}
	/* No /bin/sh, no init, no other programs.  Callers (powermenu,
	 * power_shutdown, led_i2c's modprobe) all treat failure as "do the
	 * next fallback", which is exactly what happens. */
	errno = ENOSYS;
	return -1;
}

FILE *popen(const char *command, const char *type)
{
	(void)command;
	(void)type;
	errno = ENOSYS;
	return NULL;
}

int pclose(FILE *stream)
{
	(void)stream;
	errno = ECHILD;
	return -1;
}

pid_t setsid(void)
{
	errno = EPERM;		/* the caller is the session leader already */
	return -1;
}

void _exit(int status)
{
	char msg[48];

	/* "Terminate immediately": the honest bare-metal reading is to end
	 * the calling task (there is nothing else to tear down).  The
	 * message keeps the console truthful about why output stopped. */
	snprintf(msg, sizeof(msg), "\ndev: _exit(%d): task ends\n", status);
	x1600_uart_puts(msg);
	tk_ext_tsk();
	for (;;)
		__asm__ volatile ("wait");
}

/* ---- prctl / rlimits ------------------------------------------------------------ */

int prctl(int option, ...)
{
	va_list ap;
	char *name;
	unsigned long arg2;

	switch (option) {
	case PR_SET_NAME:
		va_start(ap, option);
		name = va_arg(ap, char *);
		arg2 = va_arg(ap, unsigned long);
		va_end(ap);
		(void)arg2;
		if (!name) {
			errno = EFAULT;
			return -1;
		}
		/* /proc/self/comm (glue_dev.c) reads this. */
		strncpy(g_comm, name, sizeof(g_comm) - 1);
		g_comm[sizeof(g_comm) - 1] = '\0';
		return 0;
	case PR_GET_NAME:
		va_start(ap, option);
		name = va_arg(ap, char *);
		va_end(ap);
		if (!name) {
			errno = EFAULT;
			return -1;
		}
		strncpy(name, g_comm, 16);
		name[16] = '\0';
		return 0;
	case PR_GET_DUMPABLE:
		return 1;
	case PR_SET_DUMPABLE:
	case PR_SET_TIMERSLACK:
	case PR_SET_NO_NEW_PRIVS:
	case PR_SET_KEEPCAPS:
	case PR_GET_KEEPCAPS:
	case PR_SET_CHILD_SUBREAPER:
		return 0;
	default:
		return 0;	/* accepted, nothing to enforce */
	}
}

/* ---- syslog / wall clock ---------------------------------------------------------- */

int klogctl(int type, char *bufp, int len)
{
	/* No kernel ring buffer exists on this platform.  Reads answer an
	 * immediate EOF; control actions are accepted. */
	(void)type;
	(void)len;
	if (bufp && len > 0)
		bufp[0] = '\0';
	return 0;
}

int settimeofday(const struct timeval *tv, const struct timezone *tz)
{
	(void)tz;
	if (tv) {
		extern void hontoh_time_set_epoch(time_t epoch);
		hontoh_time_set_epoch(tv->tv_sec);
	}
	return 0;
}

/* ---- termios ----------------------------------------------------------------------- */

int tcgetattr(int fd, struct termios *termios_p)
{
	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	/* Only the console is a terminal here (fds 0-2, /dev/console, tty). */
	if (fd >= 3) {
		errno = ENOTTY;
		return -1;
	}
	if (!termios_p) {
		errno = EFAULT;
		return -1;
	}
	memset(termios_p, 0, sizeof(*termios_p));
	termios_p->c_iflag = IGNBRK;
	termios_p->c_oflag = 0;
	termios_p->c_cflag = CS8 | CREAD | CLOCAL;
	termios_p->c_lflag = 0;
	termios_p->c_line = 0;
	termios_p->c_cc[VMIN] = 1;
	termios_p->c_cc[VTIME] = 0;
	return 0;
}

int tcsetattr(int fd, int optional_actions, const struct termios *termios_p)
{
	(void)optional_actions;
	(void)termios_p;
	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	if (fd >= 3) {
		errno = ENOTTY;
		return -1;
	}
	return 0;		/* the UART line is already raw 115200 8N1 */
}

/* ---- mntent over the synthesized /proc/mounts --------------------------------------- */

static FILE *g_mnt_fp;

FILE *setmntent(const char *file, const char *mode)
{
	(void)mode;
	if (g_mnt_fp) {
		fclose(g_mnt_fp);
		g_mnt_fp = NULL;
	}
	g_mnt_fp = fopen(file, "r");
	return g_mnt_fp;
}

struct mntent *getmntent_r(FILE *fp, struct mntent *mnt, char *buf, int buflen)
{
	char line[512];
	int a, b;
	char *p, *fsname, *dir, *type, *opts;

	if (!fp || !mnt || !buf || buflen <= 0)
		return NULL;
	if (fp != g_mnt_fp && !g_mnt_fp)
		return NULL;
	if (!fgets(line, sizeof(line), fp))
		return NULL;
	/* "fsname dir type opts freq passno" */
	fsname = line;
	while (*fsname == ' ' || *fsname == '\t')
		fsname++;
	p = strchr(fsname, ' ');
	if (!p)
		return NULL;
	*p++ = '\0';
	while (*p == ' ' || *p == '\t')
		p++;
	dir = p;
	p = strchr(dir, ' ');
	if (!p)
		return NULL;
	*p++ = '\0';
	while (*p == ' ' || *p == '\t')
		p++;
	type = p;
	p = strchr(type, ' ');
	if (!p)
		return NULL;
	*p++ = '\0';
	while (*p == ' ' || *p == '\t')
		p++;
	opts = p;
	p = strchr(opts, ' ');
	if (!p)
		return NULL;
	*p++ = '\0';
	if (sscanf(p, "%d %d", &a, &b) != 2)
		return NULL;

	/* Copy the fields into the caller's buffer, POSIX-style. */
	if (snprintf(buf, (size_t)buflen, "%s\n%s\n%s\n%s",
		     fsname, dir, type, opts) >= buflen)
		return NULL;
	mnt->mnt_fsname = buf;
	mnt->mnt_dir = buf + strlen(fsname) + 1;
	mnt->mnt_type = mnt->mnt_dir + strlen(dir) + 1;
	mnt->mnt_opts = mnt->mnt_type + strlen(type) + 1;
	mnt->mnt_freq = a;
	mnt->mnt_passno = b;
	return mnt;
}

struct mntent *getmntent(FILE *fp)
{
	static char mbuf[512];
	static struct mntent m;

	return getmntent_r(fp, &m, mbuf, sizeof(mbuf));
}

int endmntent(FILE *fp)
{
	if (fp) {
		fclose(fp);
		if (fp == g_mnt_fp)
			g_mnt_fp = NULL;
	}
	return 1;
}

/* ---- pty family (no terminals to allocate) ------------------------------------------ */

int posix_openpt(int flags)
{
	(void)flags;
	errno = ENOSYS;
	return -1;
}

int grantpt(int fd)
{
	(void)fd;
	errno = ENOSYS;
	return -1;
}

int unlockpt(int fd)
{
	(void)fd;
	errno = ENOSYS;
	return -1;
}

int ptsname_r(int fd, char *buf, size_t buflen)
{
	(void)fd;
	(void)buflen;
	buf[0] = '\0';
	errno = ENOSYS;
	return ENOSYS;
}
