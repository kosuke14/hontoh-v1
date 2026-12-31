# Hontoh kernel (µITRON 4.0 profile)

Hontoh's kernel is a compact real-time kernel modelled on the Japanese
**µITRON 4.0** specification. The name *Hontoh* comes from **RTOS → Real-time
OS → 本当 (hontō, "the real thing")**.

The kernel lives in [`kernel/`](../kernel):

| Path | Purpose |
| --- | --- |
| `include/tron/tron.h` | µITRON 4.0 service-call API, types, error codes and object control blocks |
| `src/tron_kernel.c` | Portable kernel core: tasks, scheduler queues, semaphores, event flags, mailboxes, priority-inheriting mutexes, memory pools, message buffers, cyclic/alarm handlers and time |
| `port/tron_port_native.c` | Board-support port: per-task execution contexts, kernel lock, monotonic clock and periodic tick |
| `port/tron_port.h` | Port contract for new boards/kernels |
| `compat/pthread.h`, `compat/tron_pthread.c` | µITRON implementation of the pthread/semaphore API used by the player sources |
| `boards/` | Board descriptors (TempoTec V1, prepared HiBy R1 profile) |
| `tests/` | Host self-tests for the kernel and the pthread compatibility runtime |

## What is implemented

- **Task management**: create/start/delete/exit, priority change, sleep/wake,
  delay, suspend/resume, wait release, CPU lock, dispatch/interrupt disable,
  task reference.
- **Synchronisation**: counting semaphores, event flags (AND/OR + clear modes),
  priority-ordered mailboxes, recursive mutexes with priority inheritance and
  owner tracking.
- **Memory**: fixed-size block pools (`tk_cre_mpl`) and variable-size pools
  (`tk_cre_mpf`) with blocking acquisition and coalescing release.
- **Messages**: bounded message buffers (`tk_cre_mbf`) with blocking send and
  receive.
- **Time**: system time, cyclic handlers and one-shot alarm handlers driven by
  the port tick; all waits use absolute monotonic deadlines and return
  `E_TMOUT`.
- **Interrupt context**: `tron_isr_enter()/exit()` and `tron_tick_hook()` hooks
  for BSP interrupt and timer dispatch.

## How the player runs on it

The player has 130+ source files using pthreads for audio, networking,
streaming, Bluetooth and background workers. Rather than each worker owning
ad-hoc OS threads, the build compiles those sources against
`kernel/compat/pthread.h`:

- `pthread_create` -> `tk_cre_tsk` + `tk_sta_tsk` (µITRON task)
- `pthread_mutex_*` -> `tk_cre_mtx` / `tk_loc_mtx` / `tk_unl_mtx`
  (priority-inheriting µITRON mutex)
- `pthread_cond_*` -> per-waiter µITRON semaphores with timeout handling
- `pthread_join` / `pthread_once` / TLS -> µITRON event flags, atomic once
  state and per-task TLS slots
- `sem_*` -> µITRON semaphores
- `pthread_setschedparam` schedules through µITRON task priorities

The kernel core and BSP port are compiled without the compatibility headers so
the port itself can use the platform's native threads and timers. On the V1 the
stock boot chain brings up the X1600 board, then `sonix_player` starts the
Hontoh kernel (`tron_kernel_init()` at the top of `main()`). The firmware
packer keeps the stock kernel/boot chunks intact, exactly as TempoTec ships
them, while the application runtime is Hontoh. For future ports (see
[PORTING.md](PORTING.md)), replacing the port layer does not change the kernel
API or the player.

## Build and test

```sh
# Kernel + compatibility runtime host tests
make -C kernel test

# Player target build
make -C sonix-player target
```

`make -C kernel test` checks scheduling, semaphores, event flags, mailboxes,
mutex recursion and priority inheritance, fixed/variable pools, message buffers,
delay/timeout, cyclic and alarm handlers, and the pthread/semaphore runtime.
