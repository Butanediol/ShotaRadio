/**
 * @file sr_render.h
 * @brief Frame rendering (cover art, text, spectrum visualizer)
 */

#ifndef SR_RENDER_H
#define SR_RENDER_H

#include <shotaradio/shotaradio.h>
#include <stdint.h>
#include <stdbool.h>
struct SwsContext;

/* ===== Frame Buffer ===== */

typedef struct SRFrameBuffer {
    uint8_t *data;
    int width;
    int height;
    int stride;          /* Bytes per row (may include padding) */
    int channels;        /* 3 for RGB, 4 for RGBA */
} SRFrameBuffer;

/* ===== Renderer ===== */

typedef struct SRRenderer {
    /* Output frame buffer (RGBA) */
    SRFrameBuffer frame;

    /* YUV420p output planes */
    uint8_t *yuv_y;
    uint8_t *yuv_u;
    uint8_t *yuv_v;
    int yuv_stride_y;
    int yuv_stride_uv;
    struct SwsContext *sws_ctx;
    uint8_t *base_rgba;
    uint8_t *overlay_rgba;
    int overlay_x;
    int overlay_y;
    int overlay_w;
    int overlay_h;
    bool cache_valid;

    /* Configuration */
    SRLayout layout;
    SRColors colors;
    bool dynamic_colors_enabled;
    SRColors default_colors;      /* Fallback when no cover or disabled */

    /* Font data */
    uint8_t *font_data;
    void *font_info;      /* stbtt_fontinfo* */
    float font_scale_title;
    float font_scale_artist;

    /* Current track visuals (pre-rendered) */
    uint8_t *cover_resized;
    int cover_size;

    /* Actual cover dimensions after aspect ratio preservation */
    int cover_actual_width;
    int cover_actual_height;
    int cover_actual_x;
    int cover_actual_y;

    /* Pre-rendered text bitmaps */
    uint8_t *title_bitmap;
    int title_width;
    int title_height;

    uint8_t *artist_bitmap;
    int artist_width;
    int artist_height;

    /* Progress bar state */
    int64_t current_position_ms;
    int64_t current_duration_ms;
} SRRenderer;

/**
 * Create a new renderer.
 *
 * @param width Video width
 * @param height Video height
 * @param layout Layout configuration
 * @param colors Color configuration
 * @param font_path Path to TTF font file
 * @param enable_dynamic_colors Enable dynamic color extraction from cover art
 * @return New renderer, or NULL on error
 */
SRRenderer *sr_renderer_create(int width, int height,
                               const SRLayout *layout,
                               const SRColors *colors,
                               const char *font_path,
                               bool enable_dynamic_colors);

/**
 * Destroy a renderer.
 *
 * @param renderer Renderer to destroy (safe to pass NULL)
 */
void sr_renderer_destroy(SRRenderer *renderer);

/**
 * Set track visuals (cover art and text).
 * Call this when the track changes.
 *
 * @param renderer Renderer instance
 * @param info Track info (cover_data may be NULL)
 */
void sr_renderer_set_track(SRRenderer *renderer, const SRTrackInfo *info);

/**
 * Update playback position for progress bar rendering.
 * Call this every frame from main loop.
 *
 * @param renderer Renderer instance
 * @param position_ms Current position in milliseconds
 * @param duration_ms Total duration in milliseconds
 */
void sr_renderer_set_position(SRRenderer *renderer, int64_t position_ms, int64_t duration_ms);

/**
 * Render a frame with the given spectrum.
 *
 * @param renderer Renderer instance
 * @param bars Spectrum bar heights (0.0 - 1.0)
 * @param num_bars Number of bars
 */
void sr_renderer_draw_frame(SRRenderer *renderer, const float *bars, int num_bars);

/**
 * Get the rendered frame as YUV420p.
 *
 * @param renderer Renderer instance
 * @param y Output: Y plane pointer
 * @param u Output: U plane pointer
 * @param v Output: V plane pointer
 * @param stride_y Output: Y plane stride
 * @param stride_uv Output: U/V plane stride
 */
void sr_renderer_get_yuv(SRRenderer *renderer,
                         uint8_t **y, uint8_t **u, uint8_t **v,
                         int *stride_y, int *stride_uv);

/**
 * Get frame dimensions.
 *
 * @param renderer Renderer instance
 * @param width Output: frame width
 * @param height Output: frame height
 */
void sr_renderer_get_size(SRRenderer *renderer, int *width, int *height);

#endif /* SR_RENDER_H */
