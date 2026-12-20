#include "sr_color.h"
#include <stdlib.h>
#include <math.h>
#include <float.h>

/* Helper structures for color processing */
typedef struct {
    float r, g, b;
} ColorRGB;

typedef struct {
    float h, s, v;
} ColorHSV;

/* Convert ARGB to RGB float */
static ColorRGB argb_to_rgb(uint32_t argb) {
    ColorRGB rgb;
    rgb.r = ((argb >> 16) & 0xFF) / 255.0f;
    rgb.g = ((argb >> 8) & 0xFF) / 255.0f;
    rgb.b = (argb & 0xFF) / 255.0f;
    return rgb;
}

/* Convert RGB float to ARGB */
static uint32_t rgb_to_argb(ColorRGB rgb) {
    uint8_t r = (uint8_t)(fminf(fmaxf(rgb.r, 0.0f), 1.0f) * 255.0f);
    uint8_t g = (uint8_t)(fminf(fmaxf(rgb.g, 0.0f), 1.0f) * 255.0f);
    uint8_t b = (uint8_t)(fminf(fmaxf(rgb.b, 0.0f), 1.0f) * 255.0f);
    return 0xFF000000 | (r << 16) | (g << 8) | b;
}

/* Convert RGB to HSV */
static ColorHSV rgb_to_hsv(ColorRGB rgb) {
    ColorHSV hsv;
    float max = fmaxf(rgb.r, fmaxf(rgb.g, rgb.b));
    float min = fminf(rgb.r, fminf(rgb.g, rgb.b));
    float delta = max - min;

    hsv.v = max;

    if (max < 0.00001f) {
        hsv.s = 0.0f;
        hsv.h = 0.0f;
        return hsv;
    }

    hsv.s = delta / max;

    if (delta < 0.00001f) {
        hsv.h = 0.0f;
        return hsv;
    }

    if (rgb.r >= max) {
        hsv.h = (rgb.g - rgb.b) / delta;
    } else if (rgb.g >= max) {
        hsv.h = 2.0f + (rgb.b - rgb.r) / delta;
    } else {
        hsv.h = 4.0f + (rgb.r - rgb.g) / delta;
    }

    hsv.h *= 60.0f;
    if (hsv.h < 0.0f) {
        hsv.h += 360.0f;
    }

    return hsv;
}

/* Convert HSV to RGB */
static ColorRGB hsv_to_rgb(ColorHSV hsv) {
    ColorRGB rgb;

    if (hsv.s <= 0.0f) {
        rgb.r = rgb.g = rgb.b = hsv.v;
        return rgb;
    }

    float hh = hsv.h;
    if (hh >= 360.0f) hh = 0.0f;
    hh /= 60.0f;

    int i = (int)hh;
    float ff = hh - i;
    float p = hsv.v * (1.0f - hsv.s);
    float q = hsv.v * (1.0f - (hsv.s * ff));
    float t = hsv.v * (1.0f - (hsv.s * (1.0f - ff)));

    switch (i) {
        case 0:
            rgb.r = hsv.v; rgb.g = t; rgb.b = p;
            break;
        case 1:
            rgb.r = q; rgb.g = hsv.v; rgb.b = p;
            break;
        case 2:
            rgb.r = p; rgb.g = hsv.v; rgb.b = t;
            break;
        case 3:
            rgb.r = p; rgb.g = q; rgb.b = hsv.v;
            break;
        case 4:
            rgb.r = t; rgb.g = p; rgb.b = hsv.v;
            break;
        case 5:
        default:
            rgb.r = hsv.v; rgb.g = p; rgb.b = q;
            break;
    }

    return rgb;
}

/* Calculate relative luminance (WCAG formula) */
static float calculate_luminance(ColorRGB rgb) {
    float r = rgb.r <= 0.03928f ? rgb.r / 12.92f : powf((rgb.r + 0.055f) / 1.055f, 2.4f);
    float g = rgb.g <= 0.03928f ? rgb.g / 12.92f : powf((rgb.g + 0.055f) / 1.055f, 2.4f);
    float b = rgb.b <= 0.03928f ? rgb.b / 12.92f : powf((rgb.b + 0.055f) / 1.055f, 2.4f);
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

/* Calculate squared distance between two colors */
static float color_distance_sq(ColorRGB c1, ColorRGB c2) {
    float dr = c1.r - c2.r;
    float dg = c1.g - c2.g;
    float db = c1.b - c2.b;
    return dr * dr + dg * dg + db * db;
}

/* Downsample image for faster processing */
static ColorRGB* downsample_image(const uint8_t *rgba_data, int width, int height,
                                   int *out_width, int *out_height) {
    const int target_size = 100;
    int new_width = width;
    int new_height = height;

    if (width > target_size || height > target_size) {
        float scale = (float)target_size / fmaxf(width, height);
        new_width = (int)(width * scale);
        new_height = (int)(height * scale);
    }

    *out_width = new_width;
    *out_height = new_height;

    ColorRGB *samples = malloc(new_width * new_height * sizeof(ColorRGB));
    if (!samples) return NULL;

    for (int y = 0; y < new_height; y++) {
        for (int x = 0; x < new_width; x++) {
            int src_x = (x * width) / new_width;
            int src_y = (y * height) / new_height;
            int src_idx = (src_y * width + src_x) * 4;

            samples[y * new_width + x].r = rgba_data[src_idx] / 255.0f;
            samples[y * new_width + x].g = rgba_data[src_idx + 1] / 255.0f;
            samples[y * new_width + x].b = rgba_data[src_idx + 2] / 255.0f;
        }
    }

    return samples;
}

/* Deterministic xorshift32 PRNG */
static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint32_t seed_from_samples(const ColorRGB *samples, int num_samples, int width, int height) {
    uint32_t h = 2166136261u;
    h = (h ^ (uint32_t)width) * 16777619u;
    h = (h ^ (uint32_t)height) * 16777619u;
    int step = num_samples / 64;
    if (step < 1) step = 1;
    for (int i = 0; i < num_samples; i += step) {
        uint32_t r = (uint32_t)(samples[i].r * 255.0f + 0.5f) & 0xFFu;
        uint32_t g = (uint32_t)(samples[i].g * 255.0f + 0.5f) & 0xFFu;
        uint32_t b = (uint32_t)(samples[i].b * 255.0f + 0.5f) & 0xFFu;
        uint32_t packed = (r << 16) | (g << 8) | b;
        h = (h ^ packed) * 16777619u;
    }
    return h ? h : 0x9E3779B9u;
}

/* K-means clustering to extract dominant colors */
SRColorPalette sr_color_extract_palette(const uint8_t *rgba_data, int width, int height,
                                         int num_colors) {
    SRColorPalette palette = {0};

    if (!rgba_data || width < 1 || height < 1 || num_colors < 1 || num_colors > 5) {
        return palette;
    }

    /* Downsample image for performance */
    int sample_width, sample_height;
    ColorRGB *samples = downsample_image(rgba_data, width, height, &sample_width, &sample_height);
    if (!samples) {
        return palette;
    }

    int num_samples = sample_width * sample_height;
    if (num_samples < num_colors) {
        free(samples);
        return palette;
    }

    /* At most five clusters; reuse one scratch buffer for initialization. */
    ColorRGB centroids[5];
    int cluster_counts[5];
    float *distances = malloc(num_samples * sizeof(float));
    if (!distances) {
        free(samples);
        return palette;
    }

    uint32_t rng = seed_from_samples(samples, num_samples, width, height);

    /* First centroid: deterministic pseudo-random sample */
    centroids[0] = samples[xorshift32(&rng) % (uint32_t)num_samples];

    /* Remaining centroids: k-means++ initialization */
    for (int k = 1; k < num_colors; k++) {
        float total_distance = 0.0f;
        for (int i = 0; i < num_samples; i++) {
            float min_dist = FLT_MAX;
            for (int j = 0; j < k; j++) {
                float dist = color_distance_sq(samples[i], centroids[j]);
                if (dist < min_dist) min_dist = dist;
            }
            distances[i] = min_dist;
            total_distance += min_dist;
        }

        int selected = (k * num_samples) / num_colors;
        if (total_distance > 0.0f) {
            float u = (float)(xorshift32(&rng) & 0x00FFFFFFu) / (float)0x01000000u;
            float r = u * total_distance;
            float cumsum = 0.0f;
            selected = num_samples - 1;
            for (int i = 0; i < num_samples; i++) {
                cumsum += distances[i];
                if (cumsum >= r) {
                    selected = i;
                    break;
                }
            }
        }

        centroids[k] = samples[selected];
    }
    free(distances);

    /* K-means iterations */
    const int max_iterations = 15;
    for (int iter = 0; iter < max_iterations; iter++) {
        /* Accumulate sums during assignment instead of scanning samples twice. */
        ColorRGB new_centroids[5] = {0};
        for (int k = 0; k < num_colors; k++) cluster_counts[k] = 0;
        for (int i = 0; i < num_samples; i++) {
            float min_dist = FLT_MAX;
            int best_cluster = 0;
            for (int k = 0; k < num_colors; k++) {
                float dist = color_distance_sq(samples[i], centroids[k]);
                if (dist < min_dist) {
                    min_dist = dist;
                    best_cluster = k;
                }
            }
            cluster_counts[best_cluster]++;
            new_centroids[best_cluster].r += samples[i].r;
            new_centroids[best_cluster].g += samples[i].g;
            new_centroids[best_cluster].b += samples[i].b;
        }

        for (int k = 0; k < num_colors; k++) {
            if (cluster_counts[k] > 0) {
                new_centroids[k].r /= cluster_counts[k];
                new_centroids[k].g /= cluster_counts[k];
                new_centroids[k].b /= cluster_counts[k];
            }
            centroids[k] = new_centroids[k];
        }
    }

    /* Build palette */
    palette.count = num_colors;
    for (int k = 0; k < num_colors; k++) {
        palette.colors[k] = rgb_to_argb(centroids[k]);
        palette.weights[k] = (float)cluster_counts[k] / num_samples;
    }

    free(samples);

    return palette;
}

static float clampf_local(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Select cohesive high-contrast theme colors from palette */
void sr_color_select_full_theme(const SRColorPalette *palette,
                                uint32_t *out_background,
                                uint32_t *out_spectrum,
                                uint32_t *out_spectrum_peak,
                                uint32_t *out_text) {
    if (!palette || palette->count == 0 ||
        !out_background || !out_spectrum || !out_spectrum_peak || !out_text) {
        return;
    }

    /* Check if cover art is near-monochrome */
    float max_sat = 0.0f;
    for (int i = 0; i < palette->count; i++) {
        if (palette->weights[i] <= 0.02f) continue;
        ColorHSV hsv = rgb_to_hsv(argb_to_rgb(palette->colors[i]));
        if (hsv.s > max_sat) {
            max_sat = hsv.s;
        }
    }
    bool is_monochrome = (max_sat < 0.12f);

    /* Background: favor chromatic dark/midtone dominant cluster over pure black/white */
    int bg_idx = 0;
    float best_bg_score = -1.0f;
    for (int i = 0; i < palette->count; i++) {
        ColorHSV hsv = rgb_to_hsv(argb_to_rgb(palette->colors[i]));
        float darkness_pref = 1.0f - fabsf(hsv.v - 0.30f);
        if (darkness_pref < 0.15f) darkness_pref = 0.15f;
        float chroma_pref = is_monochrome ? 1.0f : (0.25f + 0.75f * hsv.s);
        float weight_pref = powf(palette->weights[i] + 0.04f, 0.45f);
        float score = darkness_pref * chroma_pref * weight_pref;
        if (score > best_bg_score) {
            best_bg_score = score;
            bg_idx = i;
        }
    }

    ColorHSV bg_hsv = rgb_to_hsv(argb_to_rgb(palette->colors[bg_idx]));
    if (is_monochrome) {
        bg_hsv.h = 220.0f;
        bg_hsv.s = 0.05f;
        bg_hsv.v = 0.085f;
    } else {
        bg_hsv.s = clampf_local(bg_hsv.s, 0.24f, 0.52f);
        bg_hsv.v = clampf_local(bg_hsv.v, 0.06f, 0.12f);
    }
    *out_background = rgb_to_argb(hsv_to_rgb(bg_hsv));

    /* Primary spectrum accent */
    ColorHSV spec_hsv;
    if (is_monochrome) {
        spec_hsv.h = 220.0f;
        spec_hsv.s = 0.12f;
        spec_hsv.v = 0.82f;
    } else {
        int vibrant_idx = 0;
        float best_score = -1.0f;
        for (int i = 0; i < palette->count; i++) {
            ColorHSV hsv = rgb_to_hsv(argb_to_rgb(palette->colors[i]));
            float score = (0.35f + 0.65f * powf(hsv.s, 0.8f)) *
                          (0.30f + 0.70f * hsv.v) *
                          powf(palette->weights[i] + 0.03f, 0.35f);
            if (score > best_score) {
                best_score = score;
                vibrant_idx = i;
            }
        }
        spec_hsv = rgb_to_hsv(argb_to_rgb(palette->colors[vibrant_idx]));
        spec_hsv.s = clampf_local(spec_hsv.s, 0.50f, 0.86f);
        spec_hsv.v = clampf_local(spec_hsv.v, 0.74f, 0.94f);
    }

    *out_spectrum = rgb_to_argb(hsv_to_rgb(spec_hsv));

    /* Ensure readable WCAG contrast (>= 4.5) between spectrum and background */
    for (int step = 0; step < 10; step++) {
        if (sr_color_contrast_ratio(*out_spectrum, *out_background) >= 4.5f) {
            break;
        }
        spec_hsv.v = fminf(0.98f, spec_hsv.v + 0.04f);
        if (spec_hsv.s > 0.45f) {
            spec_hsv.s = fmaxf(0.45f, spec_hsv.s - 0.04f);
        }
        *out_spectrum = rgb_to_argb(hsv_to_rgb(spec_hsv));
    }

    /* Spectrum peak accent: warm/bright incandescent highlight tip */
    ColorHSV peak_hsv = spec_hsv;
    peak_hsv.h = fmodf(peak_hsv.h + 14.0f, 360.0f);
    peak_hsv.s *= 0.58f;
    peak_hsv.v = 0.98f;
    *out_spectrum_peak = rgb_to_argb(hsv_to_rgb(peak_hsv));

    /* Text: harmonized porcelain off-white */
    ColorHSV text_hsv = { bg_hsv.h, 0.04f, 0.97f };
    *out_text = rgb_to_argb(hsv_to_rgb(text_hsv));
}

/* Select theme colors from palette */
void sr_color_select_theme(const SRColorPalette *palette, uint32_t *out_background,
                            uint32_t *out_spectrum, uint32_t *out_text) {
    uint32_t unused_peak = 0;
    sr_color_select_full_theme(palette, out_background, out_spectrum, &unused_peak, out_text);
}

static float wrap_hue_deg(float h) {
    h = fmodf(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    return h;
}

void sr_color_select_element_colors(uint32_t background,
                                    uint32_t spectrum,
                                    uint32_t out_elem_colors[5],
                                    uint32_t *out_muted_bar) {
    if (!out_elem_colors || !out_muted_bar) return;

    ColorHSV base = rgb_to_hsv(argb_to_rgb(spectrum));
    bool is_mono = (base.s < 0.16f);

    /* Muted architectural slate for faded-out non-focal bars */
    ColorHSV muted;
    muted.h = base.h;
    muted.s = is_mono ? 0.04f : clampf_local(base.s * 0.22f, 0.08f, 0.20f);
    muted.v = 0.36f;
    uint32_t muted_argb = rgb_to_argb(hsv_to_rgb(muted));
    for (int step = 0; step < 6; step++) {
        if (sr_color_contrast_ratio(muted_argb, background) >= 1.85f) break;
        muted.v = fminf(0.50f, muted.v + 0.025f);
        muted_argb = rgb_to_argb(hsv_to_rgb(muted));
    }
    *out_muted_bar = muted_argb;

    ColorHSV elem_hsv[5];
    if (is_mono) {
        static const ColorHSV mono_palette[5] = {
            { 32.0f,  0.22f, 0.96f }, /* KICK */
            { 215.0f, 0.14f, 0.84f }, /* BASS */
            { 205.0f, 0.08f, 0.90f }, /* CHORDS */
            { 195.0f, 0.26f, 0.97f }, /* SNARE */
            { 45.0f,  0.10f, 0.98f }  /* HATS */
        };
        for (int e = 0; e < 5; e++) {
            elem_hsv[e] = mono_palette[e];
        }
    } else {
        /* Split-complementary editorial palette anchored to base hue */
        elem_hsv[0].h = wrap_hue_deg(base.h - 32.0f);
        elem_hsv[0].s = clampf_local(base.s * 1.08f, 0.68f, 0.90f);
        elem_hsv[0].v = 0.95f; /* KICK */

        elem_hsv[1].h = wrap_hue_deg(base.h);
        elem_hsv[1].s = clampf_local(base.s * 0.98f, 0.56f, 0.84f);
        elem_hsv[1].v = 0.86f; /* BASS */

        elem_hsv[2].h = wrap_hue_deg(base.h + 30.0f);
        elem_hsv[2].s = clampf_local(base.s * 0.88f, 0.50f, 0.78f);
        elem_hsv[2].v = 0.91f; /* CHORDS */

        elem_hsv[3].h = wrap_hue_deg(base.h + 152.0f);
        elem_hsv[3].s = clampf_local(base.s * 0.92f, 0.58f, 0.82f);
        elem_hsv[3].v = 0.96f; /* SNARE */

        elem_hsv[4].h = wrap_hue_deg(base.h + 195.0f);
        elem_hsv[4].s = clampf_local(base.s * 0.62f, 0.38f, 0.58f);
        elem_hsv[4].v = 0.98f; /* HATS */
    }

    for (int e = 0; e < 5; e++) {
        uint32_t c = rgb_to_argb(hsv_to_rgb(elem_hsv[e]));
        if (!is_mono) {
            for (int step = 0; step < 10; step++) {
                if (sr_color_contrast_ratio(c, background) >= 4.5f) break;
                elem_hsv[e].v = fminf(0.98f, elem_hsv[e].v + 0.04f);
                if (elem_hsv[e].s > 0.42f) {
                    elem_hsv[e].s = fmaxf(0.42f, elem_hsv[e].s - 0.04f);
                }
                c = rgb_to_argb(hsv_to_rgb(elem_hsv[e]));
            }
        }
        out_elem_colors[e] = c;
    }
}

/* Adjust color brightness */
uint32_t sr_color_adjust_brightness(uint32_t color, float factor) {
    ColorRGB rgb = argb_to_rgb(color);
    ColorHSV hsv = rgb_to_hsv(rgb);
    hsv.v *= factor;
    if (hsv.v > 1.0f) hsv.v = 1.0f;
    if (hsv.v < 0.0f) hsv.v = 0.0f;
    rgb = hsv_to_rgb(hsv);
    return rgb_to_argb(rgb);
}

/* Adjust color saturation */
uint32_t sr_color_adjust_saturation(uint32_t color, float factor) {
    ColorRGB rgb = argb_to_rgb(color);
    ColorHSV hsv = rgb_to_hsv(rgb);
    hsv.s *= factor;
    if (hsv.s > 1.0f) hsv.s = 1.0f;
    if (hsv.s < 0.0f) hsv.s = 0.0f;
    rgb = hsv_to_rgb(hsv);
    return rgb_to_argb(rgb);
}

/* Calculate contrast ratio (WCAG formula) */
float sr_color_contrast_ratio(uint32_t color1, uint32_t color2) {
    ColorRGB rgb1 = argb_to_rgb(color1);
    ColorRGB rgb2 = argb_to_rgb(color2);
    float lum1 = calculate_luminance(rgb1);
    float lum2 = calculate_luminance(rgb2);
    float lighter = fmaxf(lum1, lum2);
    float darker = fminf(lum1, lum2);
    return (lighter + 0.05f) / (darker + 0.05f);
}
