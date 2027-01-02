#ifndef HONTOH_RTOS_NETIF_H
#define HONTOH_RTOS_NETIF_H

#include <stddef.h>
#include <stdint.h>

/*
 * Hontoh RTOS - network interface contract (lwIP back end).
 *
 * The TCP/IP stack is lwIP (rtos/third_party/lwip) in NO_SYS=0 mode: one
 * tcpip task owns the stack, socket calls come from player threads through
 * rtos/player/glue_net.c.  A driver only has to provide this tx callback
 * and push received frames back with hontoh_netif_rx().
 *
 * Concurrency rules:
 *   - hontoh_netif_attach / *_dhcp / *_set_addr: any task, may block
 *     (they synchronise with the tcpip task).
 *   - hontoh_netif_rx: a driver bottom-half TASK, never an ISR; it
 *     allocates a pbuf from the heap and posts into the tcpip mailbox.
 *   - tx(ctx, frame, len): called only in the tcpip task; must copy the
 *     frame out (the scratch buffer is reused) and return 0 on success.
 */
#ifdef __cplusplus
extern "C" {
#endif

#define HONTOH_NET_MAXIF	4	/* real netifs (lo is built into lwIP) */
#define HONTOH_NET_SNAP_MAX	8	/* getifaddrs snapshot entries */

struct hontoh_netif_ops {
	/* Send one Ethernet frame; 0 on success.  Called in tcpip context. */
	int (*tx)(void *ctx, const uint8_t *frame, size_t len);
	/* Optional carrier probe: non-zero = link present.  Default: up. */
	int (*link)(void *ctx);
	void *ctx;
	uint8_t mac[6];
};

/* Bring the stack up on first use (tcpip_init once; returns 0 when the
 * tcpip task is running).  All entry points below call it on demand. */
int hontoh_net_ensure(void);

/* Register a real interface (ethernet_input based, DHCP-capable).
 * Returns an ifindex >= 0 or -1 with errno set. */
int hontoh_netif_attach(const struct hontoh_netif_ops *ops, const char *name);

/* Remove an interface (closes the lwIP netif; pending frames dropped). */
int hontoh_netif_detach(int ifindex);

/* Deliver one received frame to the stack (driver bottom-half task). */
void hontoh_netif_rx(int ifindex, const uint8_t *frame, size_t len);

/* Address management: DHCP, or a static v4 triple (all in network byte
 * order; mask/gw may be 0 for none). */
int hontoh_net_start_dhcp(int ifindex);
int hontoh_net_set_addr(int ifindex, uint32_t ip, uint32_t mask, uint32_t gw);

/* Set DNS server `idx` (0/1) from an address in network byte order. */
void hontoh_net_dns_set(int idx, uint32_t server);

/* 1 when a non-loopback interface has an address and its link is up. */
int hontoh_net_is_up(void);

/* The IPv4 address of that interface, network byte order (0 when down). */
uint32_t hontoh_net_ip(void);

/* ---- getifaddrs back end (snapshot filled in tcpip context) ---------------- */

struct hontoh_ifaddr_entry {
	char name[16];
	uint8_t family;		/* AF_INET (IPv6 entries are not reported yet) */
	uint8_t flags;		/* bit0 up, bit1 running, bit2 loopback,
				 * bit3 broadcast */
	uint8_t pad[2];
	uint8_t addr[16];	/* network byte order */
	uint8_t mask[16];
};

/* Fills up to `max` entries; returns the count or -1 (stack down). */
int hontoh_net_getifaddrs(struct hontoh_ifaddr_entry *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* HONTOH_RTOS_NETIF_H */
