#pragma once
#include <stdint.h>

// Bitmap fonts for characters 32..255 in ISO 8859-2. Each glyph is `height` rows,
// bit 15 is the leftmost pixel. `width` is the cell width on the screen.
typedef struct {
    uint8_t width, height;
    const uint16_t *rows;
} font_t;

extern const font_t font_5x8, font_7x13, font_9x15;

static inline uint16_t font_row(const font_t *f, uint8_t ch, int y)
{
    if (ch < 32) ch = '?';
    return f->rows[(ch - 32) * f->height + y];
}
