/**
 * @file sr_render.c
 * @brief Frame rendering implementation
 */

#include "sr_render.h"
#include "sr_utils.h"
#include "sr_color.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

/* stb_image already defined in sr_audio.c, just need declarations */
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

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

static void blit_rgba(SRFrameBuffer *fb, int dx, int dy,
                      const uint8_t *src, int sw, int sh, int src_stride) {
    int x0 = dx < 0 ? -dx : 0;
    int y0 = dy < 0 ? -dy : 0;
    int x1 = sw < fb->width - dx ? sw : fb->width - dx;
    int y1 = sh < fb->height - dy ? sh : fb->height - dy;
    if (x0 >= x1 || y0 >= y1) return;

    for (int y = y0; y < y1; y++) {
        const uint8_t *sp = src + (size_t)y * (size_t)src_stride + (size_t)x0 * 4;
        uint8_t *dp = fb->data + (size_t)(dy + y) * (size_t)fb->stride + (size_t)(dx + x0) * 4;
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
        uint8_t *row = fb->data + (size_t)py * (size_t)fb->stride + (size_t)x0 * 4;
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

static int utf8_peek(const char *p) {
    return utf8_decode(&p);
}

static float measure_text_width(stbtt_fontinfo *font, float scale, const char *text) {
    if (!font || !text || !*text) return 0.0f;

    float total = 0.0f;
    for (const char *p = text; *p; ) {
        int c = utf8_decode(&p);
        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, c, &advance, &lsb);
        total += (float)advance * scale;
        if (*p) {
            int next_c = utf8_peek(p);
            total += (float)stbtt_GetCodepointKernAdvance(font, c, next_c) * scale;
        }
    }
    return total;
}

static void truncate_line_with_ellipsis(stbtt_fontinfo *font, float scale,
                                        const char *src, char *out, size_t out_size,
                                        float max_width) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!src || !*src || max_width <= 0.0f) return;

    if (measure_text_width(font, scale, src) <= max_width) {
        sr_strlcpy(out, src, out_size);
        return;
    }

    const char *ellipsis = (stbtt_FindGlyphIndex(font, 0x2026) != 0) ? "\xE2\x80\xA6" : "...";
    size_t ell_len = strlen(ellipsis);
    if (out_size <= ell_len + 1) return;

    size_t best_len = 0;
    const char *p = src;
    while (*p) {
        const char *prev = p;
        utf8_decode(&p);
        size_t len = (size_t)(p - src);
        if (len + ell_len >= out_size) {
            p = prev;
            break;
        }
        memcpy(out, src, len);
        memcpy(out + len, ellipsis, ell_len + 1);
        if (measure_text_width(font, scale, out) <= max_width) {
            best_len = len;
        } else {
            break;
        }
    }

    /* Trim trailing spaces before ellipsis */
    while (best_len > 0 && src[best_len - 1] == ' ') {
        best_len--;
    }

    memcpy(out, src, best_len);
    memcpy(out + best_len, ellipsis, ell_len + 1);
}

static int wrap_title_two_lines(stbtt_fontinfo *font, float scale,
                                const char *text, float max_width,
                                char *line1, size_t line1_size,
                                char *line2, size_t line2_size) {
    line1[0] = '\0';
    line2[0] = '\0';
    if (!text || !*text) return 0;

    if (measure_text_width(font, scale, text) <= max_width) {
        sr_strlcpy(line1, text, line1_size);
        return 1;
    }

    const char *last_space = NULL;
    const char *last_fit = text;
    char probe[512];

    const char *p = text;
    while (*p) {
        const char *cur_start = p;
        int c = utf8_decode(&p);
        size_t len = (size_t)(p - text);
        if (len >= sizeof(probe) || len >= line1_size) {
            break;
        }
        memcpy(probe, text, len);
        probe[len] = '\0';

        if (measure_text_width(font, scale, probe) <= max_width) {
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

    truncate_line_with_ellipsis(font, scale, rest, line2, line2_size, max_width);
    return line2[0] ? 2 : 1;
}

static uint8_t *render_text(stbtt_fontinfo *font, float scale,
                            const char *text,
                            int *out_width, int *out_height) {
    *out_width = 0;
    *out_height = 0;
    if (!font || !text || !*text) return NULL;

    int ascent, descent, line_gap;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &line_gap);

    float scaled_ascent = (float)ascent * scale;
    float scaled_descent = (float)descent * scale;
    const int margin = 4;
    int text_height = (int)(scaled_ascent - scaled_descent + 0.5f) + margin * 2;
    float total_width = measure_text_width(font, scale, text);
    int text_width = (int)ceilf(total_width) + margin * 2;

    if (text_width <= margin * 2 || text_height <= margin * 2) return NULL;

    uint8_t *bitmap = calloc((size_t)text_width * (size_t)text_height, 1);
    if (!bitmap) return NULL;

    float x = (float)margin;
    for (const char *p = text; *p; ) {
        int c = utf8_decode(&p);
        int ix = (int)floorf(x);
        float x_shift = x - (float)ix;

        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBoxSubpixel(font, c, scale, scale, x_shift, 0.0f,
                                            &x0, &y0, &x1, &y1);
        int glyph_w = x1 - x0;
        int glyph_h = y1 - y0;

        if (glyph_w > 0 && glyph_h > 0) {
            uint8_t *glyph = malloc((size_t)glyph_w * (size_t)glyph_h);
            if (glyph) {
                stbtt_MakeCodepointBitmapSubpixel(font, glyph, glyph_w, glyph_h,
                                                  glyph_w, scale, scale, x_shift, 0.0f, c);
                int glyph_x = ix + x0;
                int glyph_y = margin + (int)floorf(scaled_ascent + 0.5f) + y0;

                for (int gy = 0; gy < glyph_h; gy++) {
                    int by = glyph_y + gy;
                    if (by < 0 || by >= text_height) continue;
                    for (int gx = 0; gx < glyph_w; gx++) {
                        int bx = glyph_x + gx;
                        if (bx < 0 || bx >= text_width) continue;
                        uint8_t alpha = glyph[gy * glyph_w + gx];
                        uint8_t *dst = &bitmap[by * text_width + bx];
                        if (alpha > *dst) *dst = alpha;
                    }
                }
                free(glyph);
            }
        }

        int advance, lsb;
        stbtt_GetCodepointHMetrics(font, c, &advance, &lsb);
        x += (float)advance * scale;
        if (*p) {
            int next_c = utf8_peek(p);
            x += (float)stbtt_GetCodepointKernAdvance(font, c, next_c) * scale;
        }
    }

    *out_width = text_width;
    *out_height = text_height;
    return bitmap;
}

static void draw_text_crisp(SRFrameBuffer *fb, int x, int y,
                            const uint8_t *alpha, int w, int h,
                            uint32_t color, bool is_overlay) {
    if (!fb || !fb->data || !alpha || w <= 0 || h <= 0) return;

    /* Ultra-subtle sharp 1px vertical micro-contrast drop */
    for (int py = 0; py < h; py++) {
        int dy = y + py + 1;
        if (dy < 0 || dy >= fb->height) continue;
        uint8_t *drow = fb->data + (size_t)dy * (size_t)fb->stride;
        const uint8_t *srow = alpha + (size_t)py * (size_t)w;
        for (int px = 0; px < w; px++) {
            int dx = x + px;
            if (dx < 0 || dx >= fb->width) continue;
            uint8_t sa = clamp_u8((float)srow[px] * 0.22f);
            if (sa > 0) {
                uint8_t *dp = drow + (size_t)dx * 4;
                if (is_overlay) blend_pixel_overlay(dp, 0, 0, 0, sa);
                else blend_pixel_src_over(dp, 0, 0, 0, sa);
            }
        }
    }

    uint8_t r = color_r(color);
    uint8_t g = color_g(color);
    uint8_t b = color_b(color);
    float ca = (float)color_a(color) / 255.0f;

    for (int py = 0; py < h; py++) {
        int dy = y + py;
        if (dy < 0 || dy >= fb->height) continue;
        uint8_t *drow = fb->data + (size_t)dy * (size_t)fb->stride;
        const uint8_t *srow = alpha + (size_t)py * (size_t)w;
        for (int px = 0; px < w; px++) {
            int dx = x + px;
            if (dx < 0 || dx >= fb->width) continue;
            uint8_t a = (uint8_t)((float)srow[px] * ca + 0.5f);
            if (a > 0) {
                uint8_t *dp = drow + (size_t)dx * 4;
                if (is_overlay) blend_pixel_overlay(dp, r, g, b, a);
                else blend_pixel_src_over(dp, r, g, b, a);
            }
        }
    }
}

/* ===== Tabular Time Glyph Atlas ===== */

static void build_time_atlas(SRRenderer *renderer) {
    stbtt_fontinfo *font = renderer->font_info;
    float scale = renderer->font_scale_time;

    int ascent, descent, line_gap;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &line_gap);
    renderer->time_ascent = (int)ceilf((float)ascent * scale);

    int max_digit_adv = 0;
    for (int i = 0; i < 11; i++) {
        int ch = (i < 10) ? ('0' + i) : ':';
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(font, ch, &adv, &lsb);
        int scaled_adv = (int)ceilf((float)adv * scale);
        if (i < 10) {
            if (scaled_adv > max_digit_adv) max_digit_adv = scaled_adv;
        } else {
            renderer->time_colon_advance = scaled_adv;
        }

        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(font, ch, scale, scale, &x0, &y0, &x1, &y1);
        int gw = x1 - x0;
        int gh = y1 - y0;
        renderer->time_glyph_w[i] = gw;
        renderer->time_glyph_h[i] = gh;
        renderer->time_glyph_xoff[i] = x0;
        renderer->time_glyph_yoff[i] = y0;

        if (gw > 0 && gh > 0) {
            renderer->time_glyphs[i] = calloc((size_t)gw * (size_t)gh, 1);
            if (renderer->time_glyphs[i]) {
                stbtt_MakeCodepointBitmap(font, renderer->time_glyphs[i], gw, gh,
                                          gw, scale, scale, ch);
            }
        }
    }
    renderer->time_digit_advance = max_digit_adv;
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
                uint8_t *drow = fb->data + (size_t)dy * (size_t)fb->stride;
                const uint8_t *srow = bmp + (size_t)py * (size_t)gw;
                for (int px = 0; px < gw; px++) {
                    int dx = cell_x + px;
                    if (dx < 0 || dx >= fb->width) continue;
                    uint8_t a = (uint8_t)((float)srow[px] * opacity + 0.5f);
                    if (a > 0) {
                        blend_pixel_src_over(drow + (size_t)dx * 4, r, g, b, a);
                    }
                }
            }
        }
        cur_x += adv;
    }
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

    /* Gradient LUT from bottom (0) to top (spec_h - 1) */
    free(renderer->bar_grad_lut);
    renderer->bar_grad_lut = NULL;
    if (spec_h > 0) {
        renderer->bar_grad_lut = malloc((size_t)spec_h * sizeof(uint32_t));
        if (renderer->bar_grad_lut) {
            uint32_t c_bot = sr_color_adjust_brightness(renderer->colors.spectrum, 0.78f);
            uint32_t c_mid = renderer->colors.spectrum;
            uint32_t c_top = renderer->colors.spectrum_peak;
            float alpha_scale = renderer->layout.spectrum_fullscreen ? 0.38f : 1.0f;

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
    }

    renderer->cached_num_bars = num_bars;
}

/* ===== Cache Construction ===== */

static void draw_baseline_hairline(SRFrameBuffer *base, int x, int y, int w) {
    fill_rect_blend(base, x, y, w, 1, 0x33FFFFFFu, false);
}

static void sr_renderer_build_cache(SRRenderer *renderer) {
    SRFrameBuffer base = renderer->frame;
    base.data = renderer->base_rgba;

    SRFrameBuffer overlay = renderer->frame;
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

    if (has_cover) {
        /* Place cover on left, clamped nicely to margin_x */
        draw_cover_with_shadow(hero,
                               renderer->cover_actual_x, renderer->cover_actual_y,
                               renderer->cover_resized,
                               renderer->cover_actual_width, renderer->cover_actual_height,
                               fullscreen);

        meta_x = renderer->cover_actual_x + renderer->cover_actual_width + (int)((float)w * 0.038f);
        meta_w = (w - margin_x) - meta_x;
        if (meta_w < 120) meta_w = 120;
        hero_center_y = renderer->cover_actual_y + renderer->cover_actual_height / 2;
    } else {
        meta_w = (int)((float)w * 0.68f);
        meta_x = (w - meta_w) / 2;
        hero_center_y = (int)((float)h * 0.31f);
    }

    /* Prepare wrapped title bitmaps (1-2 lines) */
    stbtt_fontinfo *font = renderer->font_info;
    float title_scale = renderer->font_scale_title;
    char title_l1[256] = {0};
    char title_l2[256] = {0};
    int num_title_lines = 0;

    if (renderer->track_title[0]) {
        if (measure_text_width(font, title_scale, renderer->track_title) > (float)meta_w) {
            title_scale *= 0.86f;
        }
        num_title_lines = wrap_title_two_lines(font, title_scale, renderer->track_title,
                                               (float)meta_w,
                                               title_l1, sizeof(title_l1),
                                               title_l2, sizeof(title_l2));
    }

    int tl1_w = 0, tl1_h = 0, tl2_w = 0, tl2_h = 0;
    uint8_t *tl1_bmp = (num_title_lines >= 1) ? render_text(font, title_scale, title_l1, &tl1_w, &tl1_h) : NULL;
    uint8_t *tl2_bmp = (num_title_lines >= 2) ? render_text(font, title_scale, title_l2, &tl2_w, &tl2_h) : NULL;

    /* Prepare artist (1 line, truncated) */
    char artist_line[256] = {0};
    int art_w = 0, art_h = 0;
    uint8_t *art_bmp = NULL;
    if (renderer->track_artist[0]) {
        truncate_line_with_ellipsis(font, renderer->font_scale_artist,
                                    renderer->track_artist, artist_line, sizeof(artist_line),
                                    (float)meta_w);
        art_bmp = render_text(font, renderer->font_scale_artist, artist_line, &art_w, &art_h);
    }

    /* Prepare optional album (only if non-empty and different from title) */
    char album_line[256] = {0};
    int alb_w = 0, alb_h = 0;
    uint8_t *alb_bmp = NULL;
    if (renderer->track_album[0] && strcmp(renderer->track_album, renderer->track_title) != 0) {
        truncate_line_with_ellipsis(font, renderer->font_scale_album,
                                    renderer->track_album, album_line, sizeof(album_line),
                                    (float)meta_w);
        alb_bmp = render_text(font, renderer->font_scale_album, album_line, &alb_w, &alb_h);
    }

    /* Vertical stack sizing */
    int gap_title_lines = (int)((float)h * 0.004f);
    int gap_artist = (int)((float)h * 0.010f);
    int gap_album = (int)((float)h * 0.006f);
    int gap_prog = (int)((float)h * 0.030f);

    bool show_prog = renderer->layout.progress_bar_enabled && renderer->current_duration_ms > 0;
    int prog_h = renderer->layout.progress_bar_height;
    if (prog_h < 3) prog_h = 3;
    int prog_w_cap = has_cover ? (int)((float)w * 0.44f) : (int)((float)w * 0.48f);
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
        int tx = has_cover ? (meta_x - 4) : (meta_x + (meta_w - tl1_w) / 2);
        draw_text_crisp(hero, tx, cur_y, tl1_bmp, tl1_w, tl1_h,
                        renderer->colors.text, fullscreen);
        cur_y += tl1_h;
    }
    if (tl2_bmp) {
        cur_y += gap_title_lines;
        int tx = has_cover ? (meta_x - 4) : (meta_x + (meta_w - tl2_w) / 2);
        draw_text_crisp(hero, tx, cur_y, tl2_bmp, tl2_w, tl2_h,
                        renderer->colors.text, fullscreen);
        cur_y += tl2_h;
    }
    if (art_bmp) {
        if (tl1_bmp || tl2_bmp) cur_y += gap_artist;
        int ax = has_cover ? (meta_x - 4) : (meta_x + (meta_w - art_w) / 2);
        draw_text_crisp(hero, ax, cur_y, art_bmp, art_w, art_h,
                        artist_color, fullscreen);
        cur_y += art_h;
    }
    if (alb_bmp) {
        if (tl1_bmp || tl2_bmp || art_bmp) cur_y += gap_album;
        int bx = has_cover ? (meta_x - 4) : (meta_x + (meta_w - alb_w) / 2);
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
        renderer->prog_x = has_cover ? meta_x : (meta_x + (meta_w - prog_w) / 2);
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

    /* Rebuild spectrum gradient LUT */
    if (renderer->cached_num_bars > 0) {
        rebuild_spectrum_luts(renderer, renderer->cached_num_bars);
    }

    /* Crisp hairline baseline aligned directly under spectrum bars */
    if (!fullscreen) {
        int baseline_y = renderer->layout.spectrum_y + renderer->layout.spectrum_height;
        int bl_x = renderer->spec_total_w > 0 ? renderer->spec_origin_x : renderer->layout.spectrum_x;
        int bl_w = renderer->spec_total_w > 0 ? renderer->spec_total_w : renderer->layout.spectrum_width;
        draw_baseline_hairline(&base, bl_x, baseline_y, bl_w);
        renderer->overlay_x = 0;
        renderer->overlay_y = 0;
        renderer->overlay_w = 0;
        renderer->overlay_h = 0;
    } else {
        renderer->overlay_x = 0;
        renderer->overlay_y = 0;
        renderer->overlay_w = w;
        renderer->overlay_h = h;
    }

    renderer->cache_valid = true;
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
    renderer->frame.data = calloc((size_t)width * (size_t)height * 4, 1);

    if (!renderer->frame.data) {
        sr_set_error("Failed to allocate frame buffer");
        free(renderer);
        return NULL;
    }

    renderer->base_rgba = malloc((size_t)width * (size_t)height * 4);
    renderer->overlay_rgba = malloc((size_t)width * (size_t)height * 4);
    if (!renderer->base_rgba || !renderer->overlay_rgba) {
        sr_set_error("Failed to allocate render caches");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    /* Copy configuration */
    renderer->layout = *layout;
    renderer->colors = *colors;
    renderer->dynamic_colors_enabled = enable_dynamic_colors;
    renderer->default_colors = *colors;
    renderer->video_fps = 30;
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

    if (font_size <= 0) {
        fclose(f);
        sr_set_error("Invalid font file: %s", font_path);
        sr_renderer_destroy(renderer);
        return NULL;
    }

    renderer->font_data = malloc((size_t)font_size);
    if (!renderer->font_data) {
        fclose(f);
        sr_set_error("Failed to allocate font data");
        sr_renderer_destroy(renderer);
        return NULL;
    }

    if (fread(renderer->font_data, 1, (size_t)font_size, f) != (size_t)font_size) {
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
    renderer->font_scale_album = stbtt_ScaleForPixelHeight(
        renderer->font_info, layout->artist_font_size * 0.78f);
    float time_px = (float)height * 0.020f;
    if (time_px < 14.0f) time_px = 14.0f;
    renderer->font_scale_time = stbtt_ScaleForPixelHeight(renderer->font_info, time_px);

    /* Build tabular digit glyph atlas once */
    build_time_atlas(renderer);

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
    free(renderer->ambient_small);

    for (int i = 0; i < 11; i++) {
        free(renderer->time_glyphs[i]);
    }

    free(renderer->bar_grad_lut);

    free(renderer);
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

    if (renderer->layout.progress_bar_enabled &&
        renderer->current_duration_ms > 0 &&
        (!renderer->prog_visible || renderer->cached_duration_ms != renderer->current_duration_ms)) {
        renderer->cache_valid = false;
    }

    if (!renderer->cache_valid) {
        sr_renderer_build_cache(renderer);
    }

    if (bars && num_bars > 0 && num_bars != renderer->cached_num_bars) {
        rebuild_spectrum_luts(renderer, num_bars);
        if (!renderer->layout.spectrum_fullscreen) {
            renderer->cache_valid = false;
            sr_renderer_build_cache(renderer);
        }
    }

    /* Start from cached base frame */
    memcpy(fb->data, renderer->base_rgba, (size_t)fb->height * (size_t)fb->stride);

    /* Draw sharp hard-edged spectrum bars */
    if (bars && num_bars > 0 && renderer->bar_grad_lut && renderer->spec_bar_w > 0) {
        int spec_h = renderer->layout.spectrum_height;
        int baseline_y = renderer->spec_baseline_y;
        int origin_x = renderer->spec_origin_x;
        int bar_w = renderer->spec_bar_w;
        int gap = renderer->spec_bar_gap;
        bool fullscreen = renderer->layout.spectrum_fullscreen;

        int peak_r = color_r(renderer->colors.spectrum_peak);
        int peak_g = color_g(renderer->colors.spectrum_peak);
        int peak_b = color_b(renderer->colors.spectrum_peak);
        int peak_a = fullscreen ? 110 : 245;
        int peak_inv = 255 - peak_a;
        int peak_sr = peak_r * peak_a + 127;
        int peak_sg = peak_g * peak_a + 127;
        int peak_sb = peak_b * peak_a + 127;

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

            /* Crisp 2px precision top edge inside active bar */
            for (int ry = 0; ry < top_edge_rows; ry++) {
                int py = top_y + ry;
                if (py < 0 || py >= fb->height) continue;
                uint8_t *drow = fb->data + (size_t)py * (size_t)fb->stride + (size_t)px0 * 4;
                for (int px = px0; px < px1; px++) {
                    drow[0] = (uint8_t)((peak_sr + drow[0] * peak_inv) / 255);
                    drow[1] = (uint8_t)((peak_sg + drow[1] * peak_inv) / 255);
                    drow[2] = (uint8_t)((peak_sb + drow[2] * peak_inv) / 255);
                    drow += 4;
                }
            }

            /* Bar body rows (constant color & alpha per row) */
            for (int ry = top_edge_rows; ry < bar_h; ry++) {
                int py = top_y + ry;
                if (py < 0 || py >= fb->height) continue;
                int lut_idx = clampi(bar_h - 1 - ry, 0, spec_h - 1);
                uint32_t c = renderer->bar_grad_lut[lut_idx];
                int a = is_resting ? (color_a(c) * 25) / 100 : (int)color_a(c);
                if (a == 0) continue;
                int cr = color_r(c);
                int cg = color_g(c);
                int cb = color_b(c);
                int inv = 255 - a;
                int sr = cr * a + 127;
                int sg = cg * a + 127;
                int sb = cb * a + 127;

                uint8_t *drow = fb->data + (size_t)py * (size_t)fb->stride + (size_t)px0 * 4;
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
