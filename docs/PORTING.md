# Porting Hontoh to other players

Hontoh is structured so the kernel, runtime and UI are independent of the
TempoTec V1 hardware. The V1 is the reference board; a **HiBy R1** profile is
already included as preparation for the next port.

## Board descriptors

Board constants live in `kernel/boards/`:

- `board.h` defines `hontoh_board_t` (panel geometry, UI scale, device nodes,
  capability flags).
- `tempotec_v1.c` is the reference TempoTec V1 profile.
- `hiby_r1.c` is the prepared HiBy R1 profile (320×480 regular geometry).
- `board.c` selects one descriptor at build time.

Build with another board:

```sh
make -C sonix-player target BOARD=hiby_r1
```

The UI reads every size through `src/gui/board_profile.c`
(`bp_screen_w()`, `bp_padding()`, `bp_tile_radius()`, `bp_pick()` ...). The V1
profile uses `ui_scale = 1` (compact 240×320 layout); the R1 profile uses
`ui_scale = 2` (regular 480-px geometry). No page hard-codes panel dimensions
or framebuffer/touch/backlight paths; `main.c` takes those from the board
descriptor.

## Adding a new board

1. Add `kernel/boards/<id>.c` with a `hontoh_board_t`, declaring the panel
   size, scaling, and the BSP paths for framebuffer, touch input, backlight,
   power state, ALSA card and SD mount.
2. Export it from `kernel/boards/board.h` and map `BOARD=<id>` in
   `sonix-player/Makefile`.
3. Verify the touch device name hint and calibration in your BSP. If the panel
   resolution differs, check `bp_pick()` call sites and the regular-layout
   branches that are already wired through the board profile.
4. Kernel: `kernel/src/tron_kernel.c` is portable C. A new SoC only needs a
   port implementing `port/tron_port.h` (kernel lock, monotonic clock, task
   contexts, periodic tick). The existing `port/tron_port_native.c` can be used
   wherever a POSIX-like board runtime exists.
5. Audio/input/storage drivers remain in `sonix-player/src/system/` and talk to
   the board through the paths in the descriptor.

## HiBy R1 checklist

The R1 profile is intentionally conservative and requires on-device validation:

- confirm the real panel resolution/orientation and touch event node;
- map the R1 backlight/power sysfs or ioctl paths;
- verify ALSA card/control names for the R1 DAC;
- check SD mount path and removable-media behaviour;
- run UI layout tests at the regular geometry and fix page-specific overflows.

## Kernel port contract

See [`kernel/port/tron_port.h`](../kernel/port/tron_port.h). A port supplies:

- a lock (`tron_port_lock/unlock`);
- monotonic time in microseconds/milliseconds;
- per-task execution contexts (`spawn`, `wake`, `block` with deadline, exit);
- a periodic tick callback.

The µITRON service calls, object tables and compatibility runtime stay
unchanged, so every ported feature keeps its behavior.
