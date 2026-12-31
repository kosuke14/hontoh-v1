# Hontoh UI design

Hontoh refreshes the SonixOS interface with a Material 3 / Android 17-inspired
design language adapted to the **240×320** TempoTec V1 touch panel. The goal is
a calm, tonal, high-contrast UI that remains comfortable on a small screen
rather than copying a phone layout literally.

Reference guidelines:

- Material Design 3 — https://m3.material.io/
- Material 3 color roles and tonal palettes — https://m3.material.io/styles/color/roles
- Material 3 shape scale — https://m3.material.io/styles/shapes-corner-radius
- Material 3 motion — https://m3.material.io/styles/motion/overview
- Android accessibility touch-target guidance — https://support.google.com/accessibility/android/answer/7101858

## What changed

- **Tonal surfaces instead of flat grey cards.** Dark and Light palettes now
  use Material 3-style tonal neutrals, with raised surface containers and an
  accent-derived primary container. The accent picker remains dynamic, so the
  tonal roles follow the chosen seed colour.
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
- **Compact-screen ergonomics.** Touch targets stay at least 40–44 px, the
  8 px spacing rhythm is preserved, and no layout geometry was enlarged beyond
  the V1 panel.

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
