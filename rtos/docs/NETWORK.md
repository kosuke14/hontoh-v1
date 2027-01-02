# Hontoh RTOS - networking (lwIP)

Status: **the player image links with a real TCP/IP stack.** lwIP 2.2.1
(vendored at `rtos/third_party/lwip`, BSD-3) runs in NO_SYS=0 mode over
the µITRON kernel; `rtos/player/glue_net.c` backs the POSIX socket API
with the lwIP socket layer. The full player ELF links with **zero
unresolved symbols** (`make -f rtos/player/Makefile all`: ELF32 MIPS,
entry 0x80f00000, text 16.99 MB + data 0.06 MB + bss 15.33 MB; heap
`_heap_start` 0x82de1200 .. `_heap_end` 0x83a00000 ≈ 12.3 MB free).

## What exists

```
rtos/third_party/lwip/          vendored 2.2.1 + Hontoh port
  src/                          upstream tree (apps/ vendored, not built)
  port/lwipopts.h               stack configuration
  port/sys_arch.c               sem/mbox/mutex/thread/protect over tk_*
  port/arch/{cc.h,sys_arch.h}   compiler + type layer
  port/README.md                provenance, vendored patches, mapping
rtos/include/hontoh/netif.h     the driver-facing netif contract
rtos/src/net/net_stack.c        stack bring-up, netif bridge, DHCP, DNS,
                                getifaddrs snapshot
rtos/player/glue_net.c          POSIX socket API -> lwip_* (fd table, poll
                                probe, inet_*/getaddrinfo/getifaddrs)
rtos/player/glue_ipc.c          routes close/read/write/fcntl of socket fds
                                into glue_net.c (see "fd routing")
```

Two sockets pass the player's link: this stack and the mbedTLS-based
OpenSSL shim (`rtos/src/net/openssl_mbedtls_shim.c`, separate pass) - the
shim calls the socket API below, so HTTPS works once a real interface
exists.

## Threading model

Classic lwIP: **one tcpip task owns the stack core** (created by
`tcpip_init()` from the first socket/netif call, µITRON priority 34,
12 KB heap-backed stack). Player threads only ever run lwIP socket /
netifapi entry points, which serialise through the tcpip mailbox. Driver
bottom halves call `hontoh_netif_rx()` (task context only - never from an
ISR; it heap-allocates a pbuf and posts into the tcpip mailbox).

Everything is lazy: `hontoh_net_ensure()` runs `tcpip_init()` exactly
once, never before `tron_kernel_ready()`, and waits (bounded, 10 s per
call / 15 s give-up) for the tcpip task to complete `lwip_init()`.
Before that - and if it fails - the socket API keeps its offline
semantics: `socket()` answers `ENETDOWN` for INET/INET6 (and
`EAFNOSUPPORT` for every other family), numeric-only getaddrinfo, and a
synthetic loopback-only getifaddrs.

lwIP's built-in loopback netif (`LWIP_NETIF_LOOPBACK=1`) gives `lo`
(127.0.0.1/8) for free, so bind/connect/listen on 127.0.0.1 works with no
driver - which is exactly what the host smoke test (below) exercises.

## netif API (driver contract, `include/hontoh/netif.h`)

```c
struct hontoh_netif_ops {
	int  (*tx)(void *ctx, const uint8_t *frame, size_t len); // one ETH frame; 0 = ok
	int  (*link)(void *ctx);          // optional carrier probe, default up
	void *ctx;
	uint8_t mac[6];
};

int      hontoh_net_ensure(void);          // 0 when the tcpip task runs
int      hontoh_netif_attach(const struct hontoh_netif_ops *ops, const char *name);
int      hontoh_netif_detach(int ifindex);
void     hontoh_netif_rx(int ifindex, const uint8_t *frame, size_t len);
int      hontoh_net_start_dhcp(int ifindex);
int      hontoh_net_set_addr(int ifindex, uint32_t ip, uint32_t mask, uint32_t gw);
void     hontoh_net_dns_set(int idx, uint32_t server);   // network byte order
int      hontoh_net_is_up(void);           // non-loop netif with addr + link
uint32_t hontoh_net_ip(void);              // its IPv4 address (network order)
int      hontoh_net_getifaddrs(struct hontoh_ifaddr_entry *out, int max);
```

`hontoh_netif_attach()` builds an lwIP netif (`etharp_output` /
`ethip6_output` / `tcpip_input`, MTU 1500, flags BROADCAST|ETHARP|
ETHERNET|IGMP|MLD6) through `netifapi_*`, marks it up and link-up
(per the `link` op). `tx` runs in tcpip context and gets a contiguous
frame (lwIP is configured with `LWIP_NETIF_TX_SINGLE_PBUF=1`) that must
be copied/DMA'd out; `hontoh_netif_rx()` may be called from any driver
task with one full received frame. The future Wi-Fi (BCM/AIC SDIO)
driver implements only `tx`/`link` and calls `hontoh_netif_rx()`.

## Socket semantics (`rtos/player/glue_net.c`)

Every POSIX name the player uses is defined here over the lwIP socket
API (`lwip_socket`/`bind`/`listen`/`accept`/`connect`/`shutdown`/
`getsockname`/`getpeername`/`getsockopt`/`setsockopt`/`send`/`sendto`/
`sendmsg`/`recv`/`recvfrom`/`recvmsg`/`close`/`read`/`write`/`fcntl`/
`poll probe`):

- **fd space** 8192..8255 (64 sockets, above the VFS maximum and device
  descriptors). Each entry stores the wrapped lwIP socket index.
  `SOCK_NONBLOCK`/`SOCK_CLOEXEC` are accepted and pushed into lwIP via
  `lwip_fcntl`.
- **Blocking** is real: netconn calls block the calling µITRON task on a
  semaphore; `recv`/`accept` wake when the tcpip task completes the
  operation. `O_NONBLOCK` and `SO_RCVTIMEO`/`SO_SNDTIMEO` work.
- **poll()** (glue_ipc.c) probes socket fds through
  `hontoh_net_poll_probe(fd, events, *revents)`, which runs a
  zero-timeout `lwip_poll()` on the wrapped socket and translates the
  event bits (lwIP's POLL* values differ from Linux's; the same is true
  for MSG_* flags, SOL_SOCKET/TCP_*/IP_* option numbers - everything is
  translated at the boundary; see the tables in glue_net.c).
- **fd routing**: the VFS owns the `close`/`read`/`write`/`fcntl`
  symbols. glue_dev.c delegates fd 4096+ to glue_ipc.c, which now hands
  8192+ one step further to `hontoh_net_close`/`_read`/`_write`/`_fcntl`
  (a small additive change in glue_ipc.c - glue_dev.c was not touched).
  `fstat`/`lseek` on sockets answer `EBADF` (poll never needs them).
- **getaddrinfo**: numeric addresses (BSD inet_aton, including octal/
  hex/short forms) and `AI_NUMERICHOST` never touch the stack; names go
  through `lwip_getaddrinfo` (lwIP DNS, blocking until the resolver
  answers or its retry timers expire - seconds, bounded by
  `DNS_TMR_INTERVAL`x retries). lwIP's EAI codes (200..204) are mapped
  to glibc's (DNS failure -> `EAI_AGAIN`). `AI_PASSIVE`/`node == NULL`
  work offline. Non-numeric service names answer `EAI_SERVICE` (no
  /etc/services). No v4-mapped synthesis: `AF_INET6` hints return only
  v6 answers.
- **inet_aton/inet_addr/inet_pton/inet_ntop** are the glue's own
  implementations (unchanged from the offline pass).
- **getifaddrs**: with the stack up it reports the real lwIP netif list
  (snapshot taken in tcpip context; the loopback keeps the Linux name
  `lo`, real netifs are `en0`-style from the lwIP 2-letter name + index);
  offline it reports the synthetic `lo` (127.0.0.1/8) as before.
- `__res_init` is a no-op; the resolver state lives in lwIP (DHCP writes
  DNS servers via `dns_setserver`).

## Memory budget

All lwIP allocation comes from the RTOS heap (`MEM_LIBC_MALLOC=1`,
`MEMP_MEM_MALLOC=1`; `MEM_SIZE` unused). Fixed costs in the image:
tcpip task stack 12 KB, socket table (64 x ~40 B), timers, DNS table.
Per-connection: `TCP_WND` = `TCP_SND_BUF` = 16*MSS = 23 360 B receive /
send buffer (window scaling, factor 4). Nominal pool counts
(`MEMP_NUM_TCP_PCB` 32, listen 8, UDP 16, RAW 8, netconn/sockets 64) -
with `MEMP_MEM_MALLOC` these are not hard limits, so a flood can only
exhaust the heap, never corrupt anything; pbuf and mailbox pressure
falls back to dropping (the `sys_mbox_post` path has a 64-node emergency
reserve so an API message is never silently dropped at OOM).

Net effect on the image: heap shrinks from ~14.2 MB to ~12.3 MB
(lwIP + mbedTLS bss/data combined); 48 MB region, 32.4 MB image - the
link-time ASSERT holds.

## Tests

**Host smoke test** (validated; `/tmp/nettest/build.sh` + `nettest`):
builds the kernel with its native POSIX port + lwIP + the Hontoh port +
net_stack + glue_net + a test main on x86-64, and runs real traffic over
lwIP's loopback netif under the µITRON kernel: TCP echo server/client in
separate tasks (send/recv round-trip), poll-probe readiness, fcntl
O_NONBLOCK round-trip, `SOCK_NONBLOCK` sockets, connect-refused path,
close + fd-slot reuse, UDP self-echo with recvfrom address checks,
getaddrinfo (numeric v4/v6, `AI_NUMERICHOST` rejection, `AI_PASSIVE`),
live getifaddrs (`lo` with 127.0.0.1/8), and a full DNS round trip
against a minimal local UDP responder (`test.hontoh` -> 127.0.0.2 via
the lwIP resolver). All green, clean exit.

**mipsel**: all 48 vendored lwIP sources + sys_arch.c + net_stack.c +
glue_net.c compile with the player flags
(`-march=mips32r2 -mno-madd4 -mno-abicalls -fno-pic -G0 -O2
-ffreestanding -nostdlib`); the 52 net objects have **no unresolved
symbols** against the whole build; the full image links (see header).
The offline boot path is unchanged (glue behaviour before
`hontoh_net_ensure()` succeeds is byte-identical to the old ENETDOWN
glue).

## What still needs doing (Wi-Fi / future work)

- **SDIO Wi-Fi driver** (BCM/AIC on the X1600E): implement
  `hontoh_netif_ops.tx` + `link`, call `hontoh_netif_rx()` from a
  bottom-half task, then `hontoh_netif_attach()` + `hontoh_net_start_dhcp()`.
  Scan/assoc ioctls stay driver-private (the player's wifi.c talks to
  the board's iwpriv-style interface through glue_platform).
- **QEMU end-to-end**: attach a netif whose tx feeds `-net user`
  (or smoke-test with the loopback only, as the host test does).
- **TLS**: the OpenSSL shim over mbedTLS exists (separate pass); needs
  entropy + time (available) and a live interface to be useful.
- mDNS/AirPlay/ChromeCast discovery want IGMP (enabled) plus the real
  interface.
- IPv6 is compiled in but unused by the player; `AI_V4MAPPED` is not
  synthesised.
