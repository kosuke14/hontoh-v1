# Porting Hontoh to other players

Hontoh is structured so the kernel, runtime and UI are independent of the
TempoTec V1 hardware. The V1 is the reference board; a **HiBy R1** profile is
already included as preparation for the next port.

## Board descriptors

Board constants live in `kernel/boards/`:

- `board.h` defines `hontoh_board_t` (panel geometry, UI scale, device nodes,
  capability flags, slogan model code `short_name`).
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
3. Set `short_name` to the model code used in the Hontoh slogan
   (`Pure <short_name>, be light.`), e.g. `V1` for TempoTec Variations V1 or
   `R1` for HiBy R1. The home screen composes the slogan at build time from
   `bp_slogan()` / `bp_board_short()`.

   **Slogan abbreviation rules**

   - Use an established family abbreviation when the product line is commonly
     known by one: Sony Walkman -> `WM` (e.g. `Pure WM, be light.`).
   - Otherwise use the model/generation letters and number from the product
     name without spaces: TempoTec Variations V1 -> `V1`, HiBy R1 -> `R1`,
     HiBy R3 Pro II -> `R3P2` (or `R3` if the board only covers R3).
   - Keep it uppercase, 1–4 characters, no punctuation. Add an explicit
     `short_name` to the board descriptor rather than deriving it in shared UI
     code, so unusual model names stay readable and testable.
4. Verify the touch device name hint and calibration in your BSP. If the panel
   resolution differs, check `bp_pick()` call sites and the regular-layout
   branches that are already wired through the board profile.
6. Kernel: `kernel/src/tron_kernel.c` is portable C. A new SoC only needs a
   port implementing `port/tron_port.h` (kernel lock, monotonic clock, task
   contexts, periodic tick). The existing `port/tron_port_native.c` can be used
   wherever a POSIX-like board runtime exists.
7. Audio/input/storage drivers remain in `sonix-player/src/system/` and talk to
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
