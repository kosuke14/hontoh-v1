// board_profile.h -- display/layout dimensions for the selected Hontoh board.
//
// The values come from the board descriptor in kernel/boards/ (selected with
// BOARD= at build time).  TempoTec V1 is the default; HiBy R1 is prepared with
// a regular 320x480 geometry so the same UI code can be ported without edits.

#ifndef SRC_GUI_BOARD_PROFILE_H_
#define SRC_GUI_BOARD_PROFILE_H_

#include <stdbool.h>

#include "lvgl/lvgl.h"

// Always true. Kept as a question because the pages that ask it read better
// than a comment would, and because the answer is now what was compiled
// rather than what the environment says: BOARD is not consulted.
bool bp_is_tempotec_v1(void);
bool bp_is_hiby_r1(void);
const char *bp_board_id(void);
const char *bp_board_name(void);
const char *bp_board_short(void);
const char *bp_slogan(void);
const char *bp_fb_path(void);
const char *bp_touch_event(void);
const char *bp_backlight_brightness(void);
const char *bp_backlight_max(void);
const char *bp_blank_path(void);
const char *bp_power_state_path(void);

int bp_screen_w(void);
int bp_screen_h(void);
int bp_padding(void);
int bp_status_bar_h(void);
int bp_tile_radius(void);

// Black quarter-circle masks on the system layer, matching the glass. 16 px on
// the V1 (about 2 mm of the 2" 240×320 IPS).
int bp_screen_corner_radius(void);

// Common compact-shell geometry. Callers which already have gui_config_t can
// key off screen_width; these helpers are for code built before the display
// exists (notably fonts_init()).
int bp_header_button_size(void);
int bp_header_button_gap(void);

// One geometry number per page element. The pairs were written for a 240-pixel
// V1 and a 480-pixel HiBy panel; only the compact half is reachable now, and
// the second argument is kept so the call sites still read as pairs of pixel
// sizes rather than as a bare number with a mysterious provenance.
int bp_pick(int compact, int regular);

// Fonts used by the most crowded player/list labels. fonts.c maps the named UI
// fonts to compact raster sizes for this panel, so pages which use font_ui_24
// directly do not keep 24 physical pixels on a 240-pixel display.
const lv_font_t *bp_title_font(void);
const lv_font_t *bp_artist_font(void);
const lv_font_t *bp_time_font(void);
const lv_font_t *bp_tile_label_font(void);
const lv_font_t *bp_queue_label_font(void);
const lv_font_t *bp_format_label_font(void);

#endif // SRC_GUI_BOARD_PROFILE_H_
