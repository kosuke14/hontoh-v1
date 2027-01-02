/*
 * lwIP configuration for the Hontoh RTOS (bare-metal µITRON on X1600E).
 *
 * This is the lwipopts.h found through -I$(RTOS)/third_party/lwip/port.
 * The OS layer (sys_arch.c) maps lwIP's primitives onto the µITRON kernel
 * (tk_* service calls); see port/sys_arch.c and rtos/docs/NETWORK.md.
 *
 * Memory model: everything comes from the RTOS heap (rtos/src/runtime/heap.c,
 * ~14 MB free at the player link point) through MEM_LIBC_MALLOC, with
 * MEMP_MEM_MALLOC so the fixed pools are heap-backed too.  MEM_SIZE is
 * therefore unused; the budgets that matter are the per-connection
 * TCP_WND/TCP_SND_BUF and the pcb counts below.
 */
#ifndef LWIP_LWIPOPTS_H_HONTOH
#define LWIP_LWIPOPTS_H_HONTOH

#include <stdint.h>

/* ---- OS integration ------------------------------------------------------- */

#define NO_SYS				0	/* full OS mode: tcpip thread */
#define LWIP_SOCKET			1	/* socket API (glue_net.c wraps it) */
#define LWIP_NETCONN			1	/* netconn API (sockets are built on it) */
#define LWIP_NETIF_API			1	/* netifapi_* (netif setup from player threads) */
#define LWIP_TCPIP_CORE_LOCKING		0	/* classic single tcpip-thread model */
#define LWIP_TCPIP_CORE_LOCKING_INPUT	0
#define SYS_LIGHTWEIGHT_PROT		1	/* sys_arch_protect = tk_dis_dsp */
#define LWIP_COMPAT_MUTEX		0	/* real mutexes exist (tk_cre_mtx) */
#define LWIP_COMPAT_SOCKETS		0	/* glue_net.c calls lwip_* by name */
#define LWIP_TIMEVAL_PRIVATE		0	/* use the sysroot <sys/time.h> */

/* Number of sockets the socket layer can hand out; our POSIX fd table in
 * glue_net.c is the same size (8192..8255). */
#define MEMP_NUM_NETCONN		64
#define TCPIP_MBOX_SIZE			64	/* advisory: our mbox is unbounded */
#define TCPIP_THREAD_NAME		"lwip_tcpip"
#define TCPIP_THREAD_STACKSIZE		12288
#define TCPIP_THREAD_PRIO		1	/* sys_arch maps this to µITRON prio 34 */
#define DEFAULT_THREAD_STACKSIZE	4096
#define DEFAULT_THREAD_PRIO		2

/* ---- protocols ------------------------------------------------------------- */

#define LWIP_IPV4			1
#define LWIP_IPV6			1	/* optional per plan; IPv4 is the target */
#define IPV6_FRAG_COPYHEADER		1	/* required by the reassembler assert */
#define LWIP_ICMP			1
#define LWIP_IGMP			1	/* multicast join (mDNS later) */
#define LWIP_RAW			1
#define LWIP_UDP			1
#define LWIP_UDPLITE			0
#define LWIP_TCP			1
#define LWIP_ARP			1
#define LWIP_ETHERNET			1
#define LWIP_DNS			1
#define LWIP_DHCP			1
#define LWIP_AUTOIP			0
#define LWIP_SNMP			0
#define LWIP_6LOWPAN			0
#define LWIP_MULTICAST_PING		0
#define LWIP_BROADCAST_PING		0

/* ---- memory ---------------------------------------------------------------- */

/* All allocation through the RTOS heap (thread-safe: kernel-lock protected). */
#define MEM_LIBC_MALLOC			1
#define MEMP_MEM_MALLOC			1
#define MEM_ALIGNMENT			4
#define MEM_SIZE			(64 * 1024)	/* unused with MEM_LIBC_MALLOC */

#define PBUF_POOL_SIZE			16	/* nominal with MEMP_MEM_MALLOC */
#define PBUF_POOL_BUFSIZE		1536
#define PBUF_LINK_ENCAPSULATION_HLEN	0

/* pcb budgets (nominal with MEMP_MEM_MALLOC; documented in NETWORK.md) */
#define MEMP_NUM_TCP_PCB		32
#define MEMP_NUM_TCP_PCB_LISTEN		8
#define MEMP_NUM_UDP_PCB		16
#define MEMP_NUM_RAW_PCB		8

/* ---- TCP ------------------------------------------------------------------- */

#define TCP_MSS				1460
#define TCP_WND				(16 * TCP_MSS)
#define TCP_SND_BUF			(16 * TCP_MSS)
#define TCP_SND_QUEUELEN		((4 * TCP_SND_BUF + (TCP_MSS - 1)) / TCP_MSS)
#define TCP_QUEUE_OOSEQ			1
#define TCP_LISTEN_BACKLOG		1
#define LWIP_TCP_KEEPALIVE		1
#define LWIP_WND_SCALE			1
#define TCP_RCV_SCALE			2
#define LWIP_TCP_TIMESTAMPS		0
#define LWIP_NETIF_TX_SINGLE_PBUF	1	/* one contiguous frame per tx */

/* ---- sockets --------------------------------------------------------------- */

#define LWIP_SOCKET_OFFSET		0
#define LWIP_SOCKET_SELECT		1
#define LWIP_SOCKET_POLL		1
#define LWIP_SO_RCVTIMEO		1
#define LWIP_SO_SNDTIMEO		1
#define LWIP_SO_RCVBUF			1
#define LWIP_SO_LINGER			1
#define LWIP_FIONREAD_LINUXMODE		0
#define LWIP_NETCONN_FULLDUPLEX		0	/* sequential socket hand-off only */

/* ---- DHCP / DNS ------------------------------------------------------------ */

#define LWIP_DHCP_MAX_DNS_SERVERS	2
#define DNS_TABLE_SIZE			4
#define DNS_MAX_NAME_LENGTH		256
#define DNS_TMR_INTERVAL		1000

/* ---- netif / loopback ------------------------------------------------------ */

/* LWIP_NETIF_LOOPBACK gives us the automatic "lo" netif (127.0.0.1/8)
 * created by netif_init() inside tcpip_init(). */
#define LWIP_NETIF_LOOPBACK		1
#define LWIP_LOOPBACK_MAX_PBUFS		16
#define LWIP_NETIF_STATUS_CALLBACK	1
#define LWIP_NETIF_LINK_CALLBACK	1
#define LWIP_NETIF_HWADDRHINT		0

/* ---- misc ------------------------------------------------------------------ */

#define LWIP_STATS			0
#define LWIP_DEBUG			0
#define LWIP_RAND()			hontoh_net_rand()
uint32_t hontoh_net_rand(void);		/* net_stack.c (OST-seeded LCG) */

#endif /* LWIP_LWIPOPTS_H_HONTOH */
