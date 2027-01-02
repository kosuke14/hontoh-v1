/*
 * Hontoh RTOS player glue - native pipes, eventfd and poll().
 *
 * The player's threads coordinate through the POSIX fd primitives: the GUI
 * main loop waits on an eventfd (gui.c/main.c), the Bluetooth and network
 * helpers use wake pipes (btlog.c, mdns.c, transferhttp.c, wifi.c) and the
 * key/touch readers poll /dev/input/eventN fds (chargescreen.c, gbinput.c).
 * All of that is implemented here, natively: nothing is forwarded to Linux.
 *
 * fd layout on this platform (see also rtos/src/fs/vfs.c and glue_dev.c):
 *
 *   0..2      UART console (glue_dev.c)
 *   3..63     VFS/FatFs files and directories (HONTOH_FS_MAX_FD 64)
 *   64..87    virtual /dev, /sys and /proc descriptors (glue_dev.c)
 *   4096..    pipes and eventfds (this file)
 *   8192..    sockets (glue_net.c, only once a TCP/IP stack registers)
 *
 * The ranges above the VFS maximum ride the VFS's existing weak dev hooks:
 * vfs.c calls hontoh_dev_read/write/close/fstat/lseek for every fd, and
 * glue_dev.c delegates anything in the 4096+ range to the hontoh_ipc_*
 * entry points below.  No VFS changes were needed.
 *
 * Blocking semantics (deliberate, documented): the µITRON kernel has no
 * fd-wakeup primitive, so blocking reads/writes and poll() re-check the
 * condition every IPC_SLICE_US of tk_sleep_us.  A sleeper really blocks
 * (the task yields the core), and a wake is observed within one slice
 * (2 ms), which is far below any human-visible latency for the GUI and
 * audio paths involved.  poll() with a negative timeout waits forever in
 * the same slicing loop; with timeout 0 it makes a single pass; with a
 * positive timeout it sleeps until readiness or the deadline.  There are
 * no signals on this platform, so poll() never returns EINTR, and
 * EAGAIN is only produced by the non-blocking read/write paths.
 *
 * poll() coverage: POLLIN/POLLOUT/POLLHUP/POLLERR/POLLNVAL for
 *   - pipe and eventfd fds (this file),
 *   - socket fds (consulted through hontoh_net_poll_probe, glue_net.c),
 *   - /dev/input/eventN fds (hontoh_dev_input_ready, glue_dev.c; that
 *     hook also pumps the hardware once per call so a poll-only reader
 *     sees fresh key/touch traffic),
 *   - regular VFS files/dirs (always readable/writable, like Linux) and
 *   - the remaining /dev character devices (always ready).
 * Console fds 0/1/2 report never-ready: the UART driver offers no
 * data-ready probe that does not consume the byte, and nothing in the
 * player polls stdin.  A blocking read(0) still works (glue_dev.c).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "tron/tron.h"
#include "hontoh/platform.h"

/* glue_dev.c: /dev/input readiness (also pumps the hardware). */
extern int hontoh_dev_input_ready(int fd);
extern int hontoh_dev_input_node(int fd);
/* glue_net.c: socket fd classification for poll(). */
extern int hontoh_net_poll_probe(int fd, short events, short *revents);
/* glue_net.c: socket fds (8192..8255) ride these VFS hooks one step past
 * the IPC range.  glue_dev.c owns the POSIX close/read/write/fcntl
 * symbols and delegates here; nothing in the net pass defines them. */
extern int hontoh_net_close(int fd, int *rc);
extern int hontoh_net_read(int fd, void *buf, size_t count, ssize_t *out);
extern int hontoh_net_write(int fd, const void *buf, size_t count,
			    ssize_t *out);
extern int hontoh_net_fcntl(int fd, int cmd, long arg, long *out);

/* ---- fd range ----------------------------------------------------------- */

#define IPC_FD_BASE	4096
#define IPC_FD_MAX	64		/* 16 pipes x 2 ends + 16 eventfds + spare */
#define IPC_PIPE_MAX	16
#define IPC_EFD_MAX	16
#define IPC_PIPE_BUF	8192		/* ring bytes per pipe */
#define IPC_SLICE_US	2000		/* blocking poll/read/write slice */
#define IPC_EFD_MAXVAL	0xfffffffffffffffeULL

enum ipc_kind {
	IPC_PIPE_RD = 1,
	IPC_PIPE_WR,
	IPC_EVENTFD,
};

struct ipc_pipe {
	uint8_t in_use;
	uint8_t rd_open, wr_open;
	uint8_t pad[2];
	unsigned head;			/* next byte to read            */
	unsigned count;			/* bytes buffered (<= BUF)      */
	uint8_t buf[IPC_PIPE_BUF];
};

struct ipc_efd {
	uint8_t in_use;
	uint8_t semaphore;
	uint8_t pad[2];
	uint64_t counter;
};

struct ipc_fd {
	uint8_t used;
	uint8_t kind;
	uint8_t nonblock;
	uint8_t pad;
	int idx;			/* index into g_pipes / g_efds  */
};

static struct ipc_pipe g_pipes[IPC_PIPE_MAX];
static struct ipc_efd g_efds[IPC_EFD_MAX];
static struct ipc_fd g_ipcfd[IPC_FD_MAX];

static int ipc_in_range(int fd)
{
	return fd >= IPC_FD_BASE && fd < IPC_FD_BASE + IPC_FD_MAX;
}

static struct ipc_fd *ipc_fd_of(int fd)
{
	if (!ipc_in_range(fd) || !g_ipcfd[fd - IPC_FD_BASE].used)
		return NULL;
	return &g_ipcfd[fd - IPC_FD_BASE];
}

/* Sleep helper: really blocks once the kernel is up; spins before that
 * (same pattern as glue_time.c). */
static void ipc_sleep(uint32_t us)
{
	if (tron_kernel_ready()) {
		tk_sleep_us(us);
		return;
	}
	{
		uint64_t target = x1600_ost_now_us() + us;

		while (x1600_ost_now_us() < target)
			;
	}
}

static int ipc_alloc_fd(void)
{
	int i;

	for (i = 0; i < IPC_FD_MAX; i++) {
		if (!g_ipcfd[i].used) {
			memset(&g_ipcfd[i], 0, sizeof(g_ipcfd[i]));
			g_ipcfd[i].used = 1;
			return IPC_FD_BASE + i;
		}
	}
	errno = ENFILE;
	return -1;
}

static void ipc_free_fd(int fd)
{
	if (ipc_in_range(fd))
		memset(&g_ipcfd[fd - IPC_FD_BASE], 0, sizeof(g_ipcfd[0]));
}

/* ---- pipes ---------------------------------------------------------------- */

static int pipe_open_ends(struct ipc_pipe *p)
{
	return (p->rd_open ? 1 : 0) + (p->wr_open ? 1 : 0);
}

static void pipe_close_end(int fd)
{
	struct ipc_fd *d = ipc_fd_of(fd);
	struct ipc_pipe *p;

	if (!d || d->kind == IPC_EVENTFD)
		return;
	p = &g_pipes[d->idx];
	if (d->kind == IPC_PIPE_RD)
		p->rd_open = 0;
	else
		p->wr_open = 0;
	if (!pipe_open_ends(p))
		memset(p, 0, sizeof(*p));	/* both ends gone */
}

int pipe2(int pipefd[2], int flags)
{
	struct ipc_pipe *p = NULL;
	int i, fd_r, fd_w;

	if (!pipefd) {
		errno = EFAULT;
		return -1;
	}
	/* O_CLOEXEC is accepted (no exec exists); O_DIRECT (packet mode)
	 * is not: a wake pipe never needs it. */
	if (flags & ~(O_NONBLOCK | O_CLOEXEC)) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i < IPC_PIPE_MAX; i++) {
		if (!g_pipes[i].in_use) {
			p = &g_pipes[i];
			break;
		}
	}
	if (!p) {
		errno = ENFILE;
		return -1;
	}
	fd_r = ipc_alloc_fd();
	if (fd_r < 0)
		return -1;
	fd_w = ipc_alloc_fd();
	if (fd_w < 0) {
		ipc_free_fd(fd_r);
		return -1;
	}
	memset(p, 0, sizeof(*p));
	p->in_use = 1;
	p->rd_open = 1;
	p->wr_open = 1;

	g_ipcfd[fd_r - IPC_FD_BASE].kind = IPC_PIPE_RD;
	g_ipcfd[fd_r - IPC_FD_BASE].idx = i;
	g_ipcfd[fd_r - IPC_FD_BASE].nonblock = (flags & O_NONBLOCK) ? 1 : 0;
	g_ipcfd[fd_w - IPC_FD_BASE].kind = IPC_PIPE_WR;
	g_ipcfd[fd_w - IPC_FD_BASE].idx = i;
	g_ipcfd[fd_w - IPC_FD_BASE].nonblock = (flags & O_NONBLOCK) ? 1 : 0;

	pipefd[0] = fd_r;		/* read end  */
	pipefd[1] = fd_w;		/* write end */
	return 0;
}

int pipe(int pipefd[2])
{
	return pipe2(pipefd, 0);
}

/* ---- eventfd ---------------------------------------------------------------- */

int eventfd(unsigned int initval, int flags)
{
	struct ipc_efd *e = NULL;
	int i, fd;

	if (flags & ~(int)(EFD_NONBLOCK | EFD_SEMAPHORE | EFD_CLOEXEC)) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i < IPC_EFD_MAX; i++) {
		if (!g_efds[i].in_use) {
			e = &g_efds[i];
			break;
		}
	}
	if (!e) {
		errno = ENFILE;
		return -1;
	}
	fd = ipc_alloc_fd();
	if (fd < 0)
		return -1;
	memset(e, 0, sizeof(*e));
	e->in_use = 1;
	e->semaphore = (flags & EFD_SEMAPHORE) ? 1 : 0;
	e->counter = initval;
	g_ipcfd[fd - IPC_FD_BASE].kind = IPC_EVENTFD;
	g_ipcfd[fd - IPC_FD_BASE].idx = i;
	g_ipcfd[fd - IPC_FD_BASE].nonblock = (flags & EFD_NONBLOCK) ? 1 : 0;
	return fd;
}

/* ---- read / write ------------------------------------------------------------ */

/*
 * Delegated from glue_dev.c's VFS hooks.  Contract: return 1 with *out set
 * (an errno-carrying -1 included) when fd belongs to this module, 0 when
 * it does not.
 */
int hontoh_ipc_read(int fd, void *buf, size_t count, ssize_t *out)
{
	struct ipc_fd *d = ipc_fd_of(fd);

	if (!d)
		return hontoh_net_read(fd, buf, count, out);
	if (!buf && count > 0) {
		errno = EFAULT;
		*out = -1;
		return 1;
	}
	if (d->kind == IPC_EVENTFD) {
		struct ipc_efd *e = &g_efds[d->idx];

		if (count < 8) {
			errno = EINVAL;	/* eventfd reads are 8 bytes */
			*out = -1;
			return 1;
		}
		for (;;) {
			if (e->counter > 0) {
				uint64_t v;

				if (e->semaphore) {
					v = 1;
					e->counter--;
				} else {
					v = e->counter;
					e->counter = 0;
				}
				memcpy(buf, &v, sizeof(v));
				*out = (ssize_t)sizeof(v);
				return 1;
			}
			if (d->nonblock) {
				errno = EAGAIN;
				*out = -1;
				return 1;
			}
			ipc_sleep(IPC_SLICE_US);
		}
	}
	{
		struct ipc_pipe *p = &g_pipes[d->idx];

		if (d->kind != IPC_PIPE_RD) {
			errno = EBADF;	/* write end is not readable */
			*out = -1;
			return 1;
		}
		if (count == 0) {
			*out = 0;
			return 1;
		}
		for (;;) {
			if (p->count > 0) {
				unsigned n = p->count;
				unsigned tail = IPC_PIPE_BUF - p->head;

				if (n > count)
					n = (unsigned)count;
				if (n > tail) {
					memcpy(buf, p->buf + p->head, tail);
					memcpy((char *)buf + tail, p->buf,
					       n - tail);
				} else {
					memcpy(buf, p->buf + p->head, n);
				}
				p->head = (p->head + n) % IPC_PIPE_BUF;
				p->count -= n;
				*out = (ssize_t)n;
				return 1;
			}
			if (!p->wr_open) {
				*out = 0;	/* EOF: no writers left */
				return 1;
			}
			if (d->nonblock) {
				errno = EAGAIN;
				*out = -1;
				return 1;
			}
			ipc_sleep(IPC_SLICE_US);
		}
	}
}

int hontoh_ipc_write(int fd, const void *buf, size_t count, ssize_t *out)
{
	struct ipc_fd *d = ipc_fd_of(fd);

	if (!d)
		return hontoh_net_write(fd, buf, count, out);
	if (!buf && count > 0) {
		errno = EFAULT;
		*out = -1;
		return 1;
	}
	if (d->kind == IPC_EVENTFD) {
		struct ipc_efd *e = &g_efds[d->idx];
		uint64_t val;

		if (count < 8) {
			errno = EINVAL;
			*out = -1;
			return 1;
		}
		memcpy(&val, buf, sizeof(val));
		if (val == 0) {
			*out = (ssize_t)sizeof(val);	/* no-op wake request */
			return 1;
		}
		for (;;) {
			if (e->counter <= IPC_EFD_MAXVAL - val) {
				e->counter += val;
				*out = (ssize_t)sizeof(val);
				return 1;
			}
			if (d->nonblock) {
				errno = EAGAIN;	/* counter would overflow */
				*out = -1;
				return 1;
			}
			ipc_sleep(IPC_SLICE_US);
		}
	}
	{
		struct ipc_pipe *p = &g_pipes[d->idx];

		if (d->kind != IPC_PIPE_WR) {
			errno = EBADF;	/* read end is not writable */
			*out = -1;
			return 1;
		}
		if (!p->rd_open) {
			errno = EPIPE;	/* no readers: no SIGPIPE here */
			*out = -1;
			return 1;
		}
		if (count == 0) {
			*out = 0;
			return 1;
		}
		for (;;) {
			unsigned room = IPC_PIPE_BUF - p->count;
			unsigned tail, n;

			if (room > 0) {
				unsigned w = (p->head + p->count) % IPC_PIPE_BUF;

				n = room;
				if (n > count)
					n = (unsigned)count;
				tail = IPC_PIPE_BUF - w;
				if (n > tail) {
					memcpy(p->buf + w, buf, tail);
					memcpy(p->buf, (const char *)buf + tail,
					       n - tail);
				} else {
					memcpy(p->buf + w, buf, n);
				}
				p->count += n;
				*out = (ssize_t)n;	/* may be partial */
				return 1;
			}
			if (d->nonblock) {
				errno = EAGAIN;	/* buffer full */
				*out = -1;
				return 1;
			}
			ipc_sleep(IPC_SLICE_US);
		}
	}
}

/* ---- close / fstat / lseek ---------------------------------------------------- */

int hontoh_ipc_close(int fd, int *rc)
{
	struct ipc_fd *d = ipc_fd_of(fd);

	if (!d)
		return hontoh_net_close(fd, rc);
	if (d->kind == IPC_EVENTFD)
		memset(&g_efds[d->idx], 0, sizeof(g_efds[0]));
	else
		pipe_close_end(fd);
	ipc_free_fd(fd);
	*rc = 0;
	return 1;
}

int hontoh_ipc_fstat(int fd, struct stat *st)
{
	struct ipc_fd *d = ipc_fd_of(fd);

	if (!d)
		return 0;
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFIFO | 0600;
	st->st_blksize = 4096;
	st->st_nlink = 1;
	st->st_uid = 0;
	st->st_gid = 0;
	if (d->kind != IPC_EVENTFD)
		st->st_size = (off_t)g_pipes[d->idx].count;
	return 1;
}

int hontoh_ipc_lseek(int fd, off_t offset, int whence, off_t *out)
{
	struct ipc_fd *d = ipc_fd_of(fd);

	(void)offset;
	(void)whence;
	if (!d)
		return 0;
	errno = ESPIPE;		/* pipes and eventfds are not seekable */
	*out = -1;
	return 1;
}

/* ---- fcntl ---------------------------------------------------------------------- */

/*
 * Delegated from glue_dev.c's fcntl().  Returns 1 with *out set when the
 * (fd, cmd) pair is handled here, 0 otherwise (so the caller's switch can
 * answer F_DUPFD & co. with its usual ENOSYS).
 */
int hontoh_ipc_fcntl(int fd, int cmd, long arg, long *out)
{
	struct ipc_fd *d = ipc_fd_of(fd);

	if (!d)
		return hontoh_net_fcntl(fd, cmd, arg, out);
	switch (cmd) {
	case F_GETFL:
		*out = O_RDWR | (d->nonblock ? O_NONBLOCK : 0);
		return 1;
	case F_SETFL:
		d->nonblock = (arg & O_NONBLOCK) ? 1 : 0;
		*out = 0;
		return 1;
	case F_GETFD:
	case F_SETFD:
		*out = 0;	/* no fd-flag table; nothing inherits */
		return 1;
	default:
		return 0;
	}
}

/* ---- poll ------------------------------------------------------------------------ */

static short ipc_probe(int fd, short events)
{
	struct ipc_fd *d = ipc_fd_of(fd);
	short re = 0;

	if (!d)
		return POLLNVAL;
	if (d->kind == IPC_EVENTFD) {
		struct ipc_efd *e = &g_efds[d->idx];

		if ((events & POLLIN) && e->counter > 0)
			re |= POLLIN;
		if ((events & POLLOUT) && e->counter < IPC_EFD_MAXVAL)
			re |= POLLOUT;
		return re;
	}
	{
		struct ipc_pipe *p = &g_pipes[d->idx];

		if (!p->wr_open)
			re |= POLLHUP;	/* EOF once drained, readable now */
		if (!p->rd_open)
			re |= POLLERR;	/* writers get EPIPE too */
		if (events & POLLIN) {
			if (p->count > 0 || !p->wr_open)
				re |= POLLIN;
		}
		if (events & POLLOUT) {
			if (p->count < IPC_PIPE_BUF && p->rd_open)
				re |= POLLOUT;
		}
		return re;
	}
}

/* Readiness bits for one fd; masked by the caller against the requested
 * events (POLLERR/HUP/NVAL are always reported, like Linux). */
static short poll_probe_fd(int fd, short events)
{
	short net_re = 0;
	struct stat st;

	if (fd < 0)
		return 0;		/* negative fds are ignored */
	if (fd < 3)
		return 0;		/* console: see the file comment */
	if (ipc_in_range(fd))
		return ipc_probe(fd, events);
	if (hontoh_net_poll_probe(fd, events, &net_re) == 1)
		return net_re;
	if (hontoh_dev_input_node(fd))
		return hontoh_dev_input_ready(fd) ? POLLIN : 0;
	/* Everything else answers through its own fstat: VFS files and
	 * directories, and the glue_dev character devices. */
	if (fstat(fd, &st) != 0)
		return POLLNVAL;
	if (S_ISDIR(st.st_mode))
		return POLLIN;
	return POLLIN | POLLOUT;	/* regular files, chr/blk devices */
}

static int poll_scan(struct pollfd *fds, nfds_t nfds)
{
	int n = 0;
	nfds_t i;

	for (i = 0; i < nfds; i++) {
		struct pollfd *p = &fds[i];
		short re;

		p->revents = 0;
		if (p->fd < 0)
			continue;
		re = poll_probe_fd(p->fd, p->events);
		if (re & POLLNVAL)
			re = POLLNVAL;
		else {
			short keep = (short)(p->events | POLLERR |
					     POLLHUP | POLLNVAL);

			re &= keep;
		}
		p->revents = re;
		if (re)
			n++;
	}
	return n;
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
	uint64_t deadline = 0;

	if (!fds && nfds > 0) {
		errno = EFAULT;
		return -1;
	}
	if (timeout > 0)
		deadline = x1600_ost_now_us() + (uint64_t)timeout * 1000u;

	for (;;) {
		int n = poll_scan(fds, nfds);

		if (n > 0)
			return n;
		if (timeout == 0)
			return 0;
		if (timeout > 0) {
			uint64_t now = x1600_ost_now_us();

			if ((int64_t)(now - deadline) >= 0)
				return 0;
		}
		/* Sleep one slice and re-scan; the deadline check above
		 * bounds the total wait.  No signals exist, so this never
		 * returns EINTR. */
		ipc_sleep(IPC_SLICE_US);
	}
}
