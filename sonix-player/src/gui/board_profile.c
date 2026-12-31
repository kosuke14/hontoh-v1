// Board profile implementation.  Every value is read from the board descriptor
// selected at build time (kernel/boards/board.h); this file has no hard-coded
// panel geometry any more.
#include "src/gui/board_profile.h"

#include "src/gui/fonts/fonts.h"
#include <string.h>
#include <stdio.h>
#include "../../../kernel/boards/board.h"

static const hontoh_board_t *bp_board(void) {
	return hontoh_board_current();
}

// Weak fallback for standalone UI tests that link board_profile.c without the
// kernel board objects. In the player build kernel/boards/board.c provides the
// strong definition selected by BOARD=.
__attribute__((weak)) const hontoh_board_t *hontoh_board_current(void) {
	static const hontoh_board_t fallback = {
		.id = "tempotec_v1", .display_name = "TempoTec V1", .short_name = "V1",
		.soc = "Ingenic X1600", .dac = "Dual Cirrus Logic CS43131",
		.screen_w = 240, .screen_h = 320, .padding = 6, .status_bar_h = 24,
		.tile_radius = 12, .screen_corner_radius = 16,
		.header_button_size = 36, .header_button_gap = 4, .ui_scale = 1,
		.touch_supported = true, .bluetooth_supported = true,
		.wifi_supported = true, .usb_dac_supported = true,
		.fb_path = "/dev/fb0", .touch_event = "/dev/input/event1",
		.touch_name_hint = "cst8xx",
		.backlight_brightness = "/sys/class/backlight/backlight_pwm0/brightness",
		.backlight_max = "/sys/class/backlight/backlight_pwm0/max_brightness",
		.blank_path = "/sys/class/graphics/fb0/blank",
		.power_state_path = "/sys/power/state",
		.alsa_card = "hw:0,0", .sd_mount = "/mnt/sd_0",
	};
	return &fallback;
}

bool bp_is_tempotec_v1(void) {
	return strcmp(bp_board()->id, "tempotec_v1") == 0;
}

bool bp_is_hiby_r1(void) {
	return strcmp(bp_board()->id, "hiby_r1") == 0;
}

const char *bp_board_id(void) { return bp_board()->id; }
const char *bp_board_name(void) { return bp_board()->display_name; }
const char *bp_board_short(void) { return bp_board()->short_name ? bp_board()->short_name : "V1"; }
const char *bp_slogan(void) {
	static char slogan[64];
	snprintf(slogan, sizeof(slogan), "Pure %s, be light.", bp_board_short());
	return slogan;
}
const char *bp_fb_path(void) { return bp_board()->fb_path; }
const char *bp_touch_event(void) { return bp_board()->touch_event; }
const char *bp_backlight_brightness(void) { return bp_board()->backlight_brightness; }
const char *bp_backlight_max(void) { return bp_board()->backlight_max; }
const char *bp_blank_path(void) { return bp_board()->blank_path; }
const char *bp_power_state_path(void) { return bp_board()->power_state_path; }

int bp_screen_w(void) { return bp_board()->screen_w; }
int bp_screen_h(void) { return bp_board()->screen_h; }
int bp_padding(void) { return bp_board()->padding; }
int bp_status_bar_h(void) { return bp_board()->status_bar_h; }
int bp_tile_radius(void) { return bp_board()->tile_radius; }
int bp_screen_corner_radius(void) { return bp_board()->screen_corner_radius; }
int bp_header_button_size(void) { return bp_board()->header_button_size; }
int bp_header_button_gap(void) { return bp_board()->header_button_gap; }

int bp_pick(int compact, int regular) {
	return bp_board()->ui_scale > 1 ? regular : compact;
}

const lv_font_t *bp_title_font(void) { return &font_ui_16; }
const lv_font_t *bp_artist_font(void) { return &font_ui_14; }
const lv_font_t *bp_time_font(void) { return &font_ui_14; }
const lv_font_t *bp_tile_label_font(void) { return &font_ui_14; }
const lv_font_t *bp_queue_label_font(void) { return &font_ui_14; }
const lv_font_t *bp_format_label_font(void) { return &font_ui_14; }
