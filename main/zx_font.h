#pragma once

#include <stdint.h>

#define ZX_FONT_WIDTH 6
#define ZX_FONT_HEIGHT 8
#define ZX_FONT_GLYPH_COUNT 160

extern const uint8_t zx_font_glyphs[ZX_FONT_GLYPH_COUNT][ZX_FONT_HEIGHT];

const uint8_t *zx_font_glyph(uint8_t cell);
