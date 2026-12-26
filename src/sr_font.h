#ifndef SR_FONT_H
#define SR_FONT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct SRFonts SRFonts;

typedef struct SRTextPen {
    float x;
    struct SRFontFace *previous;
    unsigned glyph;
} SRTextPen;

SRFonts *sr_fonts_create(const char *primary, const char *fallback);
void sr_fonts_destroy(SRFonts *fonts);
bool sr_fonts_has(SRFonts *fonts, int cp);
int sr_font_line_height(SRFonts *fonts, float px, int *ascent);

/* Advance the pen, optionally painting a mask at the given baseline. */
void sr_font_step(SRFonts *fonts, float px, int cp, SRTextPen *pen,
                  uint8_t *mask, int width, int height, int baseline, int *ink);
uint8_t *sr_font_atlas_glyph(SRFonts *fonts, float px, int cp, int *advance,
                             int *width, int *height, int *left, int *top);

#endif
