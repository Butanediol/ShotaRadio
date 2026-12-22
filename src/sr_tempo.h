/**
 * @file sr_tempo.h
 * @brief ArrowVortex-based variable-BPM and non-4/4 meter timeline analysis
 *
 * BPM and offset detection ported from ArrowVortex (uvcat7/ArrowVortex,
 * Bram van de Wetering, GPL-3.0) with complex-domain onset detection
 * following aubio's "complex" onset method.
 */

#ifndef SR_TEMPO_H
#define SR_TEMPO_H

#include <stdbool.h>

#define SR_TEMPO_MAX_BEATS_PER_BAR 16

typedef struct SRTempoInfo {
    bool valid;

    /* Tempo & phase (absolute track timestamps in seconds for map segments) */
    double bpm;                                     /* Detected BPM */
    double offset_sec;                              /* Anchor beat timestamp (s) */
    double downbeat_sec;                            /* Anchor Beat-1 timestamp (s) */
    double bar_period_sec;                          /* Exact duration of one full visual bar (s) */
    float confidence;                               /* BPM detection confidence (0.0 - 1.0) */

    /* Time signature & metrical grouping */
    int time_sig_num;                               /* e.g. 4, 3, 6, 5, 7, 9, 11, 13 */
    int time_sig_den;                               /* 4 or 8 */
    int beats_per_bar;                              /* Visual cell count (<= SR_TEMPO_MAX_BEATS_PER_BAR) */
    bool is_compound;                               /* true for compound meters (e.g. 6/8, 9/8) */
    int group_count;                                /* Number of metrical sub-groups (1..4) */
    int group_sizes[4];                             /* Cell count per group (sums to beats_per_bar) */
    float beat_weights[SR_TEMPO_MAX_BEATS_PER_BAR]; /* Accent weight per cell (0..1, [0] == 1.0) */
    float meter_confidence;                         /* Time signature confidence (0.0 - 1.0) */
} SRTempoInfo;

typedef struct SRTempoSegment {
    double start_sec;
    double end_sec;
    SRTempoInfo info;
} SRTempoSegment;

typedef struct SRTempoMap {
    bool valid;
    SRTempoSegment *segments;
    int count;
    double duration_sec;
    double min_bpm;
    double max_bpm;
    float ref_rms_db; /* 90th-percentile short-term RMS loudness (dBFS) for adaptive visual scaling */
} SRTempoMap;

/**
 * Analyze mono float PCM samples into a multi-segment variable-BPM / variable-meter map.
 */
bool sr_tempo_map_analyze_pcm(const float *mono_samples, int num_frames,
                              int sample_rate, SRTempoMap *out_map);

/**
 * Decode an audio file (up to 600s, mono 44.1 kHz float) via FFmpeg and build a tempo map.
 */
bool sr_tempo_map_analyze_file(const char *filepath, SRTempoMap *out_map);

/**
 * Free all heap memory owned by a tempo map (safe to call on zeroed or NULL map).
 */
void sr_tempo_map_free(SRTempoMap *map);

/**
 * Deep-copy a tempo map from src to dst (frees existing dst contents first).
 */
bool sr_tempo_map_copy(SRTempoMap *dst, const SRTempoMap *src);

/**
 * Look up the active tempo/meter segment at time_sec (clamped at boundaries).
 * Returns NULL if the map is invalid or empty.
 */
const SRTempoSegment *sr_tempo_map_segment_at(const SRTempoMap *map,
                                              double time_sec,
                                              int *out_index);

/**
 * Single-tempo compatibility wrappers (return the first segment of the analyzed map).
 */
bool sr_tempo_analyze_pcm(const float *mono_samples, int num_frames,
                          int sample_rate, SRTempoInfo *out_info);
bool sr_tempo_analyze_file(const char *filepath, SRTempoInfo *out_info);

#endif /* SR_TEMPO_H */
