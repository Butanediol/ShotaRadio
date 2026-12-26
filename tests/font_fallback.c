/* Requires a system text font and emoji coverage (e.g. Noto Color Emoji).
 * CI sets SR_TEST_FONT to a limited Latin font and SR_TEST_REQUIRE_CJK=1
 * where CJK fonts are provisioned. SR_TEST_FALLBACK can name a second
 * limited font. Neither override should contain the test emoji. */
#include "sr_font.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PX = 44, WIDTH = 192, HEIGHT = 128, NOTE = 0x1F3B5, ROCKET = 0x1F680 };

typedef uint8_t Mask[WIDTH * HEIGHT];

static bool draw(SRFonts *fonts, int cp, Mask mask) {
    if (!sr_fonts_has(fonts, cp)) {
        fprintf(stderr, "Missing glyph U+%04X\n", cp);
        return false;
    }
    SRTextPen measure = {0}, render = {0};
    int ascent, ink = 0;
    int height = sr_font_line_height(fonts, PX, &ascent) + 8;
    if (height <= 8 || height > HEIGHT) return false;
    sr_font_step(fonts, PX, cp, &measure, NULL, 0, 0, 0, NULL);
    sr_font_step(fonts, PX, cp, &render, mask, WIDTH, height, ascent + 4, &ink);
    if (ink <= 0 || measure.x <= 0 || fabsf(measure.x - render.x) > 0.001f) {
        fprintf(stderr, "U+%04X ink %d, measured %.3f, rendered %.3f\n",
                cp, ink, measure.x, render.x);
        return false;
    }

    /* A fallback with an ascender taller than the primary must keep its ink. */
    Mask shifted = {0};
    SRTextPen short_line = {0};
    sr_font_step(fonts, PX, cp, &short_line, shifted, WIDTH, height, 1, NULL);
    unsigned normal = 0, high = 0;
    for (int i = 0; i < WIDTH * height; ++i) {
        normal += mask[i];
        high += shifted[i];
    }
    if (!normal || normal != high) {
        fprintf(stderr, "U+%04X lost ink near the top of the line\n", cp);
        return false;
    }
    return true;
}

static bool exercise(const char *primary, const char *fallback) {
    SRFonts *fonts = sr_fonts_create(primary, fallback);
    if (!fonts) {
        fprintf(stderr, "Cannot load %s\n", primary ? primary : "system font");
        return false;
    }
    Mask text = {0}, note = {0}, rocket = {0};
    bool ok = draw(fonts, 'A', text) && draw(fonts, NOTE, note) && draw(fonts, ROCKET, rocket);
    if (ok && !memcmp(note, rocket, sizeof(note))) {
        fprintf(stderr, "Distinct emoji produced identical masks\n");
        ok = false;
    }
    if (ok && (getenv("SR_TEST_REQUIRE_CJK") || sr_fonts_has(fonts, 0x4E2D))) {
        Mask cjk = {0};
        ok = draw(fonts, 0x4E2D, cjk);
    }
    sr_fonts_destroy(fonts);
    return ok;
}

int main(void) {
    if (!exercise(NULL, NULL)) return EXIT_FAILURE;
    const char *primary = getenv("SR_TEST_FONT");
    const char *fallback = getenv("SR_TEST_FALLBACK");
    if (primary && *primary && !exercise(primary, fallback ? fallback : primary)) return EXIT_FAILURE;
    return EXIT_SUCCESS;
}
