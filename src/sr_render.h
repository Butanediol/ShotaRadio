/**
 * @file sr_render.h
 * @brief Frame rendering (cover art, text, spectrum visualizer)
 */

#ifndef SR_RENDER_H
#define SR_RENDER_H

#include <shotaradio/shotaradio.h>
#include "sr_fft.h"
#include "sr_tempo.h"
#include <stdint.h>
#include <stdbool.h>

/* ===== Frame Buffer ===== */

typedef struct SRFrameBuffer {
    uint8_t *data;
    int width;
    int height;
    int stride;          /* Bytes per row (may include padding) */
    int channels;        /* 3 for RGB, 4 for RGBA */
} SRFrameBuffer;

/* Per-row vertical shading factors for multi-focal-point spectrum bars */
typedef struct SRBarRowShade {
    uint16_t mul;    /* 0..256 vertical brightness scale */
    uint16_t lift;   /* 0..256 top-end incandescent white lift */
    uint8_t alpha;   /* base row alpha 190..248 */
} SRBarRowShade;

/* ===== Renderer ===== */

typedef struct SRRenderer {
    /* Output frame buffer (RGBA) */
    SRFrameBuffer frame;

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
    int video_fps;

    /* Font data */
    uint8_t *font_data;
    void *font_info;      /* stbtt_fontinfo* */
    float font_scale_title;
    float font_scale_artist;
    float font_scale_album;
    float font_scale_time;
    float font_scale_hud;

    /* Pre-rendered tabular time glyph atlas ('0'-'9', ':') */
    uint8_t *time_glyphs[11];
    int time_glyph_w[11];
    int time_glyph_h[11];
    int time_glyph_xoff[11];
    int time_glyph_yoff[11];
    int time_digit_advance;
    int time_colon_advance;
    int time_ascent;

#define SR_HUD_GLYPH_COUNT 95

    /* Pre-rendered printable ASCII HUD glyph atlas (32..126) */
    uint8_t *hud_glyphs[SR_HUD_GLYPH_COUNT];
    int hud_glyph_w[SR_HUD_GLYPH_COUNT];
    int hud_glyph_h[SR_HUD_GLYPH_COUNT];
    int hud_glyph_xoff[SR_HUD_GLYPH_COUNT];
    int hud_glyph_yoff[SR_HUD_GLYPH_COUNT];
    int hud_glyph_adv[SR_HUD_GLYPH_COUNT];
    int hud_digit_adv;
    int hud_ascent;

    /* Current track raw metadata (for width-aware wrapping in cache build) */
    char track_title[256];
    char track_artist[256];
    char track_album[256];

    /* Current track visuals (pre-rendered) */
    uint8_t *cover_resized;
    int cover_size;
    uint8_t *ambient_small;
    int ambient_w;
    int ambient_h;

    /* Actual cover dimensions after aspect ratio preservation */
    int cover_actual_width;
    int cover_actual_height;
    int cover_actual_x;
    int cover_actual_y;

    /* Cached progress bar geometry */
    int prog_x;
    int prog_y;
    int prog_w;
    int prog_h;
    int time_y;
    bool prog_visible;
    int64_t cached_duration_ms;

    /* Cached visualizer geometry & LUTs */
    int cached_num_bars;
    int spec_origin_x;
    int spec_total_w;
    int spec_baseline_y;
    int spec_bar_w;
    int spec_bar_gap;
    uint32_t *bar_grad_lut;
    uint32_t elem_colors[5];
    uint32_t muted_bar_color;
    SRBarRowShade *bar_row_shade;

    /* Cached hard-edged unified element telemetry strip geometry */
    bool hud_visible;
    bool hud_show_freq;
    int hud_y;
    int hud_tick_x[4];
    int hud_freq_x[4];
    int hud_meter_x[4];
    int hud_meter_y;
    int hud_meter_w;
    int hud_meter_h;
    int hud_db_x[4];
    int hud_hp_bar_x;
    int hud_hp_bar_w;
    int hud_hp_text_x;

    /* Cached spectrogram header & 12-semitone chromagram geometry */
    bool spec_hdr_visible;
    int spec_hdr_y;
    int spec_hdr_col_x[4];
    int spec_hdr_val_x[4];
    int spec_hdr_peak_hz_x;
    int spec_hdr_cols_visible;
    int chroma_x;
    int chroma_y;
    int chroma_bar_w;
    int chroma_bar_gap;
    int chroma_bar_h;

    /* Live perceptual element telemetry */
    SRSpectrumElements elements;
    bool has_elements;
    float *bar_percussive_copy;
    int bar_perc_cap;
    int bar_perc_count;

    /* Multi-segment tempo & time signature state (minimal bouncing beat bars beside chromagram) */
    SRTempoMap tempo_map;
    double tempo_position_sec;
    bool tempo_visible;
    int tempo_anchor_right_x;
    int tempo_baseline_y;
    int tempo_max_h;
    int tempo_min_x;
    int tempo_last_seg_idx;
    int tempo_last_active;
    int tempo_last_n;
    double tempo_last_pos_sec;
    float tempo_bar_peak[SR_TEMPO_MAX_BEATS_PER_BAR];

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
 * Set target video FPS for peak-hold physics.
 *
 * @param renderer Renderer instance
 * @param fps Video frames per second
 */
void sr_renderer_set_fps(SRRenderer *renderer, int fps);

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
 * Update detected/enhanced musical element telemetry for debug display.
 *
 * @param renderer Renderer instance
 * @param elements Detected element levels and dB boosts (may be NULL)
 * @param bar_percussive Per-bar percussive share array (may be NULL)
 * @param num_bars Number of bars in bar_percussive
 */
void sr_renderer_set_elements(SRRenderer *renderer,
                              const SRSpectrumElements *elements,
                              const float *bar_percussive,
                              int num_bars);

/**
 * Set detected multi-segment tempo & meter map for the top-right kinetic beat bars.
 * Pass NULL to hide the widget for the current track.
 */
void sr_renderer_set_tempo_map(SRRenderer *renderer, const SRTempoMap *map);

/**
 * Update sub-millisecond playback timestamp for the kinetic beat bars.
 */
void sr_renderer_set_tempo_time(SRRenderer *renderer, double position_sec);

/**
 * Render a frame with the given spectrum.
 *
 * @param renderer Renderer instance
 * @param bars Spectrum bar heights (0.0 - 1.0)
 * @param num_bars Number of bars
 */
void sr_renderer_draw_frame(SRRenderer *renderer, const float *bars, int num_bars);

/**
 * Get the rendered frame as RGBA.
 *
 * @param renderer Renderer instance
 * @param rgba_data Output: RGBA frame data pointer
 * @param stride Output: Row stride in bytes
 */
void sr_renderer_get_rgba(SRRenderer *renderer,
                          const uint8_t **rgba_data,
                          int *stride);

/**
 * Get frame dimensions.
 *
 * @param renderer Renderer instance
 * @param width Output: frame width
 * @param height Output: frame height
 */
void sr_renderer_get_size(SRRenderer *renderer, int *width, int *height);

#endif /* SR_RENDER_H */
