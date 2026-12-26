/**
 * @file sr_render.c
 * @brief Frame rendering implementation
 */

#include "sr_render.h"
#include "sr_font.h"
#include "sr_utils.h"
#include "sr_color.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#define SR_PI_F 3.14159265358979323846f

/* stb_image already defined in sr_audio.c, just need declarations */
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define AMBIENT_W 160
#define AMBIENT_H 90

/* ===== Color & Math Helpers ===== */

static inline uint8_t color_r(uint32_t c) { return (uint8_t)((c >> 16) & 0xFFu); }
static inline uint8_t color_g(uint32_t c) { return (uint8_t)((c >> 8) & 0xFFu); }
static inline uint8_t color_b(uint32_t c) { return (uint8_t)(c & 0xFFu); }
static inline uint8_t color_a(uint32_t c) { return (uint8_t)((c >> 24) & 0xFFu); }

static inline float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)(v + 0.5f);
}

static inline float hash_dither(int x, int y) {
    uint32_t n = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    n = (n ^ (n >> 13)) * 1274126177u;
    n ^= (n >> 16);
    float u1 = (float)(n & 0xFFFFu) / 65535.0f;
    float u2 = (float)((n >> 16) & 0xFFFFu) / 65535.0f;
    return (u1 + u2 - 1.0f) * 1.5f;
}

static inline uint32_t lerp_argb(uint32_t c0, uint32_t c1, float t) {
    t = clampf(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    uint32_t a = (uint32_t)(color_a(c0) * inv + color_a(c1) * t + 0.5f);
    uint32_t r = (uint32_t)(color_r(c0) * inv + color_r(c1) * t + 0.5f);
    uint32_t g = (uint32_t)(color_g(c0) * inv + color_g(c1) * t + 0.5f);
    uint32_t b = (uint32_t)(color_b(c0) * inv + color_b(c1) * t + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* Linear-light sRGB text blending LUTs (initialized once in sr_renderer_create) */
static bool g_text_luts_ready = false;
static uint16_t g_srgb_to_lin12[256];
static uint8_t g_lin12_to_srgb[4096];
static uint8_t g_small_stem_lut[256];

static void init_text_luts(void) {
    if (g_text_luts_ready) return;
    /* CoreText-style display gamma 1.45 avoids dark-mode light-on-dark bloom */
    const float blend_gamma = 1.45f;
    for (int i = 0; i < 256; i++) {
        float x = (float)i / 255.0f;
        g_srgb_to_lin12[i] = (uint16_t)(powf(x, blend_gamma) * 4095.0f + 0.5f);

        /* Monotonic stem-darkening curve preserves thin display-serif hairlines ('#', '+', 'H') */
        g_small_stem_lut[i] = clamp_u8(powf(x, 0.55f) * 255.0f);
    }
    for (int i = 0; i < 4096; i++) {
        float x = (float)i / 4095.0f;
        int v = (int)(powf(x, 1.0f / blend_gamma) * 255.0f + 0.5f);
        g_lin12_to_srgb[i] = (uint8_t)(v > 255 ? 255 : v);
    }
    g_text_luts_ready = true;
}

/* One-time 3x3 unsharp-mask pass on baked glyph bitmaps (zero per-frame cost) */
static void sharpen_glyph_bitmap(uint8_t *bmp, int w, int h, float amount) {
    if (!bmp || w < 3 || h < 3 || amount <= 0.0f) return;
    size_t n = (size_t)w * (size_t)h;
    uint8_t *src = malloc(n);
    if (!src) return;
    memcpy(src, bmp, n);

    for (int y = 0; y < h; y++) {
        int y0 = y > 0 ? y - 1 : 0;
        int y1 = y + 1 < h ? y + 1 : h - 1;
        for (int x = 0; x < w; x++) {
            int x0 = x > 0 ? x - 1 : 0;
            int x1 = x + 1 < w ? x + 1 : w - 1;
            int sum =
                src[y0 * w + x0] + src[y0 * w + x] + src[y0 * w + x1] +
                src[y  * w + x0] + src[y  * w + x] + src[y  * w + x1] +
                src[y1 * w + x0] + src[y1 * w + x] + src[y1 * w + x1];
            float blur = (float)sum / 9.0f;
            float center = (float)src[y * w + x];
            float sharp = center + amount * (center - blur);
            bmp[y * w + x] = clamp_u8(sharp);
        }
    }
    free(src);
}

/* Linear-light SRC_OVER for crisp anti-aliased text on opaque RGBA destinations */
static inline void blend_pixel_text_linear(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (a == 255) {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = 255;
        return;
    }
    uint32_t alpha = a;
    uint32_t inv = 255u - alpha;
    uint32_t rl = (g_srgb_to_lin12[r] * alpha + g_srgb_to_lin12[dst[0]] * inv + 127u) / 255u;
    uint32_t gl = (g_srgb_to_lin12[g] * alpha + g_srgb_to_lin12[dst[1]] * inv + 127u) / 255u;
    uint32_t bl = (g_srgb_to_lin12[b] * alpha + g_srgb_to_lin12[dst[2]] * inv + 127u) / 255u;
    dst[0] = g_lin12_to_srgb[rl > 4095u ? 4095u : rl];
    dst[1] = g_lin12_to_srgb[gl > 4095u ? 4095u : gl];
    dst[2] = g_lin12_to_srgb[bl > 4095u ? 4095u : bl];
    dst[3] = 255;
}

/* Porter-Duff SRC_OVER for opaque destination RGBA buffer */
static inline void blend_pixel_src_over(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (a == 255) {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = 255;
        return;
    }
    int alpha = a;
    int inv = 255 - alpha;
    dst[0] = (uint8_t)((r * alpha + dst[0] * inv + 127) / 255);
    dst[1] = (uint8_t)((g * alpha + dst[1] * inv + 127) / 255);
    dst[2] = (uint8_t)((b * alpha + dst[2] * inv + 127) / 255);
    dst[3] = 255;
}

/* Porter-Duff SRC_OVER for transparent overlay RGBA buffer */
static inline void blend_pixel_overlay(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    int sa = a;
    int da = dst[3];
    if (sa == 255 || da == 0) {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = (uint8_t)sa;
        return;
    }
    int inv_sa = 255 - sa;
    int out_a = sa + (da * inv_sa + 127) / 255;
    if (out_a <= 0) return;
    dst[0] = (uint8_t)((r * sa * 255 + dst[0] * da * inv_sa + out_a * 127) / (out_a * 255));
    dst[1] = (uint8_t)((g * sa * 255 + dst[1] * da * inv_sa + out_a * 127) / (out_a * 255));
    dst[2] = (uint8_t)((b * sa * 255 + dst[2] * da * inv_sa + out_a * 127) / (out_a * 255));
    dst[3] = (uint8_t)out_a;
}

/* ===== Basic Drawing Primitives ===== */

static inline size_t band_bytes(const SRFrameBuffer *fb, int y) {
    int rows = fb->height - y;
    if (rows > SR_FRAME_BAND_HEIGHT) rows = SR_FRAME_BAND_HEIGHT;
    return (size_t)rows * fb->stride;
}

static inline uint8_t *writable_row(SRFrameBuffer *fb, int y) {
    if (fb->band_flags) {
        int band = y / SR_FRAME_BAND_HEIGHT;
        uint8_t flags = fb->band_flags[band];
        if (!(flags & SR_BAND_DRAWN)) {
            if (!(flags & SR_BAND_SAVED)) {
                int first_y = band * SR_FRAME_BAND_HEIGHT;
                size_t offset = (size_t)first_y * fb->stride;
                memcpy(fb->saved_rows + offset, fb->data + offset, band_bytes(fb, first_y));
            }
            fb->band_flags[band] = flags | SR_BAND_DRAWN | SR_BAND_SAVED;
        }
    }
    return fb->data + (size_t)y * fb->stride;
}

static void blit_rgba(SRFrameBuffer *fb, int dx, int dy,
                      const uint8_t *src, int sw, int sh, int src_stride) {
    int x0 = dx < 0 ? -dx : 0;
    int y0 = dy < 0 ? -dy : 0;
    int x1 = sw < fb->width - dx ? sw : fb->width - dx;
    int y1 = sh < fb->height - dy ? sh : fb->height - dy;
    if (x0 >= x1 || y0 >= y1) return;

    for (int y = y0; y < y1; y++) {
        const uint8_t *sp = src + (size_t)y * (size_t)src_stride + (size_t)x0 * 4;
        uint8_t *dp = writable_row(fb, dy + y) + (size_t)(dx + x0) * 4;
        for (int x = x0; x < x1; x++) {
            uint8_t sa = sp[3];
            if (sa > 0) {
                blend_pixel_src_over(dp, sp[0], sp[1], sp[2], sa);
            }
            sp += 4;
            dp += 4;
        }
    }
}

static void fill_rect_blend(SRFrameBuffer *fb, int x, int y, int w, int h,
                            uint32_t color, bool is_overlay) {
    if (!fb || !fb->data || w <= 0 || h <= 0) return;

    int x0 = clampi(x, 0, fb->width);
    int y0 = clampi(y, 0, fb->height);
    int x1 = clampi(x + w, 0, fb->width);
    int y1 = clampi(y + h, 0, fb->height);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t cr = color_r(color);
    uint8_t cg = color_g(color);
    uint8_t cb = color_b(color);
    uint8_t ca = color_a(color);
    if (ca == 0) return;

    for (int py = y0; py < y1; py++) {
        uint8_t *row = writable_row(fb, py) + (size_t)x0 * 4;
        if (is_overlay) {
            for (int px = x0; px < x1; px++) {
                blend_pixel_overlay(row, cr, cg, cb, ca);
                row += 4;
            }
        } else if (ca == 255) {
            for (int px = x0; px < x1; px++) {
                row[0] = cr;
                row[1] = cg;
                row[2] = cb;
                row[3] = 255;
                row += 4;
            }
        } else {
            int inv = 255 - ca;
            int sr = cr * ca + 127;
            int sg = cg * ca + 127;
            int sb = cb * ca + 127;
            for (int px = x0; px < x1; px++) {
                row[0] = (uint8_t)((sr + row[0] * inv) / 255);
                row[1] = (uint8_t)((sg + row[1] * inv) / 255);
                row[2] = (uint8_t)((sb + row[2] * inv) / 255);
                row[3] = 255;
                row += 4;
            }
        }
    }
}

static void fill_rect_gradient_h(SRFrameBuffer *fb, int x, int y, int w, int h,
                                 int full_w, uint32_t c0, uint32_t c1) {
    if (!fb || !fb->data || w <= 0 || h <= 0 || full_w <= 0) return;

    int x0 = clampi(x, 0, fb->width);
    int y0 = clampi(y, 0, fb->height);
    int x1 = clampi(x + w, 0, fb->width);
    int y1 = clampi(y + h, 0, fb->height);
    if (x0 >= x1 || y0 >= y1) return;

    if (fb->band_flags) {
        for (int y = y0; y < y1; y++) writable_row(fb, y);
    }

    float inv_full = 1.0f / (float)full_w;
    for (int px = x0; px < x1; px++) {
        uint32_t c = lerp_argb(c0, c1, (float)(px - x) * inv_full);
        uint8_t cr = color_r(c);
        uint8_t cg = color_g(c);
        uint8_t cb = color_b(c);
        uint8_t ca = color_a(c);
        for (int py = y0; py < y1; py++) {
            uint8_t *dp = fb->data + (size_t)py * (size_t)fb->stride + (size_t)px * 4;
            blend_pixel_src_over(dp, cr, cg, cb, ca);
        }
    }
}

/* ===== Box Blur Helpers ===== */

static void box_blur_rgba(uint8_t *src, uint8_t *tmp, int w, int h, int radius, int passes) {
    if (!src || !tmp || w <= 0 || h <= 0 || radius <= 0) return;

    for (int pass = 0; pass < passes; pass++) {
        /* Horizontal pass */
        for (int y = 0; y < h; y++) {
            const uint8_t *srow = src + (size_t)y * (size_t)w * 4;
            uint8_t *drow = tmp + (size_t)y * (size_t)w * 4;
            int sr = 0, sg = 0, sb = 0, count = 0;
            for (int x = 0; x <= radius && x < w; x++) {
                sr += srow[x * 4 + 0];
                sg += srow[x * 4 + 1];
                sb += srow[x * 4 + 2];
                count++;
            }
            for (int x = 0; x < w; x++) {
                drow[x * 4 + 0] = (uint8_t)((sr + count / 2) / count);
                drow[x * 4 + 1] = (uint8_t)((sg + count / 2) / count);
                drow[x * 4 + 2] = (uint8_t)((sb + count / 2) / count);
                drow[x * 4 + 3] = 255;

                int add_x = x + radius + 1;
                if (add_x < w) {
                    sr += srow[add_x * 4 + 0];
                    sg += srow[add_x * 4 + 1];
                    sb += srow[add_x * 4 + 2];
                    count++;
                }
                int sub_x = x - radius;
                if (sub_x >= 0) {
                    sr -= srow[sub_x * 4 + 0];
                    sg -= srow[sub_x * 4 + 1];
                    sb -= srow[sub_x * 4 + 2];
                    count--;
                }
            }
        }

        /* Vertical pass */
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, count = 0;
            for (int y = 0; y <= radius && y < h; y++) {
                const uint8_t *p = tmp + ((size_t)y * (size_t)w + (size_t)x) * 4;
                sr += p[0];
                sg += p[1];
                sb += p[2];
                count++;
            }
            for (int y = 0; y < h; y++) {
                uint8_t *dp = src + ((size_t)y * (size_t)w + (size_t)x) * 4;
                dp[0] = (uint8_t)((sr + count / 2) / count);
                dp[1] = (uint8_t)((sg + count / 2) / count);
                dp[2] = (uint8_t)((sb + count / 2) / count);
                dp[3] = 255;

                int add_y = y + radius + 1;
                if (add_y < h) {
                    const uint8_t *p = tmp + ((size_t)add_y * (size_t)w + (size_t)x) * 4;
                    sr += p[0];
                    sg += p[1];
                    sb += p[2];
                    count++;
                }
                int sub_y = y - radius;
                if (sub_y >= 0) {
                    const uint8_t *p = tmp + ((size_t)sub_y * (size_t)w + (size_t)x) * 4;
                    sr -= p[0];
                    sg -= p[1];
                    sb -= p[2];
                    count--;
                }
            }
        }
    }
}

/* ===== Backdrop & Cover Rendering ===== */

static void render_ambient_backdrop(SRRenderer *renderer, SRFrameBuffer *base,
                                    float cover_cx, float cover_cy) {
    int w = base->width;
    int h = base->height;
    float bg_r = (float)color_r(renderer->colors.background);
    float bg_g = (float)color_g(renderer->colors.background);
    float bg_b = (float)color_b(renderer->colors.background);

    if (renderer->ambient_small && renderer->ambient_w > 0 && renderer->ambient_h > 0) {
        size_t small_bytes = (size_t)renderer->ambient_w * (size_t)renderer->ambient_h * 4;
        uint8_t *blurred = malloc(small_bytes);
        uint8_t *tmp = malloc(small_bytes);
        if (blurred && tmp) {
            memcpy(blurred, renderer->ambient_small, small_bytes);
            box_blur_rgba(blurred, tmp, renderer->ambient_w, renderer->ambient_h, 10, 3);
            stbir_resize_uint8_srgb(
                blurred, renderer->ambient_w, renderer->ambient_h, 0,
                base->data, w, h, base->stride,
                STBIR_RGBA
            );
            free(blurred);
            free(tmp);

            float inv_w = 1.0f / (float)(w > 1 ? w - 1 : 1);
            float inv_h = 1.0f / (float)(h > 1 ? h - 1 : 1);
            float max_dist = sqrtf((float)w * (float)w + (float)h * (float)h) * 0.72f;
            float inv_max_dist = 1.0f / (max_dist > 1.0f ? max_dist : 1.0f);

            for (int y = 0; y < h; y++) {
                uint8_t *row = base->data + (size_t)y * (size_t)base->stride;
                float dy = (float)y - cover_cy;
                float ny = (float)y * inv_h;
                float v_fade = 1.0f - 0.50f * ny * ny;

                for (int x = 0; x < w; x++) {
                    float pr = (float)row[0];
                    float pg = (float)row[1];
                    float pb = (float)row[2];

                    /* Boost saturation slightly so cover wash remains vibrant */
                    float luma = 0.2126f * pr + 0.7152f * pg + 0.0722f * pb;
                    pr = luma + (pr - luma) * 1.25f;
                    pg = luma + (pg - luma) * 1.25f;
                    pb = luma + (pb - luma) * 1.25f;
                    pr = clampf(pr, 0.0f, 255.0f);
                    pg = clampf(pg, 0.0f, 255.0f);
                    pb = clampf(pb, 0.0f, 255.0f);

                    float dx = (float)x - cover_cx;
                    float radial = clampf(sqrtf(dx * dx + dy * dy) * inv_max_dist, 0.0f, 1.0f);
                    float smooth_r = 1.0f - radial * radial * (3.0f - 2.0f * radial);

                    float aura = (0.08f + 0.14f * smooth_r) * v_fade;

                    /* Corner vignette on background */
                    float nx = ((float)x * inv_w - 0.5f) * 2.0f;
                    float cy_norm = (ny - 0.42f) * 1.85f;
                    float vig = clampf((nx * nx * 0.55f + cy_norm * cy_norm * 0.65f), 0.0f, 1.0f);
                    float bg_scale = 1.0f - 0.30f * vig;

                    float dither = hash_dither(x, y);
                    float or = aura * pr + (1.0f - aura) * (bg_r * bg_scale) + dither;
                    float og = aura * pg + (1.0f - aura) * (bg_g * bg_scale) + dither;
                    float ob = aura * pb + (1.0f - aura) * (bg_b * bg_scale) + dither;

                    row[0] = clamp_u8(or);
                    row[1] = clamp_u8(og);
                    row[2] = clamp_u8(ob);
                    row[3] = 255;
                    row += 4;
                }
            }
            return;
        }
        free(blurred);
        free(tmp);
    }

    /* Fallback atmospheric glow when no cover art is available */
    float sp_r = (float)color_r(renderer->colors.spectrum);
    float sp_g = (float)color_g(renderer->colors.spectrum);
    float sp_b = (float)color_b(renderer->colors.spectrum);
    float glow_cx = (float)w * 0.5f;
    float glow_cy = (float)h * 0.28f;
    float rx = (float)w * 0.58f;
    float ry = (float)h * 0.58f;
    float inv_w = 1.0f / (float)(w > 1 ? w - 1 : 1);
    float inv_h = 1.0f / (float)(h > 1 ? h - 1 : 1);

    for (int y = 0; y < h; y++) {
        uint8_t *row = base->data + (size_t)y * (size_t)base->stride;
        float dy = ((float)y - glow_cy) / (ry > 1.0f ? ry : 1.0f);
        float ny = (float)y * inv_h;
        for (int x = 0; x < w; x++) {
            float dx = ((float)x - glow_cx) / (rx > 1.0f ? rx : 1.0f);
            float d2 = dx * dx + dy * dy;
            float glow = expf(-d2 * 1.9f) * 0.09f;

            float nx = ((float)x * inv_w - 0.5f) * 2.0f;
            float cy_norm = (ny - 0.38f) * 1.85f;
            float vig = clampf((nx * nx * 0.50f + cy_norm * cy_norm * 0.65f), 0.0f, 1.0f);
            float bg_scale = 1.0f - 0.30f * vig;

            float dither = hash_dither(x, y);
            float or = bg_r * bg_scale * (1.0f - glow) + sp_r * glow + dither;
            float og = bg_g * bg_scale * (1.0f - glow) + sp_g * glow + dither;
            float ob = bg_b * bg_scale * (1.0f - glow) + sp_b * glow + dither;

            row[0] = clamp_u8(or);
            row[1] = clamp_u8(og);
            row[2] = clamp_u8(ob);
            row[3] = 255;
            row += 4;
        }
    }
}

static void draw_cover_with_shadow(SRFrameBuffer *dst, int cx, int cy,
                                   const uint8_t *cover, int tw, int th,
                                   bool is_overlay) {
    if (!dst || !dst->data || !cover || tw <= 0 || th <= 0) return;

    float half_w = 0.5f * (float)tw;
    float half_h = 0.5f * (float)th;
    float center_x = (float)cx + half_w;
    float center_y = (float)cy + half_h;

    int pad = th / 8;
    if (pad < 24) pad = 24;

    int sx0 = clampi(cx - pad, 0, dst->width);
    int sy0 = clampi(cy - pad, 0, dst->height);
    int sx1 = clampi(cx + tw + pad, 0, dst->width);
    int sy1 = clampi(cy + th + pad, 0, dst->height);

    float sh_offset_y = (float)(th / 48 > 6 ? th / 48 : 6);
    float sh_sigma = (float)th * 0.036f;
    float sh_inv_2s2 = 0.5f / (sh_sigma * sh_sigma);
    float pad_f = (float)pad;

    /* Pass 1: tight grounded dark drop shadow (sharp rectangle distance) */
    for (int py = sy0; py < sy1; py++) {
        uint8_t *row = dst->data + (size_t)py * (size_t)dst->stride + (size_t)sx0 * 4;
        float dy_sh = fabsf(((float)py + 0.5f) - (center_y + sh_offset_y)) - half_h;
        float dy_out = dy_sh > 0.0f ? dy_sh : 0.0f;
        float dy2 = dy_out * dy_out;
        for (int px = sx0; px < sx1; px++) {
            float dx_sh = fabsf(((float)px + 0.5f) - center_x) - half_w;
            float dx_out = dx_sh > 0.0f ? dx_sh : 0.0f;
            float d2 = dx_out * dx_out + dy2;
            float d = sqrtf(d2);
            float fade_s = clampf(1.0f - d / pad_f, 0.0f, 1.0f);
            float win_s = fade_s * fade_s * (3.0f - 2.0f * fade_s);
            float sa = 0.38f * expf(-d2 * sh_inv_2s2) * win_s;
            uint8_t a_sh = clamp_u8(sa * 255.0f);
            if (a_sh > 0) {
                if (is_overlay) blend_pixel_overlay(row, 0, 0, 0, a_sh);
                else blend_pixel_src_over(row, 0, 0, 0, a_sh);
            }
            row += 4;
        }
    }

    /* Pass 2: sharp 90-degree cover art with crisp 1px inner hairline border */
    int x0 = clampi(cx, 0, dst->width);
    int y0 = clampi(cy, 0, dst->height);
    int x1 = clampi(cx + tw, 0, dst->width);
    int y1 = clampi(cy + th, 0, dst->height);

    for (int py = y0; py < y1; py++) {
        int ly = py - cy;
        const uint8_t *sp = cover + (size_t)ly * (size_t)tw * 4 + (size_t)(x0 - cx) * 4;
        uint8_t *dp = dst->data + (size_t)py * (size_t)dst->stride + (size_t)x0 * 4;

        for (int px = x0; px < x1; px++) {
            int lx = px - cx;
            uint8_t ur = sp[0];
            uint8_t ug = sp[1];
            uint8_t ub = sp[2];

            if (is_overlay) {
                blend_pixel_overlay(dp, ur, ug, ub, 255);
            } else {
                dp[0] = ur;
                dp[1] = ug;
                dp[2] = ub;
                dp[3] = 255;
            }

            if (ly == 0) {
                if (is_overlay) blend_pixel_overlay(dp, 255, 255, 255, 46);
                else blend_pixel_src_over(dp, 255, 255, 255, 46);
            } else if (ly == th - 1 || lx == 0 || lx == tw - 1) {
                if (is_overlay) blend_pixel_overlay(dp, 255, 255, 255, 31);
                else blend_pixel_src_over(dp, 255, 255, 255, 31);
            }

            sp += 4;
            dp += 4;
        }
    }
}

/* ===== Text Rendering & Layout ===== */

/* Decode one UTF-8 character safely, guarding against truncated/NUL bytes */
static int utf8_decode(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    int c = *s;

    if (c == 0) {
        return 0;
    } else if (c < 0x80) {
        (*p)++;
        return c;
    } else if ((c & 0xE0) == 0xC0 && s[1] != 0) {
        c = ((c & 0x1F) << 6) | (s[1] & 0x3F);
        (*p) += 2;
        return c;
    } else if ((c & 0xF0) == 0xE0 && s[1] != 0 && s[2] != 0) {
        c = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        (*p) += 3;
        return c;
    } else if ((c & 0xF8) == 0xF0 && s[1] != 0 && s[2] != 0 && s[3] != 0) {
        c = ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        (*p) += 4;
        return c;
    }

    (*p)++;
    return 0xFFFD;
}

static void measure_span(SRFonts *font, float px, SRTextPen *pen,
                         const char *text, const char *end) {
    while ((!end || text < end) && *text) {
        sr_font_step(font, px, utf8_decode(&text), pen, NULL, 0, 0, 0, NULL);
    }
}

static float measure_text_width(SRFonts *font, float px, const char *text) {
    SRTextPen pen = {0};
    measure_span(font, px, &pen, text, NULL);
    return pen.x;
}

static inline bool is_cjk_codepoint(int cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) ||
           (cp >= 0x3040 && cp <= 0x30FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

static void truncate_line_with_ellipsis(SRFonts *font, float px,
                                        const char *src, char *out, size_t out_size,
                                        float max_width) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!src || !*src || max_width <= 0.0f) return;

    if (measure_text_width(font, px, src) <= max_width) {
        sr_strlcpy(out, src, out_size);
        return;
    }

    const char *ellipsis = sr_fonts_has(font, 0x2026) ? "\xE2\x80\xA6" : "...";
    size_t ell_len = strlen(ellipsis);
    if (out_size <= ell_len || measure_text_width(font, px, ellipsis) > max_width) return;

    size_t best_len = 0;
    SRTextPen pen = {0};
    for (const char *p = src; *p; ) {
        sr_font_step(font, px, utf8_decode(&p), &pen, NULL, 0, 0, 0, NULL);
        size_t len = (size_t)(p - src);
        if (len + ell_len >= out_size) break;
        SRTextPen candidate = pen;
        measure_span(font, px, &candidate, ellipsis, NULL);
        if (candidate.x > max_width) break;
        best_len = len;
    }

    /* Trim trailing spaces before ellipsis */
    while (best_len > 0 && src[best_len - 1] == ' ') {
        best_len--;
    }

    memcpy(out, src, best_len);
    memcpy(out + best_len, ellipsis, ell_len + 1);
}

static int wrap_title_two_lines(SRFonts *font, float px,
                                const char *text, float max_width,
                                char *line1, size_t line1_size,
                                char *line2, size_t line2_size) {
    line1[0] = '\0';
    line2[0] = '\0';
    if (!text || !*text) return 0;

    if (measure_text_width(font, px, text) <= max_width) {
        sr_strlcpy(line1, text, line1_size);
        return 1;
    }

    const char *last_space = NULL;
    const char *last_fit = text;
    SRTextPen pen = {0};
    const char *p = text;
    while (*p) {
        const char *cur_start = p;
        int c = utf8_decode(&p);
        if ((size_t)(p - text) >= line1_size) break;
        sr_font_step(font, px, c, &pen, NULL, 0, 0, 0, NULL);
        if (pen.x <= max_width) {
            last_fit = p;
            if (c == ' ' || c == '-' || c == '/' || c == '_') {
                last_space = (c == ' ') ? cur_start : p;
            }
        } else {
            break;
        }
    }

    const char *split = last_space ? last_space : last_fit;
    if (split == text) {
        const char *adv = text;
        utf8_decode(&adv);
        split = adv;
    }

    size_t l1_len = (size_t)(split - text);
    while (l1_len > 0 && text[l1_len - 1] == ' ') {
        l1_len--;
    }
    if (l1_len >= line1_size) l1_len = line1_size - 1;
    memcpy(line1, text, l1_len);
    line1[l1_len] = '\0';

    const char *rest = split;
    while (*rest == ' ') rest++;
    if (!*rest) return 1;

    truncate_line_with_ellipsis(font, px, rest, line2, line2_size, max_width);
    return line2[0] ? 2 : 1;
}

static uint8_t *render_text(SRFonts *font, float px, const char *text,
                            int *out_width, int *out_height,
                            int *out_ink_w, int *out_advance_w) {
    *out_width = *out_height = 0;
    if (out_ink_w) *out_ink_w = 0;
    if (out_advance_w) *out_advance_w = 0;
    if (!text || !*text) return NULL;

    const int margin = 4;
    int ascent;
    int text_height = sr_font_line_height(font, px, &ascent) + margin * 2;
    int advance = (int)ceilf(measure_text_width(font, px, text));
    if (advance <= 0) return NULL;
    if (out_advance_w) *out_advance_w = advance;
    int text_width = advance + margin * 2;
    uint8_t *bitmap = calloc((size_t)text_width, text_height);
    if (!bitmap) return NULL;

    SRTextPen pen = {.x = margin};
    int max_ink_x = margin;
    while (*text) {
        sr_font_step(font, px, utf8_decode(&text), &pen, bitmap, text_width,
                     text_height, ascent + margin, &max_ink_x);
    }
    sharpen_glyph_bitmap(bitmap, text_width, text_height, 0.30f);
    *out_width = text_width;
    *out_height = text_height;
    if (out_ink_w) {
        int ink = max_ink_x - margin;
        *out_ink_w = ink > 0 ? ink : 0;
    }
    return bitmap;
}

static void draw_text_crisp(SRFrameBuffer *fb, int x, int y,
                            const uint8_t *alpha, int w, int h,
                            uint32_t color, bool is_overlay) {
    if (!fb || !fb->data || !alpha || w <= 0 || h <= 0) return;

    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    uint32_t ca = color_a(color);

    for (int py = 0; py < h; py++) {
        int dy = y + py;
        if (dy < 0 || dy >= fb->height) continue;
        uint8_t *drow = writable_row(fb, dy);
        const uint8_t *srow = alpha + (size_t)py * (size_t)w;
        for (int px = 0; px < w; px++) {
            int dx = x + px;
            if (dx < 0 || dx >= fb->width) continue;
            uint8_t a = (uint8_t)((srow[px] * ca + 127u) / 255u);
            if (a > 0) {
                uint8_t *dp = drow + (size_t)dx * 4;
                if (is_overlay) blend_pixel_overlay(dp, r, g, b, a);
                else blend_pixel_text_linear(dp, r, g, b, a);
            }
        }
    }
}

/* ===== Tabular Time Glyph Atlas ===== */

static void build_time_atlas(SRRenderer *renderer, float px) {
    sr_font_line_height(renderer->fonts, px, &renderer->time_ascent);
    for (int i = 0; i < 11; i++) {
        int ch = i < 10 ? '0' + i : ':';
        int adv;
        renderer->time_glyphs[i] = sr_font_atlas_glyph(renderer->fonts, px, ch, &adv,
            &renderer->time_glyph_w[i], &renderer->time_glyph_h[i],
            &renderer->time_glyph_xoff[i], &renderer->time_glyph_yoff[i]);
        if (i == 10) renderer->time_colon_advance = adv;
        else if (adv > renderer->time_digit_advance) renderer->time_digit_advance = adv;
    }
}

static void format_time_str(int64_t ms, char *buf, size_t buf_size) {
    if (ms < 0) ms = 0;
    int64_t total_sec = ms / 1000;
    int64_t hours = total_sec / 3600;
    int64_t mins = (total_sec % 3600) / 60;
    int64_t secs = total_sec % 60;
    if (hours > 0) {
        snprintf(buf, buf_size, "%lld:%02lld:%02lld",
                 (long long)hours, (long long)mins, (long long)secs);
    } else {
        snprintf(buf, buf_size, "%02lld:%02lld", (long long)mins, (long long)secs);
    }
}

static int measure_time_str(const SRRenderer *renderer, const char *str) {
    int width = 0;
    for (const char *p = str; *p; p++) {
        if (*p >= '0' && *p <= '9') width += renderer->time_digit_advance;
        else if (*p == ':') width += renderer->time_colon_advance;
    }
    return width;
}

static void draw_time_str(SRFrameBuffer *fb, const SRRenderer *renderer,
                          int x, int y, const char *str,
                          uint32_t color, float opacity) {
    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    int cur_x = x;
    int baseline_y = y + renderer->time_ascent;

    for (const char *p = str; *p; p++) {
        int idx = -1;
        int adv = 0;
        if (*p >= '0' && *p <= '9') {
            idx = *p - '0';
            adv = renderer->time_digit_advance;
        } else if (*p == ':') {
            idx = 10;
            adv = renderer->time_colon_advance;
        } else {
            continue;
        }

        const uint8_t *bmp = renderer->time_glyphs[idx];
        int gw = renderer->time_glyph_w[idx];
        int gh = renderer->time_glyph_h[idx];
        if (bmp && gw > 0 && gh > 0) {
            /* Center digits inside tabular advance cell */
            int cell_x = cur_x + (idx < 10 ? (adv - gw) / 2 - renderer->time_glyph_xoff[idx] / 4 : renderer->time_glyph_xoff[idx]);
            int cell_y = baseline_y + renderer->time_glyph_yoff[idx];
            for (int py = 0; py < gh; py++) {
                int dy = cell_y + py;
                if (dy < 0 || dy >= fb->height) continue;
                uint8_t *drow = writable_row(fb, dy);
                const uint8_t *srow = bmp + (size_t)py * (size_t)gw;
                for (int px = 0; px < gw; px++) {
                    int dx = cell_x + px;
                    if (dx < 0 || dx >= fb->width) continue;
                    uint32_t op_u8 = (uint32_t)clamp_u8(opacity * 255.0f);
                    uint8_t stem = g_small_stem_lut[srow[px]];
                    uint8_t a = (uint8_t)((stem * op_u8 + 127u) / 255u);
                    if (a > 0) {
                        blend_pixel_text_linear(drow + (size_t)dx * 4, r, g, b, a);
                    }
                }
            }
        }
        cur_x += adv;
    }
}

static const char *const NOTE_NAMES[12] = {
    "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"
};

static int midi_from_hz(float hz) {
    if (hz <= 1.0f) return 0;
    return clampi((int)roundf(69.0f + 12.0f * log2f(hz / 440.0f)), 12, 120);
}

static void format_midi_note(int midi, char *buf, size_t n) {
    if (!buf || n == 0) return;
    if (midi < 12 || midi > 120) {
        buf[0] = '\0';
        return;
    }
    int pc = midi % 12;
    int oct = midi / 12 - 1;
    snprintf(buf, n, "%s%d", NOTE_NAMES[pc], oct);
}

static void format_freq_short(float hz, char *buf, size_t n) {
    if (!buf || n == 0) return;
    if (hz < 1.0f) {
        snprintf(buf, n, "--");
    } else if (hz < 1000.0f) {
        snprintf(buf, n, "%dHz", (int)(hz + 0.5f));
    } else {
        snprintf(buf, n, "%.1fkHz", hz / 1000.0f);
    }
}

static inline int hud_char_index(char ch) {
    unsigned char uc = (unsigned char)ch;
    if (uc < 32 || uc > 126) return -1;
    return (int)uc - 32;
}

static void build_hud_atlas(SRRenderer *renderer, float px) {
    sr_font_line_height(renderer->fonts, px, &renderer->hud_ascent);
    for (int i = 0; i < SR_HUD_GLYPH_COUNT; i++) {
        int ch = 32 + i;
        int adv;
        renderer->hud_glyphs[i] = sr_font_atlas_glyph(renderer->fonts, px, ch, &adv,
            &renderer->hud_glyph_w[i], &renderer->hud_glyph_h[i],
            &renderer->hud_glyph_xoff[i], &renderer->hud_glyph_yoff[i]);
        renderer->hud_glyph_adv[i] = adv;
        if (ch >= '0' && ch <= '9' && adv > renderer->hud_digit_adv) renderer->hud_digit_adv = adv;
    }
}

static int measure_hud_str(const SRRenderer *renderer, const char *str) {
    int width = 0;
    for (const char *p = str; *p; p++) {
        int idx = hud_char_index(*p);
        if (idx < 0) continue;
        bool is_digit = (*p >= '0' && *p <= '9');
        width += is_digit ? renderer->hud_digit_adv : renderer->hud_glyph_adv[idx];
    }
    return width;
}

static int draw_hud_str(SRFrameBuffer *fb, const SRRenderer *renderer,
                        int x, int y, const char *str,
                        uint32_t color, float opacity) {
    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    int cur_x = x;
    int baseline_y = y + renderer->hud_ascent;

    for (const char *p = str; *p; p++) {
        int idx = hud_char_index(*p);
        if (idx < 0) continue;
        bool is_digit = (*p >= '0' && *p <= '9');
        int adv = is_digit ? renderer->hud_digit_adv : renderer->hud_glyph_adv[idx];

        const uint8_t *bmp = renderer->hud_glyphs[idx];
        int gw = renderer->hud_glyph_w[idx];
        int gh = renderer->hud_glyph_h[idx];
        if (bmp && gw > 0 && gh > 0) {
            int cell_x = cur_x + (is_digit ? (adv - gw) / 2 : renderer->hud_glyph_xoff[idx]);
            int cell_y = baseline_y + renderer->hud_glyph_yoff[idx];
            for (int py = 0; py < gh; py++) {
                int dy = cell_y + py;
                if (dy < 0 || dy >= fb->height) continue;
                uint8_t *drow = writable_row(fb, dy);
                const uint8_t *srow = bmp + (size_t)py * (size_t)gw;
                for (int px = 0; px < gw; px++) {
                    int dx = cell_x + px;
                    if (dx < 0 || dx >= fb->width) continue;
                    uint32_t op_u8 = (uint32_t)clamp_u8(opacity * 255.0f);
                    uint8_t stem = g_small_stem_lut[srow[px]];
                    uint8_t a = (uint8_t)((stem * op_u8 + 127u) / 255u);
                    if (a > 0) {
                        blend_pixel_text_linear(drow + (size_t)dx * 4, r, g, b, a);
                    }
                }
            }
        }
        cur_x += adv;
    }
    return cur_x;
}

/* ===== Visualizer LUTs ===== */

static void rebuild_spectrum_luts(SRRenderer *renderer, int num_bars) {
    if (num_bars <= 0) return;

    int spec_w = renderer->layout.spectrum_width;
    int spec_h = renderer->layout.spectrum_height;
    int spec_x = renderer->layout.spectrum_x;
    int spec_y = renderer->layout.spectrum_y;

    int pitch = spec_w / num_bars;
    if (pitch < 1) pitch = 1;

    int gap;
    int bar_w;
    if (pitch <= 3) {
        gap = 1;
        bar_w = pitch - 1;
        if (bar_w < 1) bar_w = 1;
    } else {
        gap = (int)((float)pitch * 0.22f);
        if (gap < 2) gap = 2;
        if (gap > pitch / 2) gap = pitch / 2;
        bar_w = pitch - gap;
        if (bar_w < 1) bar_w = 1;
    }

    int total_w = num_bars * bar_w + (num_bars - 1) * gap;
    renderer->spec_origin_x = spec_x + (spec_w - total_w) / 2;
    renderer->spec_total_w = total_w;
    renderer->spec_baseline_y = spec_y + spec_h;
    renderer->spec_bar_w = bar_w;
    renderer->spec_bar_gap = gap;

    /* Gradient LUT & vertical row shading factors from bottom (0) to top (spec_h - 1) */
    free(renderer->bar_grad_lut);
    renderer->bar_grad_lut = NULL;
    free(renderer->bar_row_shade);
    renderer->bar_row_shade = NULL;
    if (spec_h > 0) {
        float alpha_scale = renderer->layout.spectrum_fullscreen ? 0.38f : 1.0f;

        renderer->bar_grad_lut = malloc((size_t)spec_h * sizeof(uint32_t));
        if (renderer->bar_grad_lut) {
            uint32_t c_bot = sr_color_adjust_brightness(renderer->colors.spectrum, 0.78f);
            uint32_t c_mid = renderer->colors.spectrum;
            uint32_t c_top = renderer->colors.spectrum_peak;

            for (int row = 0; row < spec_h; row++) {
                float t = (spec_h > 1) ? ((float)row / (float)(spec_h - 1)) : 1.0f;
                uint32_t c;
                if (t < 0.72f) {
                    c = lerp_argb(c_bot, c_mid, t / 0.72f);
                } else {
                    c = lerp_argb(c_mid, c_top, (t - 0.72f) / 0.28f);
                }
                float a = (190.0f + (248.0f - 190.0f) * t) * alpha_scale;
                uint32_t ua = (uint32_t)clamp_u8(a);
                renderer->bar_grad_lut[row] = (c & 0x00FFFFFFu) | (ua << 24);
            }
        }

        renderer->bar_row_shade = malloc((size_t)spec_h * sizeof(SRBarRowShade));
        if (renderer->bar_row_shade) {
            for (int row = 0; row < spec_h; row++) {
                float t = (spec_h > 1) ? ((float)row / (float)(spec_h - 1)) : 1.0f;
                float mul_f = (t < 0.72f) ? (0.72f + 0.28f * (t / 0.72f)) : 1.0f;
                float lift_f = (t > 0.72f) ? (0.24f * (t - 0.72f) / 0.28f) : 0.0f;
                float a = (190.0f + (248.0f - 190.0f) * t) * alpha_scale;
                renderer->bar_row_shade[row].mul = (uint16_t)(mul_f * 256.0f + 0.5f);
                renderer->bar_row_shade[row].lift = (uint16_t)(lift_f * 256.0f + 0.5f);
                renderer->bar_row_shade[row].alpha = clamp_u8(a);
            }
        }
    }

    renderer->cached_num_bars = num_bars;
}

/* ===== Minimalist Crisp Shutter-Cut Lyrics ===== */

static void free_lyric_vis_bitmaps(SRLyricVisualLine *vl) {
    if (!vl) return;
    for (int w = 0; w < vl->word_baked_count; w++) {
        free(vl->words[w].bmp);
    }
    free(vl->words);
    vl->words = NULL;
    vl->word_baked_count = 0;
    vl->is_word_sync = false;
    vl->baked = false;
}

static void free_lyrics_vis(SRRenderer *renderer) {
    if (!renderer) return;
    for (int i = 0; i < renderer->lyrics_vis_count; i++) {
        free_lyric_vis_bitmaps(&renderer->lyrics_vis[i]);
    }
    free(renderer->lyrics_vis);
    renderer->lyrics_vis = NULL;
    renderer->lyrics_vis_count = 0;
    renderer->lyrics_cached_text_w = 0;
    renderer->lyrics_cur_idx = -1;
    renderer->lyrics_prev_idx = -1;
    renderer->lyrics_trans_start_ms = -10000.0;
    renderer->lyrics_state_init = false;
    renderer->lyrics_env_vocal = 0.0f;
    renderer->lyrics_vocal_phase = 0.0f;
    renderer->lyrics_env_prism = 0.0f;
}

static void reset_lyrics_layout_cache(SRRenderer *renderer) {
    free_lyrics_vis(renderer);
    if (!renderer->lyrics.lines || renderer->lyrics.line_count <= 0 || renderer->lyrics_text_w < 80) {
        return;
    }
    renderer->lyrics_vis = calloc((size_t)renderer->lyrics.line_count, sizeof(SRLyricVisualLine));
    if (!renderer->lyrics_vis) return;
    renderer->lyrics_vis_count = renderer->lyrics.line_count;
    renderer->lyrics_cached_text_w = renderer->lyrics_text_w;
}

typedef struct SRTextSpan {
    size_t start;
    size_t len;
} SRTextSpan;

/* CJK-aware line wrapper returning byte spans; sets *out_overflow if last row exceeds max_width */
static int wrap_lyric_text_spans(const SRRenderer *renderer, float px_size,
                                 const char *text, float max_width,
                                 int max_rows, SRTextSpan *out_spans,
                                 bool *out_overflow) {
    if (out_overflow) *out_overflow = false;
    if (!text || !*text || max_rows <= 0 || max_width <= 8.0f) return 0;

    size_t text_len = strlen(text);
    size_t pos = 0;
    int rows = 0;

    while (pos < text_len && rows < max_rows) {
        while (pos < text_len && text[pos] == ' ') pos++;
        if (pos >= text_len) break;

        if (rows == max_rows - 1) {
            size_t len = text_len - pos;
            while (len > 0 && text[pos + len - 1] == ' ') len--;
            out_spans[rows].start = pos;
            out_spans[rows].len = len;
            if (len > 0) {
                if (out_overflow) {
                    SRTextPen pen = {0};
                    measure_span(renderer->fonts, px_size, &pen, text + pos, text + pos + len);
                    if (pen.x > max_width) {
                        *out_overflow = true;
                    }
                }
                rows++;
            }
            break;
        }

        const char *line_start = text + pos;
        const char *p = line_start;
        const char *last_break = NULL;
        const char *last_fit = line_start;
        SRTextPen pen = {0};
        while (*p) {
            const char *cur = p;
            int cp = utf8_decode(&p);
            sr_font_step(renderer->fonts, px_size, cp, &pen, NULL, 0, 0, 0, NULL);
            if (pen.x <= max_width) {
                last_fit = p;
                if (cp == ' ' || cp == '-' || cp == '/' || is_cjk_codepoint(cp)) {
                    last_break = (cp == ' ') ? cur : p;
                }
            } else {
                break;
            }
        }

        const char *end_ptr = *last_fit && last_break ? last_break : last_fit;
        if (end_ptr == line_start) {
            const char *adv = line_start;
            utf8_decode(&adv);
            end_ptr = adv;
        }

        size_t slen = (size_t)(end_ptr - line_start);
        while (slen > 0 && line_start[slen - 1] == ' ') slen--;
        out_spans[rows].start = pos;
        out_spans[rows].len = slen;
        rows++;

        pos = (size_t)(end_ptr - text);
    }

    return rows;
}

static int layout_lyric_words(const SRRenderer *renderer, float px_size,
                              const SRLyricLine *line, float max_width,
                              int max_rows, int *out_row_idx,
                              int *out_x_in_row, int *out_adv_w,
                              bool *out_overflow) {
    if (out_overflow) *out_overflow = false;
    if (!line || line->word_count <= 0) return 0;

    int row = 0;
    float cur_x = 0.0f;
    for (int w = 0; w < line->word_count; w++) {
        const char *wtxt = line->words[w].text ? line->words[w].text : "";
        float adv = measure_text_width(renderer->fonts, px_size, wtxt);
        int adv_i = (int)ceilf(adv);

        if (cur_x > 0.0f && cur_x + adv > max_width) {
            if (row + 1 < max_rows) {
                row++;
                cur_x = 0.0f;
            } else if (out_overflow) {
                *out_overflow = true;
            }
        } else if (adv > max_width && out_overflow) {
            *out_overflow = true;
        }

        if (out_row_idx) out_row_idx[w] = row;
        if (out_x_in_row) out_x_in_row[w] = (int)floorf(cur_x + 0.5f);
        if (out_adv_w) out_adv_w[w] = adv_i;
        cur_x += adv;
    }
    return row + 1;
}

static inline bool is_lyric_punct(int cp) {
    if (cp < 0x80) {
        bool is_alnum = (cp >= '0' && cp <= '9') ||
                        (cp >= 'A' && cp <= 'Z') ||
                        (cp >= 'a' && cp <= 'z');
        return !is_alnum;
    }
    return (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF01 && cp <= 0xFF0F) ||
           (cp >= 0xFF1A && cp <= 0xFF20) ||
           (cp >= 0xFF3B && cp <= 0xFF40) ||
           (cp >= 0xFF5B && cp <= 0xFF65) ||
           cp == 0x2026 || cp == 0x2014 || cp == 0x2013 ||
           cp == 0x2018 || cp == 0x2019 || cp == 0x201C || cp == 0x201D;
}

static inline uint32_t lyric_hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

/* Split UTF-8 span into single-char CJK tokens and contiguous Western word tokens */
static int tokenize_span_to_words(const SRRenderer *renderer, float px,
                                  const char *text, size_t len,
                                  int row_idx, float start_x,
                                  int64_t start_ms, int64_t end_ms,
                                  SRLyricWordBitmap *out_arr, bool *out_elig) {
    if (!text || len == 0) return 0;
    const char *p = text;
    const char *end = text + len;
    SRTextPen pen = { .x = start_x };
    int count = 0;

    while (p < end) {
        const char *cur = p;
        int cp = utf8_decode(&p);
        if (p > end) p = end;

        if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') {
            sr_font_step(renderer->fonts, px, cp, &pen, NULL, 0, 0, 0, NULL);
            continue;
        }

        float tok_start_x = pen.x;
        const char *tok_start = cur;
        const char *tok_end = p;
        sr_font_step(renderer->fonts, px, cp, &pen, NULL, 0, 0, 0, NULL);
        bool elig = !is_lyric_punct(cp);

        if (!is_cjk_codepoint(cp)) {
            while (p < end) {
                const char *q = p;
                int cp2 = utf8_decode(&q);
                if (q > end) q = end;
                if (cp2 == ' ' || cp2 == '\t' || cp2 == '\r' || cp2 == '\n' ||
                    is_cjk_codepoint(cp2)) {
                    break;
                }
                sr_font_step(renderer->fonts, px, cp2, &pen, NULL, 0, 0, 0, NULL);
                if (!is_lyric_punct(cp2)) elig = true;
                p = q;
                tok_end = q;
            }
        }

        if (out_arr) {
            size_t tlen = (size_t)(tok_end - tok_start);
            char tok_buf[256];
            if (tlen >= sizeof(tok_buf)) tlen = sizeof(tok_buf) - 1;
            memcpy(tok_buf, tok_start, tlen);
            tok_buf[tlen] = '\0';

            SRLyricWordBitmap *wb = &out_arr[count];
            int adv_actual = 0;
            int pen_adv = (int)ceilf(pen.x - tok_start_x);
            wb->bmp = render_text(renderer->fonts, px, tok_buf,
                                  &wb->w, &wb->h, &wb->ink_w, &adv_actual);
            wb->row_idx = row_idx;
            wb->x_in_row = (int)floorf(tok_start_x + 0.5f);
            wb->advance_w = adv_actual > 0 ? adv_actual : pen_adv;
            wb->start_ms = start_ms;
            wb->end_ms = end_ms;
            wb->float_amp = 0.0f;
            wb->float_dir = -1.0f;
            wb->float_phase = 0.0f;
            wb->float_speed = 1.0f;
            if (out_elig) out_elig[count] = elig;
        }
        count++;
    }
    return count;
}

/* Deterministically select ~40% well-spaced eligible tokens to float on vocals */
static void assign_lyric_float_tokens(int line_idx, SRLyricWordBitmap *words,
                                      const bool *elig, int count) {
    if (!words || !elig || count <= 0) return;

    int *elig_idx = malloc((size_t)count * sizeof(int));
    if (!elig_idx) return;
    int e_count = 0;
    for (int i = 0; i < count; i++) {
        words[i].float_amp = 0.0f;
        if (elig[i]) elig_idx[e_count++] = i;
    }
    if (e_count < 2) {
        free(elig_idx);
        return;
    }

    bool *picked = calloc((size_t)e_count, sizeof(bool));
    if (!picked) {
        free(elig_idx);
        return;
    }

    int start = (int)(lyric_hash_u32((uint32_t)line_idx * 73u + 17u) & 1u);
    int pick_count = 0;
    for (int j = 0; j < e_count; j++) {
        if ((j % 2) == start &&
            (e_count < 5 || (lyric_hash_u32((uint32_t)line_idx * 131u + (uint32_t)j * 29u) % 5u) != 0u)) {
            picked[j] = true;
            pick_count++;
        }
    }
    if (pick_count == 0) {
        picked[e_count / 2] = true;
        pick_count = 1;
    }
    if (pick_count == e_count) {
        picked[0] = false;
    }

    int flip = (int)(lyric_hash_u32((uint32_t)line_idx * 197u + 3u) & 1u);
    int pick_ord = 0;
    for (int j = 0; j < e_count; j++) {
        if (!picked[j]) continue;
        SRLyricWordBitmap *wb = &words[elig_idx[j]];
        uint32_t h1 = lyric_hash_u32((uint32_t)line_idx * 313u + (uint32_t)j * 97u + 11u);
        uint32_t h2 = lyric_hash_u32(h1 ^ 0x9e3779b9u);
        float f1 = (float)(h1 & 0xFFFFu) / 65535.0f;
        float f2 = (float)(h2 & 0xFFFFu) / 65535.0f;
        wb->float_amp   = 0.72f + 0.28f * f1;
        wb->float_dir   = (((pick_ord + flip) & 1) == 0) ? -1.0f : 1.0f;
        wb->float_speed = 0.85f + 0.35f * f2;
        wb->float_phase = (float)pick_ord * 2.15f + f1 * 1.40f;
        pick_ord++;
    }

    free(picked);
    free(elig_idx);
}

static void ensure_lyric_line_baked(SRRenderer *renderer, int idx) {
    if (!renderer || idx < 0 || idx >= renderer->lyrics_vis_count) return;
    SRLyricVisualLine *vl = &renderer->lyrics_vis[idx];
    if (vl->baked) return;

    const SRLyricLine *line = &renderer->lyrics.lines[idx];
    int fh = renderer->frame.height;
    float max_w = (float)renderer->lyrics_text_w;
    int max_h = renderer->lyrics_stage_h;

    /* Header-slot single-line-first tiers aligned with CENTROID & metronome bars */
    const float tier_fracs[4] = { 0.0270f, 0.0240f, 0.0215f, 0.0195f };
    const int tier_max_rows[4] = { 1, 1, 1, 2 };
    bool is_word = (line->word_count > 0 && line->words != NULL);

    float chosen_px = (float)fh * tier_fracs[3];
    if (chosen_px < 15.0f) chosen_px = 15.0f;
    int chosen_max_rows = 4;
    int chosen_line_h = 0;
    int chosen_ascent = 0;
    int chosen_row_gap = 0;
    int chosen_rows = 1;

    SRTextSpan spans[4];
    for (int t = 0; t < 4; t++) {
        float px = (float)fh * tier_fracs[t];
        if (px < 15.0f) px = 15.0f;
        int asc;
        int lh = sr_font_line_height(renderer->fonts, px, &asc) + 8;
        int rg = clampi((int)(px * 0.16f + 0.5f), 4, 12);

        bool overflow = false;
        int rc = 1;
        if (is_word) {
            rc = layout_lyric_words(renderer, px, line, max_w, tier_max_rows[t],
                                    NULL, NULL, NULL, &overflow);
        } else {
            rc = wrap_lyric_text_spans(renderer, px, line->text, max_w,
                                       tier_max_rows[t], spans, &overflow);
        }
        if (rc < 1) rc = 1;
        int vis_h = (rc - 1) * (lh + rg) + asc;

        chosen_px = px;
        chosen_max_rows = tier_max_rows[t];
        chosen_line_h = lh;
        chosen_ascent = asc;
        chosen_row_gap = rg;
        chosen_rows = rc;

        if (!overflow && vis_h <= max_h) {
            break;
        }
    }

    vl->is_word_sync = is_word;
    vl->font_px = chosen_px;
    vl->line_h = chosen_line_h;
    vl->ascent = chosen_ascent;
    vl->row_gap = chosen_row_gap;
    vl->row_count = chosen_rows;
    vl->total_h = chosen_rows * chosen_line_h + (chosen_rows - 1) * chosen_row_gap;

    if (is_word) {
        int wc = line->word_count;
        int *row_idx = calloc((size_t)wc, sizeof(int));
        int *x_in_row = calloc((size_t)wc, sizeof(int));
        int *adv_w = calloc((size_t)wc, sizeof(int));
        if (row_idx && x_in_row && adv_w) {
            int rc = layout_lyric_words(renderer, chosen_px, line, max_w, chosen_max_rows,
                                        row_idx, x_in_row, adv_w, NULL);
            if (rc < 1) rc = 1;
            vl->row_count = rc;
            vl->total_h = rc * chosen_line_h + (rc - 1) * chosen_row_gap;

            int total_toks = 0;
            for (int w = 0; w < wc; w++) {
                const char *wtxt = line->words[w].text ? line->words[w].text : "";
                total_toks += tokenize_span_to_words(renderer, chosen_px,
                                                     wtxt, strlen(wtxt),
                                                     row_idx[w], (float)x_in_row[w],
                                                     line->words[w].start_ms,
                                                     line->words[w].end_ms,
                                                     NULL, NULL);
            }
            if (total_toks > 0) {
                vl->words = calloc((size_t)total_toks, sizeof(SRLyricWordBitmap));
                bool *elig = calloc((size_t)total_toks, sizeof(bool));
                if (vl->words && elig) {
                    int off = 0;
                    for (int w = 0; w < wc; w++) {
                        const char *wtxt = line->words[w].text ? line->words[w].text : "";
                        off += tokenize_span_to_words(renderer, chosen_px,
                                                      wtxt, strlen(wtxt),
                                                      row_idx[w], (float)x_in_row[w],
                                                      line->words[w].start_ms,
                                                      line->words[w].end_ms,
                                                      vl->words + off, elig + off);
                    }
                    vl->word_baked_count = off;
                    assign_lyric_float_tokens(idx, vl->words, elig, off);
                }
                free(elig);
            }
        }
        free(row_idx);
        free(x_in_row);
        free(adv_w);
    } else {
        int rc = wrap_lyric_text_spans(renderer, chosen_px, line->text, max_w,
                                       chosen_max_rows, spans, NULL);
        if (rc > 0) {
            vl->row_count = rc;
            vl->total_h = rc * chosen_line_h + (rc - 1) * chosen_row_gap;

            int total_toks = 0;
            for (int r = 0; r < rc; r++) {
                total_toks += tokenize_span_to_words(renderer, chosen_px,
                                                     line->text + spans[r].start,
                                                     spans[r].len, r, 0.0f,
                                                     line->start_ms, line->end_ms,
                                                     NULL, NULL);
            }
            if (total_toks > 0) {
                vl->words = calloc((size_t)total_toks, sizeof(SRLyricWordBitmap));
                bool *elig = calloc((size_t)total_toks, sizeof(bool));
                if (vl->words && elig) {
                    int off = 0;
                    for (int r = 0; r < rc; r++) {
                        off += tokenize_span_to_words(renderer, chosen_px,
                                                      line->text + spans[r].start,
                                                      spans[r].len, r, 0.0f,
                                                      line->start_ms, line->end_ms,
                                                      vl->words + off, elig + off);
                    }
                    vl->word_baked_count = off;
                    assign_lyric_float_tokens(idx, vl->words, elig, off);
                }
                free(elig);
            }
        }
    }

    vl->baked = true;
}

static void draw_alpha_clipped(SRFrameBuffer *fb, int x, int y,
                               const uint8_t *alpha, int w, int h,
                               uint32_t color, float opacity,
                               int clip_x0, int clip_y0, int clip_x1, int clip_y1) {
    if (!fb || !fb->data || !alpha || w <= 0 || h <= 0 || opacity <= 0.002f) return;
    int x0 = clip_x0 > 0 ? clip_x0 : 0;
    int y0 = clip_y0 > 0 ? clip_y0 : 0;
    int x1 = clip_x1 < fb->width ? clip_x1 : fb->width;
    int y1 = clip_y1 < fb->height ? clip_y1 : fb->height;
    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    uint32_t op_u8 = (uint32_t)clamp_u8(opacity * 255.0f);

    for (int py = 0; py < h; py++) {
        int dy = y + py;
        if (dy < y0 || dy >= y1) continue;
        uint8_t *drow = writable_row(fb, dy);
        const uint8_t *srow = alpha + (size_t)py * (size_t)w;
        for (int px = 0; px < w; px++) {
            int dx = x + px;
            if (dx < x0 || dx >= x1) continue;
            uint8_t a = (uint8_t)((srow[px] * op_u8 + 127u) / 255u);
            if (a > 0) {
                blend_pixel_text_linear(drow + (size_t)dx * 4, r, g, b, a);
            }
        }
    }
}

static int find_active_lyric_index(const SRLyrics *lyrics, double t_ms) {
    if (!lyrics || !lyrics->lines || lyrics->line_count <= 0) return -1;
    if (t_ms < (double)lyrics->lines[0].start_ms) return -1;

    int lo = 0;
    int hi = lyrics->line_count - 1;
    int ans = 0;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if ((double)lyrics->lines[mid].start_ms <= t_ms) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}

/* Sub-pixel bilinear sampler for zero-allocation acoustic glass refraction */
static inline float sample_alpha_bilinear(const uint8_t *bmp, int w, int h, float fx, float fy) {
    if (fx <= -1.0f || fy <= -1.0f || fx >= (float)w || fy >= (float)h) return 0.0f;
    int x0 = (int)floorf(fx);
    int y0 = (int)floorf(fy);
    float tx = fx - (float)x0;
    float ty = fy - (float)y0;
    int x1 = x0 + 1;
    int y1 = y0 + 1;

    float v00 = (x0 >= 0 && x0 < w && y0 >= 0 && y0 < h) ? (float)bmp[y0 * w + x0] : 0.0f;
    float v10 = (x1 >= 0 && x1 < w && y0 >= 0 && y0 < h) ? (float)bmp[y0 * w + x1] : 0.0f;
    float v01 = (x0 >= 0 && x0 < w && y1 >= 0 && y1 < h) ? (float)bmp[y1 * w + x0] : 0.0f;
    float v11 = (x1 >= 0 && x1 < w && y1 >= 0 && y1 < h) ? (float)bmp[y1 * w + x1] : 0.0f;

    float top = v00 + (v10 - v00) * tx;
    float bot = v01 + (v11 - v01) * tx;
    return top + (bot - top) * ty;
}

/* 5-tap micro-bokeh optical defocus kernel */
static inline float sample_alpha_soft(const uint8_t *bmp, int w, int h,
                                      float fx, float fy, float defocus_px) {
    float c = sample_alpha_bilinear(bmp, w, h, fx, fy);
    if (defocus_px <= 0.05f) return c;
    float l = sample_alpha_bilinear(bmp, w, h, fx - defocus_px, fy);
    float r = sample_alpha_bilinear(bmp, w, h, fx + defocus_px, fy);
    float u = sample_alpha_bilinear(bmp, w, h, fx, fy - defocus_px);
    float d = sample_alpha_bilinear(bmp, w, h, fx, fy + defocus_px);
    return 0.44f * c + 0.14f * (l + r + u + d);
}

/* Per-channel linear-light text blend so chromatic dispersion fringes only edges */
static inline void blend_pixel_text_linear_rgb(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b,
                                               uint8_t ar, uint8_t ag, uint8_t ab) {
    if ((ar | ag | ab) == 0) return;
    uint32_t ir = 255u - ar;
    uint32_t ig = 255u - ag;
    uint32_t ib = 255u - ab;
    uint32_t rl = (g_srgb_to_lin12[r] * ar + g_srgb_to_lin12[dst[0]] * ir + 127u) / 255u;
    uint32_t gl = (g_srgb_to_lin12[g] * ag + g_srgb_to_lin12[dst[1]] * ig + 127u) / 255u;
    uint32_t bl = (g_srgb_to_lin12[b] * ab + g_srgb_to_lin12[dst[2]] * ib + 127u) / 255u;
    dst[0] = g_lin12_to_srgb[rl > 4095u ? 4095u : rl];
    dst[1] = g_lin12_to_srgb[gl > 4095u ? 4095u : gl];
    dst[2] = g_lin12_to_srgb[bl > 4095u ? 4095u : bl];
    dst[3] = 255;
}

static void draw_alpha_optical(SRFrameBuffer *fb, float dst_x, float dst_y,
                               const uint8_t *alpha, int w, int h,
                               uint32_t color, float opacity,
                               int clip_x0, int clip_y0, int clip_x1, int clip_y1,
                               float chroma_px, float stretch_x, float stretch_y,
                               float defocus_px) {
    if (!fb || !fb->data || !alpha || w <= 0 || h <= 0 || opacity <= 0.002f) return;

    if (chroma_px < 0.04f && defocus_px < 0.04f &&
        fabsf(stretch_x - 1.0f) < 0.002f && fabsf(stretch_y - 1.0f) < 0.002f &&
        fabsf(dst_x - roundf(dst_x)) < 0.02f && fabsf(dst_y - roundf(dst_y)) < 0.02f) {
        draw_alpha_clipped(fb, (int)lroundf(dst_x), (int)lroundf(dst_y),
                           alpha, w, h, color, opacity,
                           clip_x0, clip_y0, clip_x1, clip_y1);
        return;
    }

    float max_sx = stretch_x > 1.0f ? stretch_x : 1.0f;
    float max_sy = stretch_y > 1.0f ? stretch_y : 1.0f;
    int pad_x = (int)ceilf((chroma_px * 1.4f + defocus_px + 3.0f) * max_sx);
    int pad_y = (int)ceilf((chroma_px * 0.5f + defocus_px + 3.0f) * max_sy);

    int x0 = clip_x0 > 0 ? clip_x0 : 0;
    int y0 = clip_y0 > 0 ? clip_y0 : 0;
    int x1 = clip_x1 < fb->width ? clip_x1 : fb->width;
    int y1 = clip_y1 < fb->height ? clip_y1 : fb->height;

    float cy = 0.5f * (float)(h - 1);
    float half_h = 0.5f * (float)h * stretch_y;
    int dx0 = (int)floorf(dst_x) - pad_x;
    int dx1 = (int)ceilf(dst_x + (float)w * stretch_x) + pad_x;
    int dy0 = (int)floorf(dst_y + cy - half_h) - pad_y;
    int dy1 = (int)ceilf(dst_y + cy + half_h) + pad_y;
    if (dx0 < x0) dx0 = x0;
    if (dy0 < y0) dy0 = y0;
    if (dx1 > x1) dx1 = x1;
    if (dy1 > y1) dy1 = y1;
    if (dx0 >= dx1 || dy0 >= dy1) return;

    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);

    float inv_sx = (stretch_x > 0.2f) ? (1.0f / stretch_x) : 1.0f;
    float inv_sy = (stretch_y > 0.2f) ? (1.0f / stretch_y) : 1.0f;
    bool use_chroma = (chroma_px > 0.04f);
    float chroma_y = chroma_px * 0.32f;

    for (int dy = dy0; dy < dy1; dy++) {
        uint8_t *drow = writable_row(fb, dy);
        float sy = cy + (((float)dy - dst_y) - cy) * inv_sy;

        for (int dx = dx0; dx < dx1; dx++) {
            float sx = ((float)dx - dst_x) * inv_sx;

            if (use_chroma) {
                /* Subtle diagonal glass-prism optical dispersion on R/B channels */
                float af_r = sample_alpha_soft(alpha, w, h, sx - chroma_px, sy - chroma_y, defocus_px);
                float af_g = sample_alpha_soft(alpha, w, h, sx, sy, defocus_px);
                float af_b = sample_alpha_soft(alpha, w, h, sx + chroma_px, sy + chroma_y, defocus_px);
                uint8_t ar = clamp_u8(af_r * opacity);
                uint8_t ag = clamp_u8(af_g * opacity);
                uint8_t ab = clamp_u8(af_b * opacity);
                if ((ar | ag | ab) != 0) {
                    blend_pixel_text_linear_rgb(drow + (size_t)dx * 4, r, g, b, ar, ag, ab);
                }
            } else {
                float af = sample_alpha_soft(alpha, w, h, sx, sy, defocus_px);
                uint8_t a = clamp_u8(af * opacity);
                if (a > 0) {
                    blend_pixel_text_linear(drow + (size_t)dx * 4, r, g, b, a);
                }
            }
        }
    }
}

/* Compute centered row origins across all tokens on each row */
static void compute_lyric_row_origins(const SRRenderer *renderer, int fb_w,
                                      const SRLyricVisualLine *vl,
                                      float out_row_x[4],
                                      int *out_cx0, int *out_cx1) {
    int row_ink_w[4] = { 0, 0, 0, 0 };
    for (int w = 0; w < vl->word_baked_count; w++) {
        const SRLyricWordBitmap *wb = &vl->words[w];
        int ri = clampi(wb->row_idx, 0, 3);
        int rw = (wb->ink_w > 0) ? wb->ink_w : wb->advance_w;
        int edge = wb->x_in_row + rw;
        if (edge > row_ink_w[ri]) row_ink_w[ri] = edge;
    }
    for (int r = 0; r < 4; r++) {
        out_row_x[r] = (float)renderer->lyrics_text_x +
                       0.5f * (float)(renderer->lyrics_text_w - row_ink_w[r]);
    }
    int cx0 = renderer->lyrics_folio_x - 4;
    int cx1 = renderer->lyrics_folio_x + renderer->lyrics_folio_w + 4;
    if (cx0 < 0) cx0 = 0;
    if (cx1 > fb_w) cx1 = fb_w;
    *out_cx0 = cx0;
    *out_cx1 = cx1;
}

/* Crisp 60ms upward shutter shear with optical defocus for the outgoing line */
static void draw_outgoing_lyric_shutter(SRRenderer *renderer, SRFrameBuffer *fb,
                                        int prev_idx, float trans_t,
                                        float base_chroma) {
    if (prev_idx < 0 || prev_idx >= renderer->lyrics_vis_count) return;
    SRLyricVisualLine *pvl = &renderer->lyrics_vis[prev_idx];
    if (!pvl->baked || pvl->word_baked_count <= 0 || !pvl->words) return;

    float t = clampf(trans_t, 0.0f, 1.0f);
    float e = t * t; /* Crisp quadratic ease-in exit */
    float fade = (1.0f - e) * 0.85f;
    if (fade <= 0.01f) return;

    float px_scale_y = (float)fb->height / 1080.0f;
    float defocus = 1.6f * px_scale_y * e;
    float chroma = fmaxf(base_chroma, 1.6f * px_scale_y * e);

    int row_stride = pvl->line_h + pvl->row_gap;
    int block_y = renderer->lyrics_baseline_y - (pvl->row_count - 1) * row_stride - pvl->ascent;
    int max_y1 = renderer->layout.spectrum_y - 2;
    float shift_y = -floorf(e * 18.0f * px_scale_y + 0.5f);
    double cut_ms = renderer->lyrics_trans_start_ms;

    float row_x[4];
    int cx0 = 0, cx1 = fb->width;
    compute_lyric_row_origins(renderer, fb->width, pvl, row_x, &cx0, &cx1);

    for (int w = 0; w < pvl->word_baked_count; w++) {
        const SRLyricWordBitmap *wb = &pvl->words[w];
        if (!wb->bmp) continue;
        if (pvl->is_word_sync && (double)wb->start_ms > cut_ms) continue;
        int ri = clampi(wb->row_idx, 0, 3);
        int row_top = block_y + wb->row_idx * row_stride;
        int rclip_y1 = row_top + pvl->line_h;
        if (rclip_y1 > max_y1) rclip_y1 = max_y1;
        float dst_x = row_x[ri] + (float)(wb->x_in_row - 4);
        float dst_y = (float)(row_top - 4) + shift_y;
        draw_alpha_optical(fb, dst_x, dst_y,
                           wb->bmp, wb->w, wb->h,
                           renderer->colors.text, fade,
                           cx0, row_top, cx1, rclip_y1,
                           chroma, 1.0f, 1.0f, defocus);
    }
}

static void draw_lyrics_folio(SRRenderer *renderer, SRFrameBuffer *fb) {
    if (!renderer->lyrics_visible || !renderer->lyrics.lines ||
        renderer->lyrics.line_count <= 0 || renderer->lyrics_vis_count != renderer->lyrics.line_count) {
        return;
    }

    int count = renderer->lyrics.line_count;
    double t_ms = renderer->lyrics_time_ms;
    if (t_ms < 0.0) t_ms = 0.0;

    int stage_h = renderer->lyrics_stage_h;
    int text_w = renderer->lyrics_text_w;
    if (stage_h < 24 || text_w < 80) return;

    /* Transient-gated prism optics + smooth syllable-driven selective vertical buoyancy */
    float dt = (renderer->video_fps > 0) ? (1.0f / (float)renderer->video_fps) : (1.0f / 30.0f);
    float prism_in = 0.0f, vocal_in = 0.0f;
    if (renderer->has_elements) {
        const SRSpectrumElements *el = &renderer->elements;
        float peak_boost = fmaxf(el->kick_boost_db, el->snare_boost_db);
        prism_in = clampf((peak_boost - 0.60f) / 2.20f, 0.0f, 1.0f);
        vocal_in = clampf(el->vocal_syllable, 0.0f, 1.0f);
    }

    float tau_prism = (prism_in > renderer->lyrics_env_prism) ? 0.016f : 0.155f;
    float tau_vocal = (vocal_in > renderer->lyrics_env_vocal) ? 0.028f : 0.185f;

    renderer->lyrics_env_prism += (prism_in - renderer->lyrics_env_prism) * (1.0f - expf(-dt / tau_prism));
    renderer->lyrics_env_vocal += (vocal_in - renderer->lyrics_env_vocal) * (1.0f - expf(-dt / tau_vocal));

    if (renderer->lyrics_env_vocal > 0.02f) {
        renderer->lyrics_vocal_phase += dt * (1.20f + 2.80f * renderer->lyrics_env_vocal);
        if (renderer->lyrics_vocal_phase > 6283.1853f) {
            renderer->lyrics_vocal_phase -= 6283.1853f;
        }
    }

    float v_curve = powf(clampf(renderer->lyrics_env_vocal, 0.0f, 1.0f), 1.05f);
    float px_scale_y = (float)fb->height / 1080.0f;
    float chroma_px = 3.40f * px_scale_y * renderer->lyrics_env_prism;
    float defocus_base = 1.25f * px_scale_y * renderer->lyrics_env_prism;

    int active_idx = find_active_lyric_index(&renderer->lyrics, t_ms);

    /* Interlude / silence detection -> calm empty negative space */
    bool in_interlude = false;
    if (active_idx < 0) {
        in_interlude = true;
    } else if (active_idx + 1 < count) {
        int64_t cur_end = renderer->lyrics.lines[active_idx].end_ms;
        int64_t next_start = renderer->lyrics.lines[active_idx + 1].start_ms;
        if (next_start - cur_end >= 2500 && t_ms > (double)cur_end + 250.0) {
            in_interlude = true;
        }
    } else {
        int64_t last_end = renderer->lyrics.lines[active_idx].end_ms;
        if (t_ms > (double)last_end + 400.0) {
            in_interlude = true;
        }
    }

    int eff_idx = in_interlude ? -1 : active_idx;

    /* Transition tracking (snap cleanly on track start or backward seek) */
    bool snap = !renderer->lyrics_state_init || (t_ms < renderer->lyrics_last_time_ms - 120.0);
    if (snap) {
        renderer->lyrics_cur_idx = eff_idx;
        renderer->lyrics_prev_idx = -1;
        renderer->lyrics_trans_start_ms = -10000.0;
        renderer->lyrics_state_init = true;
    } else if (eff_idx != renderer->lyrics_cur_idx) {
        renderer->lyrics_prev_idx = renderer->lyrics_cur_idx;
        renderer->lyrics_cur_idx = eff_idx;
        renderer->lyrics_trans_start_ms = t_ms;
    }
    renderer->lyrics_last_time_ms = t_ms;

    /* Keep only current, previous, and next line baked in memory */
    int prev_idx = renderer->lyrics_prev_idx;
    int next_idx = (active_idx >= 0 && active_idx + 1 < count) ? (active_idx + 1) : 0;
    for (int i = 0; i < count; i++) {
        bool keep = (i == eff_idx) || (i == prev_idx) || (i == next_idx);
        if (keep) {
            if (i == eff_idx || i == next_idx) ensure_lyric_line_baked(renderer, i);
        } else if (renderer->lyrics_vis[i].baked) {
            free_lyric_vis_bitmaps(&renderer->lyrics_vis[i]);
        }
    }

    /* Crisp 60ms outgoing shutter cut, strictly before incoming line snaps in (no text collision) */
    double trans_elapsed = t_ms - renderer->lyrics_trans_start_ms;
    bool in_cut = (prev_idx >= 0 && prev_idx != eff_idx && trans_elapsed >= 0.0);
    if (in_cut && trans_elapsed < 60.0) {
        draw_outgoing_lyric_shutter(renderer, fb, prev_idx, (float)(trans_elapsed / 60.0),
                                    chroma_px);
        return;
    }

    /* Pure negative space during silence/interludes */
    if (eff_idx < 0 || eff_idx >= count) return;

    double enter_offset_ms = (in_cut && trans_elapsed < 400.0) ? 60.0 : 0.0;

    const SRLyricLine *line = &renderer->lyrics.lines[eff_idx];
    SRLyricVisualLine *vl = &renderer->lyrics_vis[eff_idx];
    if (!vl->baked || vl->word_baked_count <= 0 || !vl->words) return;

    int row_stride = vl->line_h + vl->row_gap;
    int block_y = renderer->lyrics_baseline_y - (vl->row_count - 1) * row_stride - vl->ascent;
    int max_y1 = renderer->layout.spectrum_y - 2;

    float row_x[4];
    int cx0 = 0, cx1 = fb->width;
    compute_lyric_row_origins(renderer, fb->width, vl, row_x, &cx0, &cx1);

    float row_scale = (vl->row_count > 1) ? 0.52f : 1.0f;
    float max_float_up = 10.6f * px_scale_y * row_scale;
    float max_float_dn = 6.9f * px_scale_y * row_scale;

    int64_t latest_started_ms = -1;
    float step_t = 1.0f;
    if (vl->is_word_sync) {
        for (int w = 0; w < vl->word_baked_count; w++) {
            int64_t ws = vl->words[w].start_ms;
            if ((double)ws <= t_ms && ws > latest_started_ms) {
                latest_started_ms = ws;
            }
        }
        if (latest_started_ms < 0) return;
        step_t = clampf((float)((t_ms - (double)latest_started_ms) / 90.0), 0.0f, 1.0f);
    }

    float word_slide_px = 10.0f * px_scale_y;
    float row_slide_px = 14.0f * px_scale_y;

    for (int w = 0; w < vl->word_baked_count; w++) {
        const SRLyricWordBitmap *wb = &vl->words[w];
        if (!wb->bmp) continue;

        double age_ms;
        float u, ease, op;
        int dy;
        uint32_t col = renderer->colors.text;
        float w_chroma = chroma_px;
        float w_defocus = defocus_base;

        if (vl->is_word_sync) {
            if ((double)wb->start_ms > t_ms) continue;
            age_ms = t_ms - (double)wb->start_ms;
            if (wb->start_ms == line->start_ms) age_ms -= enter_offset_ms;
            if (age_ms < 0.0) age_ms = 0.0;
            u = clampf((float)(age_ms / 90.0), 0.0f, 1.0f);
            float inv = 1.0f - u;
            float inv2 = inv * inv;
            ease = 1.0f - inv2 * inv2; /* Quartic ease-out */
            dy = (int)floorf((1.0f - ease) * word_slide_px + 0.5f);

            bool is_active_word = (wb->start_ms == latest_started_ms);
            float react = is_active_word ? 1.0f : 0.55f;
            w_chroma = chroma_px * react;
            w_defocus = defocus_base * react + (1.1f * px_scale_y * (1.0f - ease));

            if (is_active_word) {
                float atk = clampf(1.0f - (float)(age_ms / 100.0), 0.0f, 1.0f);
                col = lerp_argb(renderer->colors.text, renderer->colors.spectrum_peak, 0.36f * atk);
                op = ease;
            } else {
                op = ease * (1.0f - 0.42f * step_t); /* Decisive step-down to 0.58 */
            }
        } else {
            age_ms = t_ms - (double)line->start_ms - enter_offset_ms - (double)wb->row_idx * 28.0;
            if (age_ms < 0.0) continue;
            u = clampf((float)(age_ms / 130.0), 0.0f, 1.0f);
            float inv = 1.0f - u;
            float inv2 = inv * inv;
            ease = 1.0f - inv2 * inv2; /* Quartic ease-out */
            dy = (int)floorf((1.0f - ease) * row_slide_px + 0.5f);

            float atk = clampf(1.0f - (float)(age_ms / 120.0), 0.0f, 1.0f);
            col = lerp_argb(renderer->colors.text, renderer->colors.spectrum_peak, 0.32f * atk);
            op = 0.96f * ease;
            w_defocus = defocus_base + 1.1f * px_scale_y * (1.0f - ease);
        }

        float float_dy = 0.0f;
        if (wb->float_amp > 0.001f && v_curve > 0.002f) {
            float wave = sinf(renderer->lyrics_vocal_phase * wb->float_speed + wb->float_phase);
            float offset_norm = 0.65f * wb->float_dir + 0.35f * wave;
            float amp_px = (offset_norm < 0.0f) ? max_float_up : max_float_dn;
            float_dy = wb->float_amp * offset_norm * amp_px * v_curve * ease;
        }

        int ri = clampi(wb->row_idx, 0, 3);
        int row_top = block_y + wb->row_idx * row_stride;
        float dst_x = row_x[ri] + (float)(wb->x_in_row - 4);
        float dst_y = (float)(row_top - 4 + dy) + float_dy;

        int rclip_y0 = row_top - (int)ceilf(max_float_up + 12.0f);
        int rclip_y1 = row_top + vl->line_h + (int)ceilf((max_float_dn + 12.0f) * (u * u));
        if (rclip_y0 < 0) rclip_y0 = 0;
        if (rclip_y1 > max_y1) rclip_y1 = max_y1;

        draw_alpha_optical(fb, dst_x, dst_y, wb->bmp, wb->w, wb->h,
                           col, op, cx0, rclip_y0, cx1, rclip_y1,
                           w_chroma, 1.0f, 1.0f, w_defocus);
    }
}

/* ===== Cache Construction ===== */

static void draw_baseline_hairline(SRFrameBuffer *base, int x, int y, int w) {
    fill_rect_blend(base, x, y, w, 1, 0x33FFFFFFu, false);
}

static void sr_renderer_build_cache(SRRenderer *renderer) {
    SRFrameBuffer base = renderer->frame;
    base.band_flags = NULL;
    if (renderer->layout.spectrum_fullscreen) base.data = renderer->base_rgba;

    SRFrameBuffer overlay = base;
    overlay.data = renderer->overlay_rgba;

    int w = base.width;
    int h = base.height;
    bool fullscreen = renderer->layout.spectrum_fullscreen;
    bool has_cover = renderer->cover_resized && renderer->cover_actual_width > 0;

    float cover_cx = has_cover
        ? (float)renderer->cover_actual_x + 0.5f * (float)renderer->cover_actual_width
        : (float)w * 0.5f;
    float cover_cy = has_cover
        ? (float)renderer->cover_actual_y + 0.5f * (float)renderer->cover_actual_height
        : (float)h * 0.30f;

    /* Backdrop always renders into base_rgba */
    render_ambient_backdrop(renderer, &base, cover_cx, cover_cy);

    /* Choose target buffer for hero elements */
    SRFrameBuffer *hero = fullscreen ? &overlay : &base;
    if (fullscreen) {
        memset(overlay.data, 0, (size_t)overlay.height * (size_t)overlay.stride);
    }

    int margin_x = (int)((float)w * 0.075f);
    int meta_x = 0;
    int meta_w = 0;
    int hero_center_y = 0;

    /* Rebuild spectrum gradient LUT early so right edge matches spectrum exactly */
    if (!fullscreen && renderer->cached_num_bars > 0) {
        rebuild_spectrum_luts(renderer, renderer->cached_num_bars);
    }

    /* Lyrics sit in the spectrogram header slot between CENTROID and metronome */
    bool want_lyrics = (!fullscreen && renderer->lyrics.line_count > 0 && w >= 640 && h >= 360);
    renderer->lyrics_visible = false;

    if (has_cover) {
        /* Place cover on left, clamped nicely to margin_x */
        draw_cover_with_shadow(hero,
                               renderer->cover_actual_x, renderer->cover_actual_y,
                               renderer->cover_resized,
                               renderer->cover_actual_width, renderer->cover_actual_height,
                               fullscreen);

        meta_x = renderer->cover_actual_x + renderer->cover_actual_width + (int)((float)w * 0.038f);
        meta_w = (w - margin_x) - meta_x;
        hero_center_y = renderer->cover_actual_y + renderer->cover_actual_height / 2;
        if (meta_w < 120) meta_w = 120;
    } else {
        meta_w = (int)((float)w * 0.68f);
        meta_x = (w - meta_w) / 2;
        hero_center_y = (int)((float)h * 0.31f);
    }

    bool left_align_meta = has_cover;

    /* Prepare wrapped title bitmaps (1-2 lines) */
    SRFonts *font = renderer->fonts;
    float title_px = renderer->layout.title_font_size;
    float artist_px = renderer->layout.artist_font_size;
    float album_px = renderer->layout.artist_font_size * 0.78f;
    char title_l1[256] = {0};
    char title_l2[256] = {0};
    int num_title_lines = 0;

    if (renderer->track_title[0]) {
        if (measure_text_width(font, title_px, renderer->track_title) > (float)meta_w) {
            title_px *= 0.86f;
        }
        num_title_lines = wrap_title_two_lines(font, title_px, renderer->track_title,
                                               (float)meta_w,
                                               title_l1, sizeof(title_l1),
                                               title_l2, sizeof(title_l2));
    }

    int tl1_w = 0, tl1_h = 0, tl2_w = 0, tl2_h = 0;
    uint8_t *tl1_bmp = (num_title_lines >= 1) ? render_text(font, title_px, title_l1, &tl1_w, &tl1_h, NULL, NULL) : NULL;
    uint8_t *tl2_bmp = (num_title_lines >= 2) ? render_text(font, title_px, title_l2, &tl2_w, &tl2_h, NULL, NULL) : NULL;

    /* Prepare artist (1 line, truncated) */
    char artist_line[256] = {0};
    int art_w = 0, art_h = 0;
    uint8_t *art_bmp = NULL;
    if (renderer->track_artist[0]) {
        truncate_line_with_ellipsis(font, artist_px,
                                    renderer->track_artist, artist_line, sizeof(artist_line),
                                    (float)meta_w);
        art_bmp = render_text(font, artist_px,
                                 artist_line, &art_w, &art_h, NULL, NULL);
    }

    /* Prepare optional album (only if non-empty and different from title) */
    char album_line[256] = {0};
    int alb_w = 0, alb_h = 0;
    uint8_t *alb_bmp = NULL;
    if (renderer->track_album[0] && strcmp(renderer->track_album, renderer->track_title) != 0) {
        truncate_line_with_ellipsis(font, album_px,
                                    renderer->track_album, album_line, sizeof(album_line),
                                    (float)meta_w);
        alb_bmp = render_text(font, album_px,
                                 album_line, &alb_w, &alb_h, NULL, NULL);
    }

    /* Vertical stack sizing */
    int gap_title_lines = (int)((float)h * 0.004f);
    int gap_artist = (int)((float)h * 0.010f);
    int gap_album = (int)((float)h * 0.006f);
    int gap_prog = (int)((float)h * 0.030f);

    bool show_prog = renderer->layout.progress_bar_enabled && renderer->current_duration_ms > 0;
    int prog_h = renderer->layout.progress_bar_height;
    if (prog_h < 3) prog_h = 3;
    int prog_w_cap = left_align_meta ? (int)((float)w * 0.44f) : (int)((float)w * 0.48f);
    int prog_w = meta_w < prog_w_cap ? meta_w : prog_w_cap;
    int time_row_h = (int)ceilf((float)renderer->time_ascent + 6.0f);

    int stack_h = 0;
    if (tl1_bmp) stack_h += tl1_h;
    if (tl2_bmp) stack_h += gap_title_lines + tl2_h;
    if (art_bmp) stack_h += (stack_h > 0 ? gap_artist : 0) + art_h;
    if (alb_bmp) stack_h += (stack_h > 0 ? gap_album : 0) + alb_h;
    if (show_prog) stack_h += (stack_h > 0 ? gap_prog : 0) + prog_h + 10 + time_row_h;

    int cur_y = hero_center_y - stack_h / 2;

    uint32_t artist_color = (renderer->colors.text & 0x00FFFFFFu) | 0xBA000000u; /* ~73% */
    uint32_t album_color  = (renderer->colors.text & 0x00FFFFFFu) | 0x8C000000u; /* ~55% */

    if (tl1_bmp) {
        int tx = left_align_meta ? (meta_x - 4) : (meta_x + (meta_w - tl1_w) / 2);
        draw_text_crisp(hero, tx, cur_y, tl1_bmp, tl1_w, tl1_h,
                        renderer->colors.text, fullscreen);
        cur_y += tl1_h;
    }
    if (tl2_bmp) {
        cur_y += gap_title_lines;
        int tx = left_align_meta ? (meta_x - 4) : (meta_x + (meta_w - tl2_w) / 2);
        draw_text_crisp(hero, tx, cur_y, tl2_bmp, tl2_w, tl2_h,
                        renderer->colors.text, fullscreen);
        cur_y += tl2_h;
    }
    if (art_bmp) {
        if (tl1_bmp || tl2_bmp) cur_y += gap_artist;
        int ax = left_align_meta ? (meta_x - 4) : (meta_x + (meta_w - art_w) / 2);
        draw_text_crisp(hero, ax, cur_y, art_bmp, art_w, art_h,
                        artist_color, fullscreen);
        cur_y += art_h;
    }
    if (alb_bmp) {
        if (tl1_bmp || tl2_bmp || art_bmp) cur_y += gap_album;
        int bx = left_align_meta ? (meta_x - 4) : (meta_x + (meta_w - alb_w) / 2);
        draw_text_crisp(hero, bx, cur_y, alb_bmp, alb_w, alb_h,
                        album_color, fullscreen);
        cur_y += alb_h;
    }

    bool had_meta = (tl1_bmp != NULL || tl2_bmp != NULL || art_bmp != NULL || alb_bmp != NULL);

    free(tl1_bmp);
    free(tl2_bmp);
    free(art_bmp);
    free(alb_bmp);

    /* Progress bar rail + total duration (always baked into base_rgba so live bar sits cleanly) */
    renderer->prog_visible = show_prog;
    renderer->cached_duration_ms = renderer->current_duration_ms;
    if (show_prog) {
        if (had_meta) cur_y += gap_prog;
        renderer->prog_x = left_align_meta ? meta_x : (meta_x + (meta_w - prog_w) / 2);
        renderer->prog_y = cur_y;
        renderer->prog_w = prog_w;
        renderer->prog_h = prog_h;
        renderer->time_y = cur_y + prog_h + 10;

        /* Sharp rectangular track rail at rgba(255, 255, 255, 0.15) */
        fill_rect_blend(&base, renderer->prog_x, renderer->prog_y,
                        renderer->prog_w, renderer->prog_h, 0x26FFFFFFu, false);

        /* Right-aligned total duration */
        char dur_str[32];
        format_time_str(renderer->current_duration_ms, dur_str, sizeof(dur_str));
        int dur_w = measure_time_str(renderer, dur_str);
        draw_time_str(&base, renderer, renderer->prog_x + renderer->prog_w - dur_w,
                      renderer->time_y, dur_str, renderer->colors.text, 0.52f);
    }

    /* Rebuild spectrum gradient LUT (fullscreen mode only; non-fullscreen rebuilt earlier) */
    if (fullscreen && renderer->cached_num_bars > 0) {
        rebuild_spectrum_luts(renderer, renderer->cached_num_bars);
    }

    /* Crisp hairline baseline aligned directly under spectrum bars */
    if (!fullscreen) {
        int spec_y = renderer->layout.spectrum_y;
        int spec_h = renderer->layout.spectrum_height;
        int baseline_y = spec_y + spec_h;
        int bl_x = renderer->spec_total_w > 0 ? renderer->spec_origin_x : renderer->layout.spectrum_x;
        int bl_w = renderer->spec_total_w > 0 ? renderer->spec_total_w : renderer->layout.spectrum_width;

        /* Mastering-scope vertical octave gridlines & frequency axis ticks */
        static const float grid_freqs[9] = {
            63.0f, 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 4000.0f, 8000.0f, 15000.0f
        };
        static const char *const grid_labels[9] = {
            "63", "125", "250", "500", "1k", "2k", "4k", "8k", "15k"
        };
        float log_span = logf(15500.0f / 32.0f);
        for (int g = 0; g < 9; g++) {
            float t = clampf(logf(grid_freqs[g] / 32.0f) / log_span, 0.0f, 1.0f);
            int gx = bl_x + (int)(t * (float)(bl_w - 1) + 0.5f);
            if (g >= 1 && g <= 6) {
                fill_rect_blend(&base, gx, spec_y, 1, spec_h, 0x0AFFFFFFu, false);
            }
            fill_rect_blend(&base, gx, baseline_y + 1, 1, 4, 0x38FFFFFFu, false);
            int lw = measure_hud_str(renderer, grid_labels[g]);
            int lx = clampi(gx - lw / 2, bl_x, bl_x + bl_w - lw);
            draw_hud_str(&base, renderer, lx, baseline_y + 7,
                         grid_labels[g], renderer->colors.text, 0.42f);
        }

        draw_baseline_hairline(&base, bl_x, baseline_y, bl_w);

        /* Spectrogram header geometry & static labels / 12-semitone chromagram slots */
        int hdr_offset = (int)((float)h * 0.032f);
        if (hdr_offset < 28) hdr_offset = 28;
        int hdr_y = spec_y - hdr_offset;
        renderer->spec_hdr_visible = (hdr_y >= 10) && (bl_w >= 480);
        if (renderer->spec_hdr_visible) {
            renderer->spec_hdr_y = hdr_y;
            int cb_w = clampi(bl_w / 145, 7, 11);
            int cb_gap = 3;
            int cb_h = renderer->hud_ascent + 2;
            if (cb_h < 14) cb_h = 14;
            int total_cw = 12 * cb_w + 11 * cb_gap;
            renderer->chroma_bar_w = cb_w;
            renderer->chroma_bar_gap = cb_gap;
            renderer->chroma_bar_h = cb_h;
            renderer->chroma_x = bl_x + bl_w - total_cw;
            renderer->chroma_y = hdr_y;

            for (int pc = 0; pc < 12; pc++) {
                int cx = renderer->chroma_x + pc * (cb_w + cb_gap);
                fill_rect_blend(&base, cx, renderer->chroma_y, cb_w, cb_h, 0x12FFFFFFu, false);
            }

            /* Fixed non-jittering header columns */
            static const char *const col_labels[4] = { "KEY ", "CHORD ", "PEAK ", "CENTROID " };
            int lbl_w[4];
            for (int c = 0; c < 4; c++) lbl_w[c] = measure_hud_str(renderer, col_labels[c]);
            int key_val_max_w = measure_hud_str(renderer, "F# MIN");
            int chord_val_max_w = measure_hud_str(renderer, "Ab MIN");
            int peak_note_max_w = measure_hud_str(renderer, "C#8 ");
            int freq_max_w = measure_hud_str(renderer, "15.5kHz");
            int col_gap = clampi((int)((float)bl_w * 0.022f), 18, 36);
            int pip_w = 8;

            int cx = bl_x;
            int col_total_w[4] = {
                pip_w + lbl_w[0] + key_val_max_w,
                lbl_w[1] + chord_val_max_w,
                lbl_w[2] + peak_note_max_w + freq_max_w,
                lbl_w[3] + freq_max_w
            };

            int div_y = hdr_y + renderer->hud_ascent / 2 - 5;
            int vis_cols = 0;
            for (int c = 0; c < 4; c++) {
                if (c == 3 && cx + col_total_w[c] + 24 > renderer->chroma_x) break;
                if (cx + col_total_w[c] + 12 > renderer->chroma_x) break;

                renderer->spec_hdr_col_x[c] = cx;
                if (c == 0) {
                    fill_rect_blend(&base, cx, div_y, 2, 10, renderer->colors.spectrum_peak, false);
                    draw_hud_str(&base, renderer, cx + pip_w, hdr_y,
                                 col_labels[c], renderer->colors.text, 0.66f);
                    renderer->spec_hdr_val_x[c] = cx + pip_w + lbl_w[c];
                } else {
                    int div_x = cx - col_gap / 2;
                    fill_rect_blend(&base, div_x, div_y, 1, 10, 0x29FFFFFFu, false);
                    draw_hud_str(&base, renderer, cx, hdr_y,
                                 col_labels[c], renderer->colors.text, 0.66f);
                    renderer->spec_hdr_val_x[c] = cx + lbl_w[c];
                    if (c == 2) {
                        renderer->spec_hdr_peak_hz_x = renderer->spec_hdr_val_x[c] + peak_note_max_w;
                    }
                }
                cx += col_total_w[c] + col_gap;
                vis_cols++;
            }
            renderer->spec_hdr_cols_visible = vis_cols;
            int centroid_end_x = (vis_cols > 0) ? (cx - col_gap) : bl_x;
            int sep_gap = clampi(bl_w / 55, 22, 56);

            /* Position minimal bouncing beat bars right beside the 12-semitone chromagram */
            renderer->tempo_visible = renderer->tempo_map.valid && renderer->tempo_map.count > 0;
            if (renderer->tempo_visible) {
                renderer->tempo_anchor_right_x = renderer->chroma_x - sep_gap;
                renderer->tempo_baseline_y = renderer->chroma_y + renderer->chroma_bar_h;
                renderer->tempo_max_h = clampi((int)((float)renderer->chroma_bar_h * 1.75f + 0.5f), 24, 72);
                renderer->tempo_min_x = cx;
                if (renderer->tempo_anchor_right_x > renderer->tempo_min_x + 36) {
                    fill_rect_blend(&base, renderer->chroma_x - sep_gap / 2, div_y, 1, 10,
                                    0x29FFFFFFu, false);
                } else {
                    renderer->tempo_visible = false;
                }
            }

            /* Place centered lyrics between CENTROID and the bouncing metronome bars */
            int tempo_reserved_w = 0;
            if (renderer->tempo_visible && renderer->tempo_map.valid && renderer->tempo_map.count > 0) {
                int max_n = 0;
                for (int s = 0; s < renderer->tempo_map.count; s++) {
                    int sn = renderer->tempo_map.segments[s].info.beats_per_bar;
                    if (sn <= 0) sn = renderer->tempo_map.segments[s].info.time_sig_num;
                    if (sn > max_n) max_n = sn;
                }
                max_n = clampi(max_n > 0 ? max_n : 4, 2, SR_TEMPO_MAX_BEATS_PER_BAR);
                int t_bw = (max_n >= 9)
                    ? clampi(renderer->chroma_bar_w, 6, 18)
                    : clampi(renderer->chroma_bar_w + 2, 8, 26);
                int t_gap = (max_n >= 9)
                    ? clampi(renderer->chroma_bar_gap, 2, 6)
                    : clampi(renderer->chroma_bar_gap + 1, 3, 10);
                tempo_reserved_w = max_n * t_bw + (max_n - 1) * t_gap;
            }

            if (want_lyrics && renderer->spec_hdr_visible) {
                int right_elem_x = renderer->tempo_visible
                    ? (renderer->tempo_anchor_right_x - tempo_reserved_w)
                    : renderer->chroma_x;
                int safe_pad_l = clampi(col_gap / 2, 12, 20);
                int safe_pad_r = clampi(sep_gap / 2, 12, 20);
                int bound_x0 = centroid_end_x + safe_pad_l;
                int bound_x1 = right_elem_x - safe_pad_r;
                int bound_w = bound_x1 - bound_x0;
                int stretch_pad = clampi(bound_w / 18, 12, 32);
                int l_x = bound_x0 + stretch_pad;
                int l_w = bound_w - 2 * stretch_pad;

                int hdr_baseline_y = hdr_y + renderer->hud_ascent;
                int hero_bottom = has_cover
                    ? (renderer->cover_actual_y + renderer->cover_actual_height + 8)
                    : (show_prog ? (renderer->time_y + time_row_h + 12) : (cur_y + 12));
                int max_band_h = (int)((float)h * 0.085f);
                int avail_h = hdr_baseline_y - hero_bottom;
                if (avail_h > max_band_h) avail_h = max_band_h;
                if (avail_h < 28) avail_h = 28;

                if (l_w >= 140) {
                    renderer->lyrics_visible = true;
                    renderer->lyrics_divider_x = 0;
                    renderer->lyrics_folio_x = bound_x0;
                    renderer->lyrics_folio_w = bound_w;
                    renderer->lyrics_folio_top = hdr_baseline_y - avail_h;
                    renderer->lyrics_folio_bottom = hdr_baseline_y;
                    renderer->lyrics_stage_y = hdr_baseline_y - avail_h;
                    renderer->lyrics_stage_h = avail_h;
                    renderer->lyrics_baseline_y = hdr_baseline_y;
                    renderer->lyrics_text_x = l_x;
                    renderer->lyrics_text_w = l_w;

                    if (renderer->lyrics_cached_text_w != renderer->lyrics_text_w ||
                        renderer->lyrics_vis_count != renderer->lyrics.line_count) {
                        reset_lyrics_layout_cache(renderer);
                    }
                }
            }
        } else {
            renderer->tempo_visible = false;
        }

        /* Unified hard-edged element telemetry strip below frequency axis (KICK, BASS, SNARE, HATS + H/P) */
        int hud_gap_top = (int)((float)h * 0.020f);
        if (hud_gap_top < 18) hud_gap_top = 18;
        int hud_y = baseline_y + renderer->hud_ascent + hud_gap_top;
        renderer->hud_visible = (hud_y + renderer->hud_ascent + 8 <= h) && (bl_w >= 480);
        renderer->hud_show_freq = false;

        if (renderer->hud_visible) {
            static const char *const labels[4] = { "KICK", "BASS", "SNARE", "HATS" };
            static const char *const freq_samples[4] = { "145Hz", "C#4", "5.5kHz", "15.0kHz" };
            int meter_h = 4;
            int meter_y = hud_y + renderer->hud_ascent / 2 - 1;

            int hp_text_max_w = measure_hud_str(renderer, "H 100% / P 100%");
            int hp_bar_w = clampi((int)((float)bl_w * 0.06f), 56, 104);
            int hp_text_x = bl_x + bl_w - hp_text_max_w;
            int hp_bar_x = hp_text_x - 10 - hp_bar_w;
            int hp_section_w = (bl_x + bl_w) - hp_bar_x;

            int section_gap = clampi((int)((float)bl_w * 0.025f), 16, 40);
            int elem_area_w = bl_w - hp_section_w - section_gap;
            int slot_w = elem_area_w / 4;
            int db_max_w = measure_hud_str(renderer, "+5.5dB");

            int lbl_w[4];
            int freq_w[4];
            int max_fixed_with_freq = 0;
            int max_fixed_no_freq = 0;
            for (int s = 0; s < 4; s++) {
                lbl_w[s] = measure_hud_str(renderer, labels[s]);
                freq_w[s] = measure_hud_str(renderer, freq_samples[s]);
                int fw_with = 8 + lbl_w[s] + 8 + freq_w[s] + 8 + 10 + db_max_w + 16;
                int fw_no   = 8 + lbl_w[s] + 8 + 10 + db_max_w + 16;
                if (fw_with > max_fixed_with_freq) max_fixed_with_freq = fw_with;
                if (fw_no > max_fixed_no_freq) max_fixed_no_freq = fw_no;
            }

            int avail_with_freq = slot_w - max_fixed_with_freq;
            int meter_w;
            if (avail_with_freq >= 34) {
                renderer->hud_show_freq = true;
                meter_w = clampi(avail_with_freq, 34, 112);
            } else {
                renderer->hud_show_freq = false;
                meter_w = clampi(slot_w - max_fixed_no_freq, 34, 124);
            }

            int tick_y = meter_y - 3;

            renderer->hud_y = hud_y;
            renderer->hud_meter_y = meter_y;
            renderer->hud_meter_w = meter_w;
            renderer->hud_meter_h = meter_h;
            renderer->hud_hp_bar_x = hp_bar_x;
            renderer->hud_hp_bar_w = hp_bar_w;
            renderer->hud_hp_text_x = hp_text_x;

            static const int slot_elem[4] = { 0, 1, 3, 4 };
            for (int s = 0; s < 4; s++) {
                int sx = bl_x + s * slot_w;
                renderer->hud_tick_x[s] = sx;
                uint32_t idle_tick_c = (renderer->elem_colors[slot_elem[s]] & 0x00FFFFFFu) | 0x66000000u;
                fill_rect_blend(&base, sx, tick_y, 2, 10, idle_tick_c, false);

                draw_hud_str(&base, renderer, sx + 8, hud_y,
                             labels[s], renderer->colors.text, 0.68f);

                int mx;
                if (renderer->hud_show_freq) {
                    renderer->hud_freq_x[s] = sx + 8 + lbl_w[s] + 8;
                    mx = renderer->hud_freq_x[s] + freq_w[s] + 8;
                } else {
                    renderer->hud_freq_x[s] = 0;
                    mx = sx + 8 + lbl_w[s] + 8;
                }
                renderer->hud_meter_x[s] = mx;
                fill_rect_blend(&base, mx, meter_y, meter_w, meter_h, 0x1FFFFFFFu, false);

                renderer->hud_db_x[s] = mx + meter_w + 10;
            }

            /* Static H/P track background */
            fill_rect_blend(&base, hp_bar_x, meter_y, hp_bar_w, meter_h, 0x1FFFFFFFu, false);
        }

        renderer->overlay_x = 0;
        renderer->overlay_y = 0;
        renderer->overlay_w = 0;
        renderer->overlay_h = 0;
    } else {
        renderer->hud_visible = false;
        renderer->hud_show_freq = false;
        renderer->spec_hdr_visible = false;
        renderer->tempo_visible = false;
        renderer->lyrics_visible = false;
        renderer->overlay_x = 0;
        renderer->overlay_y = 0;
        renderer->overlay_w = w;
        renderer->overlay_h = h;
    }

    if (renderer->frame.band_flags) {
        size_t count = ((size_t)h + SR_FRAME_BAND_HEIGHT - 1) / SR_FRAME_BAND_HEIGHT;
        memset(renderer->frame.band_flags, 0, count);
    }
    renderer->cache_valid = true;
    renderer->cache_generation++;
}

/* ===== Public API ===== */

SRRenderer *sr_renderer_create(int width, int height,
                               const SRLayout *layout,
                               const SRColors *colors,
                               const char *font_path,
                               const char *fallback_font_path,
                               bool enable_dynamic_colors) {
    SRRenderer *renderer = calloc(1, sizeof(SRRenderer));
    if (!renderer) {
        sr_set_error("Failed to allocate renderer");
        return NULL;
    }

    init_text_luts();

    /* Initialize frame buffer (RGBA) */
    renderer->frame.width = width;
    renderer->frame.height = height;
    renderer->frame.channels = 4;
    renderer->frame.stride = width * 4;
    renderer->frame.data = calloc((size_t)width * (size_t)height * 4, 1);

    if (!renderer->frame.data) {
        sr_set_error("Failed to allocate frame buffer");
        free(renderer);
        return NULL;
    }

    renderer->base_rgba = malloc((size_t)width * (size_t)height * 4);
    if (layout->spectrum_fullscreen) {
        renderer->overlay_rgba = malloc((size_t)width * (size_t)height * 4);
    } else {
        /* Back up rows on first write so static rows never touch this buffer. */
        size_t count = ((size_t)height + SR_FRAME_BAND_HEIGHT - 1) / SR_FRAME_BAND_HEIGHT;
        renderer->frame.band_flags = calloc(count, 1);
        renderer->frame.saved_rows = renderer->base_rgba;
    }
    if (!renderer->base_rgba || (layout->spectrum_fullscreen
        ? !renderer->overlay_rgba : !renderer->frame.band_flags)) {
        sr_set_error("Failed to allocate render caches");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    /* Copy configuration */
    renderer->layout = *layout;
    renderer->colors = *colors;
    sr_color_select_element_colors(renderer->colors.background,
                                   renderer->colors.spectrum,
                                   renderer->elem_colors,
                                   &renderer->muted_bar_color);
    renderer->dynamic_colors_enabled = enable_dynamic_colors;
    renderer->default_colors = *colors;
    renderer->video_fps = 30;
    renderer->cache_valid = false;

    renderer->fonts = sr_fonts_create(font_path, fallback_font_path);
    if (!renderer->fonts) {
        sr_renderer_destroy(renderer);
        return NULL;
    }
    build_time_atlas(renderer, fmaxf(16.0f, height * 0.021f));
    build_hud_atlas(renderer, fmaxf(15.0f, height * 0.0185f));

    renderer->tempo_last_seg_idx = -1;
    renderer->tempo_last_active = -1;
    renderer->tempo_last_n = 0;
    renderer->tempo_last_pos_sec = -1.0;
    memset(renderer->tempo_bar_peak, 0, sizeof(renderer->tempo_bar_peak));

    SR_LOG_DEBUG("Created renderer: %dx%d", width, height);

    return renderer;
}

void sr_renderer_destroy(SRRenderer *renderer) {
    if (!renderer) return;

    free(renderer->frame.data);
    free(renderer->frame.band_flags);
    free(renderer->base_rgba);
    free(renderer->overlay_rgba);
    sr_fonts_destroy(renderer->fonts);
    free(renderer->cover_resized);
    free(renderer->ambient_small);

    for (int i = 0; i < 11; i++) {
        free(renderer->time_glyphs[i]);
    }
    for (int i = 0; i < SR_HUD_GLYPH_COUNT; i++) {
        free(renderer->hud_glyphs[i]);
    }

    free(renderer->bar_grad_lut);
    free(renderer->bar_row_shade);
    free(renderer->bar_percussive_copy);
    sr_tempo_map_free(&renderer->tempo_map);
    free_lyrics_vis(renderer);
    sr_lyrics_free(&renderer->lyrics);

    free(renderer);
}

void sr_renderer_set_lyrics(SRRenderer *renderer, const SRLyrics *lyrics) {
    if (!renderer) return;
    free_lyrics_vis(renderer);
    sr_lyrics_free(&renderer->lyrics);
    renderer->lyrics_time_ms = 0.0;
    renderer->lyrics_last_time_ms = -1.0;
    if (lyrics && lyrics->line_count > 0) {
        sr_lyrics_copy(&renderer->lyrics, lyrics);
    }
    renderer->cache_valid = false;
}

void sr_renderer_set_lyrics_time(SRRenderer *renderer, double position_ms) {
    if (!renderer) return;
    renderer->lyrics_time_ms = (position_ms > 0.0) ? position_ms : 0.0;
}

void sr_renderer_set_fps(SRRenderer *renderer, int fps) {
    if (!renderer || fps <= 0) return;
    renderer->video_fps = fps;
}

void sr_renderer_set_track(SRRenderer *renderer, const SRTrackInfo *info) {
    if (!renderer || !info) return;

    /* Free old track visuals */
    free(renderer->cover_resized);
    renderer->cover_resized = NULL;
    free(renderer->ambient_small);
    renderer->ambient_small = NULL;
    renderer->ambient_w = 0;
    renderer->ambient_h = 0;

    /* Reset cover dimensions */
    renderer->cover_actual_width = 0;
    renderer->cover_actual_height = 0;
    renderer->cover_actual_x = 0;
    renderer->cover_actual_y = 0;

    /* Save track metadata for width-aware wrapping */
    sr_strlcpy(renderer->track_title, info->title, sizeof(renderer->track_title));
    sr_strlcpy(renderer->track_artist, info->artist, sizeof(renderer->track_artist));
    sr_strlcpy(renderer->track_album, info->album, sizeof(renderer->track_album));
    renderer->current_duration_ms = info->duration_ms;

    /* Reset tempo map & lyrics state until loaded for this track */
    sr_tempo_map_free(&renderer->tempo_map);
    renderer->tempo_position_sec = 0.0;
    free_lyrics_vis(renderer);
    sr_lyrics_free(&renderer->lyrics);
    renderer->lyrics_time_ms = 0.0;
    renderer->lyrics_last_time_ms = -1.0;

    /* Resize cover art with aspect ratio preservation (gamma-correct sRGB) */
    renderer->cover_size = renderer->layout.cover_size;
    int margin_x = (int)((float)renderer->frame.width * 0.075f);

    if (info->cover_data && info->cover_width > 0 && info->cover_height > 0) {
        int max_w = renderer->layout.cover_max_width;
        int max_h = renderer->layout.cover_max_height;
        float aspect = (float)info->cover_width / (float)info->cover_height;
        int target_w, target_h;

        if (aspect >= 1.0f) {
            target_w = max_w;
            target_h = (int)((float)max_w / aspect + 0.5f);
            if (target_h > max_h) {
                target_h = max_h;
                target_w = (int)((float)max_h * aspect + 0.5f);
            }
        } else {
            target_h = max_h;
            target_w = (int)((float)max_h * aspect + 0.5f);
            if (target_w > max_w) {
                target_w = max_w;
                target_h = (int)((float)max_w / aspect + 0.5f);
            }
        }

        if (target_w < 100) target_w = 100;
        if (target_h < 100) target_h = 100;

        renderer->cover_actual_width = target_w;
        renderer->cover_actual_height = target_h;
        renderer->cover_actual_x = renderer->layout.cover_x - target_w / 2;
        if (renderer->cover_actual_x < margin_x) {
            renderer->cover_actual_x = margin_x;
        }
        renderer->cover_actual_y = renderer->layout.cover_y - target_h / 2;
        if (renderer->cover_actual_y < margin_x / 3) {
            renderer->cover_actual_y = margin_x / 3;
        }

        renderer->cover_resized = malloc((size_t)target_w * (size_t)target_h * 4);
        if (renderer->cover_resized) {
            stbir_resize_uint8_srgb(
                info->cover_data, info->cover_width, info->cover_height, 0,
                renderer->cover_resized, target_w, target_h, 0,
                STBIR_RGBA
            );
        }

        /* Create center-cropped aspect-fill 160x90 thumbnail for ambient backdrop */
        renderer->ambient_small = malloc((size_t)AMBIENT_W * (size_t)AMBIENT_H * 4);
        if (renderer->ambient_small) {
            float target_aspect = (float)AMBIENT_W / (float)AMBIENT_H;
            int crop_x = 0, crop_y = 0;
            int crop_w = info->cover_width;
            int crop_h = info->cover_height;
            if (aspect > target_aspect) {
                crop_w = (int)((float)info->cover_height * target_aspect + 0.5f);
                if (crop_w < 1) crop_w = 1;
                crop_x = (info->cover_width - crop_w) / 2;
            } else {
                crop_h = (int)((float)info->cover_width / target_aspect + 0.5f);
                if (crop_h < 1) crop_h = 1;
                crop_y = (info->cover_height - crop_h) / 2;
            }
            const uint8_t *crop_ptr = info->cover_data +
                ((size_t)crop_y * (size_t)info->cover_width + (size_t)crop_x) * 4;
            stbir_resize_uint8_srgb(
                crop_ptr, crop_w, crop_h, info->cover_width * 4,
                renderer->ambient_small, AMBIENT_W, AMBIENT_H, 0,
                STBIR_RGBA
            );
            renderer->ambient_w = AMBIENT_W;
            renderer->ambient_h = AMBIENT_H;
        }
    }

    /* Extract dynamic colors from cover art if enabled */
    if (renderer->dynamic_colors_enabled && renderer->cover_resized &&
        renderer->cover_actual_width >= 50 && renderer->cover_actual_height >= 50) {
        SRColorPalette palette = sr_color_extract_palette(
            renderer->cover_resized,
            renderer->cover_actual_width,
            renderer->cover_actual_height,
            5
        );

        if (palette.count > 0) {
            uint32_t bg, spectrum, peak, text;
            sr_color_select_full_theme(&palette, &bg, &spectrum, &peak, &text);

            renderer->colors.background = bg;
            renderer->colors.spectrum = spectrum;
            renderer->colors.spectrum_peak = peak;
            renderer->colors.text = text;

            SR_LOG_DEBUG("Applied dynamic colors: bg=0x%08x, spectrum=0x%08x, peak=0x%08x, text=0x%08x",
                         bg, spectrum, peak, text);
        } else {
            renderer->colors = renderer->default_colors;
        }
    } else {
        renderer->colors = renderer->default_colors;
    }

    sr_color_select_element_colors(renderer->colors.background,
                                   renderer->colors.spectrum,
                                   renderer->elem_colors,
                                   &renderer->muted_bar_color);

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

void sr_renderer_set_elements(SRRenderer *renderer,
                              const SRSpectrumElements *elements,
                              const float *bar_percussive,
                              int num_bars) {
    if (!renderer) return;
    if (elements) {
        renderer->elements = *elements;
        renderer->has_elements = true;
    } else {
        renderer->has_elements = false;
    }

    if (bar_percussive && num_bars > 0) {
        if (num_bars > renderer->bar_perc_cap) {
            float *buf = realloc(renderer->bar_percussive_copy, (size_t)num_bars * sizeof(float));
            if (buf) {
                renderer->bar_percussive_copy = buf;
                renderer->bar_perc_cap = num_bars;
            }
        }
        if (num_bars <= renderer->bar_perc_cap) {
            memcpy(renderer->bar_percussive_copy, bar_percussive, (size_t)num_bars * sizeof(float));
            renderer->bar_perc_count = num_bars;
        }
    } else {
        renderer->bar_perc_count = 0;
    }
}

void sr_renderer_set_tempo_map(SRRenderer *renderer, const SRTempoMap *map) {
    if (!renderer) return;
    sr_tempo_map_free(&renderer->tempo_map);
    if (map && map->valid && map->count > 0) {
        sr_tempo_map_copy(&renderer->tempo_map, map);
    }
    renderer->tempo_last_seg_idx = -1;
    renderer->tempo_last_active = -1;
    renderer->tempo_last_n = 0;
    renderer->tempo_last_pos_sec = -1.0;
    memset(renderer->tempo_bar_peak, 0, sizeof(renderer->tempo_bar_peak));
    renderer->cache_valid = false;
}

void sr_renderer_set_tempo_time(SRRenderer *renderer, double position_sec) {
    if (!renderer) return;
    renderer->tempo_position_sec = (position_sec > 0.0) ? position_sec : 0.0;
}

void sr_renderer_draw_frame(SRRenderer *renderer, const float *bars, int num_bars) {
    if (!renderer) return;

    SRFrameBuffer *fb = &renderer->frame;

    if (renderer->layout.progress_bar_enabled &&
        renderer->current_duration_ms > 0 &&
        (!renderer->prog_visible || renderer->cached_duration_ms != renderer->current_duration_ms)) {
        renderer->cache_valid = false;
    }

    bool bars_changed = bars && num_bars > 0 && num_bars != renderer->cached_num_bars;
    bool fullscreen = renderer->layout.spectrum_fullscreen;
    if (bars_changed && !fullscreen) {
        renderer->cached_num_bars = num_bars;
        renderer->cache_valid = false;
    }

    if (!renderer->cache_valid) {
        sr_renderer_build_cache(renderer);
    }

    if (bars_changed && (fullscreen || (renderer->layout.spectrum_height > 0 &&
        (!renderer->bar_grad_lut || !renderer->bar_row_shade)))) {
        rebuild_spectrum_luts(renderer, num_bars);
    }

    if (fb->band_flags) {
        for (int y = 0, band = 0; y < fb->height; y += SR_FRAME_BAND_HEIGHT, band++) {
            uint8_t flags = fb->band_flags[band];
            fb->band_flags[band] = flags & SR_BAND_SAVED;
            if (flags & SR_BAND_DRAWN) {
                size_t offset = (size_t)y * fb->stride;
                memcpy(fb->data + offset, fb->saved_rows + offset, band_bytes(fb, y));
                fb->band_flags[band] |= SR_BAND_RESTORED;
            }
        }
    } else {
        memcpy(fb->data, renderer->base_rgba, (size_t)fb->height * fb->stride);
    }

    /* Draw sharp hard-edged spectrum bars */
    if (bars && num_bars > 0 && renderer->bar_grad_lut && renderer->spec_bar_w > 0) {
        int spec_h = renderer->layout.spectrum_height;
        int baseline_y = renderer->spec_baseline_y;
        int origin_x = renderer->spec_origin_x;
        int bar_w = renderer->spec_bar_w;
        int gap = renderer->spec_bar_gap;

        int peak_r = color_r(renderer->colors.spectrum_peak);
        int peak_g = color_g(renderer->colors.spectrum_peak);
        int peak_b = color_b(renderer->colors.spectrum_peak);
        int peak_a = fullscreen ? 110 : 245;

        bool use_focal = (!fullscreen && renderer->has_elements && renderer->bar_row_shade != NULL);
        float focal_strength[5] = { 0 };
        float focal_inv_2sigma2[5] = { 0 };
        float focal_anchor[5] = { 0 };
        float elem_r[5] = { 0 }, elem_g[5] = { 0 }, elem_b[5] = { 0 };
        float base_r = 0.0f, base_g = 0.0f, base_b = 0.0f;

        if (use_focal) {
            static const float base_sigma[5] = { 3.4f, 4.4f, 6.2f, 4.4f, 4.8f };
            const SRSpectrumElements *el_f = &renderer->elements;
            float levels_f[5] = { el_f->kick, el_f->bass, el_f->chords, el_f->snare, el_f->hats };
            float boosts_f[5] = {
                el_f->kick_boost_db, el_f->bass_boost_db, el_f->chords_boost_db,
                el_f->snare_boost_db, el_f->hats_boost_db
            };
            float bar_scale = (float)num_bars / 64.0f;
            base_r = (float)color_r(renderer->muted_bar_color);
            base_g = (float)color_g(renderer->muted_bar_color);
            base_b = (float)color_b(renderer->muted_bar_color);

            for (int e = 0; e < 5; e++) {
                float boost_norm = clampf((boosts_f[e] - 0.25f) / 3.25f, 0.0f, 1.0f);
                float raw_s = 0.55f * clampf(levels_f[e], 0.0f, 1.0f) + 0.45f * boost_norm;
                float s_lin = clampf((raw_s - 0.08f) / 0.62f, 0.0f, 1.0f);
                float st = (s_lin > 0.0f) ? powf(s_lin, 0.80f) : 0.0f;
                float sigma = base_sigma[e] * bar_scale * (0.85f + 0.30f * st);
                if (sigma < 0.5f) sigma = 0.5f;
                focal_strength[e] = st;
                focal_inv_2sigma2[e] = 0.5f / (sigma * sigma);
                focal_anchor[e] = el_f->elem_bar[e];
                elem_r[e] = (float)color_r(renderer->elem_colors[e]);
                elem_g[e] = (float)color_g(renderer->elem_colors[e]);
                elem_b[e] = (float)color_b(renderer->elem_colors[e]);
            }
        }

        for (int i = 0; i < num_bars; i++) {
            float val = clampf(bars[i], 0.0f, 1.0f);
            int bx = origin_x + i * (bar_w + gap);
            if (bx >= fb->width || bx + bar_w <= 0) continue;

            int px0 = bx < 0 ? 0 : bx;
            int px1 = bx + bar_w > fb->width ? fb->width : bx + bar_w;

            bool is_resting = (val < 0.01f);
            int bar_h = is_resting ? 2 : (int)(val * (float)spec_h + 0.5f);
            if (bar_h < 2) bar_h = 2;
            if (bar_h > spec_h) bar_h = spec_h;

            int top_y = baseline_y - bar_h;
            int top_edge_rows = (!is_resting) ? (bar_h < 2 ? bar_h : 2) : 0;

            int bar_r = 0, bar_g = 0, bar_b = 0;
            float focus = 0.0f;
            int focus_q8 = 0;
            int bar_alpha_q8 = 256;

            if (use_focal) {
                float one_minus = 1.0f;
                float w_sum = 0.0f;
                float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f;
                for (int e = 0; e < 5; e++) {
                    if (focal_strength[e] <= 0.0f) continue;
                    float d = (float)i - focal_anchor[e];
                    float w = focal_strength[e] * expf(-d * d * focal_inv_2sigma2[e]);
                    one_minus *= (1.0f - w);
                    float w2 = w * w;
                    w_sum += w2;
                    sum_r += w2 * elem_r[e];
                    sum_g += w2 * elem_g[e];
                    sum_b += w2 * elem_b[e];
                }
                focus = clampf(1.0f - one_minus, 0.0f, 1.0f);
                float fr = (w_sum > 1e-6f) ? (sum_r / w_sum) : base_r;
                float fg = (w_sum > 1e-6f) ? (sum_g / w_sum) : base_g;
                float fb_c = (w_sum > 1e-6f) ? (sum_b / w_sum) : base_b;
                bar_r = clampi((int)(base_r + (fr - base_r) * focus + 0.5f), 0, 255);
                bar_g = clampi((int)(base_g + (fg - base_g) * focus + 0.5f), 0, 255);
                bar_b = clampi((int)(base_b + (fb_c - base_b) * focus + 0.5f), 0, 255);
                focus_q8 = (int)(focus * 256.0f + 0.5f);
                bar_alpha_q8 = (int)((0.66f + 0.34f * focus) * 256.0f + 0.5f);
            }

            /* Crisp 2px precision top edge inside active bar (flashes brighter on percussive hits) */
            if (top_edge_rows > 0) {
                int tr = peak_r;
                int tg = peak_g;
                int tb = peak_b;
                int ta = peak_a;
                if (use_focal) {
                    float top_lift = 0.18f + 0.36f * focus;
                    tr = clampi((int)((float)bar_r + (255.0f - (float)bar_r) * top_lift + 0.5f), 0, 255);
                    tg = clampi((int)((float)bar_g + (255.0f - (float)bar_g) * top_lift + 0.5f), 0, 255);
                    tb = clampi((int)((float)bar_b + (255.0f - (float)bar_b) * top_lift + 0.5f), 0, 255);
                    ta = clampi((int)(165.0f + 90.0f * focus + 0.5f), 0, 255);
                }
                if (renderer->bar_perc_count == num_bars) {
                    float perc = clampf(renderer->bar_percussive_copy[i], 0.0f, 1.0f);
                    if (perc > 0.50f) {
                        float k = (perc - 0.50f) / 0.50f;
                        tr = (int)((float)tr + (255.0f - (float)tr) * (0.65f * k) + 0.5f);
                        tg = (int)((float)tg + (255.0f - (float)tg) * (0.65f * k) + 0.5f);
                        tb = (int)((float)tb + (255.0f - (float)tb) * (0.65f * k) + 0.5f);
                        if (!fullscreen) ta = 255;
                    }
                }
                int t_inv = 255 - ta;
                int t_sr = tr * ta + 127;
                int t_sg = tg * ta + 127;
                int t_sb = tb * ta + 127;
                for (int ry = 0; ry < top_edge_rows; ry++) {
                    int py = top_y + ry;
                    if (py < 0 || py >= fb->height) continue;
                    uint8_t *drow = writable_row(fb, py) + (size_t)px0 * 4;
                    for (int px = px0; px < px1; px++) {
                        drow[0] = (uint8_t)((t_sr + drow[0] * t_inv) / 255);
                        drow[1] = (uint8_t)((t_sg + drow[1] * t_inv) / 255);
                        drow[2] = (uint8_t)((t_sb + drow[2] * t_inv) / 255);
                        drow += 4;
                    }
                }
            }

            /* Bar body rows (constant color & alpha per row) */
            for (int ry = top_edge_rows; ry < bar_h; ry++) {
                int py = top_y + ry;
                if (py < 0 || py >= fb->height) continue;
                int lut_idx = clampi(bar_h - 1 - ry, 0, spec_h - 1);
                int a, cr, cg, cb;
                if (use_focal) {
                    SRBarRowShade sh = renderer->bar_row_shade[lut_idx];
                    int lift_q8 = ((int)sh.lift * focus_q8) >> 8;
                    cr = (bar_r * (int)sh.mul) >> 8;
                    cg = (bar_g * (int)sh.mul) >> 8;
                    cb = (bar_b * (int)sh.mul) >> 8;
                    cr += ((255 - cr) * lift_q8) >> 8;
                    cg += ((255 - cg) * lift_q8) >> 8;
                    cb += ((255 - cb) * lift_q8) >> 8;
                    a = ((int)sh.alpha * bar_alpha_q8) >> 8;
                    if (is_resting) a = (a * 25) / 100;
                } else {
                    uint32_t c = renderer->bar_grad_lut[lut_idx];
                    a = is_resting ? (color_a(c) * 25) / 100 : (int)color_a(c);
                    cr = color_r(c);
                    cg = color_g(c);
                    cb = color_b(c);
                }
                if (a == 0) continue;
                int inv = 255 - a;
                int sr = cr * a + 127;
                int sg = cg * a + 127;
                int sb = cb * a + 127;

                uint8_t *drow = writable_row(fb, py) + (size_t)px0 * 4;
                for (int px = px0; px < px1; px++) {
                    drow[0] = (uint8_t)((sr + drow[0] * inv) / 255);
                    drow[1] = (uint8_t)((sg + drow[1] * inv) / 255);
                    drow[2] = (uint8_t)((sb + drow[2] * inv) / 255);
                    drow += 4;
                }
            }
        }
    }

    /* Composite cached overlay only in fullscreen spectrum mode */
    if (renderer->overlay_w > 0 && renderer->overlay_h > 0) {
        const uint8_t *overlay = renderer->overlay_rgba +
                                 (size_t)renderer->overlay_y * (size_t)fb->stride +
                                 (size_t)renderer->overlay_x * 4;
        blit_rgba(fb, renderer->overlay_x, renderer->overlay_y,
                  overlay, renderer->overlay_w, renderer->overlay_h, fb->stride);
    }

    /* Draw live progress bar fill, sharp vertical playhead cursor, and elapsed time */
    if (renderer->prog_visible && renderer->current_duration_ms > 0) {
        float progress = (float)renderer->current_position_ms /
                         (float)renderer->current_duration_ms;
        progress = clampf(progress, 0.0f, 1.0f);

        int filled_w = (int)(progress * (float)renderer->prog_w + 0.5f);
        if (filled_w > 0) {
            fill_rect_gradient_h(fb, renderer->prog_x, renderer->prog_y,
                                 filled_w, renderer->prog_h, renderer->prog_w,
                                 renderer->colors.spectrum,
                                 renderer->colors.spectrum_peak);
        }

        int cursor_x = clampi(renderer->prog_x + filled_w - 1,
                              renderer->prog_x,
                              renderer->prog_x + renderer->prog_w - 2);
        int cursor_h = renderer->prog_h + 10;
        int cursor_y = renderer->prog_y - 5;
        fill_rect_blend(fb, cursor_x, cursor_y, 2, cursor_h,
                        renderer->colors.spectrum_peak, false);

        char elapsed_str[32];
        format_time_str(renderer->current_position_ms, elapsed_str, sizeof(elapsed_str));
        draw_time_str(fb, renderer, renderer->prog_x, renderer->time_y,
                      elapsed_str, renderer->colors.text, 0.58f);
    }

    /* Draw live Editorial Lyrics Folio */
    if (renderer->lyrics_visible) {
        draw_lyrics_folio(renderer, fb);
    }

    /* Draw minimal bouncing beat bars in spectrogram header right beside the chromagram */
    if (renderer->tempo_visible && renderer->spec_hdr_visible &&
        renderer->tempo_map.valid && renderer->tempo_map.count > 0) {
        SRTempoEval ev;
        if (sr_tempo_map_eval(&renderer->tempo_map, renderer->tempo_position_sec, &ev) &&
            ev.valid && ev.beats_per_bar >= 2 && ev.bar_period_sec > 0.05) {
            int seg_idx = ev.segment_index;
            int n = ev.beats_per_bar;
            if (n > SR_TEMPO_MAX_BEATS_PER_BAR) n = SR_TEMPO_MAX_BEATS_PER_BAR;

            int avail_w = renderer->tempo_anchor_right_x - renderer->tempo_min_x;
            int bar_w = (n >= 9)
                ? clampi(renderer->chroma_bar_w, 6, 18)
                : clampi(renderer->chroma_bar_w + 2, 8, 26);
            int gap_unit = (n >= 9)
                ? clampi(renderer->chroma_bar_gap, 2, 6)
                : clampi(renderer->chroma_bar_gap + 1, 3, 10);
            int total_gaps = (n - 1) * gap_unit;
            int total_w = n * bar_w + total_gaps;

            if (total_w > avail_w && avail_w > 0) {
                gap_unit = clampi(gap_unit - 1, 1, 6);
                total_gaps = (n - 1) * gap_unit;
                bar_w = clampi((avail_w - total_gaps) / n, 3, bar_w);
                total_w = n * bar_w + total_gaps;
            }

            int origin_x = renderer->tempo_anchor_right_x - total_w;
            if (origin_x >= renderer->tempo_min_x && bar_w >= 3) {
                int baseline_y = renderer->tempo_baseline_y;
                int max_h = renderer->tempo_max_h;
                double pos_sec = renderer->tempo_position_sec;

                /* Track-adaptive live loudness scaling */
                float ref_db = (renderer->tempo_map.ref_rms_db < -1.0f &&
                                renderer->tempo_map.ref_rms_db > -55.0f)
                    ? renderer->tempo_map.ref_rms_db : -14.0f;
                float cur_db = renderer->has_elements ? renderer->elements.loudness_db : ref_db;
                float loud_t = clampf((cur_db - (ref_db - 24.0f)) / 26.0f, 0.0f, 1.0f);
                float loud_scale = 0.22f + 0.78f * powf(loud_t, 0.85f);

                double bar_phase = ev.bar_phase;
                double cell_pos = bar_phase * (double)n;
                int active = clampi((int)floor(cell_pos), 0, n - 1);
                float beat_frac = clampf((float)(cell_pos - (double)active), 0.0f, 1.0f);

                /* Latch each bar's peak loudness at the moment it fires */
                if (seg_idx != renderer->tempo_last_seg_idx ||
                    n != renderer->tempo_last_n ||
                    pos_sec < renderer->tempo_last_pos_sec - 0.1) {
                    memset(renderer->tempo_bar_peak, 0, sizeof(renderer->tempo_bar_peak));
                    renderer->tempo_last_active = -1;
                }
                if (active != renderer->tempo_last_active) {
                    if (renderer->tempo_last_active >= 0 &&
                        (pos_sec - renderer->tempo_last_pos_sec) < ev.bar_period_sec) {
                        int k = (renderer->tempo_last_active + 1) % n;
                        while (k != active) {
                            renderer->tempo_bar_peak[k] = loud_scale;
                            k = (k + 1) % n;
                        }
                    }
                    renderer->tempo_bar_peak[active] = loud_scale;
                    renderer->tempo_last_active = active;
                } else if (beat_frac < 0.28f && loud_scale > renderer->tempo_bar_peak[active]) {
                    /* Peak-hold upward during the attack transient (45ms loudness envelope) */
                    renderer->tempo_bar_peak[active] = loud_scale;
                }
                renderer->tempo_last_seg_idx = seg_idx;
                renderer->tempo_last_n = n;
                renderer->tempo_last_pos_sec = pos_sec;

                uint32_t c_sp_mid = renderer->colors.spectrum;
                uint32_t c_sp_top = renderer->colors.spectrum_peak;
                uint32_t pk_rgb = c_sp_top & 0x00FFFFFFu;

                int cx_cur = origin_x;

                for (int i = 0; i < n; i++) {
                    bool is_downbeat = (i == 0);
                    float age_beats = (i == active)
                        ? beat_frac
                        : ((float)((active - i + n) % n) + beat_frac);
                    float cycle_u = clampf(2.0f * age_beats / (float)n, 0.0f, 1.0f);
                    float rise = 1.0f - expf(-age_beats * 42.0f);
                    float decay = powf(1.0f - cycle_u, 1.65f);
                    float bar_peak = renderer->tempo_bar_peak[i];
                    float h_norm = clampf(rise * decay * bar_peak, 0.0f, 1.0f);
                    int bar_h = clampi((int)(h_norm * (float)max_h + 0.5f), 2, max_h);
                    int top_y = baseline_y - bar_h;

                    if (bar_h <= 2) {
                        uint32_t stub_c = is_downbeat ? (pk_rgb | 0x60000000u) : 0x28FFFFFFu;
                        fill_rect_blend(fb, cx_cur, top_y, bar_w, bar_h, stub_c, false);
                    } else {
                        uint32_t col_bot = c_sp_mid;
                        uint32_t col_top = is_downbeat
                            ? lerp_argb(c_sp_top, 0xFFFFFFFFu, 0.45f * decay)
                            : c_sp_top;
                        uint8_t base_a = clamp_u8((0.42f + 0.56f * h_norm) * 255.0f);
                        int cap_h = (bar_h > 3) ? 2 : 0;

                        for (int py = top_y + cap_h; py < baseline_y; py++) {
                            if (py < 0 || py >= fb->height) continue;
                            float t = (bar_h > 1)
                                ? (float)(baseline_y - 1 - py) / (float)(bar_h - 1)
                                : 1.0f;
                            uint32_t rc = lerp_argb(col_bot, col_top, t);
                            uint8_t ra = clamp_u8((float)base_a * (0.70f + 0.30f * t));
                            fill_rect_blend(fb, cx_cur, py, bar_w, 1,
                                            (rc & 0x00FFFFFFu) | ((uint32_t)ra << 24), false);
                        }

                        if (cap_h > 0) {
                            uint32_t cap_c = is_downbeat
                                ? lerp_argb(c_sp_top, 0xFFFFFFFFu, 0.65f * decay)
                                : lerp_argb(c_sp_top, 0xFFFFFFFFu, 0.28f * decay);
                            fill_rect_blend(fb, cx_cur, top_y, bar_w, cap_h,
                                            (cap_c & 0x00FFFFFFu) | 0xF5000000u, false);
                        }
                    }

                    cx_cur += bar_w + gap_unit;
                }
            }
        }
    }

    /* On-spectrogram annotations: header, chromagram, active baseline, centroid needle, peak callouts */
    if (!renderer->layout.spectrum_fullscreen && renderer->has_elements &&
        bars && num_bars > 0 && renderer->spec_bar_w > 0) {
        const SRSpectrumElements *el = &renderer->elements;
        int spec_h = renderer->layout.spectrum_height;
        int baseline_y = renderer->spec_baseline_y;
        int origin_x = renderer->spec_origin_x;
        int bar_w = renderer->spec_bar_w;
        int gap = renderer->spec_bar_gap;
        int bl_x = renderer->spec_total_w > 0 ? origin_x : renderer->layout.spectrum_x;
        int bl_w = renderer->spec_total_w > 0 ? renderer->spec_total_w : renderer->layout.spectrum_width;

        float boosts[5] = {
            el->kick_boost_db, el->bass_boost_db, el->chords_boost_db,
            el->snare_boost_db, el->hats_boost_db
        };

        /* 1. Spectrogram Header: fixed non-jittering value columns + 12-semitone chromagram */
        if (renderer->spec_hdr_visible) {
            int hy = renderer->spec_hdr_y;
            char val[32];

            if (renderer->spec_hdr_cols_visible >= 1) {
                if (el->key_root >= 0 && el->key_root < 12) {
                    snprintf(val, sizeof(val), "%s %s",
                             NOTE_NAMES[el->key_root], el->key_is_minor ? "MIN" : "MAJ");
                    draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[0], hy,
                                 val, renderer->colors.text, 0.96f);
                } else {
                    draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[0], hy,
                                 "--", renderer->colors.text, 0.45f);
                }
            }

            if (renderer->spec_hdr_cols_visible >= 2) {
                if (el->chord_root >= 0 && el->chord_root < 12 && el->chord_confidence > 0.18f) {
                    snprintf(val, sizeof(val), "%s %s",
                             NOTE_NAMES[el->chord_root], el->chord_is_minor ? "MIN" : "MAJ");
                    draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[1], hy,
                                 val, renderer->colors.text, 0.90f);
                } else {
                    draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[1], hy,
                                 "--", renderer->colors.text, 0.45f);
                }
            }

            if (renderer->spec_hdr_cols_visible >= 3) {
                if (el->dominant_freq_hz > 1.0f) {
                    char note_buf[12], freq_buf[16];
                    format_midi_note(el->dominant_midi, note_buf, sizeof(note_buf));
                    format_freq_short(el->dominant_freq_hz, freq_buf, sizeof(freq_buf));
                    draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[2], hy,
                                 note_buf, renderer->colors.text, 0.88f);
                    draw_hud_str(fb, renderer, renderer->spec_hdr_peak_hz_x, hy,
                                 freq_buf, renderer->colors.text, 0.82f);
                } else {
                    draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[2], hy,
                                 "--", renderer->colors.text, 0.45f);
                }
            }

            if (renderer->spec_hdr_cols_visible >= 4) {
                format_freq_short(el->centroid_hz, val, sizeof(val));
                draw_hud_str(fb, renderer, renderer->spec_hdr_val_x[3], hy,
                             val, renderer->colors.text, 0.80f);
            }

            /* 12-semitone pitch-class chromagram (C..B) */
            for (int pc = 0; pc < 12; pc++) {
                int cx = renderer->chroma_x + pc * (renderer->chroma_bar_w + renderer->chroma_bar_gap);
                float cval = clampf(el->chroma[pc], 0.0f, 1.0f);
                int ch = (int)(cval * (float)renderer->chroma_bar_h + 0.5f);
                if (ch < 1) ch = 1;
                if (ch > renderer->chroma_bar_h) ch = renderer->chroma_bar_h;
                int cy = renderer->chroma_y + renderer->chroma_bar_h - ch;

                bool is_highlight = (pc == el->key_root) ||
                                    (pc == el->chord_root && el->chord_confidence > 0.18f);
                uint32_t cc = is_highlight ? renderer->colors.spectrum_peak : renderer->colors.spectrum;
                uint8_t ca = clamp_u8((0.35f + 0.65f * cval) * 255.0f);
                fill_rect_blend(fb, cx, cy, renderer->chroma_bar_w, ch,
                                (cc & 0x00FFFFFFu) | ((uint32_t)ca << 24), false);

                if (pc == el->key_root) {
                    fill_rect_blend(fb, cx, renderer->chroma_y + renderer->chroma_bar_h + 2,
                                    renderer->chroma_bar_w, 2, renderer->colors.spectrum_peak, false);
                }
            }
        }

        /* 2. Live baseline active-zone highlights & spectral centroid needle */
        for (int e = 0; e < 5; e++) {
            if (boosts[e] <= 0.8f) continue;
            int center_bar = clampi((int)roundf(el->elem_bar[e]), 0, num_bars - 1);
            int b0 = clampi(center_bar - 2, 0, num_bars - 1);
            int b1 = clampi(center_bar + 2, 0, num_bars - 1);
            int seg_x = origin_x + b0 * (bar_w + gap);
            int seg_w = (b1 - b0 + 1) * bar_w + (b1 - b0) * gap;
            float a_f = clampf((boosts[e] - 0.5f) / 3.0f, 0.25f, 0.90f);
            uint32_t seg_c = (renderer->elem_colors[e] & 0x00FFFFFFu) |
                             ((uint32_t)clamp_u8(a_f * 255.0f) << 24);
            fill_rect_blend(fb, seg_x, baseline_y, seg_w, 2, seg_c, false);
        }

        if (num_bars > 1 && el->centroid_hz > 1.0f) {
            float cn = clampf(el->centroid_bar / (float)(num_bars - 1), 0.0f, 1.0f);
            int cent_x = bl_x + (int)(cn * (float)(bl_w - 2) + 0.5f);
            fill_rect_blend(fb, cent_x, baseline_y - 4, 2, 9,
                            (renderer->colors.text & 0x00FFFFFFu) | 0xE6000000u, false);
        }

        /* 3. Unobtrusive 3x3 anchor pips on live peak bar tips (KICK, CHORDS, SNARE, HATS) */
        {
            static const int pip_elems[4] = { 0, 2, 3, 4 };
            for (int c = 0; c < 4; c++) {
                int e = pip_elems[c];
                float boost = boosts[e];
                if (boost < 0.75f) continue;

                float ebar = clampf(el->elem_bar[e], 0.0f, (float)(num_bars - 1));
                int b_idx = clampi((int)roundf(ebar), 0, num_bars - 1);
                int bar_h = (int)(clampf(bars[b_idx], 0.0f, 1.0f) * (float)spec_h + 0.5f);
                if (bar_h < 2) bar_h = 2;
                int anchor_x = origin_x + (int)(ebar * (float)(bar_w + gap) + 0.5f) + bar_w / 2;
                int anchor_y = baseline_y - bar_h;

                float fade = clampf((boost - 0.65f) / 1.00f, 0.55f, 1.0f);
                uint32_t pip_rgb = lerp_argb(renderer->elem_colors[e], 0xFFFFFFFFu, 0.45f) & 0x00FFFFFFu;
                uint32_t pip_c = pip_rgb | ((uint32_t)clamp_u8(0.95f * fade * 255.0f) << 24);
                fill_rect_blend(fb, anchor_x - 1, anchor_y - 1, 3, 3, pip_c, false);
            }
        }
    }

    /* Draw unified hard-edged element telemetry strip (KICK, BASS, SNARE, HATS + H/P) */
    if (renderer->hud_visible && renderer->has_elements) {
        const SRSpectrumElements *el = &renderer->elements;
        static const int slot_elem[4] = { 0, 1, 3, 4 }; /* KICK, BASS, SNARE, HATS */
        float levels[4] = { el->kick, el->bass, el->snare, el->hats };
        float boosts[4] = {
            el->kick_boost_db, el->bass_boost_db,
            el->snare_boost_db, el->hats_boost_db
        };
        int tick_y = renderer->hud_meter_y - 3;

        for (int s = 0; s < 4; s++) {
            int e = slot_elem[s];
            uint32_t elem_c = renderer->elem_colors[e];
            float lvl = clampf(levels[s], 0.0f, 1.0f);
            float db = boosts[s];

            if (db > 0.6f) {
                uint8_t ta = clamp_u8((0.40f + 0.60f * lvl) * 255.0f);
                uint32_t tick_c = (elem_c & 0x00FFFFFFu) | ((uint32_t)ta << 24);
                fill_rect_blend(fb, renderer->hud_tick_x[s], tick_y, 2, 10, tick_c, false);
            }

            if (renderer->hud_show_freq) {
                char freq_str[20];
                float hz = el->elem_freq_hz[e];
                if (s == 1) {
                    int midi = midi_from_hz(hz);
                    if (midi >= 12) {
                        format_midi_note(midi, freq_str, sizeof(freq_str));
                    } else {
                        snprintf(freq_str, sizeof(freq_str), "--");
                    }
                } else {
                    format_freq_short(hz, freq_str, sizeof(freq_str));
                }
                float freq_op = (db > 0.6f) ? 0.86f : 0.48f;
                draw_hud_str(fb, renderer, renderer->hud_freq_x[s], renderer->hud_y,
                             freq_str, renderer->colors.text, freq_op);
            }

            int fill_w = (int)(lvl * (float)renderer->hud_meter_w + 0.5f);
            if (fill_w > 0) {
                uint32_t elem_hi = lerp_argb(elem_c, 0xFFFFFFFFu, 0.30f);
                fill_rect_gradient_h(fb, renderer->hud_meter_x[s], renderer->hud_meter_y,
                                     fill_w, renderer->hud_meter_h, renderer->hud_meter_w,
                                     elem_c,
                                     elem_hi);
            }

            char db_str[16];
            snprintf(db_str, sizeof(db_str), "+%.1fdB", db);
            float db_op = (db > 0.8f) ? 0.92f : 0.56f;
            draw_hud_str(fb, renderer, renderer->hud_db_x[s], renderer->hud_y,
                         db_str, renderer->colors.text, db_op);
        }

        /* Right-side H/P balance bar and readout */
        float hr = clampf(el->harmonic_ratio, 0.0f, 1.0f);
        int h_w = (int)(hr * (float)renderer->hud_hp_bar_w + 0.5f);
        int p_w = renderer->hud_hp_bar_w - h_w;
        if (h_w > 0) {
            fill_rect_blend(fb, renderer->hud_hp_bar_x, renderer->hud_meter_y,
                            h_w, renderer->hud_meter_h, renderer->colors.spectrum, false);
        }
        if (p_w > 0) {
            fill_rect_blend(fb, renderer->hud_hp_bar_x + h_w, renderer->hud_meter_y,
                            p_w, renderer->hud_meter_h, renderer->colors.spectrum_peak, false);
        }

        int h_pct = (int)(hr * 100.0f + 0.5f);
        int p_pct = 100 - h_pct;
        char hp_str[32];
        snprintf(hp_str, sizeof(hp_str), "H %2d%% / P %2d%%", h_pct, p_pct);
        draw_hud_str(fb, renderer, renderer->hud_hp_text_x, renderer->hud_y,
                     hp_str, renderer->colors.text, 0.78f);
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
