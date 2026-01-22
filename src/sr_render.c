/**
 * @file sr_render.c
 * @brief Frame rendering implementation
 */

#include "sr_render.h"
#include "sr_utils.h"
#include "sr_color.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* stb_image already defined in sr_audio.c, just need declarations */
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* ===== Color Helpers ===== */

static inline uint8_t color_r(uint32_t c) { return (c >> 16) & 0xFF; }
static inline uint8_t color_g(uint32_t c) { return (c >> 8) & 0xFF; }
static inline uint8_t color_b(uint32_t c) { return c & 0xFF; }
static inline uint8_t color_a(uint32_t c) { return (c >> 24) & 0xFF; }

/* ===== Drawing Primitives ===== */

static void fill_rect(SRFrameBuffer *fb, int x, int y, int w, int h, uint32_t color) {
    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    uint8_t a = color_a(color);

    for (int py = y; py < y + h && py < fb->height; py++) {
        if (py < 0) continue;
        for (int px = x; px < x + w && px < fb->width; px++) {
            if (px < 0) continue;
            int idx = (py * fb->stride) + (px * fb->channels);

            if (a == 255) {
                fb->data[idx + 0] = r;
                fb->data[idx + 1] = g;
                fb->data[idx + 2] = b;
                if (fb->channels == 4) fb->data[idx + 3] = 255;
            } else if (a > 0) {
                /* Alpha blend */
                float alpha = a / 255.0f;
                fb->data[idx + 0] = (uint8_t)(r * alpha + fb->data[idx + 0] * (1 - alpha));
                fb->data[idx + 1] = (uint8_t)(g * alpha + fb->data[idx + 1] * (1 - alpha));
                fb->data[idx + 2] = (uint8_t)(b * alpha + fb->data[idx + 2] * (1 - alpha));
            }
        }
    }
}

static void blit_rgba(SRFrameBuffer *fb, int dx, int dy,
                      const uint8_t *src, int sw, int sh, int src_stride) {
    for (int y = 0; y < sh; y++) {
        int py = dy + y;
        if (py < 0 || py >= fb->height) continue;

        for (int x = 0; x < sw; x++) {
            int px = dx + x;
            if (px < 0 || px >= fb->width) continue;

            int src_idx = y * src_stride + x * 4;
            int dst_idx = py * fb->stride + px * fb->channels;

            uint8_t sr = src[src_idx + 0];
            uint8_t sg = src[src_idx + 1];
            uint8_t sb = src[src_idx + 2];
            uint8_t sa = src[src_idx + 3];

            if (sa == 255) {
                fb->data[dst_idx + 0] = sr;
                fb->data[dst_idx + 1] = sg;
                fb->data[dst_idx + 2] = sb;
                if (fb->channels == 4) fb->data[dst_idx + 3] = 255;
            } else if (sa > 0) {
                float alpha = sa / 255.0f;
                fb->data[dst_idx + 0] = (uint8_t)(sr * alpha + fb->data[dst_idx + 0] * (1 - alpha));
                fb->data[dst_idx + 1] = (uint8_t)(sg * alpha + fb->data[dst_idx + 1] * (1 - alpha));
                fb->data[dst_idx + 2] = (uint8_t)(sb * alpha + fb->data[dst_idx + 2] * (1 - alpha));
            }
        }
    }
}

static void blit_alpha(SRFrameBuffer *fb, int dx, int dy,
                       const uint8_t *alpha_map, int sw, int sh,
                       uint32_t color) {
    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);

    for (int y = 0; y < sh; y++) {
        int py = dy + y;
        if (py < 0 || py >= fb->height) continue;

        for (int x = 0; x < sw; x++) {
            int px = dx + x;
            if (px < 0 || px >= fb->width) continue;

            uint8_t a = alpha_map[y * sw + x];
            if (a == 0) continue;

            int dst_idx = py * fb->stride + px * fb->channels;

            if (a == 255) {
                fb->data[dst_idx + 0] = r;
                fb->data[dst_idx + 1] = g;
                fb->data[dst_idx + 2] = b;
            } else {
                float alpha = a / 255.0f;
                fb->data[dst_idx + 0] = (uint8_t)(r * alpha + fb->data[dst_idx + 0] * (1 - alpha));
                fb->data[dst_idx + 1] = (uint8_t)(g * alpha + fb->data[dst_idx + 1] * (1 - alpha));
                fb->data[dst_idx + 2] = (uint8_t)(b * alpha + fb->data[dst_idx + 2] * (1 - alpha));
            }
        }
    }
}

/* ===== RGB to YUV420p Conversion ===== */

static void rgb_to_yuv420p(const SRFrameBuffer *rgb,
                           uint8_t *y, uint8_t *u, uint8_t *v,
                           int stride_y, int stride_uv) {
    int width = rgb->width;
    int height = rgb->height;

    for (int py = 0; py < height; py++) {
        for (int px = 0; px < width; px++) {
            int idx = py * rgb->stride + px * rgb->channels;
            uint8_t r = rgb->data[idx + 0];
            uint8_t g = rgb->data[idx + 1];
            uint8_t b = rgb->data[idx + 2];

            /* BT.601 conversion */
            int yval = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            y[py * stride_y + px] = (uint8_t)(yval < 0 ? 0 : (yval > 255 ? 255 : yval));
        }
    }

    /* Subsample U and V (2x2 blocks) */
    for (int py = 0; py < height; py += 2) {
        for (int px = 0; px < width; px += 2) {
            int r = 0, g = 0, b = 0;
            int count = 0;

            for (int dy = 0; dy < 2 && py + dy < height; dy++) {
                for (int dx = 0; dx < 2 && px + dx < width; dx++) {
                    int idx = (py + dy) * rgb->stride + (px + dx) * rgb->channels;
                    r += rgb->data[idx + 0];
                    g += rgb->data[idx + 1];
                    b += rgb->data[idx + 2];
                    count++;
                }
            }

            r /= count;
            g /= count;
            b /= count;

            int uval = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int vval = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;

            int uv_x = px / 2;
            int uv_y = py / 2;

            u[uv_y * stride_uv + uv_x] = (uint8_t)(uval < 0 ? 0 : (uval > 255 ? 255 : uval));
            v[uv_y * stride_uv + uv_x] = (uint8_t)(vval < 0 ? 0 : (vval > 255 ? 255 : vval));
        }
    }
}

/* ===== Text Rendering ===== */

static uint8_t *render_text(stbtt_fontinfo *font, float scale,
                            const char *text,
                            int *out_width, int *out_height) {
    if (!text || !*text) {
        *out_width = 0;
        *out_height = 0;
        return NULL;
    }

    /* Calculate text dimensions */
    int ascent, descent, line_gap;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &line_gap);

    float scaled_ascent = ascent * scale;
    float scaled_descent = descent * scale;
    int text_height = (int)(scaled_ascent - scaled_descent + 0.5f);

    /* Calculate total width */
    float total_width = 0;
    for (const char *p = text; *p; p++) {
        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, (unsigned char)*p, &advance, &lsb);
        total_width += advance * scale;

        /* Kerning */
        if (*(p + 1)) {
            total_width += stbtt_GetCodepointKernAdvance(font, *p, *(p + 1)) * scale;
        }
    }

    int text_width = (int)(total_width + 0.5f);
    if (text_width <= 0 || text_height <= 0) {
        *out_width = 0;
        *out_height = 0;
        return NULL;
    }

    /* Allocate bitmap */
    uint8_t *bitmap = calloc(text_width * text_height, 1);
    if (!bitmap) {
        *out_width = 0;
        *out_height = 0;
        return NULL;
    }

    /* Render glyphs */
    float x = 0;
    for (const char *p = text; *p; p++) {
        int c = (unsigned char)*p;

        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(font, c, scale, scale, &x0, &y0, &x1, &y1);

        int glyph_w = x1 - x0;
        int glyph_h = y1 - y0;

        if (glyph_w > 0 && glyph_h > 0) {
            int glyph_x = (int)(x + x0);
            int glyph_y = (int)(scaled_ascent + y0);

            /* Render glyph to temporary buffer */
            uint8_t *glyph = malloc(glyph_w * glyph_h);
            if (glyph) {
                stbtt_MakeCodepointBitmap(font, glyph, glyph_w, glyph_h,
                                          glyph_w, scale, scale, c);

                /* Copy to main bitmap */
                for (int gy = 0; gy < glyph_h; gy++) {
                    int by = glyph_y + gy;
                    if (by < 0 || by >= text_height) continue;

                    for (int gx = 0; gx < glyph_w; gx++) {
                        int bx = glyph_x + gx;
                        if (bx < 0 || bx >= text_width) continue;

                        uint8_t alpha = glyph[gy * glyph_w + gx];
                        if (alpha > bitmap[by * text_width + bx]) {
                            bitmap[by * text_width + bx] = alpha;
                        }
                    }
                }

                free(glyph);
            }
        }

        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, c, &advance, &lsb);
        x += advance * scale;

        if (*(p + 1)) {
            x += stbtt_GetCodepointKernAdvance(font, c, *(p + 1)) * scale;
        }
    }

    *out_width = text_width;
    *out_height = text_height;
    return bitmap;
}

/* ===== Public API ===== */

SRRenderer *sr_renderer_create(int width, int height,
                               const SRLayout *layout,
                               const SRColors *colors,
                               const char *font_path,
                               bool enable_dynamic_colors) {
    SRRenderer *renderer = calloc(1, sizeof(SRRenderer));
    if (!renderer) {
        sr_set_error("Failed to allocate renderer");
        return NULL;
    }

    /* Initialize frame buffer (RGBA) */
    renderer->frame.width = width;
    renderer->frame.height = height;
    renderer->frame.channels = 4;
    renderer->frame.stride = width * 4;
    renderer->frame.data = calloc(width * height * 4, 1);

    if (!renderer->frame.data) {
        sr_set_error("Failed to allocate frame buffer");
        free(renderer);
        return NULL;
    }

    /* Allocate YUV planes */
    renderer->yuv_stride_y = width;
    renderer->yuv_stride_uv = width / 2;

    renderer->yuv_y = malloc(width * height);
    renderer->yuv_u = malloc((width / 2) * (height / 2));
    renderer->yuv_v = malloc((width / 2) * (height / 2));

    if (!renderer->yuv_y || !renderer->yuv_u || !renderer->yuv_v) {
        sr_set_error("Failed to allocate YUV planes");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    /* Copy configuration */
    renderer->layout = *layout;
    renderer->colors = *colors;
    renderer->dynamic_colors_enabled = enable_dynamic_colors;
    renderer->default_colors = *colors;  /* Save original colors as fallback */

    /* Load font */
    FILE *f = fopen(font_path, "rb");
    if (!f) {
        sr_set_error("Cannot open font file: %s", font_path);
        sr_renderer_destroy(renderer);
        return NULL;
    }

    fseek(f, 0, SEEK_END);
    long font_size = ftell(f);
    fseek(f, 0, SEEK_SET);

    renderer->font_data = malloc(font_size);
    if (!renderer->font_data) {
        fclose(f);
        sr_set_error("Failed to allocate font data");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    if (fread(renderer->font_data, 1, font_size, f) != (size_t)font_size) {
        fclose(f);
        sr_set_error("Failed to read font file");
        sr_renderer_destroy(renderer);
        return NULL;
    }
    fclose(f);

    /* Initialize stbtt */
    renderer->font_info = malloc(sizeof(stbtt_fontinfo));
    if (!renderer->font_info) {
        sr_set_error("Failed to allocate font info");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    if (!stbtt_InitFont(renderer->font_info, renderer->font_data, 0)) {
        sr_set_error("Failed to initialize font");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    /* Calculate font scales */
    renderer->font_scale_title = stbtt_ScaleForPixelHeight(
        renderer->font_info, layout->title_font_size);
    renderer->font_scale_artist = stbtt_ScaleForPixelHeight(
        renderer->font_info, layout->artist_font_size);

    SR_LOG_DEBUG("Created renderer: %dx%d", width, height);

    return renderer;
}

void sr_renderer_destroy(SRRenderer *renderer) {
    if (!renderer) return;

    free(renderer->frame.data);
    free(renderer->yuv_y);
    free(renderer->yuv_u);
    free(renderer->yuv_v);
    free(renderer->font_data);
    free(renderer->font_info);
    free(renderer->cover_resized);
    free(renderer->title_bitmap);
    free(renderer->artist_bitmap);

    free(renderer);
}

void sr_renderer_set_track(SRRenderer *renderer, const SRTrackInfo *info) {
    if (!renderer || !info) return;

    /* Free old track visuals */
    free(renderer->cover_resized);
    renderer->cover_resized = NULL;
    free(renderer->title_bitmap);
    renderer->title_bitmap = NULL;
    free(renderer->artist_bitmap);
    renderer->artist_bitmap = NULL;

    /* Reset actual cover dimensions */
    renderer->cover_actual_width = 0;
    renderer->cover_actual_height = 0;
    renderer->cover_actual_x = 0;
    renderer->cover_actual_y = 0;

    /* Resize cover art with aspect ratio preservation */
    renderer->cover_size = renderer->layout.cover_size;

    if (info->cover_data && info->cover_width > 0 && info->cover_height > 0) {
        int max_w = renderer->layout.cover_max_width;
        int max_h = renderer->layout.cover_max_height;

        /* Calculate aspect ratio */
        float aspect = (float)info->cover_width / (float)info->cover_height;

        /* Determine target dimensions within max constraints */
        int target_w, target_h;

        if (aspect >= 1.0f) {
            /* Wider than tall or square */
            target_w = max_w;
            target_h = (int)(max_w / aspect);

            /* Check if height exceeds constraint */
            if (target_h > max_h) {
                target_h = max_h;
                target_w = (int)(max_h * aspect);
            }
        } else {
            /* Taller than wide */
            target_h = max_h;
            target_w = (int)(max_h * aspect);

            /* Check if width exceeds constraint */
            if (target_w > max_w) {
                target_w = max_w;
                target_h = (int)(max_w / aspect);
            }
        }

        /* Apply minimum size check to prevent invisible covers */
        if (target_w < 100) target_w = 100;
        if (target_h < 100) target_h = 100;

        /* Calculate centered position */
        renderer->cover_actual_width = target_w;
        renderer->cover_actual_height = target_h;
        renderer->cover_actual_x = renderer->layout.cover_x - target_w / 2;
        renderer->cover_actual_y = renderer->layout.cover_y - target_h / 2;

        /* Allocate and resize cover */
        renderer->cover_resized = malloc(target_w * target_h * 4);
        if (renderer->cover_resized) {
            stbir_resize_uint8_linear(
                info->cover_data, info->cover_width, info->cover_height, 0,
                renderer->cover_resized, target_w, target_h, 0,
                STBIR_RGBA
            );
        }
    }

    /* Extract dynamic colors from cover art if enabled */
    if (renderer->dynamic_colors_enabled && renderer->cover_resized &&
        renderer->cover_actual_width >= 50 && renderer->cover_actual_height >= 50) {
        SRColorPalette palette = sr_color_extract_palette(
            renderer->cover_resized,
            renderer->cover_actual_width,
            renderer->cover_actual_height,
            4  /* Extract 4 dominant colors */
        );

        if (palette.count > 0) {
            uint32_t bg, spectrum, text;
            sr_color_select_theme(&palette, &bg, &spectrum, &text);

            renderer->colors.background = bg;
            renderer->colors.spectrum = spectrum;
            renderer->colors.text = text;

            SR_LOG_DEBUG("Applied dynamic colors: bg=0x%08x, spectrum=0x%08x, text=0x%08x",
                         bg, spectrum, text);
        } else {
            /* Fallback to default colors on extraction failure */
            renderer->colors = renderer->default_colors;
        }
    } else {
        /* Fallback to default colors when disabled or no cover */
        renderer->colors = renderer->default_colors;
    }

    /* Render title text */
    if (info->title[0]) {
        renderer->title_bitmap = render_text(
            renderer->font_info, renderer->font_scale_title,
            info->title,
            &renderer->title_width, &renderer->title_height
        );
    }

    /* Render artist text */
    if (info->artist[0]) {
        renderer->artist_bitmap = render_text(
            renderer->font_info, renderer->font_scale_artist,
            info->artist,
            &renderer->artist_width, &renderer->artist_height
        );
    }

    SR_LOG_DEBUG("Set track: %s - %s (cover: %s, %dx%d)",
                 info->artist, info->title,
                 renderer->cover_resized ? "yes" : "no",
                 renderer->cover_actual_width, renderer->cover_actual_height);
}

void sr_renderer_draw_frame(SRRenderer *renderer, const float *bars, int num_bars) {
    if (!renderer) return;

    SRFrameBuffer *fb = &renderer->frame;

    /* Clear to background color */
    fill_rect(fb, 0, 0, fb->width, fb->height, renderer->colors.background);

    /* Draw spectrum bars as background layer (drawn first, behind everything) */
    if (bars && num_bars > 0) {
        int spec_x = renderer->layout.spectrum_x;
        int spec_y = renderer->layout.spectrum_y;
        int spec_w = renderer->layout.spectrum_width;
        int spec_h = renderer->layout.spectrum_height;

        /* Use semi-transparent color for full-screen background effect */
        uint32_t spectrum_color = renderer->colors.spectrum;
        if (renderer->layout.spectrum_fullscreen) {
            /* Apply 25% opacity for background effect */
            spectrum_color = (spectrum_color & 0x00FFFFFF) | 0x40000000;
        }

        int bar_width = (spec_w - (num_bars - 1) * 2) / num_bars;  /* 2px gap */
        if (bar_width < 1) bar_width = 1;

        int gap = 2;

        for (int i = 0; i < num_bars; i++) {
            int bar_height = (int)(bars[i] * spec_h);
            if (bar_height < 1) bar_height = 1;

            int bx = spec_x + i * (bar_width + gap);
            int by = spec_y + spec_h - bar_height;

            fill_rect(fb, bx, by, bar_width, bar_height, spectrum_color);
        }
    }

    /* Draw cover art (using actual dimensions) */
    if (renderer->cover_resized && renderer->cover_actual_width > 0) {
        blit_rgba(fb, renderer->cover_actual_x, renderer->cover_actual_y,
                  renderer->cover_resized,
                  renderer->cover_actual_width, renderer->cover_actual_height,
                  renderer->cover_actual_width * 4);
    }

    /* Draw title (centered) */
    if (renderer->title_bitmap) {
        int text_x = renderer->layout.title_x - renderer->title_width / 2;
        blit_alpha(fb, text_x, renderer->layout.title_y,
                   renderer->title_bitmap,
                   renderer->title_width, renderer->title_height,
                   renderer->colors.text);
    }

    /* Draw artist (centered) */
    if (renderer->artist_bitmap) {
        int text_x = renderer->layout.artist_x - renderer->artist_width / 2;
        blit_alpha(fb, text_x, renderer->layout.artist_y,
                   renderer->artist_bitmap,
                   renderer->artist_width, renderer->artist_height,
                   renderer->colors.text);
    }

    /* Convert to YUV420p */
    rgb_to_yuv420p(fb, renderer->yuv_y, renderer->yuv_u, renderer->yuv_v,
                   renderer->yuv_stride_y, renderer->yuv_stride_uv);
}

void sr_renderer_get_yuv(SRRenderer *renderer,
                         uint8_t **y, uint8_t **u, uint8_t **v,
                         int *stride_y, int *stride_uv) {
    if (!renderer) {
        *y = *u = *v = NULL;
        *stride_y = *stride_uv = 0;
        return;
    }

    *y = renderer->yuv_y;
    *u = renderer->yuv_u;
    *v = renderer->yuv_v;
    *stride_y = renderer->yuv_stride_y;
    *stride_uv = renderer->yuv_stride_uv;
}

void sr_renderer_get_size(SRRenderer *renderer, int *width, int *height) {
    if (!renderer) {
        *width = *height = 0;
        return;
    }

    *width = renderer->frame.width;
    *height = renderer->frame.height;
}
