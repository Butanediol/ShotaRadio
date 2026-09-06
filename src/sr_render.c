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
    if (!fb || !fb->data || w <= 0 || h <= 0) {
        return;
    }

    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > fb->width) x1 = fb->width;
    if (y1 > fb->height) y1 = fb->height;

    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    uint8_t a = color_a(color);
    int channels = fb->channels;

    if (a == 0) {
        return;
    }

    int width = x1 - x0;

    if (a == 255) {
        for (int py = y0; py < y1; py++) {
            uint8_t *dst = fb->data + py * fb->stride + x0 * channels;
            for (int px = 0; px < width; px++) {
                dst[0] = r;
                dst[1] = g;
                dst[2] = b;
                if (channels == 4) {
                    dst[3] = 255;
                }
                dst += channels;
            }
        }
        return;
    }

    int alpha = a;
    int inv_alpha = 255 - alpha;

    for (int py = y0; py < y1; py++) {
        uint8_t *dst = fb->data + py * fb->stride + x0 * channels;
        for (int px = 0; px < width; px++) {
            dst[0] = (uint8_t)((r * alpha + dst[0] * inv_alpha + 127) / 255);
            dst[1] = (uint8_t)((g * alpha + dst[1] * inv_alpha + 127) / 255);
            dst[2] = (uint8_t)((b * alpha + dst[2] * inv_alpha + 127) / 255);
            dst += channels;
        }
    }
}

static void blit_rgba(SRFrameBuffer *fb, int dx, int dy,
                      const uint8_t *src, int sw, int sh, int src_stride) {
    int x0 = dx < 0 ? -dx : 0;
    int y0 = dy < 0 ? -dy : 0;
    int x1 = sw < fb->width - dx ? sw : fb->width - dx;
    int y1 = sh < fb->height - dy ? sh : fb->height - dy;
    for (int y = y0; y < y1; y++) {
        int py = dy + y;
        for (int x = x0; x < x1; x++) {
            int px = dx + x;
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

static void blit_rgba_overwrite(SRFrameBuffer *fb, int dx, int dy,
                                const uint8_t *src, int sw, int sh, int src_stride) {
    /* All renderer buffers are RGBA; clip once and copy contiguous rows. */
    int x0 = dx < 0 ? -dx : 0;
    int y0 = dy < 0 ? -dy : 0;
    int x1 = sw < fb->width - dx ? sw : fb->width - dx;
    int y1 = sh < fb->height - dy ? sh : fb->height - dy;
    if (x0 >= x1 || y0 >= y1) return;

    for (int y = y0; y < y1; y++) {
        memcpy(fb->data + (dy + y) * fb->stride + (dx + x0) * 4,
               src + y * src_stride + x0 * 4, (size_t)(x1 - x0) * 4);
    }
}

static void blit_alpha_to_rgba(SRFrameBuffer *fb, int dx, int dy,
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

            fb->data[dst_idx + 0] = r;
            fb->data[dst_idx + 1] = g;
            fb->data[dst_idx + 2] = b;
            if (fb->channels == 4) {
                fb->data[dst_idx + 3] = a;
            }
        }
    }
}

/* ===== Text Rendering ===== */

/* Decode one UTF-8 character from string, return codepoint and advance pointer */
static int utf8_decode(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    int c = *s;

    if (c < 0x80) {
        /* ASCII (0xxxxxxx) */
        (*p)++;
        return c;
    } else if ((c & 0xE0) == 0xC0) {
        /* 2-byte sequence (110xxxxx 10xxxxxx) */
        c = ((c & 0x1F) << 6) | (s[1] & 0x3F);
        (*p) += 2;
        return c;
    } else if ((c & 0xF0) == 0xE0) {
        /* 3-byte sequence (1110xxxx 10xxxxxx 10xxxxxx) */
        c = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        (*p) += 3;
        return c;
    } else if ((c & 0xF8) == 0xF0) {
        /* 4-byte sequence (11110xxx 10xxxxxx 10xxxxxx 10xxxxxx) */
        c = ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        (*p) += 4;
        return c;
    }

    /* Invalid UTF-8, skip byte */
    (*p)++;
    return 0xFFFD;  /* Unicode replacement character */
}

/* Peek at next UTF-8 codepoint without advancing pointer */
static int utf8_peek(const char *p) {
    return utf8_decode(&p);
}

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
    for (const char *p = text; *p; ) {
        int c = utf8_decode(&p);
        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, c, &advance, &lsb);
        total_width += advance * scale;

        /* Kerning */
        if (*p) {
            int next_c = utf8_peek(p);
            total_width += stbtt_GetCodepointKernAdvance(font, c, next_c) * scale;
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
    for (const char *p = text; *p; ) {
        int c = utf8_decode(&p);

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

        if (*p) {
            int next_c = utf8_peek(p);
            x += stbtt_GetCodepointKernAdvance(font, c, next_c) * scale;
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

    renderer->base_rgba = malloc(width * height * 4);
    renderer->overlay_rgba = malloc(width * height * 4);
    if (!renderer->base_rgba || !renderer->overlay_rgba) {
        sr_set_error("Failed to allocate render caches");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    /* Copy configuration */
    renderer->layout = *layout;
    renderer->colors = *colors;
    renderer->dynamic_colors_enabled = enable_dynamic_colors;
    renderer->default_colors = *colors;  /* Save original colors as fallback */
    renderer->cache_valid = false;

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
    free(renderer->base_rgba);
    free(renderer->overlay_rgba);
    free(renderer->font_data);
    free(renderer->font_info);
    free(renderer->cover_resized);
    free(renderer->title_bitmap);
    free(renderer->artist_bitmap);

    free(renderer);
}

static void update_bounds(int *min_x, int *min_y, int *max_x, int *max_y,
                          int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (x < *min_x) *min_x = x;
    if (y < *min_y) *min_y = y;
    if (x + w > *max_x) *max_x = x + w;
    if (y + h > *max_y) *max_y = y + h;
}

static void sr_renderer_build_cache(SRRenderer *renderer) {
    SRFrameBuffer base = renderer->frame;
    base.data = renderer->base_rgba;

    SRFrameBuffer overlay = renderer->frame;
    overlay.data = renderer->overlay_rgba;

    memset(base.data, 0, base.height * base.stride);
    fill_rect(&base, 0, 0, base.width, base.height, renderer->colors.background);
    memset(overlay.data, 0, overlay.height * overlay.stride);

    int min_x = base.width;
    int min_y = base.height;
    int max_x = 0;
    int max_y = 0;
    bool has_overlay = false;

    /* Calculate text positions relative to cover */
    int text_gap = 20;  /* Gap between text and cover */
    int title_x, title_y, artist_x, artist_y;
    bool has_cover = renderer->cover_resized && renderer->cover_actual_width > 0;

    if (has_cover) {
        /* Blit cover */
        blit_rgba_overwrite(&overlay, renderer->cover_actual_x, renderer->cover_actual_y,
                            renderer->cover_resized,
                            renderer->cover_actual_width, renderer->cover_actual_height,
                            renderer->cover_actual_width * 4);
        update_bounds(&min_x, &min_y, &max_x, &max_y,
                      renderer->cover_actual_x, renderer->cover_actual_y,
                      renderer->cover_actual_width, renderer->cover_actual_height);
        has_overlay = true;

        /* Position text to the left of cover, right-aligned */
        /* Calculate vertical center of text block relative to cover */
        int text_block_height = renderer->title_height +
                                (renderer->artist_height > 0 ? text_gap + renderer->artist_height : 0);
        int text_block_top = renderer->cover_actual_y +
                             (renderer->cover_actual_height - text_block_height) / 2;

        /* Title: right-aligned, ends before cover starts */
        title_x = renderer->cover_actual_x - text_gap - renderer->title_width;
        title_y = text_block_top;

        /* Artist: right-aligned, below title */
        artist_x = renderer->cover_actual_x - text_gap - renderer->artist_width;
        artist_y = title_y + renderer->title_height + text_gap;
    } else {
        /* Fallback: use layout positions (centered) */
        title_x = renderer->layout.title_x - renderer->title_width / 2;
        title_y = renderer->layout.title_y;
        artist_x = renderer->layout.artist_x - renderer->artist_width / 2;
        artist_y = renderer->layout.artist_y;
    }

    if (renderer->title_bitmap) {
        blit_alpha_to_rgba(&overlay, title_x, title_y,
                           renderer->title_bitmap,
                           renderer->title_width, renderer->title_height,
                           renderer->colors.text);
        update_bounds(&min_x, &min_y, &max_x, &max_y,
                      title_x, title_y, renderer->title_width, renderer->title_height);
        has_overlay = true;
    }

    if (renderer->artist_bitmap) {
        blit_alpha_to_rgba(&overlay, artist_x, artist_y,
                           renderer->artist_bitmap,
                           renderer->artist_width, renderer->artist_height,
                           renderer->colors.text);
        update_bounds(&min_x, &min_y, &max_x, &max_y,
                      artist_x, artist_y, renderer->artist_width, renderer->artist_height);
        has_overlay = true;
    }

    if (has_overlay) {
        if (min_x < 0) min_x = 0;
        if (min_y < 0) min_y = 0;
        if (max_x > base.width) max_x = base.width;
        if (max_y > base.height) max_y = base.height;

        renderer->overlay_x = min_x;
        renderer->overlay_y = min_y;
        renderer->overlay_w = max_x - min_x;
        renderer->overlay_h = max_y - min_y;
    } else {
        renderer->overlay_x = 0;
        renderer->overlay_y = 0;
        renderer->overlay_w = 0;
        renderer->overlay_h = 0;
    }

    renderer->cache_valid = true;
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

    renderer->cache_valid = false;
}

void sr_renderer_set_position(SRRenderer *renderer, int64_t position_ms, int64_t duration_ms) {
    if (!renderer) return;
    renderer->current_position_ms = position_ms;
    renderer->current_duration_ms = duration_ms;
}

void sr_renderer_draw_frame(SRRenderer *renderer, const float *bars, int num_bars) {
    if (!renderer) return;

    SRFrameBuffer *fb = &renderer->frame;

    if (!renderer->cache_valid) {
        sr_renderer_build_cache(renderer);
    }

    /* Start from cached background */
    memcpy(fb->data, renderer->base_rgba, fb->height * fb->stride);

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

        /* Bars do not overlap and start on a uniform background. Blend once
         * when opaque, preserving the original integer rounding exactly. */
        int alpha = color_a(spectrum_color);
        if (alpha > 0 && alpha < 255 && renderer->base_rgba[3] == 255) {
            const uint8_t *bg = renderer->base_rgba;
            int r = (color_r(spectrum_color) * alpha + bg[0] * (255 - alpha) + 127) / 255;
            int g = (color_g(spectrum_color) * alpha + bg[1] * (255 - alpha) + 127) / 255;
            int b = (color_b(spectrum_color) * alpha + bg[2] * (255 - alpha) + 127) / 255;
            spectrum_color = 0xFF000000u | (r << 16) | (g << 8) | b;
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

    /* Composite cached overlay (cover + text) */
    if (renderer->overlay_w > 0 && renderer->overlay_h > 0) {
        const uint8_t *overlay = renderer->overlay_rgba +
                                 renderer->overlay_y * fb->stride +
                                 renderer->overlay_x * 4;
        blit_rgba(fb, renderer->overlay_x, renderer->overlay_y,
                  overlay, renderer->overlay_w, renderer->overlay_h, fb->stride);
    }

    /* Draw progress bar on top layer */
    if (renderer->layout.progress_bar_enabled &&
        renderer->current_duration_ms > 0) {

        int bar_height = renderer->layout.progress_bar_height;
        int bar_y = 0;  /* Top of screen */
        int bar_width = fb->width;

        /* Calculate progress percentage */
        float progress = (float)renderer->current_position_ms /
                         (float)renderer->current_duration_ms;
        if (progress > 1.0f) progress = 1.0f;
        if (progress < 0.0f) progress = 0.0f;

        int filled_width = (int)(progress * bar_width);

        /* Draw filled portion using spectrum color */
        if (filled_width > 0) {
            fill_rect(fb, 0, bar_y, filled_width, bar_height, renderer->colors.spectrum);
        }
    }
}

void sr_renderer_get_rgba(SRRenderer *renderer,
                          const uint8_t **rgba_data,
                          int *stride) {
    if (!renderer) {
        *rgba_data = NULL;
        *stride = 0;
        return;
    }

    *rgba_data = renderer->frame.data;
    *stride = renderer->frame.stride;
}

void sr_renderer_get_size(SRRenderer *renderer, int *width, int *height) {
    if (!renderer) {
        *width = *height = 0;
        return;
    }

    *width = renderer->frame.width;
    *height = renderer->frame.height;
}
