/* Export non-inline fx_glyph() symbol for pb-fix37 & live_ui (Zero-Fenestra EL1). */
#include <stdint.h>
#define fx_glyph fx_glyph_inline_impl
#include "fenestra_canvas.h"
#undef fx_glyph

uint8_t fx_glyph(char c, uint32_t row) {
    return fx_glyph_inline_impl(c, row);
}
