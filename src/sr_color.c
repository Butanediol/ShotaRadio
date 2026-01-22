#include "sr_color.h"
#include <stdlib.h>
#include <string.h>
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

    /* Initialize centroids using k-means++ */
    ColorRGB *centroids = malloc(num_colors * sizeof(ColorRGB));
    int *assignments = malloc(num_samples * sizeof(int));
    int *cluster_counts = malloc(num_colors * sizeof(int));

    if (!centroids || !assignments || !cluster_counts) {
        free(samples);
        free(centroids);
        free(assignments);
        free(cluster_counts);
        return palette;
    }

    /* First centroid: random sample */
    centroids[0] = samples[rand() % num_samples];

    /* Remaining centroids: k-means++ initialization */
    for (int k = 1; k < num_colors; k++) {
        float *distances = malloc(num_samples * sizeof(float));
        if (!distances) break;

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

        /* Select next centroid with probability proportional to distance */
        float r = ((float)rand() / RAND_MAX) * total_distance;
        float cumsum = 0.0f;
        int selected = 0;
        for (int i = 0; i < num_samples; i++) {
            cumsum += distances[i];
            if (cumsum >= r) {
                selected = i;
                break;
            }
        }

        centroids[k] = samples[selected];
        free(distances);
    }

    /* K-means iterations */
    const int max_iterations = 15;
    for (int iter = 0; iter < max_iterations; iter++) {
        /* Assignment step */
        memset(cluster_counts, 0, num_colors * sizeof(int));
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
            assignments[i] = best_cluster;
            cluster_counts[best_cluster]++;
        }

        /* Update step */
        ColorRGB *new_centroids = calloc(num_colors, sizeof(ColorRGB));
        if (!new_centroids) break;

        for (int i = 0; i < num_samples; i++) {
            int k = assignments[i];
            new_centroids[k].r += samples[i].r;
            new_centroids[k].g += samples[i].g;
            new_centroids[k].b += samples[i].b;
        }

        for (int k = 0; k < num_colors; k++) {
            if (cluster_counts[k] > 0) {
                new_centroids[k].r /= cluster_counts[k];
                new_centroids[k].g /= cluster_counts[k];
                new_centroids[k].b /= cluster_counts[k];
            }
        }

        memcpy(centroids, new_centroids, num_colors * sizeof(ColorRGB));
        free(new_centroids);
    }

    /* Build palette */
    palette.count = num_colors;
    for (int k = 0; k < num_colors; k++) {
        palette.colors[k] = rgb_to_argb(centroids[k]);
        palette.weights[k] = (float)cluster_counts[k] / num_samples;
    }

    free(samples);
    free(centroids);
    free(assignments);
    free(cluster_counts);

    return palette;
}

/* Select theme colors from palette */
void sr_color_select_theme(const SRColorPalette *palette, uint32_t *out_background,
                            uint32_t *out_spectrum, uint32_t *out_text) {
    if (!palette || palette->count == 0 || !out_background || !out_spectrum || !out_text) {
        return;
    }

    /* Find darkest color for background */
    int darkest_idx = 0;
    float min_luminance = 1.0f;
    for (int i = 0; i < palette->count; i++) {
        ColorRGB rgb = argb_to_rgb(palette->colors[i]);
        float lum = calculate_luminance(rgb);
        if (lum < min_luminance) {
            min_luminance = lum;
            darkest_idx = i;
        }
    }

    /* Background: darken and desaturate */
    ColorRGB bg_rgb = argb_to_rgb(palette->colors[darkest_idx]);
    if (calculate_luminance(bg_rgb) > 0.3f) {
        *out_background = sr_color_adjust_brightness(palette->colors[darkest_idx], 0.5f);
    } else {
        *out_background = palette->colors[darkest_idx];
    }
    *out_background = sr_color_adjust_saturation(*out_background, 0.85f);

    /* Find most vibrant color for spectrum */
    int vibrant_idx = 0;
    float max_vibrancy = 0.0f;
    for (int i = 0; i < palette->count; i++) {
        ColorRGB rgb = argb_to_rgb(palette->colors[i]);
        ColorHSV hsv = rgb_to_hsv(rgb);
        float vibrancy = hsv.s * hsv.v;
        if (vibrancy > max_vibrancy) {
            max_vibrancy = vibrancy;
            vibrant_idx = i;
        }
    }

    /* Spectrum: boost saturation */
    *out_spectrum = sr_color_adjust_saturation(palette->colors[vibrant_idx], 1.2f);

    /* Ensure contrast between spectrum and background */
    float contrast = sr_color_contrast_ratio(*out_spectrum, *out_background);
    if (contrast < 3.0f) {
        *out_spectrum = sr_color_adjust_brightness(*out_spectrum, 1.5f);
    }

    /* Text: white with good contrast */
    *out_text = 0xFFFFFFFF;
    contrast = sr_color_contrast_ratio(*out_text, *out_background);
    if (contrast < 4.5f) {
        *out_text = 0xFFFFFFFF;  /* Force pure white */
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
