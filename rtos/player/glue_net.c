/*
 * Hontoh RTOS player glue - the POSIX socket API surface over lwIP.
 *
 * The player was written against a Linux board with a working TCP/IP
 * stack: it opens sockets for streaming, DLNA, AirPlay, mDNS, the web
 * transfer UI and the TLS layer.  The stack is lwIP 2.2.1
 * (rtos/third_party/lwip, NO_SYS=0 over the µITRON kernel): one tcpip
 * task owns the core, and the lwIP socket API (lwip_socket &
 * friends) is the back end for every POSIX name below.
 *
 * Lifecycle: the stack starts lazily - the first socket()/name-lookup
 * call runs hontoh_net_ensure() (tcpip_init once; the loopback netif
 * 127.0.0.1/8 comes from lwIP's LWIP_NETIF_LOOPBACK).  Before that:
 *   - socket() fails: ENETDOWN for AF_INET/AF_INET6 (the stack is down),
 *     EAFNOSUPPORT for AF_UNIX/AF_NETLINK/AF_BLUETOOTH and anything else.
 *   - getaddrinfo() resolves numeric addresses (AI_NUMERICHOST works,
 *     and numerics are always tried first like Linux) but any name that
 *     would need DNS answers EAI_AGAIN.
 *   - getifaddrs() reports the loopback interface (127.0.0.1/8, up,
 *     running, loopback); with the stack up it reports the real lwIP
 *     netif list instead.
 *
 * fd space: sockets live at 8192..8255 (above the VFS maximum of 63 and
 * the device descriptors 64..87).  Each entry carries the lwIP socket
 * index it wraps; poll() classifies them through hontoh_net_poll_probe()
 * (glue_ipc.c) which asks lwIP with a zero-timeout lwip_poll().
 *
 * Read/write/close/fcntl on socket fds are routed here by glue_ipc.c's
 * VFS-hook delegation (glue_dev.c owns the POSIX read/write/close/fcntl
 * symbols and delegates anything in 4096+ to glue_ipc.c; sockets ride
 * the same path one step further).  fstat/lseek on sockets answer EBADF
 * like they always have; poll() never needs them (the net probe runs
 * before the fstat fallback).
 *
 * ABI translation: lwIP compiles its option/flag switches with its own
 * constant values (lwip/sockets.h), which match Linux on MIPS for the
 * SO_* set but NOT for SOL_SOCKET, TCP_*, IP_*, IPV6_* options, MSG_*
 * flags or the poll() event bits; the x86 host build differs again.
 * Everything crossing the boundary is translated below; see
 * rtos/docs/NETWORK.md for the full table.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <stdio.h>

#include "hontoh/netif.h"

/* ---- lwIP socket API ---------------------------------------------------------- */

/*
 * Declared against the sysroot's glibc types instead of including
 * lwip/sockets.h: that header defines its own sockaddr family (a
 * redefinition clash) and its own compat macros.  On this target the ABI
 * is identical: 32-bit pointers/integers, socklen_t == u32, sockaddr_in
 * = family byte(s) at 0, port at 2, address at 4.  lwIP is built with
 * LWIP_SOCKET_HAVE_SA_LEN=0 (see third_party/lwip/port/README.md) so its
 * family field starts at offset 0 like glibc's; the single-byte family
 * writes are made safe by zeroing buffers before lwIP fills them.
 * struct lwip_pollfd/msghdr/iovec are the lwIP layouts spelled out
 * explicitly (glibc's msghdr differs on 64-bit hosts).
 */

extern int lwip_socket(int domain, int type, int protocol);
extern int lwip_bind(int s, const struct sockaddr *name, socklen_t namelen);
extern int lwip_listen(int s, int backlog);
extern int lwip_accept(int s, struct sockaddr *addr, socklen_t *addrlen);
extern int lwip_connect(int s, const struct sockaddr *name, socklen_t namelen);
extern int lwip_shutdown(int s, int how);
extern int lwip_getsockname(int s, struct sockaddr *name, socklen_t *namelen);
extern int lwip_getpeername(int s, struct sockaddr *name, socklen_t *namelen);
extern int lwip_getsockopt(int s, int level, int optname, void *optval,
			   socklen_t *optlen);
extern int lwip_setsockopt(int s, int level, int optname, const void *optval,
			   socklen_t optlen);
extern ssize_t lwip_send(int s, const void *dataptr, size_t size, int flags);
extern ssize_t lwip_sendto(int s, const void *dataptr, size_t size, int flags,
			   const struct sockaddr *to, socklen_t tolen);
extern ssize_t lwip_recv(int s, void *mem, size_t len, int flags);
extern ssize_t lwip_recvfrom(int s, void *mem, size_t len, int flags,
			     struct sockaddr *from, socklen_t *fromlen);
extern int lwip_close(int s);
extern int lwip_fcntl(int s, int cmd, int val);

struct lwip_iovec {
	void *iov_base;
	size_t iov_len;
};

struct lwip_msghdr {
	void *msg_name;
	socklen_t msg_namelen;
	struct lwip_iovec *msg_iov;
	int msg_iovlen;
	void *msg_control;
	socklen_t msg_controllen;
	int msg_flags;
};

extern ssize_t lwip_sendmsg(int s, const struct lwip_msghdr *message,
			    int flags);
extern ssize_t lwip_recvmsg(int s, struct lwip_msghdr *message, int flags);

struct lwip_pollfd {
	int fd;
	short events;
	short revents;
};

extern int lwip_poll(struct lwip_pollfd *fds, nfds_t nfds, int timeout);

/* lwIP's own option numbers (lwip/sockets.h); the glue translates. */
#define LW_SOL_SOCKET		0xfff
#define LW_SO_ACCEPTCONN	0x0002
#define LW_SO_REUSEADDR		0x0004
#define LW_SO_KEEPALIVE		0x0008
#define LW_SO_DONTROUTE		0x0010
#define LW_SO_BROADCAST		0x0020
#define LW_SO_LINGER		0x0080
#define LW_SO_OOBINLINE		0x0100
#define LW_SO_REUSEPORT		0x0200
#define LW_SO_SNDBUF		0x1001
#define LW_SO_RCVBUF		0x1002
#define LW_SO_SNDLOWAT		0x1003
#define LW_SO_RCVLOWAT		0x1004
#define LW_SO_SNDTIMEO		0x1005
#define LW_SO_RCVTIMEO		0x1006
#define LW_SO_ERROR		0x1007
#define LW_SO_TYPE		0x1008
#define LW_SO_NO_CHECK		0x100a
#define LW_SO_BINDTODEVICE	0x100b

#define LW_TCP_NODELAY		0x01
#define LW_TCP_KEEPALIVE	0x02
#define LW_TCP_KEEPIDLE		0x03
#define LW_TCP_KEEPINTVL	0x04
#define LW_TCP_KEEPCNT		0x05

#define LW_IP_TOS		1
#define LW_IP_TTL		2
#define LW_IP_ADD_MEMBERSHIP	3
#define LW_IP_DROP_MEMBERSHIP	4
#define LW_IP_MULTICAST_TTL	5
#define LW_IP_MULTICAST_IF	6
#define LW_IP_MULTICAST_LOOP	7

#define LW_IPV6_V6ONLY		27
#define LW_IPV6_JOIN_GROUP	12
#define LW_IPV6_LEAVE_GROUP	13

/* MSG_* flag bits (lwip/sockets.h). */
#define LW_MSG_PEEK		0x01
#define LW_MSG_OOB		0x04
#define LW_MSG_DONTWAIT		0x08
#define LW_MSG_MORE		0x10
#define LW_MSG_NOSIGNAL		0x20

/* poll() event bits (lwip/sockets.h). */
#define LW_POLLIN		0x001
#define LW_POLLOUT		0x002
#define LW_POLLERR		0x004
#define LW_POLLNVAL		0x008
#define LW_POLLRDNORM		0x010
#define LW_POLLWRNORM		0x080
#define LW_POLLHUP		0x200

/* lwIP's fcntl constants (its fallbacks when the platform omits them). */
#define LW_F_SETFL		4
#define LW_O_NONBLOCK		1

/* lwIP netdb EAI_* codes (200..204, netdb.h) -> glibc's negative codes. */
#define LWIP_EAI_NONAME		200
#define LWIP_EAI_SERVICE	201
#define LWIP_EAI_FAIL		202
#define LWIP_EAI_MEMORY		203
#define LWIP_EAI_FAMILY		204

extern int lwip_getaddrinfo(const char *nodename, const char *servname,
			    const struct addrinfo *hints,
			    struct addrinfo **res);
extern void lwip_freeaddrinfo(struct addrinfo *res);

/* ---- socket fd table ---------------------------------------------------------- */

#define NET_FD_BASE	8192
#define NET_FD_MAX	64

struct net_fd {
	uint8_t used;
	uint8_t domain;		/* AF_INET / AF_INET6 */
	uint8_t nonblock;
	uint8_t pad;
	uint16_t type;		/* SOCK_STREAM/DGRAM/RAW (flags stripped) */
	uint16_t pad2;
	int protocol;
	int s;			/* the lwIP socket index */
};

static struct net_fd g_netfd[NET_FD_MAX];

static int net_in_range(int fd)
{
	return fd >= NET_FD_BASE && fd < NET_FD_BASE + NET_FD_MAX;
}

static struct net_fd *net_fd_of(int fd)
{
	if (!net_in_range(fd) || !g_netfd[fd - NET_FD_BASE].used)
		return NULL;
	return &g_netfd[fd - NET_FD_BASE];
}

/* Not one of ours: EBADF for a dead descriptor, ENOTSOCK for a real
 * (VFS or device) fd - the same answers Linux would give. */
static int net_not_socket(int fd)
{
	struct stat st;

	if (fstat(fd, &st) == 0)
		errno = ENOTSOCK;
	else
		errno = EBADF;
	return -1;
}

static int netfd_alloc(int domain, int type, int protocol, int s)
{
	int i;

	for (i = 0; i < NET_FD_MAX; i++) {
		if (!g_netfd[i].used) {
			memset(&g_netfd[i], 0, sizeof(g_netfd[i]));
			g_netfd[i].used = 1;
			g_netfd[i].domain = (uint8_t)domain;
			g_netfd[i].nonblock = 0;
			g_netfd[i].type = (uint16_t)type;
			g_netfd[i].protocol = protocol;
			g_netfd[i].s = s;
			return NET_FD_BASE + i;
		}
	}
	return -1;
}

/* ---- socket / close ------------------------------------------------------------ */

int socket(int domain, int type, int protocol)
{
	int typ, s, fd, rc;

	switch (domain) {
	case AF_INET:
	case AF_INET6:
		break;
	default:			/* AF_UNIX, netlink, bluetooth, ... */
		errno = EAFNOSUPPORT;
		return -1;
	}
	rc = hontoh_net_ensure();
	if (rc != 0) {
		errno = ENETDOWN;	/* stack unavailable (kernel not up) */
		return -1;
	}
	{
		int non_std = (int)(SOCK_NONBLOCK | SOCK_CLOEXEC);

#ifdef SOCK_CLOFORK
		non_std |= SOCK_CLOFORK;
#endif
		typ = type & ~non_std;
	}
	if (typ != SOCK_STREAM && typ != SOCK_DGRAM && typ != SOCK_RAW) {
		errno = EPROTOTYPE;
		return -1;
	}
	s = lwip_socket(domain, typ, protocol);
	if (s < 0)
		return -1;		/* errno set by lwIP */
	fd = netfd_alloc(domain, typ, protocol, s);
	if (fd < 0) {
		lwip_close(s);
		errno = ENFILE;
		return -1;
	}
	if (type & SOCK_NONBLOCK) {
		if (lwip_fcntl(s, LW_F_SETFL, LW_O_NONBLOCK) == 0)
			g_netfd[fd - NET_FD_BASE].nonblock = 1;
	}
	return fd;
}

/*
 * Called from glue_ipc.c's VFS-hook delegation (close() itself is owned
 * by the VFS).  Returns 1 with *rc set when fd is in the socket space.
 */
int hontoh_net_close(int fd, int *rc)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d) {
		if (net_in_range(fd)) {
			errno = EBADF;
			*rc = -1;
			return 1;
		}
		return 0;
	}
	*rc = lwip_close(d->s);
	if (*rc == 0)
		memset(d, 0, sizeof(*d));	/* keep on failure: retryable */
	return 1;
}

/* ---- connection oriented calls --------------------------------------------------- */

int bind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_bind(d->s, addr, addrlen);
}

int listen(int fd, int backlog)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_listen(d->s, backlog);
}

int accept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	return accept4(fd, addr, addrlen, 0);
}

int accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
	struct net_fd *d = net_fd_of(fd);
	int s, nfd;

	if (!d)
		return net_not_socket(fd);
	if (flags & ~(int)(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
		errno = EINVAL;
		return -1;
	}
	/* Zero the buffer first: lwIP writes the family as one byte and the
	 * POSIX reader wants a clean two-byte family. */
	if (addr && addrlen && *addrlen > 0)
		memset(addr, 0, *addrlen);
	s = lwip_accept(d->s, addr, addrlen);
	if (s < 0)
		return -1;
	nfd = netfd_alloc(d->domain, d->type, d->protocol, s);
	if (nfd < 0) {
		lwip_close(s);
		errno = ENFILE;
		return -1;
	}
	if (flags & SOCK_NONBLOCK) {
		if (lwip_fcntl(s, LW_F_SETFL, LW_O_NONBLOCK) == 0)
			g_netfd[nfd - NET_FD_BASE].nonblock = 1;
	}
	return nfd;
}

int connect(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_connect(d->s, addr, addrlen);
}

int shutdown(int fd, int how)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_shutdown(d->s, how);
}

/* ---- name / option calls ------------------------------------------------------------ */

int getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	if (addr && addrlen && *addrlen > 0)
		memset(addr, 0, *addrlen);
	return lwip_getsockname(d->s, addr, addrlen);
}

int getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	if (addr && addrlen && *addrlen > 0)
		memset(addr, 0, *addrlen);
	return lwip_getpeername(d->s, addr, addrlen);
}

/* glibc option level -> lwIP level.  IPPROTO_IP/TCP/RAW/ICMPV6 share the
 * numbers; SOL_SOCKET differs (0xffff on MIPS, 1 on x86, 0xfff in lwIP). */
static int sockopt_level(int level)
{
	if (level == SOL_SOCKET)
		return LW_SOL_SOCKET;
	return level;
}

/* glibc option name -> lwIP option name for one level; -1 = not
 * supported by lwIP at all (ENOPROTOOPT is the honest answer). */
static int sockopt_optname(int level, int optname)
{
	if (level == SOL_SOCKET) {
		switch (optname) {
		case SO_ACCEPTCONN:	return LW_SO_ACCEPTCONN;
		case SO_REUSEADDR:	return LW_SO_REUSEADDR;
		case SO_KEEPALIVE:	return LW_SO_KEEPALIVE;
		case SO_DONTROUTE:	return LW_SO_DONTROUTE;
		case SO_BROADCAST:	return LW_SO_BROADCAST;
		case SO_LINGER:		return LW_SO_LINGER;
		case SO_OOBINLINE:	return LW_SO_OOBINLINE;
		case SO_REUSEPORT:	return LW_SO_REUSEPORT;
		case SO_SNDBUF:		return LW_SO_SNDBUF;
		case SO_RCVBUF:		return LW_SO_RCVBUF;
		case SO_SNDLOWAT:	return LW_SO_SNDLOWAT;
		case SO_RCVLOWAT:	return LW_SO_RCVLOWAT;
		case SO_SNDTIMEO:	return LW_SO_SNDTIMEO;
		case SO_RCVTIMEO:	return LW_SO_RCVTIMEO;
		case SO_ERROR:		return LW_SO_ERROR;
		case SO_TYPE:		return LW_SO_TYPE;
#ifdef SO_NO_CHECK
		case SO_NO_CHECK:	return LW_SO_NO_CHECK;
#endif
#ifdef SO_BINDTODEVICE
		case SO_BINDTODEVICE:	return LW_SO_BINDTODEVICE;
#endif
		default:		return -1;
		}
	}
	if (level == IPPROTO_TCP) {
		switch (optname) {
		case TCP_NODELAY:	return LW_TCP_NODELAY;
#ifdef TCP_KEEPALIVE
		case TCP_KEEPALIVE:	return LW_TCP_KEEPALIVE;
#endif
		case TCP_KEEPIDLE:	return LW_TCP_KEEPIDLE;
		case TCP_KEEPINTVL:	return LW_TCP_KEEPINTVL;
		case TCP_KEEPCNT:	return LW_TCP_KEEPCNT;
		default:		return -1;
		}
	}
	if (level == IPPROTO_IP) {
		switch (optname) {
		case IP_TOS:		return LW_IP_TOS;
		case IP_TTL:		return LW_IP_TTL;
		case IP_MULTICAST_IF:	return LW_IP_MULTICAST_IF;
		case IP_MULTICAST_TTL:	return LW_IP_MULTICAST_TTL;
		case IP_MULTICAST_LOOP:	return LW_IP_MULTICAST_LOOP;
		case IP_ADD_MEMBERSHIP:	return LW_IP_ADD_MEMBERSHIP;
		case IP_DROP_MEMBERSHIP: return LW_IP_DROP_MEMBERSHIP;
		default:		return -1;
		}
	}
#ifdef IPV6_V6ONLY
	if (level == IPPROTO_IPV6) {
		switch (optname) {
		case IPV6_V6ONLY:	return LW_IPV6_V6ONLY;
#ifdef IPV6_JOIN_GROUP
		case IPV6_JOIN_GROUP:	return LW_IPV6_JOIN_GROUP;
#endif
#ifdef IPV6_LEAVE_GROUP
		case IPV6_LEAVE_GROUP:	return LW_IPV6_LEAVE_GROUP;
#endif
		default:		return -1;
		}
	}
#endif
	return optname;		/* other levels: same numbers both sides */
}

int getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
	struct net_fd *d = net_fd_of(fd);
	int lo;

	if (!d)
		return net_not_socket(fd);
	lo = sockopt_optname(level, optname);
	if (lo < 0) {
		errno = ENOPROTOOPT;
		return -1;
	}
	return lwip_getsockopt(d->s, sockopt_level(level), lo, optval, optlen);
}

int setsockopt(int fd, int level, int optname, const void *optval,
	       socklen_t optlen)
{
	struct net_fd *d = net_fd_of(fd);
	int lo;

	if (!d)
		return net_not_socket(fd);
	lo = sockopt_optname(level, optname);
	if (lo < 0) {
		errno = ENOPROTOOPT;
		return -1;
	}
	return lwip_setsockopt(d->s, sockopt_level(level), lo, optval, optlen);
}

/* ---- data transfer -------------------------------------------------------------------- */

/* glibc MSG_* bits -> lwIP MSG_* bits.  Flags lwIP does not know
 * (MSG_WAITALL, MSG_DONTROUTE, MSG_TRUNC, control-data flags, ...) are
 * dropped: recv may return short, which callers must handle anyway. */
static int msg_flags_to_lwip(int flags)
{
	int out = 0;

	if (flags & MSG_PEEK)
		out |= LW_MSG_PEEK;
	if (flags & MSG_DONTWAIT)
		out |= LW_MSG_DONTWAIT;
#ifdef MSG_MORE
	if (flags & MSG_MORE)
		out |= LW_MSG_MORE;
#endif
#ifdef MSG_NOSIGNAL
	if (flags & MSG_NOSIGNAL)
		out |= LW_MSG_NOSIGNAL;
#endif
#ifdef MSG_OOB
	if (flags & MSG_OOB)
		out |= LW_MSG_OOB;
#endif
	return out;
}

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_send(d->s, buf, len, msg_flags_to_lwip(flags));
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
	       const struct sockaddr *addr, socklen_t addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_sendto(d->s, buf, len, msg_flags_to_lwip(flags),
			   addr, addrlen);
}

ssize_t recv(int fd, void *buf, size_t len, int flags)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	return lwip_recv(d->s, buf, len, msg_flags_to_lwip(flags));
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
		 struct sockaddr *addr, socklen_t *addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	if (addr && addrlen && *addrlen > 0)
		memset(addr, 0, *addrlen);
	return lwip_recvfrom(d->s, buf, len, msg_flags_to_lwip(flags),
			     addr, addrlen);
}

/* msghdr translation: glibc's layout differs from lwIP's (msg_iovlen is
 * size_t on 64-bit glibc, int in lwIP).  The iov arrays are copied too
 * (same element layout, but the arrays are malloc'd by glibc callers and
 * lwIP walks its own type). */
#define MSGHDR_IOV_STACK	8

struct msghdr_lw {
	struct lwip_msghdr lm;
	struct lwip_iovec stack_iov[MSGHDR_IOV_STACK];
	struct lwip_iovec *iov;
};

static int msghdr_to_lwip(const struct msghdr *m, int flags,
			  struct msghdr_lw *out){
	nfds_t i;

	memset(out, 0, sizeof(*out));
	out->lm.msg_name = m->msg_name;
	out->lm.msg_namelen = m->msg_namelen;
	out->lm.msg_control = m->msg_control;
	out->lm.msg_controllen = (socklen_t)m->msg_controllen;
	out->lm.msg_iovlen = (m->msg_iovlen > INT32_MAX)
			     ? INT32_MAX : (int)m->msg_iovlen;
	if (out->lm.msg_iovlen <= 0)
		return 0;
	if ((size_t)out->lm.msg_iovlen <= MSGHDR_IOV_STACK) {
		out->iov = out->stack_iov;
	} else {
		out->iov = (struct lwip_iovec *)
			malloc(sizeof(struct lwip_iovec) *
			       (size_t)out->lm.msg_iovlen);
		if (!out->iov)
			return -1;
	}
	for (i = 0; i < (nfds_t)out->lm.msg_iovlen; i++) {
		out->iov[i].iov_base = m->msg_iov[i].iov_base;
		out->iov[i].iov_len = m->msg_iov[i].iov_len;
	}
	out->lm.msg_iov = out->iov;
	out->lm.msg_flags = msg_flags_to_lwip(flags);
	return 0;
}

static void msghdr_lw_done(struct msghdr_lw *w)
{
	if (w->iov != w->stack_iov)
		free(w->iov);
}

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags)
{
	struct net_fd *d = net_fd_of(fd);
	struct msghdr_lw w;
	ssize_t r;

	if (!d)
		return net_not_socket(fd);
	if (!msg) {
		errno = EFAULT;
		return -1;
	}
	if (msg->msg_control && msg->msg_controllen > 0) {
		errno = EOPNOTSUPP;	/* no ancillary data support */
		return -1;
	}
	if (msghdr_to_lwip(msg, flags, &w) != 0) {
		errno = ENOMEM;
		return -1;
	}
	r = lwip_sendmsg(d->s, &w.lm, msg_flags_to_lwip(flags));
	msghdr_lw_done(&w);
	return r;
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags)
{
	struct net_fd *d = net_fd_of(fd);
	struct msghdr_lw w;
	ssize_t r;

	if (!d)
		return net_not_socket(fd);
	if (!msg) {
		errno = EFAULT;
		return -1;
	}
	if (msghdr_to_lwip(msg, flags, &w) != 0) {
		errno = ENOMEM;
		return -1;
	}
	if (msg->msg_name && msg->msg_namelen > 0)
		memset(msg->msg_name, 0, msg->msg_namelen);
	r = lwip_recvmsg(d->s, &w.lm, msg_flags_to_lwip(flags));
	if (r >= 0) {
		nfds_t i;
		size_t done = (size_t)r;

		/* Re-shorten the caller's iov to what lwIP consumed. */
		for (i = 0; i < (nfds_t)w.lm.msg_iovlen && done > 0; i++) {
			size_t n = w.lm.msg_iov[i].iov_len;
			size_t take = n < done ? n : done;

			msg->msg_iov[i].iov_len = take;
			done -= take;
		}
		for (; i < (nfds_t)msg->msg_iovlen; i++)
			msg->msg_iov[i].iov_len = 0;
		msg->msg_flags = 0;
	}
	msghdr_lw_done(&w);
	return r;
}

/* ---- read / write / fcntl (via glue_ipc.c's VFS-hook delegation) ----------------------- */

int hontoh_net_read(int fd, void *buf, size_t count, ssize_t *out)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d) {
		if (net_in_range(fd)) {
			errno = EBADF;
			*out = -1;
			return 1;
		}
		return 0;
	}
	*out = lwip_recv(d->s, buf, count, 0);
	return 1;
}

int hontoh_net_write(int fd, const void *buf, size_t count, ssize_t *out)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d) {
		if (net_in_range(fd)) {
			errno = EBADF;
			*out = -1;
			return 1;
		}
		return 0;
	}
	*out = lwip_send(d->s, buf, count, 0);
	return 1;
}

/*
 * F_GETFL/F_SETFL (+ fd-flag no-ops) on socket fds; other commands fall
 * through to the caller's usual answer.  O_NONBLOCK is tracked per fd
 * and pushed into lwIP with its own (1) constant.
 */
int hontoh_net_fcntl(int fd, int cmd, long arg, long *out)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d) {
		if (net_in_range(fd)) {
			errno = EBADF;
			*out = -1;
			return 1;
		}
		return 0;
	}
	switch (cmd) {
	case F_GETFL:
		*out = O_RDWR | (d->nonblock ? O_NONBLOCK : 0);
		return 1;
	case F_SETFL: {
		int on = (arg & O_NONBLOCK) != 0;
		int rc = lwip_fcntl(d->s, LW_F_SETFL,
				    on ? LW_O_NONBLOCK : 0);

		if (rc == 0) {
			d->nonblock = (uint8_t)on;
			*out = 0;
		} else {
			*out = -1;	/* errno set by lwIP */
		}
		return 1;
	}
	case F_GETFD:
	case F_SETFD:
		*out = 0;	/* no fd-flag table; nothing inherits */
		return 1;
	default:
		return 0;
	}
}

/* ---- poll() probe (glue_ipc.c consults this for the net fd range) ------------------------ */

int hontoh_net_poll_probe(int fd, short events, short *revents)
{
	struct net_fd *d;
	struct lwip_pollfd pf;
	short lw_ev = 0, lw_re;
	int rc;

	if (!net_in_range(fd))
		return 0;		/* not a socket fd space */
	d = net_fd_of(fd);
	if (!d) {
		*revents = POLLNVAL;
		return 1;
	}
	if (events & POLLIN)
		lw_ev |= LW_POLLIN;
	if (events & POLLOUT)
		lw_ev |= LW_POLLOUT;
	memset(&pf, 0, sizeof(pf));
	pf.fd = d->s;
	pf.events = lw_ev;
	rc = lwip_poll(&pf, 1, 0);	/* non-blocking readiness probe */
	if (rc < 0) {
		*revents = POLLNVAL;	/* closed under us / EBADF */
		return 1;
	}
	lw_re = pf.revents;
	*revents = 0;
	if (lw_re & (LW_POLLIN | LW_POLLRDNORM))
		*revents |= POLLIN;
	if (lw_re & (LW_POLLOUT | LW_POLLWRNORM))
		*revents |= POLLOUT;
	if (lw_re & LW_POLLERR)
		*revents |= POLLERR;
	if (lw_re & LW_POLLHUP)
		*revents |= POLLHUP;
	if (lw_re & LW_POLLNVAL)
		*revents = POLLNVAL;
	return 1;
}

/* ---- inet address conversion ---------------------------------------------------------------- */

/*
 * Full BSD inet_aton: 1..4 parts, each decimal, octal (leading 0) or hex
 * (0x prefix).  Parts before the last are single bytes; the last part
 * fills the remaining bytes of the address (a.b.c = a.b.c as two bytes
 * above b, and a alone is the whole address).
 */
static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int inet_aton(const char *cp, struct in_addr *addr)
{
	unsigned long parts[4];
	int n = 0, i;
	uint32_t out = 0;

	if (!cp || !*cp)
		return 0;
	for (;;) {
		const char *p = cp;
		unsigned long v = 0;
		int base = 10;

		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
		    hexval(p[2]) >= 0) {
			p += 2;
			base = 16;
		} else if (p[0] == '0' && p[1] >= '0' && p[1] <= '7') {
			base = 8;
		}
		for (;;) {
			int c = *p;
			int dv = hexval(c);

			if (dv < 0 || dv >= base)
				break;
			v = v * (unsigned long)base + (unsigned long)dv;
			if (v > 0xffffffffUL)
				return 0;
			p++;
		}
		if (p == cp)
			return 0;	/* no digits in this part */
		parts[n++] = v;
		if (*p == '\0')
			break;
		if (*p != '.' || n == 4)
			return 0;
		cp = p + 1;
		if (!*cp)
			return 0;	/* trailing dot */
	}
	/* Parts before the last must fit one byte; the last fills the rest. */
	for (i = 0; i < n; i++) {
		if (i < n - 1) {
			if (parts[i] > 255)
				return 0;
			out = (out << 8) | (uint32_t)parts[i];
		} else {
			unsigned long room =
				(n == 4) ? 255 :
				(unsigned long)((1UL << (8 * (4 - (n - 1)))) - 1);

			if (parts[i] > room)
				return 0;
			out = (out << (8 * (4 - (n - 1)))) |
			      (uint32_t)parts[i];
		}
	}
	if (addr)
		addr->s_addr = htonl(out);
	return 1;
}

in_addr_t inet_addr(const char *cp)
{
	struct in_addr a;

	if (inet_aton(cp, &a))
		return a.s_addr;
	return INADDR_NONE;
}

/* ---- inet_pton / inet_ntop --------------------------------------------------------------------- */

static int pton_v4(const char *src, uint8_t out[4])
{
	int i;

	for (i = 0; i < 4; i++) {
		int v = 0, digits = 0;

		while (*src >= '0' && *src <= '9') {
			v = v * 10 + (*src - '0');
			if (++digits > 3 || v > 255)
				return 0;
			src++;
		}
		if (digits == 0)
			return 0;
		out[i] = (uint8_t)v;
		if (i < 3) {
			if (*src != '.')
				return 0;
			src++;
		}
	}
	return *src == '\0';
}

static int pton_v6(const char *src, uint8_t out[16])
{
	uint8_t tmp[16];
	int groups[8], ng = 0, dbl = -1, i;
	const char *p = src;

	memset(tmp, 0, sizeof(tmp));
	if (!*p)
		return 0;
	if (p[0] == ':' && p[1] != ':')
		return 0;
	if (p[0] == ':')
		p++;			/* leading "::" */
	while (*p) {
		/* An embedded IPv4 tail is always the last piece and holds
		 * no colon (RFC 4291: x::x:x.x.x.x). */
		if (strchr(p, ':') == NULL && strchr(p, '.') != NULL) {
			uint8_t v4[4];

			if (pton_v4(p, v4) != 1 || ng > 6)
				return 0;
			groups[ng++] = (v4[0] << 8) | v4[1];
			groups[ng++] = (v4[2] << 8) | v4[3];
			break;		/* the tail is the whole rest */
		}
		if (*p == ':') {
			if (dbl >= 0)
				return 0;	/* second "::" */
			dbl = ng;
			p++;
			if (!*p)
				break;
			continue;
		}
		{
			int v = 0, digits = 0;

			while (*p && *p != ':') {
				int c;

				if (*p >= '0' && *p <= '9')
					c = *p - '0';
				else if (*p >= 'a' && *p <= 'f')
					c = *p - 'a' + 10;
				else if (*p >= 'A' && *p <= 'F')
					c = *p - 'A' + 10;
				else
					break;
				v = v * 16 + c;
				if (++digits > 4)
					return 0;
				p++;
			}
			if (digits == 0)
				return 0;
			if (ng >= 8)
				return 0;
			groups[ng++] = v;
			if (!*p)
				break;
			if (*p != ':')
				return 0;
			p++;
		}
	}
	if (dbl < 0 && ng != 8)
		return 0;
	if (dbl >= 0 && ng > 8)
		return 0;
	{
		int left = dbl < 0 ? ng : dbl;

		for (i = 0; i < left; i++) {
			tmp[i * 2] = (uint8_t)(groups[i] >> 8);
			tmp[i * 2 + 1] = (uint8_t)groups[i];
		}
		if (dbl >= 0) {
			int right = ng - left;
			int off = 16 - right * 2;

			for (i = 0; i < right; i++) {
				tmp[off + i * 2] =
					(uint8_t)(groups[left + i] >> 8);
				tmp[off + i * 2 + 1] =
					(uint8_t)groups[left + i];
			}
		}
	}
	memcpy(out, tmp, 16);
	return 1;
}

int inet_pton(int af, const char *src, void *dst)
{
	if (!src || !dst) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	switch (af) {
	case AF_INET:
		return pton_v4(src, (uint8_t *)dst);
	case AF_INET6:
		return pton_v6(src, (uint8_t *)dst);
	default:
		errno = EAFNOSUPPORT;
		return -1;
	}
}

static const char *ntop_v4(const uint8_t in[4], char *dst, size_t cap)
{
	snprintf(dst, cap, "%u.%u.%u.%u",
		 in[0], in[1], in[2], in[3]);
	return dst;
}

static const char *ntop_v6(const uint8_t in[16], char *dst, size_t cap)
{
	int best = -1, bestlen = 0, cur = -1, curlen = 0, i, after_dd = 0;
	size_t o = 0;

	/* Longest run of zero groups (>= 2) becomes "::" (RFC 5952). */
	for (i = 0; i < 8; i++) {
		if (in[i * 2] == 0 && in[i * 2 + 1] == 0) {
			if (cur < 0)
				cur = i;
			curlen++;
			if (curlen > bestlen) {
				bestlen = curlen;
				best = cur;
			}
		} else {
			cur = -1;
			curlen = 0;
		}
	}
	if (bestlen < 2)
		best = -1;
	for (i = 0; i < 8; i++) {
		if (i == best) {
			o += (size_t)snprintf(dst + o, cap - o, "::");
			after_dd = 1;
			i += bestlen - 1;
			continue;
		}
		o += (size_t)snprintf(dst + o, cap - o, "%s%x",
				      (o && !after_dd) ? ":" : "",
				      (unsigned)(in[i * 2] << 8 | in[i * 2 + 1]));
		after_dd = 0;
	}
	return dst;
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
	if (!src || !dst || size == 0) {
		errno = ENOSPC;
		return NULL;
	}
	switch (af) {
	case AF_INET:
		if (size < 16) {
			errno = ENOSPC;
			return NULL;
		}
		return ntop_v4((const uint8_t *)src, dst, size);
	case AF_INET6:
		if (size < 46) {
			errno = ENOSPC;
			return NULL;
		}
		return ntop_v6((const uint8_t *)src, dst, size);
	default:
		errno = EAFNOSUPPORT;
		return NULL;
	}
}

/* ---- getaddrinfo / freeaddrinfo ------------------------------------------------------------------ */

#define AI_KNOWN_FLAGS (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | \
			AI_V4MAPPED | AI_ALL | AI_ADDRCONFIG | AI_NUMERICSERV)

static struct addrinfo *ai_alloc(int family, int socktype, int protocol,
				 const void *addr, socklen_t addrlen,
				 const char *canon)
{
	struct addrinfo *ai = calloc(1, sizeof(*ai));

	if (!ai)
		return NULL;
	ai->ai_addr = calloc(1, addrlen);
	if (!ai->ai_addr) {
		free(ai);
		return NULL;
	}
	memcpy(ai->ai_addr, addr, addrlen);
	ai->ai_addrlen = addrlen;
	ai->ai_family = family;
	ai->ai_socktype = socktype;
	ai->ai_protocol = protocol;
	if (canon) {
		ai->ai_canonname = strdup(canon);
		if (!ai->ai_canonname) {
			free(ai->ai_addr);
			free(ai);
			return NULL;
		}
	}
	return ai;
}

void freeaddrinfo(struct addrinfo *res)
{
	while (res) {
		struct addrinfo *next = res->ai_next;

		free(res->ai_canonname);
		free(res->ai_addr);
		free(res);
		res = next;
	}
}

static int gai_port(const char *service)
{
	int port = 0, digits = 0;

	if (!service)
		return 0;
	while (*service >= '0' && *service <= '9') {
		port = port * 10 + (*service - '0');
		digits++;
		if (port > 65535)
			return -1;
		service++;
	}
	if (digits == 0 || *service != '\0')
		return -1;		/* non-numeric (or out of range) */
	return port;
}

/* Try the node as a numeric address.  Returns 0 with *res set, EAI_MEMORY
 * on allocation failure, GAI_NOT_NUMERIC when the node is not numeric.
 * (EAI_* codes are negative in glibc, so a positive sentinel is safe.) */
#define GAI_NOT_NUMERIC 1
static int gai_numeric(const char *node, int family, int socktype, int protocol,
		       struct addrinfo **res)
{
	struct addrinfo *ai;
	struct in_addr a4;

	if (family != AF_INET6 && inet_aton(node, &a4)) {
		struct sockaddr_in s4;

		memset(&s4, 0, sizeof(s4));
		s4.sin_family = AF_INET;
		s4.sin_addr = a4;
		ai = ai_alloc(AF_INET, socktype, protocol, &s4, sizeof(s4),
			      NULL);
		if (!ai)
			return EAI_MEMORY;
		*res = ai;
		return 0;
	}
	{
		struct sockaddr_in6 s6;
		uint8_t raw[16];

		memset(&s6, 0, sizeof(s6));
		if (family != AF_INET && inet_pton(AF_INET6, node, raw) == 1) {
			s6.sin6_family = AF_INET6;
			memcpy(&s6.sin6_addr, raw, 16);
			ai = ai_alloc(AF_INET6, socktype, protocol, &s6,
				      sizeof(s6), NULL);
			if (!ai)
				return EAI_MEMORY;
			*res = ai;
			return 0;
		}
	}
	return GAI_NOT_NUMERIC;		/* not numeric */
}

/* lwIP netdb EAI codes (200..204) -> glibc EAI codes.  lwIP answers
 * EAI_FAIL for every DNS failure (no server, timeout, NXDOMAIN); EAI_AGAIN
 * is the closest glibc answer ("try again"), matching a temporary
 * resolver outage. */
static int lwip_eai_to_glibc(int e)
{
	switch (e) {
	case LWIP_EAI_NONAME:	return EAI_NONAME;
	case LWIP_EAI_SERVICE:	return EAI_SERVICE;
	case LWIP_EAI_FAIL:	return EAI_AGAIN;
	case LWIP_EAI_MEMORY:	return EAI_MEMORY;
	case LWIP_EAI_FAMILY:	return EAI_FAMILY;
	default:		return EAI_FAIL;
	}
}

/* Resolve a name through the lwIP resolver (DNS) and build the glibc
 * result chain.  Blocks until lwIP's DNS answers or its retry timers
 * expire (DNS_TMR_INTERVAL * DNS_MAX_RETRIES per server, seconds). */
static int gai_dns(const char *node, const char *service, int family,
		   int socktype, int protocol, int port, struct addrinfo **res)
{
	struct addrinfo hints, *lwres = NULL, *p, *head = NULL, **tail = &head;
	int rc, port_out;

	if (hontoh_net_ensure() != 0)
		return EAI_AGAIN;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = family;
	hints.ai_socktype = socktype;
	hints.ai_protocol = protocol;
	rc = lwip_getaddrinfo(node, service, &hints, &lwres);
	if (rc != 0)
		return lwip_eai_to_glibc(rc);

	port_out = port;
	for (p = lwres; p; p = p->ai_next) {
		struct addrinfo *ai;

		/* Honour the requested family strictly (no v4-mapped
		 * synthesis; documented in NETWORK.md). */
		if (family == AF_INET && p->ai_family != AF_INET)
			continue;
		if (family == AF_INET6 && p->ai_family != AF_INET6)
			continue;
		if (p->ai_family == AF_INET) {
			struct sockaddr_in s4;

			if (p->ai_addrlen < sizeof(s4))
				continue;
			memcpy(&s4, p->ai_addr, sizeof(s4));
			s4.sin_port = (in_port_t)htons((uint16_t)port_out);
			ai = ai_alloc(AF_INET, p->ai_socktype ? p->ai_socktype
				      : socktype, protocol, &s4, sizeof(s4),
				      NULL);
		} else if (p->ai_family == AF_INET6) {
			struct sockaddr_in6 s6;

			if (p->ai_addrlen < sizeof(s6))
				continue;
			memcpy(&s6, p->ai_addr, sizeof(s6));
			s6.sin6_port = (in_port_t)htons((uint16_t)port_out);
			ai = ai_alloc(AF_INET6, p->ai_socktype ? p->ai_socktype
				      : socktype, protocol, &s6, sizeof(s6),
				      NULL);
		} else {
			continue;
		}
		if (!ai) {
			freeaddrinfo(head);
			lwip_freeaddrinfo(lwres);
			return EAI_MEMORY;
		}
		*tail = ai;
		tail = &ai->ai_next;
	}
	lwip_freeaddrinfo(lwres);
	if (!head)
		return EAI_NONAME;	/* family filter dropped everything */
	*res = head;
	return 0;
}

int getaddrinfo(const char *node, const char *service,
		const struct addrinfo *hints, struct addrinfo **res)
{
	int family, socktype, protocol, port, flags;

	if (!res)
		return EAI_FAIL;
	*res = NULL;

	family = hints ? hints->ai_family : AF_UNSPEC;
	socktype = hints ? hints->ai_socktype : 0;
	protocol = hints ? hints->ai_protocol : 0;
	flags = hints ? hints->ai_flags : 0;
	if (flags & ~AI_KNOWN_FLAGS)
		return EAI_BADFLAGS;
	if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6)
		return EAI_FAMILY;
	if (socktype == 0) {
		socktype = SOCK_STREAM;
		protocol = IPPROTO_TCP;
	} else if (protocol == 0) {
		protocol = socktype == SOCK_DGRAM ? IPPROTO_UDP :
			   socktype == SOCK_STREAM ? IPPROTO_TCP : 0;
	}
	port = gai_port(service);
	if (port < 0)
		return EAI_SERVICE;	/* /etc/services does not exist here */

	if (!node || !node[0]) {
		/* AI_PASSIVE: the any address; otherwise loopback.  Both
		 * work without the stack - they never leave the machine. */
		int passive = (flags & AI_PASSIVE) != 0;
		struct sockaddr_in s4;
		struct addrinfo *ai;

		memset(&s4, 0, sizeof(s4));
		s4.sin_family = AF_INET;
		s4.sin_port = (in_port_t)htons((uint16_t)port);
		s4.sin_addr.s_addr = passive ? INADDR_ANY :
					       htonl(INADDR_LOOPBACK);
		ai = ai_alloc(AF_INET, socktype, protocol, &s4, sizeof(s4),
			      (flags & AI_CANONNAME) ? "localhost" : NULL);
		if (!ai)
			return EAI_MEMORY;
		*res = ai;
		return 0;
	}

	{
		struct addrinfo *ai = NULL;
		int rc = gai_numeric(node, family, socktype, protocol, &ai);

		if (rc == 0) {
			if (ai->ai_family == AF_INET) {
				((struct sockaddr_in *)ai->ai_addr)->sin_port =
					(in_port_t)htons((uint16_t)port);
			} else {
				((struct sockaddr_in6 *)ai->ai_addr)->sin6_port =
					(in_port_t)htons((uint16_t)port);
			}
			*res = ai;
			return 0;
		}
		if (rc != GAI_NOT_NUMERIC)
			return rc;
	}
	/* Not numeric: DNS, if the stack is up. */
	if (flags & AI_NUMERICHOST)
		return EAI_NONAME;
	return gai_dns(node, service, family, socktype, protocol, port, res);
}

/* ---- getifaddrs / freeifaddrs ----------------------------------------------------------------------- */

int getifaddrs(struct ifaddrs **ifap)
{
	struct hontoh_ifaddr_entry snap[HONTOH_NET_SNAP_MAX];
	int n;

	if (!ifap) {
		errno = EINVAL;
		return -1;
	}
	/* With the stack up, report the real lwIP netif list (loopback
	 * included - lwIP creates it during tcpip_init). */
	if (hontoh_net_ensure() == 0) {
		n = hontoh_net_getifaddrs(snap, (int)(
			    sizeof(snap) / sizeof(snap[0])));
		if (n > 0) {
			struct ifaddrs *ihead = NULL, **itail = &ihead;
			int i;

			for (i = 0; i < n; i++) {
				struct ifaddrs *ifa;
				struct sockaddr_in *addr, *mask;
				char *name;

				ifa = calloc(1, sizeof(*ifa));
				addr = calloc(1, sizeof(*addr));
				mask = calloc(1, sizeof(*mask));
				name = strdup(snap[i].name);
				if (!ifa || !addr || !mask || !name) {
					free(ifa);
					free(addr);
					free(mask);
					free(name);
					goto fail_list;
				}
				addr->sin_family = AF_INET;
				memcpy(&addr->sin_addr, snap[i].addr, 4);
				mask->sin_family = AF_INET;
				memcpy(&mask->sin_addr, snap[i].mask, 4);
				ifa->ifa_name = name;
				ifa->ifa_flags = IFF_UP | IFF_RUNNING |
						 IFF_MULTICAST;
				if (snap[i].flags & (1 << 2))
					ifa->ifa_flags |= IFF_LOOPBACK;
				if (snap[i].flags & (1 << 3))
					ifa->ifa_flags |= IFF_BROADCAST;
				ifa->ifa_addr = (struct sockaddr *)addr;
				ifa->ifa_netmask = (struct sockaddr *)mask;
				*itail = ifa;
				itail = &ifa->ifa_next;
			}
			*ifap = ihead;
			return 0;
fail_list:
			freeifaddrs(ihead);
			errno = ENOMEM;
			return -1;
		}
		if (n == 0) {
			*ifap = NULL;
			return 0;
		}
		/* fall through to the offline loopback report */
	}

	/* Stack down: "this host exists, no routes". */
	{
		struct ifaddrs *ifa = calloc(1, sizeof(*ifa));
		struct sockaddr_in *addr, *mask;
		char *name;

		if (!ifa) {
			errno = ENOMEM;
			return -1;
		}
		addr = calloc(1, sizeof(*addr));
		mask = calloc(1, sizeof(*mask));
		name = strdup("lo");
		if (!addr || !mask || !name) {
			free(addr);
			free(mask);
			free(name);
			free(ifa);
			errno = ENOMEM;
			return -1;
		}
		addr->sin_family = AF_INET;
		addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		mask->sin_family = AF_INET;
		mask->sin_addr.s_addr = htonl(0xff000000u);	/* /8 */
		ifa->ifa_next = NULL;
		ifa->ifa_name = name;
		ifa->ifa_flags = IFF_UP | IFF_RUNNING | IFF_LOOPBACK;
		ifa->ifa_addr = (struct sockaddr *)addr;
		ifa->ifa_netmask = (struct sockaddr *)mask;
		ifa->ifa_ifu.ifu_dstaddr = NULL;
		ifa->ifa_data = NULL;
		*ifap = ifa;
		return 0;
	}
}

void freeifaddrs(struct ifaddrs *ifa)
{
	while (ifa) {
		struct ifaddrs *next = ifa->ifa_next;

		free(ifa->ifa_name);
		free(ifa->ifa_addr);
		free(ifa->ifa_netmask);
		free(ifa);
		ifa = next;
	}
}

/* ---- resolver control -------------------------------------------------------------------------- */

int __res_init(void)
{
	/* lwIP owns the resolver; there is no glibc res_state to set up. */
	return 0;
}
