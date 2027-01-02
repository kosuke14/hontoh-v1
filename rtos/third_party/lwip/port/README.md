# lwIP 2.2.1 - Hontoh RTOS port

Vendored from the upstream release tarball
`lwip-STABLE-2_2_1_RELEASE` (git tag `STABLE-2_2_1_RELEASE`, commit
`77dcd25a`):

- `src/` - the lwIP source tree (apps/ and netif/ppp are vendored but not
  built by the player Makefile; the lowpan6/bridgeif/zepif/slipif netifs
  are excluded too).
- `LICENSE` (upstream `COPYING`, BSD-3-clause), `README`, `FILES`,
  `UPGRADING`, `CHANGELOG`.

## Port files (written for Hontoh)

| file          | purpose                                                        |
|---------------|----------------------------------------------------------------|
| `lwipopts.h`  | stack configuration (NO_SYS=0, sockets+netconn, heap memory)   |
| `arch/cc.h`   | endianness, diagnostics, byte-swap builtins, errno/timeval     |
| `arch/sys_arch.h` | sys_sem_t / sys_mbox_t / sys_mutex_t / sys_thread_t        |
| `sys_arch.c`  | the OS layer over the µITRON kernel (tk_* service calls)       |

sys_arch.c maps:

- `sys_sem_*`      -> `tk_cre_sem` / `tk_wai_sem` / `tk_sig_sem`
- `sys_mbox_*`     -> `tk_cre_mbx` / `tk_rcv_mbx` / `tk_snd_mbx` (posts
  allocate a heap node; a 64-node emergency pool keeps `sys_mbox_post`
  deliverable when the heap is exhausted)
- `sys_mutex_*`    -> `tk_cre_mtx` / `tk_loc_mtx` / `tk_unl_mtx`
- `sys_thread_new` -> `tk_cre_tsk` + `tk_sta_tsk` (TA_HLNG; stack is
  heap-allocated by the port; lwIP priority 1..n maps to µITRON
  priorities 34+ so the tcpip task sits below the player's default
  pthread priority (20) and above SCHED_IDLE (40))
- `sys_arch_protect` -> `tk_dis_dsp` / `tk_ena_dsp` (nestable in the
  Hontoh kernel)
- `sys_now()`      -> `x1600_ost_now_us() / 1000`

## Vendored-source patches (2, both in `src/include/lwip/sockets.h`)

Upstream 2.2.1 switched the sockaddr family to 4.4BSD style: a leading
`u8_t sa_len` in every sockaddr struct and `sa_family_t` typedef'd as a
byte.  The POSIX glue (`rtos/player/glue_net.c`) passes glibc-layout
sockaddrs across the `lwip_*` boundary, so the vendored header was
patched to the classic POSIX layout instead; both patches are marked
`HONTOH PORT PATCH` in the file:

1. `LWIP_SOCKET_HAVE_SA_LEN` 1 -> 0 (no length byte, no `sin_len`
   writes),
2. the sockaddr structs use a 2-byte `sa_family_t` at offset 0 and no
   `sa_len`/`sin_len` fields; `sockaddr_storage` keeps upstream's total
   size (128 B with padding) but the POSIX field layout.

With this, `struct sockaddr_in` is byte-identical to glibc's (family at
0, port at 2, address at 4) on every target this port builds for
(mipsel o32 and the x86-64 host test).

## Configuration notes (lwipopts.h)

- `MEM_LIBC_MALLOC=1` + `MEMP_MEM_MALLOC=1`: every allocation comes from
  the RTOS heap (rtos/src/runtime/heap.c, kernel-lock protected), so
  `MEM_SIZE` is unused; budgets are per-connection (`TCP_WND`/
  `TCP_SND_BUF` = 16*MSS) and nominal pool counts.
- `LWIP_NETIF_LOOPBACK=1`: lwIP creates the `lo` netif (127.0.0.1/8)
  itself inside `tcpip_init()`; no loopif driver needed.
- `LWIP_COMPAT_SOCKETS=0`, `LWIP_COMPAT_MUTEX=0`, `LWIP_TIMEVAL_PRIVATE=0`
  (the sysroot `<sys/time.h>` is used), errno comes from the runtime
  headers (cc.h includes `<errno.h>`).
- `IPV6_FRAG_COPYHEADER=1` (required by the reassembly assert).
