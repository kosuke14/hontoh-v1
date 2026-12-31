/*
 * Hontoh Material 3 Expressive-inspired design tokens.
 *
 * The V1 panel is 240x320 with a touch area that is comfortable only at 44 px
 * or larger controls, so the Android 17 / Material 3 Expressive language is
 * adapted rather than copied literally:
 *   - tonal surfaces and an emphasized primary accent instead of pure circles;
 *   - 12 px card / 8 px small-control corner rhythm (shape scale below);
 *   - 44 px minimum touch targets and 8 px spacing grid;
 *   - large title + compact body type hierarchy tuned for QVGA;
 *   - emphasized decelerate motion for page transitions and state layers.
 *
 * Everything here is header-only so UI tests can link individual source files
 * without a new translation unit.
 */
#ifndef HONTOH_MD3_H
#define HONTOH_MD3_H

#include "lvgl/lvgl.h"

/* Material 3 shape scale, adapted for a 240 px panel. */
typedef enum {
	MD3_SHAPE_NONE = 0,
	MD3_SHAPE_XS = 4,
	MD3_SHAPE_SM = 8,
	MD3_SHAPE_MD = 12,
	MD3_SHAPE_LG = 16,
	MD3_SHAPE_XL = 20,
	MD3_SHAPE_FULL = 999,
} md3_shape_t;

/* Spacing scale (dp-like pixels). */
#define MD3_SPACE_1 4
#define MD3_SPACE_2 8
#define MD3_SPACE_3 12
#define MD3_SPACE_4 16
#define MD3_SPACE_5 20
#define MD3_SPACE_6 24

/* Minimum touch target (Material 3: 48 dp; the V1's compact chrome uses 40-44). */
#define MD3_TOUCH_MIN 44
#define MD3_TOUCH_COMPACT 40

/* State layer opacities from the Material 3 interaction spec. */
#define MD3_STATE_HOVER_OPA   LV_OPA_8
#define MD3_STATE_FOCUS_OPA   LV_OPA_10
#define MD3_STATE_PRESSED_OPA LV_OPA_10
#define MD3_STATE_DRAGGED_OPA LV_OPA_16

/* Motion durations (milliseconds). */
#define MD3_DURATION_SHORT1 50
#define MD3_DURATION_SHORT2 100
#define MD3_DURATION_SHORT3 150
#define MD3_DURATION_MEDIUM1 200
#define MD3_DURATION_MEDIUM2 250
#define MD3_DURATION_MEDIUM3 300
#define MD3_DURATION_LONG1 350
#define MD3_DURATION_LONG2 400
#define MD3_DURATION_EXTRA_LONG1 450

static inline lv_color_t md3_color_mix(lv_color_t a, lv_color_t b, int pct_b) {
	if (pct_b < 0) pct_b = 0;
	if (pct_b > 100) pct_b = 100;
	int ia = 100 - pct_b;
	return lv_color_make((uint8_t)((a.red * ia + b.red * pct_b + 50) / 100),
						 (uint8_t)((a.green * ia + b.green * pct_b + 50) / 100),
						 (uint8_t)((a.blue * ia + b.blue * pct_b + 50) / 100));
}

/* Rounded-rectangle shape helper: never returns a full circle unless asked. */
static inline int md3_radius(md3_shape_t shape, int size) {
	if (shape == MD3_SHAPE_FULL) return size / 2;
	int r = (int)shape;
	int cap = size > 0 ? size / 2 : r;
	return r > cap ? cap : r;
}

/* Create a Material 3 tonal card container. Caller adds layout/content. */
static inline lv_obj_t *md3_tonal_surface(lv_obj_t *parent, lv_coord_t w, lv_coord_t h, md3_shape_t shape) {
	lv_obj_t *o = lv_obj_create(parent);
	if (!o) return NULL;
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(o, 0, 0);
	lv_obj_set_style_shadow_width(o, 0, 0);
	lv_obj_set_style_radius(o, md3_radius(shape, w < h ? w : h), 0);
	lv_obj_set_scrollable(o, false);
	return o;
}

#endif /* HONTOH_MD3_H */
