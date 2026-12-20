#ifndef SR_COLOR_H
#define SR_COLOR_H

#include <stdint.h>
#include <stdbool.h>

/**
 * Color palette extracted from an image.
 * Colors are stored in ARGB format (0xAARRGGBB).
 */
typedef struct SRColorPalette {
    uint32_t colors[5];      /* Dominant colors (ARGB format) */
    int count;               /* Number of colors extracted */
    float weights[5];        /* Relative frequency of each color */
} SRColorPalette;

/**
 * Extract dominant colors from RGBA image using k-means clustering.
 *
 * @param rgba_data Image data in RGBA format
 * @param width Image width in pixels
 * @param height Image height in pixels
 * @param num_colors Number of colors to extract (1-5)
 * @return Color palette with extracted colors
 */
SRColorPalette sr_color_extract_palette(
    const uint8_t *rgba_data,
    int width,
    int height,
    int num_colors
);

/**
 * Select theme colors from palette for background, spectrum, peak, and text.
 *
 * @param palette Color palette to select from
 * @param out_background Output background color (ARGB)
 * @param out_spectrum Output spectrum bar color (ARGB)
 * @param out_spectrum_peak Output spectrum peak highlight color (ARGB)
 * @param out_text Output text color (ARGB)
 */
void sr_color_select_full_theme(
    const SRColorPalette *palette,
    uint32_t *out_background,
    uint32_t *out_spectrum,
    uint32_t *out_spectrum_peak,
    uint32_t *out_text
);

/**
 * Select theme colors from palette for background, spectrum, and text.
 *
 * @param palette Color palette to select from
 * @param out_background Output background color (ARGB)
 * @param out_spectrum Output spectrum bar color (ARGB)
 * @param out_text Output text color (ARGB)
 */
void sr_color_select_theme(
    const SRColorPalette *palette,
    uint32_t *out_background,
    uint32_t *out_spectrum,
    uint32_t *out_text
);

/**
 * Derive 5 theme-harmonized focal element colors (kick, bass, chords, snare, hats)
 * and a muted architectural slate bar color for non-focal regions.
 *
 * @param background Background color (ARGB) used for WCAG contrast checks
 * @param spectrum Primary spectrum accent color (ARGB)
 * @param out_elem_colors Output array of 5 ARGB colors
 * @param out_muted_bar Output muted bar ARGB color
 */
void sr_color_select_element_colors(
    uint32_t background,
    uint32_t spectrum,
    uint32_t out_elem_colors[5],
    uint32_t *out_muted_bar
);

/**
 * Adjust color brightness by a factor.
 *
 * @param color Input color (ARGB)
 * @param factor Brightness factor (0.0 = black, 1.0 = unchanged, >1.0 = brighter)
 * @return Adjusted color (ARGB)
 */
uint32_t sr_color_adjust_brightness(uint32_t color, float factor);

/**
 * Adjust color saturation by a factor.
 *
 * @param color Input color (ARGB)
 * @param factor Saturation factor (0.0 = grayscale, 1.0 = unchanged, >1.0 = more saturated)
 * @return Adjusted color (ARGB)
 */
uint32_t sr_color_adjust_saturation(uint32_t color, float factor);

/**
 * Calculate contrast ratio between two colors (WCAG formula).
 *
 * @param color1 First color (ARGB)
 * @param color2 Second color (ARGB)
 * @return Contrast ratio (1.0 to 21.0)
 */
float sr_color_contrast_ratio(uint32_t color1, uint32_t color2);

#endif /* SR_COLOR_H */
