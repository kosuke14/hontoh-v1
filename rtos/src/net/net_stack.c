/*
 * Hontoh RTOS - lwIP stack bring-up and network interface glue.
 *
 * Owns the lazy tcpip_init() (first socket/netif call, never before the
 * kernel is running), the hontoh_netif_ops -> lwIP netif bridge, DHCP and
 * the getifaddrs snapshot.  The POSIX socket surface lives in
 * rtos/player/glue_net.c on top of this; rtos/include/hontoh/netif.h is
 * the driver-facing contract (the future Wi-Fi SDIO driver talks only to
 * that header).
 *
 * Threading: with the classic (non-core-locked) lwIP model, everything
 * that touches netif/dhcp/dns state is serialised through the tcpip task
 * via tcpip_callback(); player tasks only touch lwIP socket/netifapi
 * entry points, which do the same internally.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/socket.h>		/* AF_INET (family tag in the snapshot) */

#include "tron/tron.h"
#include "hontoh/platform.h"
#include "hontoh/netif.h"

#include "lwip/opt.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/netifapi.h"
#include "lwip/pbuf.h"
#include "lwip/ip4_addr.h"
#include "lwip/dns.h"
#include "lwip/dhcp.h"
#include "netif/etharp.h"
#include "netif/ethernet.h"
#include "lwip/ethip6.h"

/* ---- state ------------------------------------------------------------------ */

enum net_state {
	NET_DOWN = 0,		/* nothing started yet		*/
	NET_STARTING,		/* tcpip_init done, thread pending */
	NET_UP,			/* tcpip task is running	*/
	NET_FAILED,		/* start gave up (boot-time bug) */
};

#define NET_START_WAIT_MS	10000	/* per ensure() wait		*/
#define NET_START_GIVEUP_MS	15000	/* before declaring failure	*/

static volatile enum net_state g_state;
static ID g_init_sem;		/* completion semaphore for ensure() */
static uint64_t g_start_t0;	/* first ensure() timestamp, us */
static volatile int g_dns_idx;	/* index handed to net_dns_fn */

uint32_t hontoh_net_rand(void)
{
	/* OST-mixed LCG (same quality class as the player's getrandom glue);
	 * only used for TCP initial ports / ISN seasoning. */
	static uint64_t s;

	s = s * 6364136223846793005ULL + 1442695040888963407ULL;
	s ^= x1600_ost_now_us() << 17;
	return (uint32_t)((s >> 31) ^ (s >> 11));
}

/* ---- registered netifs --------------------------------------------------------- */

struct hontoh_netif {
	uint8_t used;
	uint8_t pad[3];
	int index;
	struct netif nif;	/* lwIP netif, embedded */
	const struct hontoh_netif_ops *ops;
	char name[8];
};

static struct hontoh_netif g_netifs[HONTOH_NET_MAXIF];

/* One frame scratch for the tcpip task: with the classic model the
 * linkoutput path never runs in two tasks at once. */
#define ETH_FRAME_MAX	1536
static uint8_t g_tx_scratch[ETH_FRAME_MAX];
static uint8_t g_tx_busy;

static struct hontoh_netif *netif_of(int ifindex)
{
	if (ifindex < 0 || ifindex >= HONTOH_NET_MAXIF)
		return NULL;
	if (!g_netifs[ifindex].used)
		return NULL;
	return &g_netifs[ifindex];
}

static err_t hontoh_netif_init_fn(struct netif *n);
static err_t hontoh_netif_linkoutput(struct netif *n, struct pbuf *p);
static int net_locked_call(void (*fn)(void *), void *arg, uint32_t tmo_ms);

/* ---- tcpip-context helpers -------------------------------------------------------- */

static void net_init_done_cb(void *arg)
{
	(void)arg;
	g_state = NET_UP;
	if (g_init_sem > 0)
		tk_sig_sem(g_init_sem, 1);
}

int hontoh_net_ensure(void)
{
	uint64_t now;

	if (g_state == NET_UP)
		return 0;
	if (g_state == NET_FAILED)
		return -1;
	if (!tron_kernel_ready())
		return -1;	/* sockets before the scheduler: ENETDOWN */

	now = x1600_ost_now_us();
	if (g_state == NET_DOWN) {
		T_CSEM cs;

		/* Exclusive one-shot start.  A failed lock means another
		 * task holds the CPU lock (i.e. it is mid-start): report
		 * down and let a later call proceed. */
		if (tk_loc_cpu() != E_OK)
			return -1;
		if (g_state == NET_DOWN) {
			memset(&cs, 0, sizeof(cs));
			cs.sematr = 0;
			cs.isemcnt = 0;
			cs.maxsem = 1;
			g_init_sem = tk_cre_sem(&cs);
			if (g_init_sem > 0) {
				g_start_t0 = now;
				tcpip_init(net_init_done_cb, NULL);
				g_state = NET_STARTING;
			} else {
				g_state = NET_FAILED;
			}
		}
		tk_unl_cpu();
		if (g_state != NET_STARTING)
			return -1;
	}

	/* Somebody may already be waiting; a stale timeout is harmless. */
	(void)tk_wai_sem(g_init_sem, 1, NET_START_WAIT_MS);
	if (g_state == NET_UP)
		return 0;
	if ((x1600_ost_now_us() - g_start_t0) / 1000u > NET_START_GIVEUP_MS) {
		g_state = NET_FAILED;	/* tcpip task never ran: boot bug */
		return -1;
	}
	return -1;		/* still starting; the next call re-waits */
}

static err_t hontoh_netif_init_fn(struct netif *n)
{
	struct hontoh_netif *h = (struct hontoh_netif *)n->state;

	if (!h || !h->ops)
		return ERR_ARG;
	n->name[0] = h->name[0] ? h->name[0] : 'e';
	n->name[1] = h->name[1] ? h->name[1] : 'n';
	n->mtu = 1500;
	memcpy(n->hwaddr, h->ops->mac, sizeof(n->hwaddr));
	n->hwaddr_len = sizeof(n->hwaddr);
	n->output = etharp_output;
#if LWIP_IPV6
	n->output_ip6 = ethip6_output;
#endif
	n->linkoutput = hontoh_netif_linkoutput;
	netif_set_flags(n, NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP |
			NETIF_FLAG_ETHERNET | NETIF_FLAG_IGMP |
			NETIF_FLAG_MLD6);
	return ERR_OK;
}

static err_t hontoh_netif_linkoutput(struct netif *n, struct pbuf *p)
{
	struct hontoh_netif *h = (struct hontoh_netif *)n->state;
	struct pbuf *q;
	size_t len = 0;

	if (!h || !h->ops || !h->ops->tx)
		return ERR_ARG;
	LWIP_ASSERT("hontoh netif: reentrant linkoutput", g_tx_busy == 0);
	g_tx_busy = 1;
	if (p->tot_len > ETH_FRAME_MAX) {
		g_tx_busy = 0;
		return ERR_BUF;
	}
	for (q = p; q; q = q->next) {
		if (len + q->len > ETH_FRAME_MAX) {
			g_tx_busy = 0;
			return ERR_BUF;
		}
		memcpy(g_tx_scratch + len, q->payload, q->len);
		len += q->len;
	}
	{
		int rc = h->ops->tx(h->ops->ctx, g_tx_scratch, len);

		g_tx_busy = 0;
		return (rc == 0) ? ERR_OK : ERR_IF;
	}
}

/* ---- attach / detach ------------------------------------------------------------------ */

int hontoh_netif_attach(const struct hontoh_netif_ops *ops, const char *name)
{
	struct hontoh_netif *h = NULL;
	ip4_addr_t ip, nm, gw;
	int i, rc;

	if (!ops || !ops->tx) {
		errno = EINVAL;
		return -1;
	}
	if (hontoh_net_ensure() != 0) {
		errno = ENETDOWN;
		return -1;
	}
	for (i = 0; i < HONTOH_NET_MAXIF; i++) {
		if (!g_netifs[i].used) {
			h = &g_netifs[i];
			break;
		}
	}
	if (!h) {
		errno = ENFILE;
		return -1;
	}
	memset(h, 0, sizeof(*h));
	h->used = 1;
	h->index = i;
	h->ops = ops;
	if (name && name[0]) {
		strncpy(h->name, name, sizeof(h->name) - 1);
		h->name[sizeof(h->name) - 1] = '\0';
	} else {
		strcpy(h->name, "en");
	}

	IP4_ADDR(&ip, 0, 0, 0, 0);
	IP4_ADDR(&nm, 0, 0, 0, 0);
	IP4_ADDR(&gw, 0, 0, 0, 0);
	rc = netifapi_netif_add(&h->nif, &ip, &nm, &gw, h,
				hontoh_netif_init_fn, tcpip_input);
	if (rc != ERR_OK) {
		h->used = 0;
		errno = (rc == ERR_MEM) ? ENOMEM : EINVAL;
		return -1;
	}
	netifapi_netif_set_up(&h->nif);
	if (!ops->link || ops->link(ops->ctx) != 0)
		netifapi_netif_set_link_up(&h->nif);
	return i;
}

int hontoh_netif_detach(int ifindex)
{
	struct hontoh_netif *h = netif_of(ifindex);

	if (!h) {
		errno = ENODEV;
		return -1;
	}
	netifapi_netif_remove(&h->nif);
	memset(h, 0, sizeof(*h));
	return 0;
}

void hontoh_netif_rx(int ifindex, const uint8_t *frame, size_t len)
{
	struct hontoh_netif *h = netif_of(ifindex);
	struct pbuf *p;

	if (!h || !frame || len == 0 || len > ETH_FRAME_MAX)
		return;
	if (g_state != NET_UP)
		return;		/* stack not accepting traffic yet */
	p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
	if (!p)
		return;		/* dropped under memory pressure, like Linux */
	if (pbuf_take(p, frame, (u16_t)len) != ERR_OK) {
		pbuf_free(p);
		return;
	}
	h->nif.input(p, &h->nif);	/* tcpip_input: posts to the tcpip task */
}

/* ---- addressing --------------------------------------------------------------------------- */

int hontoh_net_start_dhcp(int ifindex)
{
	struct hontoh_netif *h = netif_of(ifindex);
	err_t rc;

	if (!h || hontoh_net_ensure() != 0) {
		errno = ENODEV;
		return -1;
	}
	rc = netifapi_dhcp_start(&h->nif);
	if (rc != ERR_OK) {
		errno = (rc == ERR_MEM) ? ENOMEM : EIO;
		return -1;
	}
	return 0;
}

int hontoh_net_set_addr(int ifindex, uint32_t ip, uint32_t mask, uint32_t gw)
{
	struct hontoh_netif *h = netif_of(ifindex);
	ip4_addr_t a, m, g;
	err_t rc;

	if (!h || hontoh_net_ensure() != 0) {
		errno = ENODEV;
		return -1;
	}
	a.addr = ip;
	m.addr = mask;
	g.addr = gw;
	rc = netifapi_netif_set_addr(&h->nif, &a, &m, &g);
	if (rc != ERR_OK) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static void net_dns_fn(void *arg)
{
	ip_addr_t *a = (ip_addr_t *)arg;

	dns_setserver((u8_t)g_dns_idx, a);
}

void hontoh_net_dns_set(int idx, uint32_t server)
{
	ip_addr_t a;

	if (idx < 0 || idx >= DNS_MAX_SERVERS || hontoh_net_ensure() != 0)
		return;
	g_dns_idx = idx;
	ip_addr_set_ip4_u32_val(a, server);
	/* dns_setserver writes the resolver table: do it in tcpip context. */
	net_locked_call(net_dns_fn, &a, 10000);
}

/* ---- locked snapshot helpers (is_up / ip / getifaddrs) -------------------------------------- */

struct net_cb {
	void (*fn)(void *);
	void *arg;
	ID done;
};

static void net_cb_trampoline(void *arg)
{
	struct net_cb *cb = (struct net_cb *)arg;

	cb->fn(cb->arg);
	if (cb->done > 0)
		tk_sig_sem(cb->done, 1);
	/* The caller frees cb after the semaphore fires; a timed-out call
	 * leaks it deliberately (the tcpip task may still touch it). */
}

/* Run fn(arg) in tcpip context and wait (bounded).  Returns 0 on success. */
static int net_locked_call(void (*fn)(void *), void *arg, uint32_t tmo_ms)
{
	struct net_cb *cb;
	T_CSEM cs;
	ER er;

	if (g_state != NET_UP)
		return -1;
	memset(&cs, 0, sizeof(cs));
	cs.sematr = 0;
	cs.isemcnt = 0;
	cs.maxsem = 1;
	{
		ID sem = tk_cre_sem(&cs);

		if (sem <= 0)
			return -1;
		cb = (struct net_cb *)malloc(sizeof(*cb));
		if (!cb) {
			tk_del_sem(sem);
			return -1;
		}
		cb->fn = fn;
		cb->arg = arg;
		cb->done = sem;
		if (tcpip_callback(net_cb_trampoline, cb) != ERR_OK) {
			tk_del_sem(sem);
			free(cb);
			return -1;
		}
		er = tk_wai_sem(sem, 1, (TMO)tmo_ms);
		tk_del_sem(sem);
		if (er != E_OK)
			return -1;	/* cb node intentionally leaked */
		free(cb);
		return 0;
	}
}

struct net_snapshot {
	struct hontoh_ifaddr_entry *e;
	int max;
	int count;
};

static uint8_t ifaddr_flags(struct netif *n)
{
	uint8_t f = 0;

	if (netif_is_up(n))
		f |= 1 << 0;
	if (netif_is_link_up(n))
		f |= 1 << 1;
	if (n->name[0] == 'l' && n->name[1] == 'o')
		f |= 1 << 2;
#if LWIP_IPV4
	if (n->flags & NETIF_FLAG_BROADCAST)
		f |= 1 << 3;
#endif
	return f;
}

static void net_snapshot_fn(void *arg)
{
	struct net_snapshot *s = (struct net_snapshot *)arg;
	struct netif *n;

	s->count = 0;
	NETIF_FOREACH(n) {
		struct hontoh_ifaddr_entry *e;

		if (s->count >= s->max)
			break;
		e = &s->e[s->count];
		memset(e, 0, sizeof(*e));
		/* The loopback netif keeps the Linux name ("lo"); real
		 * interfaces get the lwIP two-letter name + index ("en0"). */
		if (n->name[0] == 'l' && n->name[1] == 'o')
			snprintf(e->name, sizeof(e->name), "lo");
		else
			snprintf(e->name, sizeof(e->name), "%c%c%d",
				 n->name[0], n->name[1], (int)n->num);
		e->family = AF_INET;
		e->flags = ifaddr_flags(n);
#if LWIP_IPV4
		memcpy(e->addr, &ip_2_ip4(&n->ip_addr)->addr, 4);
		memcpy(e->mask, &ip_2_ip4(&n->netmask)->addr, 4);
#endif
		s->count++;
	}
}

int hontoh_net_getifaddrs(struct hontoh_ifaddr_entry *out, int max)
{
	struct net_snapshot s;

	if (!out || max <= 0)
		return -1;
	s.e = out;
	s.max = max;
	s.count = 0;
	if (net_locked_call(net_snapshot_fn, &s, 10000) != 0)
		return -1;
	return s.count;
}

static void net_status_fn(void *arg)
{
	struct netif **out = (struct netif **)arg;
	struct netif *n;
	struct netif *best = NULL;

	NETIF_FOREACH(n) {
#if LWIP_IPV4
		if (!netif_is_up(n) || !netif_is_link_up(n))
			continue;
		if (ip4_addr_isany_val(*netif_ip4_addr(n)))
			continue;
		if (ip4_addr_isloopback(netif_ip4_addr(n)))
			continue;
		if (!best || best->num > n->num)
			best = n;
#endif
	}
	*out = best;
}

static struct netif *status_netif(void)
{
	struct netif *n = NULL;

	if (net_locked_call(net_status_fn, &n, 10000) != 0)
		return NULL;
	return n;
}

int hontoh_net_is_up(void)
{
	return status_netif() != NULL;
}

uint32_t hontoh_net_ip(void)
{
	struct netif *n = status_netif();

	if (!n)
		return 0;
#if LWIP_IPV4
	return netif_ip4_addr(n)->addr;	/* network byte order, like in_addr */
#else
	return 0;
#endif
}
