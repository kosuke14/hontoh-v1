/*
 * Hontoh RTOS player glue - the POSIX socket API surface, honestly offline.
 *
 * The player was written against a Linux board with a working TCP/IP
 * stack: it opens sockets for streaming, DLNA, AirPlay, mDNS, the web
 * transfer UI and the TLS layer.  This platform has no TCP/IP stack wired
 * in yet, and faking one would make every caller believe bytes are
 * flowing.  So the socket API here is real code with one honest twist:
 * the actual protocol work sits behind the hontoh_net_ops vtable, which
 * is NULL until a stack (lwIP or the native Ingenic MAC driver) is
 * integrated and calls hontoh_net_register().
 *
 * With no stack registered:
 *   - socket() fails: ENETDOWN for AF_INET/AF_INET6 (the stack is down),
 *     EAFNOSUPPORT for AF_UNIX/AF_NETLINK/AF_BLUETOOTH and anything else
 *     (no such address family on this machine).  Callers log and fall
 *     back, exactly as they do for a missing Linux interface.
 *   - getaddrinfo() resolves numeric addresses (AI_NUMERICHOST works,
 *     and numerics are always tried first like Linux) but any name that
 *     would need DNS answers EAI_AGAIN; non-numeric service names
 *     answer EAI_SERVICE.
 *   - getifaddrs() reports the loopback interface (127.0.0.1/8, up,
 *     running, loopback) so callers see a consistent "this host exists,
 *     no routes" picture; with a stack it forwards to the stack.
 *   - every other socket call answers EBADF/ENOTSOCK for descriptors it
 *     does not own: with socket() always failing there are no socket
 *     fds, so nothing can slip through as a fake success.
 *
 * lwIP integration hook: implement the vtable below over lwIP sockets
 * (or a native stack), call hontoh_net_register(&ops) once at boot, and
 * every function in this file starts forwarding.  The fd space for
 * sockets is 8192..8255, well above the VFS maximum (63) and the device
 * descriptors (64..87); poll() asks hontoh_net_poll_probe() about that
 * range.  A stack that has its own fd notion only needs the vtable's
 * poll_probe to classify them.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <stdio.h>

/* ---- the stack hook --------------------------------------------------------- */

/*
 * One function pointer per POSIX socket call this file exposes (plus the
 * poll() probe and the resolver/iface helpers).  All are optional in the
 * sense that a stack should provide all of them; NULL entries make the
 * corresponding call fail with ENOSYS.
 */
struct hontoh_net_ops {
	int (*socket)(int domain, int type, int protocol);
	int (*close)(int fd);
	int (*bind)(int fd, const struct sockaddr *addr, socklen_t addrlen);
	int (*listen)(int fd, int backlog);
	int (*accept4)(int fd, struct sockaddr *addr, socklen_t *addrlen,
		       int flags);
	int (*connect)(int fd, const struct sockaddr *addr, socklen_t addrlen);
	int (*shutdown)(int fd, int how);
	int (*getsockname)(int fd, struct sockaddr *addr, socklen_t *addrlen);
	int (*getpeername)(int fd, struct sockaddr *addr, socklen_t *addrlen);
	int (*getsockopt)(int fd, int level, int optname, void *optval,
			  socklen_t *optlen);
	int (*setsockopt)(int fd, int level, int optname, const void *optval,
			  socklen_t optlen);
	ssize_t (*send)(int fd, const void *buf, size_t len, int flags);
	ssize_t (*sendto)(int fd, const void *buf, size_t len, int flags,
			  const struct sockaddr *addr, socklen_t addrlen);
	ssize_t (*recv)(int fd, void *buf, size_t len, int flags);
	ssize_t (*recvfrom)(int fd, void *buf, size_t len, int flags,
			    struct sockaddr *addr, socklen_t *addrlen);
	ssize_t (*recvmsg)(int fd, struct msghdr *msg, int flags);
	ssize_t (*sendmsg)(int fd, const struct msghdr *msg, int flags);
	/* poll() classification: 1 with *revents set when fd is a socket. */
	int (*poll_probe)(int fd, short events, short *revents);
	int (*getifaddrs)(struct ifaddrs **ifap);
	void (*freeifaddrs)(struct ifaddrs *ifa);
	int (*getaddrinfo)(const char *node, const char *service,
			   const struct addrinfo *hints, struct addrinfo **res);
	void (*freeaddrinfo)(struct addrinfo *res);
};

/*
 * NULL until a TCP/IP stack registers.  The definition lives here so the
 * image has exactly one owner of the hook; the stack calls
 * hontoh_net_register() from its init.
 */
const struct hontoh_net_ops *hontoh_net_if;

void hontoh_net_register(const struct hontoh_net_ops *ops)
{
	hontoh_net_if = ops;
}

/* ---- socket fd table ---------------------------------------------------------- */

#define NET_FD_BASE	8192
#define NET_FD_MAX	64

struct net_fd {
	uint8_t used;
	uint8_t domain;
	uint16_t type;
	int protocol;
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

static int net_forward0(int fd, int (*op)(int))
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!op) {
		errno = ENOSYS;
		return -1;
	}
	return op(fd);
}

/* ---- socket / close ------------------------------------------------------------ */

int socket(int domain, int type, int protocol)
{
	int fd;

	if (hontoh_net_if && hontoh_net_if->socket) {
		fd = hontoh_net_if->socket(domain, type, protocol);
		if (fd >= 0 && net_in_range(fd)) {
			g_netfd[fd - NET_FD_BASE].used = 1;
			g_netfd[fd - NET_FD_BASE].domain = (uint8_t)domain;
			g_netfd[fd - NET_FD_BASE].type = (uint16_t)type;
			g_netfd[fd - NET_FD_BASE].protocol = protocol;
		} else if (fd >= 0 && !net_in_range(fd)) {
			/* A stack must hand out fds in the net range; a
			 * stray fd is closed again rather than adopted. */
			if (hontoh_net_if->close)
				hontoh_net_if->close(fd);
			errno = EINVAL;
			return -1;
		}
		return fd;
	}
	switch (domain) {
	case AF_INET:
	case AF_INET6:
		errno = ENETDOWN;	/* no TCP/IP stack registered */
		break;
	default:			/* AF_UNIX, netlink, bluetooth, ... */
		errno = EAFNOSUPPORT;
		break;
	}
	return -1;
}

static int net_close_fd(int fd)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	if (hontoh_net_if && hontoh_net_if->close &&
	    hontoh_net_if->close(fd) != 0) {
		/* errno set by the stack */
		return -1;
	}
	memset(d, 0, sizeof(*d));
	return 0;
}

/* The VFS never routes close() to this module, so the stack's own close
 * path must call this; kept internal until then. */
__attribute__((unused)) static int net_close_public(int fd)
{
	return net_forward0(fd, net_close_fd);
}

/* ---- connection oriented calls --------------------------------------------------- */

int bind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->bind) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->bind(fd, addr, addrlen);
}

int listen(int fd, int backlog)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->listen) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->listen(fd, backlog);
}

static int net_accept(int fd, struct sockaddr *addr, socklen_t *addrlen,
		      int flags)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->accept4) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->accept4(fd, addr, addrlen, flags);
}

int accept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	return net_accept(fd, addr, addrlen, 0);
}

int accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
	return net_accept(fd, addr, addrlen, flags);
}

int connect(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->connect) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->connect(fd, addr, addrlen);
}

int shutdown(int fd, int how)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->shutdown) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->shutdown(fd, how);
}

/* ---- name / option calls ------------------------------------------------------------ */

int getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	struct net_fd *d = net_fd_of(fd);

	if (!d)
		return net_not_socket(fd);
	if (hontoh_net_if && hontoh_net_if->getsockname)
		return hontoh_net_if->getsockname(fd, addr, addrlen);
	/* An unbound tracked socket: family only, zero address - exactly
	 * what Linux answers before a bind.  (Unreachable until a stack
	 * registers, since socket() would have failed; kept for the
	 * lwIP port where a socket can exist before its bind.) */
	if (addr && addrlen && *addrlen >= sizeof(sa_family_t)) {
		memset(addr, 0, *addrlen);
		addr->sa_family = d->domain;
		*addrlen = sizeof(sa_family_t);
		return 0;
	}
	errno = EINVAL;
	return -1;
}

int getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->getsockopt) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->getsockopt(fd, level, optname, optval, optlen);
}

int setsockopt(int fd, int level, int optname, const void *optval,
	       socklen_t optlen)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->setsockopt) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->setsockopt(fd, level, optname, optval, optlen);
}

/* ---- data transfer -------------------------------------------------------------------- */

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->send) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->send(fd, buf, len, flags);
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
	       const struct sockaddr *addr, socklen_t addrlen)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->sendto) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->sendto(fd, buf, len, flags, addr, addrlen);
}

ssize_t recv(int fd, void *buf, size_t len, int flags)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->recv) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->recv(fd, buf, len, flags);
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
		 struct sockaddr *addr, socklen_t *addrlen)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->recvfrom) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->recvfrom(fd, buf, len, flags, addr, addrlen);
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags)
{
	if (!net_fd_of(fd))
		return net_not_socket(fd);
	if (!hontoh_net_if || !hontoh_net_if->recvmsg) {
		errno = ENETDOWN;
		return -1;
	}
	return hontoh_net_if->recvmsg(fd, msg, flags);
}

/* ---- poll() probe (glue_ipc.c consults this for the net fd range) ------------------------ */

int hontoh_net_poll_probe(int fd, short events, short *revents)
{
	if (!net_in_range(fd))
		return 0;		/* not a socket fd space */
	if (!net_fd_of(fd)) {
		*revents = POLLNVAL;
		return 1;
	}
	if (hontoh_net_if && hontoh_net_if->poll_probe)
		return hontoh_net_if->poll_probe(fd, events, revents);
	/* Tracked but stack-less (cannot happen today): never ready. */
	*revents = 0;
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
	if (hontoh_net_if && hontoh_net_if->freeaddrinfo) {
		hontoh_net_if->freeaddrinfo(res);
		return;
	}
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

int getaddrinfo(const char *node, const char *service,
		const struct addrinfo *hints, struct addrinfo **res)
{
	int family, socktype, protocol, port, flags;

	if (!res)
		return EAI_FAIL;
	*res = NULL;
	if (hontoh_net_if && hontoh_net_if->getaddrinfo)
		return hontoh_net_if->getaddrinfo(node, service, hints, res);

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
		 * work without a stack - they never leave the machine. */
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
	/* Not numeric: DNS would be next, and there is no resolver. */
	if (flags & AI_NUMERICHOST)
		return EAI_NONAME;
	return EAI_AGAIN;
}

/* ---- getifaddrs / freeifaddrs ----------------------------------------------------------------------- */

int getifaddrs(struct ifaddrs **ifap)
{
	if (hontoh_net_if && hontoh_net_if->getifaddrs)
		return hontoh_net_if->getifaddrs(ifap);
	if (!ifap) {
		errno = EINVAL;
		return -1;
	}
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
	if (hontoh_net_if && hontoh_net_if->freeifaddrs) {
		hontoh_net_if->freeifaddrs(ifa);
		return;
	}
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
	/* No resolver state exists: "already initialised, zero servers". */
	return 0;
}
