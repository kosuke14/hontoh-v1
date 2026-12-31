#include "dacpage.h"

#include <stdio.h>

#include "src/gui/shell/confirm.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/core/config.h"
#include "src/system/core/panel.h"
#include "src/system/audio/usbdac.h"
#include "src/gui/settings/musicsettings.h"
#include "src/gui/audio/dacfont.h"
#include <string.h>

lv_obj_t *dacpage_screen;

static lv_obj_t *mode_switch;
static lv_obj_t *low_latency_switch;
static lv_obj_t *big_icon;
static lv_obj_t *format_label;
static lv_obj_t *status_label;
static lv_obj_t *charge_btn;
static lv_obj_t *charge_glyph;
static lv_timer_t *poll_timer;
static unsigned last_serial = (unsigned)-1;
static bool page_active;
static bool land_active;
static lv_timer_t *land_timer;
static lv_obj_t *land_touch;
static int land_press_x, land_press_y;
static bool land_pressed, land_moved, land_press_gain, land_press_lat;
static int land_pressed_btn; // 0 none, 1 gain, 2 latency
static lv_color_t status_normal_color; // the theme's colour, captured at build time
static void landscape_enter(void);
static void landscape_leave(void);

static void refresh_charge_glyph(void) {
	if (!charge_glyph) {
		return;
	}
	// A lightning bolt when the cable is allowed to charge, the struck-through
	// one when it is not.
	lv_image_set_src(charge_glyph, usbdac_charging_enabled() ? &icon_zap : &icon_zap_off);
}

static void refresh(void) {
	usbdac_state_t st;
	usbdac_get_state(&st);

	// While the DAC page is open DAC mode is always on; the switch follows the
	// mode rather than the finger, so a transient start/failed start is shown
	// honestly. Leaving the page stops DAC mode.
	if (page_active || st.active || st.starting) {
		lv_obj_add_state(mode_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(mode_switch, LV_STATE_CHECKED);
	}
	if (page_active && display_video_supported()) {
		if ((st.active || st.starting) && !land_active) {
			landscape_enter();
		} else if (!st.active && !st.starting && land_active) {
			landscape_leave();
		}
	}

	// Dimmed when the mode is off, but never LV_STATE_DISABLED: a disabled LVGL
	// object stops receiving presses altogether, so the button stays clickable
	// and explains itself instead of silently doing nothing.
	lv_obj_set_style_opa(charge_glyph, st.active ? LV_OPA_COVER : LV_OPA_40, 0);
	refresh_charge_glyph();

	// Back to the theme's colour unless the checks below make it red. Set, never
	// removed: lv_obj_remove_style(obj, NULL, ...) drops every local style on
	// that part, width, font and alignment included. The colour to restore is
	// captured at build time, before anything local is set over it.
	lv_obj_set_style_text_color(status_label, status_normal_color, 0);

	if (st.error[0]) {
		lv_label_set_text(format_label, "");
		lv_label_set_text(status_label, st.error);
		lv_obj_set_style_text_color(status_label, lv_color_make(224, 27, 36), 0);
		return;
	}

	if (st.starting) {
		lv_label_set_text(format_label, "");
		lv_label_set_text(status_label, tr("dac_turning_on_2"));
		return;
	}

	if (!st.active) {
		lv_label_set_text(format_label, "");
		lv_label_set_text(status_label, tr("dac_note"));
		return;
	}

	if (!st.streaming) {
		lv_label_set_text(format_label, "");
		lv_label_set_text(status_label, tr("dac_waiting"));
		return;
	}

	// The numbers under the icon. The rate is the host's choice: the gadget
	// announces the whole range and the computer picks one.
	//
	// Sample rate only: the driver always delivers 32-bit words whatever the
	// host negotiated, so a bit depth printed here would always read 32.
	char text[64];
	if (st.dsd) {
		// DoP carries sixteen DSD bits in each PCM-rate frame. Show the source
		// rate and multiplier, not the carrier rate selected by the USB host.
		long long dsd_rate = (long long)st.sample_rate * 16;
		long long multiple = dsd_rate / 44100;
		if (dsd_rate > 0 && dsd_rate % 44100 == 0 &&
			(multiple == 64 || multiple == 128 || multiple == 256)) {
			snprintf(text, sizeof(text), "DSD%lld  %.1f MHz", multiple, (double)dsd_rate / 1000000.0);
		} else {
			snprintf(text, sizeof(text), "DSD (DoP)  %.1f kHz carrier", st.sample_rate / 1000.0);
		}
	} else if (st.sample_rate % 1000 == 0) {
		snprintf(text, sizeof(text), "%d kHz", st.sample_rate / 1000);
	} else {
		snprintf(text, sizeof(text), "%.1f kHz", st.sample_rate / 1000.0);
	}
	lv_label_set_text(format_label, text);
	lv_label_set_text(status_label, tr(st.low_latency_fallback ? "dac_low_latency_fallback" : "dac_playing"));
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_screen_active() != dacpage_screen) {
		return;
	}
	unsigned now = usbdac_serial();
	if (now == last_serial) {
		return;
	}
	last_serial = now;
	refresh();
}

// Applies whatever the switch currently says.
static void apply_mode_from_switch(void) {
	// DAC mode stays on for the whole time the DAC page is open. Tapping the
	// row while an error is shown retries the start; it never turns the option
	// off here (leaving the page does that).
	if (page_active) {
		lv_obj_add_state(mode_switch, LV_STATE_CHECKED);
		usbdac_state_t st;
		usbdac_get_state(&st);
		if (!st.active && !st.starting) usbdac_start();
	} else if (lv_obj_has_state(mode_switch, LV_STATE_CHECKED)) {
		usbdac_start();
	} else {
		usbdac_stop();
	}
	last_serial = (unsigned)-1;
	refresh();
}

// The whole row toggles, not just the switch: a 68x36 switch at the far edge of
// the screen is a small target, and the row gives one the width of the page
// whatever else may sit over that corner.
static void mode_row_cb(lv_event_t *e) {
	(void)e;
	if (lv_obj_has_state(mode_switch, LV_STATE_CHECKED)) {
		lv_obj_remove_state(mode_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_add_state(mode_switch, LV_STATE_CHECKED);
	}
	apply_mode_from_switch();
}

static void mode_cb(lv_event_t *e) {
	(void)e;
	// The stored switch rather than the event target, matching every other
	// toggle in the settings pages: the target of a VALUE_CHANGED can be the
	// row rather than the switch depending on how the row was built.
	apply_mode_from_switch();
}

static void apply_low_latency_from_switch(void) {
	usbdac_set_low_latency(lv_obj_has_state(low_latency_switch, LV_STATE_CHECKED));
	last_serial = (unsigned)-1;
	refresh();
}

static void low_latency_row_cb(lv_event_t *e) {
	(void)e;
	if (lv_obj_has_state(low_latency_switch, LV_STATE_CHECKED)) {
		lv_obj_remove_state(low_latency_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_add_state(low_latency_switch, LV_STATE_CHECKED);
	}
	apply_low_latency_from_switch();
}

static void low_latency_cb(lv_event_t *e) {
	(void)e;
	apply_low_latency_from_switch();
}

static bool leaving;

// Leaves for real; the guard below lets the chevron through once `leaving` is
// set. Deferred by one turn of the event loop because really_leave() runs from
// inside the confirmation dialog's own handler, and navigating out from under a
// dialog that is still closing leaves the screen change undone.
static void leave_async(void *user) {
	(void)user;
	back_btn_cb(NULL);
	leaving = false;
}

static void really_leave(void *user) {
	(void)user;
	usbdac_stop();
	last_serial = (unsigned)-1;
	refresh();
	leaving = true;
	lv_async_call(leave_async, NULL);
}

// The back chevron and the swipe both come through here. Returning true means
// "handled, stay put": DAC mode is not something to wander out of by accident
// with a computer streaming through the cable. Once it is off the guard steps
// aside and back works as it does anywhere else.
static bool back_guard(void) {
	if (leaving || !usbdac_is_active()) {
		return false;
	}
	confirm_show("dac_leave_dac_mode",
				 "dac_leave_confirm_note", "leave",
				 really_leave, NULL);
	return true;
}

static void charge_cb(lv_event_t *e) {
	(void)e;
	if (!usbdac_is_active()) {
		gui_notify_popup("dac_turn_dac_mode_on_first");
		return;
	}
	// The choice is written to the config, so a player set never to charge in
	// DAC mode stays that way across reboots.
	bool now_on = !usbdac_charging_enabled();
	usbdac_set_charging(now_on);
	refresh_charge_glyph();

	// The two glyphs differ by one thin diagonal stroke, which at 34 px is not
	// enough to tell a state change from a button that did nothing. Say it in
	// words as well.
	gui_notify_popup(now_on ? "dac_usb_charging_on" : "dac_usb_charging_off");
}

bool dacpage_is_holding(void) {
	return usbdac_is_active() && lv_screen_active() == dacpage_screen;
}

// Same shape as the corner buttons on the music page.
static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_obj_t **glyph_out) {
	lv_obj_t *button = lv_btn_create(dacpage_screen);
	settingsrow_place_corner_button(button, cfg, slot);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(icon, cfg);
	lv_obj_center(icon);
	if (glyph_out) {
		*glyph_out = icon;
	}
	return button;
}

// ---------------------------------------------------------------------------
// Landscape DAC mode
//
// While DAC mode is active the panel is driven directly in 320x240 landscape:
// a huge Google Sans Flex sample-rate readout fills the upper half, and two
// tonal rounded buttons (GAIN and L.LATENCY) sit in the lower half. Touches are
// read through an invisible portrait LVGL overlay and mapped into landscape
// coordinates; a back-direction edge swipe leaves DAC mode.
// ---------------------------------------------------------------------------
#define LAND_W 320
#define LAND_H 240
#define LAND_BTN_Y 158
#define LAND_BTN_H 64
#define LAND_GAIN_X 16
#define LAND_GAIN_W 112
#define LAND_LAT_X 138
#define LAND_LAT_W 166
#define LAND_HINT_Y 230

static uint16_t land_buf[LAND_W * LAND_H];

static inline uint16_t land_rgb(int r, int g, int b) {
	return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
static inline void land_blend(uint16_t *dst, uint16_t color, uint8_t a) {
	if (a == 0) return;
	if (a == 255) { *dst = color; return; }
	int dr = ((*dst >> 11) & 0x1f) << 3;
	int dg = ((*dst >> 5) & 0x3f) << 2;
	int db = (*dst & 0x1f) << 3;
	int r = (((color >> 11) & 0x1f) << 3);
	int g = (((color >> 5) & 0x3f) << 2);
	int b = ((color & 0x1f) << 3);
	int ia = 255 - a;
	int rr = (r * a + dr * ia) / 255;
	int gg = (g * a + dg * ia) / 255;
	int bb = (b * a + db * ia) / 255;
	*dst = land_rgb(rr, gg, bb);
}
static void land_fill(int x, int y, int w, int h, uint16_t color) {
	for (int yy = y; yy < y + h; yy++) {
		if (yy < 0 || yy >= LAND_H) continue;
		for (int xx = x; xx < x + w; xx++) {
			if (xx < 0 || xx >= LAND_W) continue;
			land_buf[yy * LAND_W + xx] = color;
		}
	}
}
static bool land_in_round(int px, int py, int x, int y, int w, int h, int r) {
	int x0 = x, y0 = y, x1 = x + w - 1, y1 = y + h - 1;
	if (px < x0 || px > x1 || py < y0 || py > y1) return false;
	if (r <= 0) return true;
	int cx = px < x0 + r ? x0 + r : (px > x1 - r ? x1 - r : px);
	int cy = py < y0 + r ? y0 + r : (py > y1 - r ? y1 - r : py);
	int dx = px - cx, dy = py - cy;
	return dx * dx + dy * dy <= r * r;
}
static void land_round_rect(int x, int y, int w, int h, int r, uint16_t fill, uint16_t border, int bw) {
	for (int yy = y; yy < y + h; yy++) {
		if (yy < 0 || yy >= LAND_H) continue;
		for (int xx = x; xx < x + w; xx++) {
			if (xx < 0 || xx >= LAND_W) continue;
			if (!land_in_round(xx, yy, x, y, w, h, r)) continue;
			if (bw > 0 && !land_in_round(xx, yy, x + bw, y + bw, w - 2 * bw, h - 2 * bw, r > bw ? r - bw : 0)) {
				land_buf[yy * LAND_W + xx] = border;
			} else {
				land_buf[yy * LAND_W + xx] = fill;
			}
		}
	}
}
static const dac_glyph_t *land_glyph(const dac_font_t *f, char ch) {
	int idx = (unsigned char)ch - 32;
	if (idx < 0 || idx >= f->count) return NULL;
	return &f->glyphs[idx];
}
static int land_text_width(const dac_font_t *f, const char *text, int scale_pct) {
	int w = 0;
	for (const char *p = text; *p; p++) {
		const dac_glyph_t *g = land_glyph(f, *p);
		if (g) w += g->advance;
	}
	return (w * scale_pct + 50) / 100;
}
static void land_text_draw(const dac_font_t *f, int x, int y, const char *text, uint16_t color, int scale_pct) {
	int cx = x;
	for (const char *p = text; *p; p++) {
		const dac_glyph_t *g = land_glyph(f, *p);
		if (!g) continue;
		if (g->w && g->h) {
			int gw = (g->w * scale_pct + 50) / 100;
			int gh = (g->h * scale_pct + 50) / 100;
			if (gw < 1) gw = 1;
			if (gh < 1) gh = 1;
			int gx = cx + (g->xoff * scale_pct) / 100;
			int gy = y + (g->yoff * scale_pct) / 100;
			for (int py = 0; py < gh; py++) {
				int sy = py * g->h / gh;
				int dy = gy + py;
				if (dy < 0 || dy >= LAND_H) continue;
				for (int px = 0; px < gw; px++) {
					int sx = px * g->w / gw;
					int dx = gx + px;
					if (dx < 0 || dx >= LAND_W) continue;
					uint8_t a = f->pixels[g->off + (uint32_t)sy * g->w + sx];
					land_blend(&land_buf[dy * LAND_W + dx], color, a);
				}
			}
		}
		cx += (g->advance * scale_pct + 50) / 100;
	}
}
static void land_text_centered(const dac_font_t *f, int cy_top, const char *text, uint16_t color, int scale_pct, int x0, int x1) {
	int w = land_text_width(f, text, scale_pct);
	int x = x0 + (x1 - x0 - w) / 2;
	if (x < 0) x = 0;
	land_text_draw(f, x, cy_top, text, color, scale_pct);
}
static void land_format_rate(const usbdac_state_t *st, char *main_s, size_t main_n, char *sub, size_t sub_n) {
	main_s[0] = '\0';
	sub[0] = '\0';
	if (st->sample_rate <= 0) return;
	if (st->dsd) {
		long long dsd = (long long)st->sample_rate * 16;
		long long mult = dsd / 44100;
		if (dsd > 0 && dsd % 44100 == 0 && (mult == 64 || mult == 128 || mult == 256)) {
			snprintf(main_s, main_n, "DSD%lld", mult);
			snprintf(sub, sub_n, "%.1f MHz", (double)dsd / 1000000.0);
		} else {
			snprintf(main_s, main_n, "DSD");
			snprintf(sub, sub_n, "%.1f kHz", st->sample_rate / 1000.0);
		}
	} else if (st->sample_rate % 1000 == 0) {
		snprintf(main_s, main_n, "%d kHz", st->sample_rate / 1000);
	} else {
		snprintf(main_s, main_n, "%.1f kHz", st->sample_rate / 1000.0);
	}
}
static void land_render(void) {
	// Material You dark tonal background: deep neutral with quiet blue bias.
	for (int y = 0; y < LAND_H; y++) {
		int t = y * 255 / (LAND_H - 1);
		int r = 16 + (22 - 16) * t / 255;
		int g = 18 + (26 - 18) * t / 255;
		int b = 24 + (40 - 24) * t / 255;
		uint16_t c = land_rgb(r, g, b);
		for (int x = 0; x < LAND_W; x++) land_buf[y * LAND_W + x] = c;
	}
	// subtle upper tonal pane
	land_round_rect(10, 8, LAND_W - 20, 124, 22, land_rgb(24, 28, 42), land_rgb(58, 72, 104), 1);
	land_fill(24, 137, LAND_W - 48, 1, land_rgb(52, 64, 92));

	usbdac_state_t st;
	usbdac_get_state(&st);
	uint16_t ink = land_rgb(0xDC, 0xE6, 0xFF);
	uint16_t accent = land_rgb(0xA8, 0xC7, 0xFA);
	uint16_t mute = land_rgb(0x93, 0x9F, 0xBC);

	land_text_draw(&dac_font_small, 22, 14, "USB DAC", accent, 100);
	const char *tag = st.error[0] ? "ERROR" : (st.starting ? "STARTING" : (!st.active ? "OFF" : (st.streaming ? "STREAMING" : "WAITING")));
	int tag_w = land_text_width(&dac_font_small, tag, 100);
	land_text_draw(&dac_font_small, LAND_W - 22 - tag_w, 14, tag,
				   st.error[0] ? land_rgb(0xF2, 0xB8, 0xB5) : accent, 100);

	char main_s[48], sub[48];
	land_format_rate(&st, main_s, sizeof(main_s), sub, sizeof(sub));
	if (!main_s[0]) snprintf(main_s, sizeof(main_s), "--");
	// Choose the largest scale that fits the upper pane width.
	int scale = 100;
	int max_w = LAND_W - 44;
	int nat_w = land_text_width(&dac_font_rate, main_s, 100);
	if (nat_w > max_w) scale = max_w * 100 / nat_w;
	if (scale < 35) scale = 35;
	int main_h = (dac_font_rate.line_height * scale + 50) / 100;
	int main_y = 18 + (88 - main_h) / 2;
	if (main_y < 16) main_y = 16;
	land_text_centered(&dac_font_rate, main_y, main_s, ink, scale, 10, LAND_W - 10);
	if (sub[0]) {
		land_text_centered(&dac_font_small, 104, sub, accent, 100, 10, LAND_W - 10);
	}
	if (st.error[0]) {
		land_text_centered(&dac_font_small, 118, st.error, land_rgb(0xF2, 0xB8, 0xB5), 100, 20, LAND_W - 20);
	} else if (!st.active && !st.starting) {
		land_text_centered(&dac_font_small, 118, "CONNECT USB", mute, 100, 20, LAND_W - 20);
	} else if (st.low_latency_fallback) {
		land_text_centered(&dac_font_small, 118, "STANDARD BUFFER", mute, 100, 20, LAND_W - 20);
	}

	bool gain_on = musicsettings_high_gain();
	bool lat_on = usbdac_low_latency_enabled();
	uint16_t btn_off_fill = land_rgb(24, 29, 43);
	uint16_t btn_off_border = land_rgb(92, 106, 140);
	uint16_t btn_on_fill = land_rgb(0xA8, 0xC7, 0xFA);
	uint16_t btn_on_border = land_rgb(0xD6, 0xE3, 0xFF);
	uint16_t btn_on_ink = land_rgb(11, 29, 58);

	bool gain_pressed = land_pressed_btn == 1;
	bool lat_pressed = land_pressed_btn == 2;
	uint16_t gfill = gain_on || gain_pressed ? btn_on_fill : btn_off_fill;
	uint16_t gborder = gain_on || gain_pressed ? btn_on_border : btn_off_border;
	uint16_t gink = gain_on || gain_pressed ? btn_on_ink : ink;
	land_round_rect(LAND_GAIN_X, LAND_BTN_Y, LAND_GAIN_W, LAND_BTN_H, 18, gfill, gborder, 2);
	int lh = dac_font_label.line_height;
	int gly = LAND_BTN_Y + (LAND_BTN_H - lh) / 2;
	land_text_centered(&dac_font_label, gly, "GAIN", gink, 100, LAND_GAIN_X, LAND_GAIN_X + LAND_GAIN_W);

	uint16_t lfill = lat_on || lat_pressed ? btn_on_fill : btn_off_fill;
	uint16_t lborder = lat_on || lat_pressed ? btn_on_border : btn_off_border;
	uint16_t link = lat_on || lat_pressed ? btn_on_ink : ink;
	land_round_rect(LAND_LAT_X, LAND_BTN_Y, LAND_LAT_W, LAND_BTN_H, 18, lfill, lborder, 2);
	land_text_centered(&dac_font_label, gly, "L.LATENCY", link, 100, LAND_LAT_X, LAND_LAT_X + LAND_LAT_W);

	land_text_centered(&dac_font_small, LAND_HINT_Y, "SWIPE BACK TO EXIT", mute, 100, 0, LAND_W);
	display_video_blit_rgb565(land_buf, LAND_W, LAND_H, LAND_W, NULL);
}
static void land_timer_cb(lv_timer_t *t) {
	(void)t;
	if (land_active) land_render();
}
static void landscape_leave(void) {
	if (!land_active) return;
	land_active = false;
	if (land_timer) { lv_timer_delete(land_timer); land_timer = NULL; }
	if (land_touch) { lv_obj_delete(land_touch); land_touch = NULL; }
	land_pressed = false;
	land_pressed_btn = 0;
	display_video_leave();
}
static void dac_exit_from_landscape(void) {
	usbdac_stop();
	landscape_leave();
	last_serial = (unsigned)-1;
	leaving = true;
	lv_async_call(leave_async, NULL);
}
static void land_touch_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	lv_indev_t *indev = lv_indev_active();
	if (!indev) return;
	lv_point_t p;
	lv_indev_get_point(indev, &p);
	// Panel (portrait) -> landscape source: panel (x,y) shows src (319-y, x).
	int lx = (LAND_W - 1) - p.y;
	int ly = p.x;
	if (code == LV_EVENT_PRESSED) {
		land_pressed = true;
		land_moved = false;
		land_press_x = lx;
		land_press_y = ly;
		land_pressed_btn = 0;
		if (lx >= LAND_GAIN_X && lx < LAND_GAIN_X + LAND_GAIN_W && ly >= LAND_BTN_Y && ly < LAND_BTN_Y + LAND_BTN_H) {
			land_pressed_btn = 1;
		} else if (lx >= LAND_LAT_X && lx < LAND_LAT_X + LAND_LAT_W && ly >= LAND_BTN_Y && ly < LAND_BTN_Y + LAND_BTN_H) {
			land_pressed_btn = 2;
		}
	} else if (code == LV_EVENT_PRESSING) {
		if (!land_pressed) return;
		int dx = lx - land_press_x, dy = ly - land_press_y;
		if (dx * dx + dy * dy > 14 * 14) {
			land_moved = true;
			land_pressed_btn = 0;
		}
	} else if (code == LV_EVENT_RELEASED) {
		if (!land_pressed) return;
		land_pressed = false;
		int dx = lx - land_press_x, dy = ly - land_press_y;
		int ady = dy < 0 ? -dy : dy;
		// Back-direction swipe: from either screen edge inward, or a long
		// rightward swipe (landscape back gesture).
		if ((land_press_x < 84 && dx > 48 && ady < 80) ||
			(land_press_x > LAND_W - 84 && dx < -48 && ady < 80) ||
			(dx > 92 && ady < 64)) {
			land_pressed_btn = 0;
			dac_exit_from_landscape();
			return;
		}
		if (!land_moved && land_pressed_btn) {
			if (land_pressed_btn == 1) {
				musicsettings_set_high_gain(!musicsettings_high_gain());
			} else if (land_pressed_btn == 2) {
				usbdac_set_low_latency(!usbdac_low_latency_enabled());
				last_serial = (unsigned)-1;
			}
		}
		land_pressed_btn = 0;
	} else if (code == LV_EVENT_PRESS_LOST) {
		land_pressed = false;
		land_pressed_btn = 0;
	}
	if (land_active) land_render();
}
static void landscape_enter(void) {
	if (land_active) return;
	if (!display_video_enter()) return;
	display_video_set_landscape(true);
	land_touch = lv_obj_create(dacpage_screen);
	lv_obj_set_size(land_touch, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(land_touch, 0, 0);
	lv_obj_set_style_bg_opa(land_touch, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(land_touch, 0, 0);
	lv_obj_set_style_pad_all(land_touch, 0, 0);
	lv_obj_set_scrollable(land_touch, false);
	lv_obj_set_clickable(land_touch, true);
	lv_obj_set_event_bubble(land_touch, false);
	lv_obj_add_event_cb(land_touch, land_touch_cb, LV_EVENT_ALL, NULL);
	lv_obj_move_foreground(land_touch);
	land_active = true;
	land_timer = lv_timer_create(land_timer_cb, 33, NULL);
	land_render();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	page_active = true;
	// In DAC mode the option is always on while this screen is open: opening
	// the page arms DAC mode and it is stopped only when leaving the page.
	if (!usbdac_is_active()) {
		usbdac_state_t st;
		usbdac_get_state(&st);
		if (!st.starting) usbdac_start();
	}
	if (mode_switch) lv_obj_add_state(mode_switch, LV_STATE_CHECKED);
	last_serial = (unsigned)-1;
	refresh();
}

static void unloaded_cb(lv_event_t *e) {
	(void)e;
	page_active = false;
	landscape_leave();
	usbdac_stop();
	last_serial = (unsigned)-1;
	if (mode_switch) lv_obj_remove_state(mode_switch, LV_STATE_CHECKED);
}

void dacpage_init(gui_config_t *cfg) {
	const bool compact = cfg->screen_width < 320;
	lv_obj_t *container = settingsrow_page(dacpage_screen, cfg, "dac");

	// The mode is a switch, not a side effect of arriving: the page can be
	// looked at, and the charging button read, without the cable being taken
	// over the moment it opens.
	mode_switch = NULL;
	lv_obj_t *mode_row = settingsrow_toggle(container, "dac_mode", &mode_switch, mode_cb);
	lv_obj_set_clickable(mode_row, true);
	lv_obj_add_event_cb(mode_row, mode_row_cb, LV_EVENT_CLICKED, NULL);

	// Smaller ALSA buffering is opt-in. It is saved across boots and can be
	// changed while the host is streaming; the worker reopens its output PCM
	// on the next input block, using a standard-buffer fallback if needed.
	low_latency_switch = NULL;
	lv_obj_t *latency_row = settingsrow_toggle(container, "dac_low_latency", &low_latency_switch, low_latency_cb);
	if (usbdac_low_latency_enabled()) {
		lv_obj_add_state(low_latency_switch, LV_STATE_CHECKED);
	}
	lv_obj_set_clickable(latency_row, true);
	lv_obj_add_event_cb(latency_row, low_latency_row_cb, LV_EVENT_CLICKED, NULL);

	// Straight into the flex flow, with no alignment of its own: the container
	// settingsrow_page() builds already centres its children on the cross axis,
	// and an object positioned by alignment leaves the flow and is measured as
	// taking no space, so it would overlap the row above and steal its presses.
	// The original 200 px mark nearly fills the V1's 240 px panel and pushes the
	// status copy below the fold. Give the image a compact layout box as well as
	// a smaller draw scale so it takes only the space it visibly occupies.
	big_icon = lv_image_create(container);
	lv_image_set_src(big_icon, &icon_dac_page);
	int icon_size = compact ? 96 : 200;
	int source_side = LV_MAX((int)icon_dac_page.header.w, (int)icon_dac_page.header.h);
	lv_obj_set_size(big_icon, icon_size, icon_size);
	lv_image_set_inner_align(big_icon, LV_IMAGE_ALIGN_CENTER);
	if (source_side > 0) {
		lv_image_set_scale(big_icon, (uint32_t)(LV_SCALE_NONE * icon_size / source_side));
	}
	lv_obj_set_style_margin_top(big_icon, compact ? 8 : 40, 0);

	format_label = lv_label_create(container);
	lv_obj_set_width(format_label, lv_pct(100));
	lv_label_set_long_mode(format_label, LV_LABEL_LONG_WRAP);
	// The theme's own text style, not the inherited default, which is black and
	// so invisible on the dark theme.
	lv_obj_add_style(format_label, &theme_style_text, 0);
	lv_obj_set_style_text_align(format_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(format_label, compact ? &font_ui_20_bold : &font_ui_24_bold, 0);
	lv_obj_set_style_margin_top(format_label, compact ? 6 : 20, 0);
	lv_label_set_text(format_label, "");

	status_label = lv_label_create(container);
	lv_obj_set_width(status_label, lv_pct(100));
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status_label, compact ? &font_ui_14 : &font_ui_22, 0);
	lv_obj_set_style_margin_top(status_label, compact ? 2 : 10, 0);
	lv_label_set_text(status_label, "");
	status_normal_color = lv_obj_get_style_text_color(status_label, LV_PART_MAIN);

	charge_btn = corner_button(cfg, 0, &icon_zap, &charge_glyph);
	lv_obj_add_event_cb(charge_btn, charge_cb, LV_EVENT_CLICKED, NULL);
	// settingsrow_title reserves CORNER_BTN_SIZE on the right, but the settings
	// container spans the whole screen and is built after this button, so the
	// button must come to the front to stay reachable.
	lv_obj_move_foreground(charge_btn);
	lv_obj_set_style_opa(charge_glyph, LV_OPA_40, 0);
	refresh_charge_glyph();

	lv_obj_add_event_cb(dacpage_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(dacpage_screen, unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_set_back_guard(dacpage_screen, back_guard);

	poll_timer = lv_timer_create(poll_cb, 250, NULL);
	(void)poll_timer;
}
