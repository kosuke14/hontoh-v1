# Hontoh RTOS — Ingenic X1600E bare-metal port

A genuine bare-metal µITRON target: no Linux, no POSIX, no syscalls, no
glibc, no dynamic linking.  The portable kernel core (`kernel/src/tron_kernel.c`)
runs unmodified; everything below it is this port.

```
rtos/
  Makefile                      cross build (ELF + raw bin + `check` + `dis`)
  link.x1600.ld                 load/entry 0x80F00000, 4KiB .vector page
  src/startup.S                 _start: CPU state, .bss, sp, EBase, -> main()
  src/vector.S                  EBase vector page + full trap frame/restore
  src/port/tron_port_x1600.c    the port: lock, scheduler, dispatcher, tick
  src/main.c                    boot banner, kernel init, idle heartbeat
  tests/selftest.c              µITRON selftest (PASS/FAIL over UART)
  src/libc_min.c                freestanding memset/memcpy/strcpy/... (provided)
  include/hontoh/platform.h     SoC platform contract (provided)
```

## Build & verify

```
cd rtos
make                # build/hontoh-rtos.elf + build/hontoh-rtos.bin
make check          # entry 0x80f00000, EXEC, no dynamic/NEEDED, no undefined
                    # symbols, no POSIX symbols, .vector 4KiB-aligned
make dis            # build/hontoh-rtos.dis for review
```

Toolchain: `sonix-player/rockbox-toolchain` (mipsel GCC 9.5.0).  Flags:
`-march=mips32r2 -mno-madd4 -mno-abicalls -fno-pic -G0 -ffreestanding
-nostdlib -ffunction-sections -fdata-sections` plus `-Wl,--gc-sections`.
No libgcc is linked; the port provides `__udivdi3`/`__umoddi3`
(shift-subtract) so no compiler helpers are needed.  No floating point is
used anywhere (and `-msoft-float` is not passed because this sysroot only
ships hard-float headers; no FP code is generated either way).

The image is loaded by U-Boot `bootm` at physical 0x80F00000 (entry ==
load address, kseg0 alias used).  `.text.boot` sits at 0x80F00000, the
exception vector page at the next 4 KiB boundary (0x80F10000 in a minimal
build; `_exception_vector` moves with the layout — `startup.S` and
`tron_port_timer_start()` both take it from the linker script).
`.bss` is NOBITS; `.data` initial values are part of the payload.  Boot
stack grows down from `_stack_top` = 0x83F00000.

## Memory map (64 MiB)

| region                  | use                                        |
|-------------------------|--------------------------------------------|
| 0x80F00000..            | image (code/rodata/data), .bss (kernel tables, port pools) |
| stack pool (in .bss)    | 64 KiB bump allocator for task stacks (default/round-up 1024 B, 16-byte aligned) |
| 0x83F00000 (down)       | boot/main-task stack                       |
| MMIO                    | always kseg1 (`0xA0000000 | phys`), e.g. UART 0xB0030000, OST 0xB2000000 |

## Kernel lock = interrupt masking

`tron_port_lock/unlock` is a *nesting* critical section: depth 0 → 1 saves
Status.IE and clears it; back to 0 restores it.  While any task holds the
kernel lock, `IE` is 0, so the tick ISR can only preempt lock-free code.
The depth is a snapshot, not a heap lock: the trap dispatcher records
`cur->lock_depth = g_lock_depth` at every switch-out and restores
`g_lock_depth` (and forces the frame's `IE` bit to match) at every
switch-in, so a task resuming from `tron_port_block()` returns with the
lock held exactly as the kernel expects.

Inside the trap dispatcher (`g_in_trap > 0`) `tron_port_unlock()` only
restores the depth/IE; rescheduling stays with the dispatcher.  That is
what makes `tron_tick_hook()` (which takes its own lock) safe to call from
the timer path.

## Context switch

Every switch-out goes through a MIPS exception, so **all** saved contexts
have the same shape:

* voluntary: the port executes `syscall` (`tron_port_syscall_switch`,
  vector.S); the dispatcher advances the saved PC by 4.
* preemptive: the OST tick raises CPU IP4; the vector at `EBase+0x180`
  (Status.IV = 0) saves the interrupted task's frame on **its own stack**
  and runs the same dispatcher.

Frame (160 bytes, laid out by vector.S, asserted in the port by
`_Static_assert`): r[0..31] (slots 26/27 reserved for `$k0/$k1` and not
restored — kernel-only registers the compiler never allocates), HI, LO,
PC, SR, CAUSE, BadVAddr.  All saved `SR` values carry `EXL=1` (hardware
sets it on trap; manufactured frames for new tasks set it too), so the
`mtc0 Status .. eret` window is always interrupt-safe and the eret itself
drops EXL.

The dispatcher (`tron_port_trap`) then: acks the OST, runs the kernel tick
hook, expires deadlines, picks the next task, arms the incoming task's
lock depth/IE, and returns the frame to restore; vector.S loads it and
`eret`s.  Interrupts are never nested inside the handler (EXL=1).

## Scheduling

* µITRON priorities: 1 = highest .. 63 = lowest; strict priority, FIFO by
  "last scheduled" sequence number within a priority (tick round-robin).
* `tron_port_block(t, deadline_us)` is called with the kernel lock held:
  it stores the absolute deadline (0 = forever), marks the task BLOCKED
  and switches away.  On resume it returns 0 (woken) or 1 (timeout).
* Deadline expiry runs in the tick dispatcher; a real wake that happened
  first wins because `tron_port_wake()` flips BLOCKED → LIVE immediately
  and the expiry scan skips non-BLOCKED tasks.
* Reschedule points: after every trap, and voluntarily in
  `tron_port_unlock()` when a wake/spawn/priority-change raised
  `g_need_resched` (preemption on lock release).
* Idle: a dedicated port context (slot 1, prio 63, owner NULL) loops on
  the `wait` instruction with interrupts enabled; service calls from it
  would return E_CTX, as on any µITRON idle context.
* `tron_port_spawn` carves the stack from the static pool and
  manufactures a context that starts at the trampoline with `a0 = arg`
  (`ra` = a guard that turns "trampoline returned" into a task exit).
  `tron_port_attach_main` adopts the running boot context as "main" — its
  first trap simply saves it like any other task.

## Startup path

`_start` (interrupts off) → Status=0, EBase=vector page, clear Cause.IP1/
IP0, `sp=_stack_top`, clear `.bss` → `main()` →
`x1600_platform_early_init()` → `x1600_uart_early_init()` → banner →
`tron_kernel_init()` (port init, main attach, OST tick start, then
`Status |= IM4|IE|CU0`) → selftest → 5 s heartbeat sleeps + idle context.

## Timing

`tron_port_now_us/ms` read `x1600_ost_now_us()` (OST timer 2, free
running, 24 MHz/16).  The periodic tick is OST timer 1 via
`x1600_ost_tick_init()`; its match flag is CPU IP4 (`Cause`/`Status` bit
12 = 0x1000).  The X1600E has **no CP0 Count/Compare** and the port never
touches them.

## Emulator validation (optional, not committed)

QEMU's Malta board has no OST/UART of the X1600E, but the port has one
documented hook for validation: building with `-DPORT_TICK_IP7` makes the
dispatcher also treat Cause.IP7 as the tick (Malta's 24Kf fires the CP0
Compare interrupt there; the real OST path on IP4 is unchanged and stays
the default).  Together with out-of-tree stubs that implement
`platform.h` over Malta's ISA UART (0xB80003F8) and CP0 Count/Compare,
the full image — startup, trap vectors, context switches, tick
preemption, the whole selftest — can be executed:

```
make QEMU=1 PLATFORM_STUBS=1 PLATFORM_STUB_DIR=/tmp/hontoh-rtos-stubs
qemu-system-mipsel -M malta -m 256M -nographic -no-reboot \
    -kernel build/hontoh-rtos.elf
```

These stubs are temporary development aids and are never committed.

## Known limits

* 16 port task contexts (slot 0 = main, 1 = idle, 2..15 = tasks) and a
  64 KiB stack pool; `tron_port_spawn` returns NULL when exhausted.  The
  kernel's 256-task namespace is far larger than needed here.
* Round-robin timeslicing between equal-priority runnable tasks happens
  on tick; `tk_rot_rdq` relies on the same mechanism.
* The tick is the only interrupt source; device drivers will extend
  `tron_port_trap`'s interrupt branch.
* Cache state is left exactly as U-Boot configured it (16 KiB I/D);
  no cache management is performed.
