#ifndef DACFONT_H
#define DACFONT_H

#include <stdint.h>

typedef struct {
	uint8_t ch;
	uint8_t w, h;
	int8_t xoff, yoff;
	uint8_t advance;
	uint32_t off;
} dac_glyph_t;

typedef struct {
	const dac_glyph_t *glyphs;
	int count;
	const uint8_t *pixels;
	int ascent, descent, line_height;
} dac_font_t;

extern const dac_font_t dac_font_rate;
extern const dac_font_t dac_font_label;
extern const dac_font_t dac_font_bar;
extern const dac_font_t dac_font_small;

#endif
