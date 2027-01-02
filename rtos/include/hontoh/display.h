#ifndef HONTOH_DISPLAY_H
#define HONTOH_DISPLAY_H

#include <stdint.h>

#define HONTOH_SCREEN_WIDTH  240
#define HONTOH_SCREEN_HEIGHT 320

/* Boot handoff between stage-1 (0x80F00000) and the player (0x81000000).
 * Stage-1 writes MAGIC to this RAM word once the ST7789 panel, SLCD bus and
 * backlight are up.  The player's statically-linked copy of the display
 * driver checks it in x1600_display_init() so it adopts the live panel
 * instead of resetting/reinitialising it (which would blank the splash and
 * could fail independently of the working stage-1 setup).  The address is
 * in the unused top of the loader's 1 MiB window, between the two images. */
#define HONTOH_DISPLAY_HANDOFF_ADDR  0x80FFFFF0u
#define HONTOH_DISPLAY_HANDOFF_MAGIC 0x48444D31u	/* "HDM1" */

struct hontoh_rect {
	uint16_t x;
	uint16_t y;
	uint16_t w;
	uint16_t h;
};

/* Initialise the ST7789 240x320 panel and return the RGB565 framebuffer. */
int x1600_display_init(void);
uint16_t *x1600_display_fb(void);
uint32_t x1600_display_stride_px(void);

/* Push a dirty rectangle (NULL = full screen) to the panel. */
void x1600_display_flush(const struct hontoh_rect *r);
/* Push a rectangle from an external RGB565 buffer of the panel geometry. */
void x1600_display_flush_src(const uint16_t *fb, const struct hontoh_rect *r);

/* 0 off .. 100 full */
void x1600_display_set_backlight(uint8_t percent);

#endif /* HONTOH_DISPLAY_H */
