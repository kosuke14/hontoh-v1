# Hontoh UI design

Hontoh refreshes the SonixOS interface with a Material 3 / Android 17-inspired
design language adapted to the **240×320** TempoTec V1 touch panel. The goal is
a calm, tonal, high-contrast UI that remains comfortable on a small screen
rather than copying a phone layout literally.

- **Nova Square typography.** The default English UI face is Nova Square
  (Latin, digits, punctuation), with Noto Sans chained behind it for Cyrillic,
  Greek, CJK and symbols; CJK text uses Noto Sans CJK JP/KR subsets. MiSans is
  no longer included.

Reference guidelines:

- Material Design 3 — https://m3.material.io/
- Material 3 color roles and tonal palettes — https://m3.material.io/styles/color/roles
- Material 3 shape scale — https://m3.material.io/styles/shapes-corner-radius
- Material 3 motion — https://m3.material.io/styles/motion/overview
- Android accessibility touch-target guidance — https://support.google.com/accessibility/android/answer/7101858

## What changed

- **Material Symbols Rounded icon set.** Monochrome UI glyphs are generated from
  Google Material Symbols Rounded (`assets/icons/`, `tools/material_symbols.py`),
  including the home and section tile artwork in a tonal rounded style. Apple
  AirPods artwork, brand marks and quality badges keep their bespoke art.
- **Material You dynamic colour.** Dark and Light are generated from the chosen
  accent seed through CIELAB tonal ramps (`md3_tone()` in
  `src/gui/shell/theme.c`): neutral/neutral-variant surfaces, primary and
  secondary containers, outline roles and error roles follow Material 3 tonal
  values, so every accent produces a coherent Material You scheme. Named themes
  (Tokyo Night, Amber on Black, OLED, Liquid Glass) keep their distinctive
  palette while adopting the shared shape, icon and motion language.
- **Tonal surfaces instead of flat grey cards.** Dark and Light palettes use
  Material 3-style tonal neutrals, with raised surface containers and an
  accent-derived primary container.
- **Rounded-rectangle shape language.** Card corners use the 12 px medium
  shape, small controls use 8 px, dialogs use 20 px, and the V1 corner mask
  remains 16 px. Pill/circle radii were removed from ordinary buttons, list
  actions and corner controls; circles remain only where they carry meaning
  (album art shape, vinyl, playback legacy disc, spinners, switches/sliders).
- **Material 3 navigation and chips.** The Apple Music shell uses a bottom
  navigation bar with an active tonal indicator and 12 px rounded items, a
  tonal profile button, and 8 px filter-chip quality pills.
- **State layers and motion.** Pressed cards use an accent-tinted state layer.
  Ripple expansion is shortened and softened to a Material 3 state layer;
  page slides use emphasized decelerate easing and a 300 ms travel time.
  Motion helpers (`theme_motion_emphasized`, `theme_motion_standard`) and
  shape/spacing/state tokens (`src/gui/shell/md3.h`) are shared across pages.
- **Control centre transparency.** The quick panel background is a dark
  semi-transparent tonal scrim (`LV_OPA_70`) over the live page, with darker
  `LV_OPA_90` cards so the page behind shows faintly without washing out
  contrast.
- **Hontoh logo.** The mark is a large rounded H with `RE` and `AL` stacked in
  its gap, rendered flat from Google Sans Flex in a single Material purple colour (no
gradients, no cell backgrounds): H has moderate weight/roundness and RE/AL are
rotated 90° clockwise inside two transparent manuscript cells filling the
upper and lower counters (`tools/make_logo.py`). It appears in the README banner, boot images,
  home header and About/version page. Slogan: `Pure <model>, be light.` where
  `<model>` comes from `bp_board_short()` (`V1` on TempoTec V1, `R1` on HiBy
  R1; abbreviation rules are in `docs/PORTING.md`).
- **Compact-screen ergonomics.** Touch targets stay at least 40–44 px, the
  8 px spacing rhythm is preserved, and no layout geometry was enlarged beyond
  the V1 panel.

## Landscape USB DAC mode

Opening the DAC page arms DAC mode automatically and keeps the option on for
the whole time the page is open (it is stopped when leaving). While DAC mode is
starting or active the panel switches to a direct 320×240 landscape layout:

- upper half: the host's negotiated sample rate in a huge Google Sans Flex
  display face (tight viewBox glyphs, `tools/make_dac_font.py`), with status
  and fallback notices underneath;
- lower half: two tonal rounded buttons at the same font size — **GAIN**
  (high/low gain, filled when high) and **L.LATENCY** (low-latency buffer,
  filled when on);
- a back-direction edge swipe (from either landscape edge inward) exits DAC
  mode and returns to the previous screen.

The direct framebuffer path reuses the existing landscape video blit and touch
mapping (`x_l = 319 − y_panel`, `y_l = x_panel`).

## Token reference

`src/gui/shell/md3.h` contains:

- shape scale: `XS 4`, `SM 8`, `MD 12`, `LG 16`, `XL 20`;
- spacing scale `MD3_SPACE_1..6` (4–24 px);
- minimum touch targets `MD3_TOUCH_MIN` / `MD3_TOUCH_COMPACT`;
- state layer opacities (`8 % / 10 % / 16 %`);
- motion durations (`SHORT1..EXTRA_LONG1`, 50–450 ms).

Shared LVGL styles and tonal getters are exposed from
`src/gui/shell/theme.h` (`theme_primary_container()`,
`theme_on_primary_container()`, `theme_surface_container_high()`,
`theme_outline_variant()`, `theme_style_tonal_button`, ...), so theme and
accent changes repaint every adopting page automatically.

## Accessibility notes

- Body text remains on high-contrast `text_primary` / `text_secondary` roles;
  container ink is chosen to stay readable on tonal fills.
- All controls keep a visible pressed state and at least a 40 px hit area on
  compact chrome (44 px where layout allows).
- UI animations and the ripple remain independently switchable in
  **Settings → Appearance** for users who prefer reduced motion.

### Landscape DAC mode (1.0.5 update)
- Pure black background; the huge sample-rate readout has square (non-rounded)
  corners, fills the upper-half height as far as its width allows, is
  left-aligned, has no card/frame, and is drawn in pure white.
- A compact translucent status bar at the top shows volume icon + reading, the
  clock, and battery percentage + icon, matching the portrait top bar.
- GAIN and L.LATENCY buttons keep equal heights; the active fill is a deeper
  Material purple with white ink, and the corner radius is reduced from 18 to
  14 px.

### Smooth window transitions and µITRON scheduling (1.0.6 update)
- Page slide/cross-fade transitions now freeze both the outgoing and incoming
  screens into RGB565 snapshots and animate two opaque images while the live
  destination is hidden. Per-frame widget-tree redraws, text shaping and alpha
  blending are gone from the slide path.
- Tile-page expand and return transitions freeze the page underneath the
  growing card or fading snapshot as well.
- The software circle mask cache (16) and shadow corner cache (32) are larger,
  avoiding repeated anti-aliased mask generation for the theme's rounded cards.
- The µITRON pthread compatibility layer now applies SCHED_IDLE / SCHED_RR /
  SCHED_FIFO / SCHED_OTHER to the underlying Linux BSP thread as well as the
  ITRON task priority. Background workers are idle again, the stream bridge
  keeps nice 10, and RT/nice requests actually take effect; this removes the
  scheduler regression that made streaming UI as heavy as the old build.
- Calculator keypad captions are restored when the page loads, preventing the
  language relabel walk from rewriting digit keys whose text collides with
  short translation values.
- Apple Music seeks: checkpoint fallback uses the post-jump base frame rather
  than frame 0, produced-frame accounting is always updated on flush, and the
  audio thread restarts the stream source if a jump producer dies before the
  requested point, so large seek-bar jumps recover instead of stopping.

### Temporary logo, DAC refinements, Apple Music performance and HIG motion (1.0.7 update)
- The temporary logo is the Lucide **scan-box** icon in flat bright magenta
  (`#FF2BD6`), regenerated for the app header, About/version screen, boot
  JPEGs and README banner.
- DAC mode: the rate readout uses a fixed size calibrated so four digits plus
  ` kHz` (`8888 kHz`) span the panel width, left-aligned; longer strings
  auto-shrink to fit. Disconnected DAC shows `0 kHz`. While DAC mode owns the
  screen the screensaver is suppressed, direct video is suspended on screen
  off, and the DAC frame is rendered before the backlight returns so touch
  works immediately without a swipe.
- Apple Music: cache-while-playing is now opt-in (off by default) and, when
  enabled, paced ahead of playback instead of written at full speed. Fragment
  HTTP fetches retry transient failures before ending the track; the stream
  producer stays below the interface (nice 5). The V1 skips the full-screen
  lyrics bitmap mask layer during scrolling. Home shelves and Library albums
  build progressively in small timer batches with an inline Material progress
  ring (no full-screen modal veil).
- Apple HIG-style motion: shared eased state transitions (110 ms press
  feedback, 240 ms state/release transitions, ease-out/emphasised curves,
  disabled by Appearance → UI animations) apply to buttons, cards, rows,
  switches, sliders, pills, Apple Music tabs, quick-panel page dots, popovers,
  toasts and the power menu.

### Nova Square default face, banner refresh and E-AC-3 auto gain (1.0.8 update)
- The temporary README banner now presents Hontoh's own strengths — a light,
  responsive µITRON core, Sonix-familiar controls, and Spatial Audio — with no
  frames or feature-chip boxes, and all banner text is outlined Nova Square.
- The default English UI face is **Nova Square** (`NovaSquare.ttf`, SIL OFL
  1.1) in the firmware's `fonts` directory. Because Nova Square has one
  weight, bold UI sizes use the same face. Noto Sans stays chained behind it
  for Cyrillic, Greek, CJK and symbols.
- **Music → Settings → E-AC-3 auto gain** (above High gain, on by default)
  applies a +4 dB make-up gain to decoded E-AC-3 PCM so E-AC-3, including
  Apple Music's JOC/Atmos streams and local E-AC-3 files, sits closer to the
  level of AAC/ALAC/FLAC. It applies to all playback and takes effect at once,
  including during crossfades.

### Developer options: CPU overclock and 60 fps UI (1.0.9 update)
- Developer options has a **CPU overclock** switch (off by default). The
  X1600E is an asymmetric dual-core SoC: the primary XBurst1 core is rated at
  1.0 GHz (the stock device tree's top operating point is 1.2 GHz) and the
  V1's stock firmware runs that core at 800 MHz, while the secondary XBurst0
  real-time/security core runs at its stock 240 MHz and is not changed.
  Enabling the switch reprograms the CPM clock tree for the XBurst1 core at
  the next start to 1.5 GHz — beyond the SoC's rating, hence opt-in only —
  while L2 cache runs at 500 MHz (under the SDK's 650 MHz limit) and
  DDR/AHB/APB stay at their stock clocks. This removes the CPU-side ceiling on
  LVGL frame rendering for a smoother 60 fps interface.
- The switch is applied after a restart and shows a confirmation popup saying
  so. The trial marker is written to the card before the clock switch, and
  automatically disables the overclock on the next start if a boot fails to
  reach the stability confirmation window (10 seconds) — so a hang right
  after the switch itself cannot loop.
