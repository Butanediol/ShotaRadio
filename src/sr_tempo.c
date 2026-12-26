/**
 * @file sr_tempo.c
 * @brief ArrowVortex-based variable-BPM and non-4/4 meter timeline analysis
 *
 * Portions of the tempo & offset detector (Stages A & B) are ported from:
 *   - ArrowVortex (https://github.com/uvcat7/ArrowVortex) by Bram van de Wetering
 *     and contributors (GNU General Public License v3.0)
 *   - aubio complex-domain onset detection (Paul Brossier, GPL-3.0)
 */

#include "sr_tempo.h"
#include "sr_utils.h"

#include <fftw3.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Analysis target sample rate & cap matching ArrowVortex defaults */
#define TARGET_SR 44100
#define MAX_ANALYZE_SECONDS 600
#define INIT_ALLOC_SECONDS 30

/* Onset detector constants (ArrowVortex FindOnsets.cpp + aubio "complex") */
#define ONSET_HOP_SIZE 256
#define ONSET_WIN_SIZE (ONSET_HOP_SIZE * 4)   /* 1024 */
#define ONSET_NBINS (ONSET_WIN_SIZE / 2 + 1)  /* 513 */
#define ONSET_THRESHOLD 0.15f
#define ONSET_SILENCE_DB -70.0f
#define ONSET_MINIOI_SEC 0.050
#define ONSET_DELAY_HOPS 4.6f
#define PP_WIN_POST 5
#define PP_WIN_PRE 1
#define PP_HIST_LEN (PP_WIN_POST + PP_WIN_PRE + 1) /* 7 */

/* ArrowVortex FindTempo.cpp constants */
#define AV_MIN_BPM 89.0
#define AV_MAX_BPM 205.0
#define AV_INTERVAL_DELTA 10
#define AV_INTERVAL_DOWNSAMPLE 3

/* Variable-BPM sliding window parameters */
#define TEMPO_WIN_SEC 10.0
#define TEMPO_STEP_SEC 2.5
#define TEMPO_MIN_TRACK_SEC 18.0
#define TEMPO_MIN_REGION_WINS 3
#define TEMPO_CLUSTER_TOL 0.025

/* Chroma FFT size for beat-level harmonic change detection */
#define CHROMA_FFT_SIZE 4096

/* Sliding meter-change parameters */
#define METER_MIN_CONF 0.42f

typedef struct SROnset {
    int pos;
    double strength;
} SROnset;

typedef struct SROnsetArray {
    SROnset *data;
    int count;
    int cap;
} SROnsetArray;

typedef struct SRHopFeatures {
    float *odf;
    float *low_energy;
    float *low_flux;
    float *mid_flux;
    float *high_flux;
    float *sub_power;  /* 35-120 Hz power sum */
    float *bass_power; /* 120-250 Hz power sum */
    float *mid_power;  /* 250-2500 Hz power sum */
    float *high_power; /* 2500-10000 Hz power sum */
    int count;
} SRHopFeatures;

typedef struct SRTempoResult {
    double bpm;
    double offset;
    double fitness;
} SRTempoResult;

typedef struct SRGapData {
    const SROnset *onsets;
    int *wrapped_pos;
    double *wrapped_onsets;
    double *window;
    int buffer_size;
    int num_onsets;
    int window_size;
    int downsample;
} SRGapData;

typedef struct SRIntervalTester {
    int min_interval;
    int max_interval;
    int num_intervals;
    int samplerate;
    int num_onsets;
    const SROnset *onsets;
    double *fitness;
    double coefs[4];
    double x_mid;
    double x_half_span;
} SRIntervalTester;

typedef struct SRBpmRegion {
    int start_win;
    int end_win; /* exclusive */
    double bpm;
    double start_sec;
    double end_sec;
} SRBpmRegion;

typedef struct SRBeatFeatures {
    float *low;
    float *mid;
    float *odf;
    float *harm;
    float *duple;
    float *triplet;
    float *db_L;
    float *db_B;
    float *db_M;
    float *db_H;
    float *beat_power;
    float (*chroma)[12];
    double *beat_times; /* Optional arbitrary beat timestamps (NULL if uniform grid) */
    int num_beats;
    double first_beat_sec;
    double spb;
} SRBeatFeatures;

typedef struct SRMeterResult {
    int sig_num;
    int sig_den;
    bool is_compound;
    bool is_dotted_q_68;
    int split_first;
    int downbeat_phase;
    float confidence;
    double score;
} SRMeterResult;

/* ===== Small Utilities ===== */

static inline double clampd(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float clampf_t(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double median_double_3(double a, double b, double c) {
    if (a > b) { double t = a; a = b; b = t; }
    if (b > c) { double t = b; b = c; c = t; }
    if (a > b) { double t = a; a = b; b = t; }
    return b;
}

static bool onset_array_push(SROnsetArray *arr, int pos, double strength) {
    if (arr->count >= arr->cap) {
        int new_cap = (arr->cap == 0) ? 512 : arr->cap * 2;
        SROnset *tmp = realloc(arr->data, (size_t)new_cap * sizeof(SROnset));
        if (!tmp) return false;
        arr->data = tmp;
        arr->cap = new_cap;
    }
    arr->data[arr->count].pos = pos;
    arr->data[arr->count].strength = strength;
    arr->count++;
    return true;
}

static void hop_features_free(SRHopFeatures *hf) {
    free(hf->odf);
    free(hf->low_energy);
    free(hf->low_flux);
    free(hf->mid_flux);
    free(hf->high_flux);
    free(hf->sub_power);
    free(hf->bass_power);
    free(hf->mid_power);
    free(hf->high_power);
    memset(hf, 0, sizeof(*hf));
}

static void beat_features_free(SRBeatFeatures *bf) {
    free(bf->low);
    free(bf->mid);
    free(bf->odf);
    free(bf->harm);
    free(bf->duple);
    free(bf->triplet);
    free(bf->db_L);
    free(bf->db_B);
    free(bf->db_M);
    free(bf->db_H);
    free(bf->beat_power);
    free(bf->chroma);
    free(bf->beat_times);
    memset(bf, 0, sizeof(*bf));
}

/* Compute 90th-percentile active 100ms RMS loudness in dBFS */
static float compute_ref_rms_db(const float *samples, int num_frames, int sample_rate) {
    if (!samples || sample_rate <= 0 || num_frames < sample_rate / 10) {
        return -14.0f;
    }
    int block = sample_rate / 10;
    int hist[61] = {0}; /* bins for -60..0 dB */
    int active = 0;

    for (int off = 0; off + block <= num_frames; off += block) {
        double sum = 0.0;
        for (int i = 0; i < block; i++) {
            double s = (double)samples[off + i];
            sum += s * s;
        }
        double rms = sqrt(sum / (double)block);
        if (rms < 1e-6) continue;
        double db = 20.0 * log10(rms);
        if (db < -55.0) continue;
        int bin = (int)lround(db) + 60;
        if (bin < 0) bin = 0;
        if (bin > 60) bin = 60;
        hist[bin]++;
        active++;
    }

    if (active < 3) return -14.0f;

    int target = (int)ceil((double)active * 0.90);
    int acc = 0;
    for (int bin = 0; bin <= 60; bin++) {
        acc += hist[bin];
        if (acc >= target) {
            return (float)(bin - 60);
        }
    }
    return -14.0f;
}

static float slice_rms_db(const float *samples, int num_frames, int s0, int s1) {
    if (!samples || num_frames <= 0) return -120.0f;
    if (s0 < 0) s0 = 0;
    if (s1 > num_frames) s1 = num_frames;
    if (s1 <= s0) return -120.0f;
    double sum = 0.0;
    int n = s1 - s0;
    for (int i = s0; i < s1; i++) {
        double v = (double)samples[i];
        sum += v * v;
    }
    double rms = sqrt(sum / (double)n);
    return (float)(20.0 * log10(rms + 1e-12));
}

static int compare_float_asc(const void *a, const void *b) {
    float fa = *(const float *)a;
    float fb = *(const float *)b;
    if (fa < fb) return -1;
    if (fa > fb) return 1;
    return 0;
}

static float float_median_qsort(const float *src, int n, float *scratch) {
    if (n <= 0) return 0.0f;
    memcpy(scratch, src, (size_t)n * sizeof(float));
    qsort(scratch, (size_t)n, sizeof(float), compare_float_asc);
    if ((n & 1) == 1) return scratch[n / 2];
    return 0.5f * (scratch[n / 2 - 1] + scratch[n / 2]);
}

static void robust_zscore(const float *src, float *dst, int n, float *scratch) {
    if (n <= 0) return;
    if (n == 1) { dst[0] = 0.0f; return; }
    float med = float_median_qsort(src, n, scratch);
    for (int i = 0; i < n; i++) {
        scratch[i] = fabsf(src[i] - med);
    }
    qsort(scratch, (size_t)n, sizeof(float), compare_float_asc);
    float mad = ((n & 1) == 1) ? scratch[n / 2] : (0.5f * (scratch[n / 2 - 1] + scratch[n / 2]));
    float scale = 1.4826f * mad + 1e-6f;
    for (int i = 0; i < n; i++) {
        float z = (src[i] - med) / scale;
        dst[i] = clampf_t(z, -3.0f, 3.0f);
    }
}

static inline float sigmoid_f(float x) {
    return 1.0f / (1.0f + expf(-clampf_t(x, -12.0f, 12.0f)));
}

static float float_median(float *vals, int n) {
    if (n <= 0) return 0.0f;
    for (int i = 1; i < n; i++) {
        float key = vals[i];
        int j = i - 1;
        while (j >= 0 && vals[j] > key) {
            vals[j + 1] = vals[j];
            j--;
        }
        vals[j + 1] = key;
    }
    if ((n & 1) == 1) {
        return vals[n / 2];
    }
    return 0.5f * (vals[n / 2 - 1] + vals[n / 2]);
}

static bool map_push_segment(SRTempoSegment **segs, int *count, int *cap,
                             const SRTempoSegment *seg) {
    if (*count >= *cap) {
        int new_cap = (*cap == 0) ? 4 : (*cap * 2);
        SRTempoSegment *tmp = realloc(*segs, (size_t)new_cap * sizeof(SRTempoSegment));
        if (!tmp) return false;
        *segs = tmp;
        *cap = new_cap;
    }
    (*segs)[*count] = *seg;
    (*count)++;
    return true;
}

/* ===== Stage A: Complex-Domain Onset Detection (aubio "complex") ===== */

static void biquad_filter_inplace(float *buf, int n) {
    const double b0 = 0.15998789;
    const double b1 = 0.31997577;
    const double b2 = 0.15998789;
    const double a1 = 0.23484048;
    const double a2 = 0.0;
    double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
    for (int i = 0; i < n; i++) {
        double x = (double)buf[i];
        double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        buf[i] = (float)y;
    }
}

static void biquad_filtfilt(float *buf, float *scratch, int n) {
    biquad_filter_inplace(buf, n);
    for (int i = 0; i < n; i++) {
        scratch[i] = buf[n - 1 - i];
    }
    biquad_filter_inplace(scratch, n);
    for (int i = 0; i < n; i++) {
        buf[i] = scratch[n - 1 - i];
    }
}

static bool frame_is_silent(const float *samples, int n, float silence_db) {
    double sum = 0.0;
    for (int i = 0; i < n; i++) {
        double s = (double)samples[i];
        sum += s * s;
    }
    double db = 10.0 * log10(sum / (double)n + 1e-20);
    return db < (double)silence_db;
}

static bool find_onsets(const float *samples, int samplerate, int num_frames,
                        SROnsetArray *out_onsets, SRHopFeatures *out_hf) {
    memset(out_onsets, 0, sizeof(*out_onsets));
    memset(out_hf, 0, sizeof(*out_hf));

    if (num_frames < ONSET_WIN_SIZE) return false;

    int num_hops = (num_frames - ONSET_HOP_SIZE) / ONSET_HOP_SIZE + 1;
    if (num_hops < PP_HIST_LEN + 2) return false;

    out_hf->odf = calloc((size_t)num_hops, sizeof(float));
    out_hf->low_energy = calloc((size_t)num_hops, sizeof(float));
    out_hf->low_flux = calloc((size_t)num_hops, sizeof(float));
    out_hf->mid_flux = calloc((size_t)num_hops, sizeof(float));
    out_hf->high_flux = calloc((size_t)num_hops, sizeof(float));
    out_hf->sub_power = calloc((size_t)num_hops, sizeof(float));
    out_hf->bass_power = calloc((size_t)num_hops, sizeof(float));
    out_hf->mid_power = calloc((size_t)num_hops, sizeof(float));
    out_hf->high_power = calloc((size_t)num_hops, sizeof(float));
    if (!out_hf->odf || !out_hf->low_energy || !out_hf->low_flux ||
        !out_hf->mid_flux || !out_hf->high_flux ||
        !out_hf->sub_power || !out_hf->bass_power ||
        !out_hf->mid_power || !out_hf->high_power) {
        hop_features_free(out_hf);
        return false;
    }
    out_hf->count = num_hops;

    float *fft_in = fftwf_alloc_real(ONSET_WIN_SIZE);
    fftwf_complex *fft_out = fftwf_alloc_complex(ONSET_NBINS);
    float *window = malloc((size_t)ONSET_WIN_SIZE * sizeof(float));
    float *ring = calloc((size_t)ONSET_WIN_SIZE, sizeof(float));
    float *norm = calloc((size_t)ONSET_NBINS, sizeof(float));
    float *phas = calloc((size_t)ONSET_NBINS, sizeof(float));
    float *oldmag = calloc((size_t)ONSET_NBINS, sizeof(float));
    float *raw_oldmag = calloc((size_t)ONSET_NBINS, sizeof(float));
    float *theta1 = calloc((size_t)ONSET_NBINS, sizeof(float));
    float *theta2 = calloc((size_t)ONSET_NBINS, sizeof(float));
    float *whitening_peak = calloc((size_t)ONSET_NBINS, sizeof(float));

    if (!fft_in || !fft_out || !window || !ring || !norm || !phas ||
        !oldmag || !raw_oldmag || !theta1 || !theta2 || !whitening_peak) {
        fftwf_free(fft_in);
        fftwf_free(fft_out);
        free(window);
        free(ring);
        free(norm);
        free(phas);
        free(oldmag);
        free(raw_oldmag);
        free(theta1);
        free(theta2);
        free(whitening_peak);
        hop_features_free(out_hf);
        return false;
    }

    fftwf_plan plan = fftwf_plan_dft_r2c_1d(ONSET_WIN_SIZE, fft_in, fft_out, FFTW_ESTIMATE);
    if (!plan) {
        fftwf_free(fft_in);
        fftwf_free(fft_out);
        free(window);
        free(ring);
        free(norm);
        free(phas);
        free(oldmag);
        free(raw_oldmag);
        free(theta1);
        free(theta2);
        free(whitening_peak);
        hop_features_free(out_hf);
        return false;
    }

    for (int i = 0; i < ONSET_WIN_SIZE; i++) {
        window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)ONSET_WIN_SIZE));
    }

    const float relax_time = 250.0f;
    const float wh_floor = 1e-4f;
    const float r_decay = powf(0.001f, ((float)ONSET_HOP_SIZE / (float)samplerate) / relax_time);
    for (int j = 0; j < ONSET_NBINS; j++) {
        whitening_peak[j] = wh_floor;
    }

    const float bin_hz = (float)samplerate / (float)ONSET_WIN_SIZE;
    int b_low_lo = (int)floorf(30.0f / bin_hz);
    int b_low_hi = (int)ceilf(180.0f / bin_hz);
    int b_mid_lo = (int)floorf(200.0f / bin_hz);
    int b_mid_hi = (int)ceilf(2500.0f / bin_hz);
    int b_hi_lo = (int)floorf(3500.0f / bin_hz);
    int b_hi_hi = (int)ceilf(12000.0f / bin_hz);
    if (b_low_lo < 1) b_low_lo = 1;
    if (b_low_hi >= ONSET_NBINS) b_low_hi = ONSET_NBINS - 1;
    if (b_mid_lo < 1) b_mid_lo = 1;
    if (b_mid_hi >= ONSET_NBINS) b_mid_hi = ONSET_NBINS - 1;
    if (b_hi_lo < 1) b_hi_lo = 1;
    if (b_hi_hi >= ONSET_NBINS) b_hi_hi = ONSET_NBINS - 1;

    /* 4 downbeat separation bands: L (35-120), B (120-250), M (250-2500), H (2500-10000) */
    int p_sub_lo = (int)floorf(35.0f / bin_hz);
    int p_sub_hi = (int)ceilf(120.0f / bin_hz);
    int p_bas_lo = p_sub_hi + 1;
    int p_bas_hi = (int)ceilf(250.0f / bin_hz);
    int p_mid_lo = p_bas_hi + 1;
    int p_mid_hi = (int)ceilf(2500.0f / bin_hz);
    int p_hi_lo  = p_mid_hi + 1;
    int p_hi_hi  = (int)ceilf(10000.0f / bin_hz);
    if (p_sub_lo < 1) p_sub_lo = 1;
    if (p_sub_hi >= ONSET_NBINS) p_sub_hi = ONSET_NBINS - 1;
    if (p_bas_hi >= ONSET_NBINS) p_bas_hi = ONSET_NBINS - 1;
    if (p_mid_hi >= ONSET_NBINS) p_mid_hi = ONSET_NBINS - 1;
    if (p_hi_hi >= ONSET_NBINS) p_hi_hi = ONSET_NBINS - 1;

    float onset_keep[PP_HIST_LEN] = {0};
    float onset_proc[PP_HIST_LEN] = {0};
    float scratch[PP_HIST_LEN] = {0};
    float onset_peek[3] = {0};
    const int minioi = (int)(ONSET_MINIOI_SEC * (double)samplerate + 0.5);
    const int delay = (int)(ONSET_DELAY_HOPS * (float)ONSET_HOP_SIZE);
    int last_onset = 0;
    const int half_win = ONSET_WIN_SIZE / 2;

    for (int hop = 0; hop < num_hops; hop++) {
        int sample_pos = hop * ONSET_HOP_SIZE;
        const float *in_hop = samples + sample_pos;

        memmove(ring, ring + ONSET_HOP_SIZE,
                (size_t)(ONSET_WIN_SIZE - ONSET_HOP_SIZE) * sizeof(float));
        memcpy(ring + (ONSET_WIN_SIZE - ONSET_HOP_SIZE), in_hop,
               (size_t)ONSET_HOP_SIZE * sizeof(float));

        for (int i = 0; i < half_win; i++) {
            float v0 = ring[i] * window[i];
            float v1 = ring[i + half_win] * window[i + half_win];
            fft_in[i] = v1;
            fft_in[i + half_win] = v0;
        }

        fftwf_execute(plan);

        float low_e = 0.0f;
        float low_f = 0.0f;
        float mid_f = 0.0f;
        float hi_f = 0.0f;
        float p_sub = 0.0f, p_bas = 0.0f, p_mid = 0.0f, p_hi = 0.0f;

        for (int j = 0; j < ONSET_NBINS; j++) {
            float re = fft_out[j][0];
            float im = fft_out[j][1];
            float pow_j = re * re + im * im;
            float mag = sqrtf(pow_j);
            float ph = atan2f(im, re);

            if (j >= p_sub_lo && j <= p_sub_hi) p_sub += pow_j;
            else if (j >= p_bas_lo && j <= p_bas_hi) p_bas += pow_j;
            else if (j >= p_mid_lo && j <= p_mid_hi) p_mid += pow_j;
            else if (j >= p_hi_lo  && j <= p_hi_hi)  p_hi  += pow_j;

            float diff = mag - raw_oldmag[j];
            if (j >= b_low_lo && j <= b_low_hi) {
                low_e += pow_j;
                if (diff > 0.0f) low_f += diff;
            }
            if (j >= b_mid_lo && j <= b_mid_hi) {
                if (diff > 0.0f) mid_f += diff;
            }
            if (j >= b_hi_lo && j <= b_hi_hi) {
                if (diff > 0.0f) hi_f += diff;
            }
            raw_oldmag[j] = mag;

            float peak = whitening_peak[j] * r_decay;
            if (peak < wh_floor) peak = wh_floor;
            if (mag > peak) peak = mag;
            whitening_peak[j] = peak;
            float wmag = mag / peak;

            norm[j] = logf(1.0f + wmag);
            phas[j] = ph;
        }

        float odf = 0.0f;
        for (int j = 0; j < ONSET_NBINS; j++) {
            float dev = 2.0f * theta1[j] - theta2[j];
            float r1 = oldmag[j];
            float r2 = norm[j];
            float d2 = r1 * r1 + r2 * r2 - 2.0f * r1 * r2 * cosf(dev - phas[j]);
            odf += sqrtf(fabsf(d2));
            theta2[j] = theta1[j];
            theta1[j] = phas[j];
            oldmag[j] = r2;
        }

        out_hf->odf[hop] = odf;
        out_hf->low_energy[hop] = sqrtf(low_e);
        out_hf->low_flux[hop] = low_f;
        out_hf->mid_flux[hop] = mid_f;
        out_hf->high_flux[hop] = hi_f;
        out_hf->sub_power[hop] = p_sub;
        out_hf->bass_power[hop] = p_bas;
        out_hf->mid_power[hop] = p_mid;
        out_hf->high_power[hop] = p_hi;

        for (int k = 0; k < PP_HIST_LEN - 1; k++) {
            onset_keep[k] = onset_keep[k + 1];
        }
        onset_keep[PP_HIST_LEN - 1] = odf;
        memcpy(onset_proc, onset_keep, sizeof(onset_proc));

        biquad_filtfilt(onset_proc, scratch, PP_HIST_LEN);

        float mean = 0.0f;
        for (int k = 0; k < PP_HIST_LEN; k++) {
            mean += onset_proc[k];
        }
        mean /= (float)PP_HIST_LEN;

        memcpy(scratch, onset_proc, sizeof(scratch));
        float med = float_median(scratch, PP_HIST_LEN);

        onset_peek[0] = onset_peek[1];
        onset_peek[1] = onset_peek[2];
        onset_peek[2] = onset_proc[PP_WIN_POST] - med - mean * ONSET_THRESHOLD;

        float isonset = 0.0f;
        if (onset_peek[1] > onset_peek[0] &&
            onset_peek[1] > onset_peek[2] &&
            onset_peek[1] > 0.0f) {
            float s0 = onset_peek[0];
            float s1 = onset_peek[1];
            float s2 = onset_peek[2];
            float denom = s0 - 2.0f * s1 + s2;
            float delta = 0.0f;
            if (fabsf(denom) > 1e-12f) {
                delta = 0.5f * (s0 - s2) / denom;
                delta = clampf_t(delta, -0.5f, 0.5f);
            }
            isonset = 1.0f + delta;
        }

        if (isonset > 0.0f) {
            if (!frame_is_silent(in_hop, ONSET_HOP_SIZE, ONSET_SILENCE_DB)) {
                int new_onset = sample_pos + (int)lround((double)(isonset * (float)ONSET_HOP_SIZE));
                if (last_onset + minioi < new_onset) {
                    if (!(last_onset > 0 && delay > new_onset)) {
                        last_onset = (delay > new_onset) ? delay : new_onset;
                        int pos = last_onset - delay;
                        if (pos >= 0 && pos < num_frames) {
                            onset_array_push(out_onsets, pos, 1.0);
                        }
                    }
                }
            }
        } else if (sample_pos <= delay) {
            if (!frame_is_silent(in_hop, ONSET_HOP_SIZE, ONSET_SILENCE_DB)) {
                int new_onset = sample_pos;
                if (sample_pos == 0 || last_onset + minioi < new_onset) {
                    last_onset = sample_pos + delay;
                    int pos = last_onset - delay;
                    if (pos >= 0 && pos < num_frames) {
                        onset_array_push(out_onsets, pos, 1.0);
                    }
                }
            }
        }
    }

    /* Keep raw uniform strength=1.0 on onsets; reweight a copy when running global FindTempo */
    fftwf_destroy_plan(plan);
    fftwf_free(fft_in);
    fftwf_free(fft_out);
    free(window);
    free(ring);
    free(norm);
    free(phas);
    free(oldmag);
    free(raw_oldmag);
    free(theta1);
    free(theta2);
    free(whitening_peak);

    return true;
}

static SROnset *copy_onsets_slice(const SROnset *all, int all_count,
                                  int start_sample, int end_sample,
                                  const float *samples_for_intro_reweight,
                                  int num_frames, bool reweight_intro,
                                  int *out_count) {
    int i0 = 0;
    while (i0 < all_count && all[i0].pos < start_sample) i0++;
    int i1 = i0;
    while (i1 < all_count && all[i1].pos < end_sample) i1++;

    int n = i1 - i0;
    *out_count = n;
    if (n <= 0) return NULL;

    SROnset *slice = malloc((size_t)n * sizeof(SROnset));
    if (!slice) {
        *out_count = 0;
        return NULL;
    }

    for (int i = 0; i < n; i++) {
        slice[i].pos = all[i0 + i].pos - start_sample;
        slice[i].strength = 1.0;
    }

    if (reweight_intro && samples_for_intro_reweight) {
        int reweight_n = (n < 100) ? n : 100;
        for (int i = 0; i < reweight_n; i++) {
            int abs_pos = all[i0 + i].pos;
            int a = abs_pos - 100;
            int b = abs_pos + 100;
            if (a < 0) a = 0;
            if (b > num_frames) b = num_frames;
            double v = 0.0;
            for (int j = a; j < b; j++) {
                v += fabs((double)samples_for_intro_reweight[j]);
            }
            int span = (b - a > 1) ? (b - a) : 1;
            slice[i].strength = v / (double)span;
        }
    }

    return slice;
}

/* ===== Stage B: ArrowVortex FindTempo Algorithm ===== */

static void create_hamming_window(double *out, int n) {
    if (n <= 1) {
        if (n == 1) out[0] = 1.0;
        return;
    }
    const double t = 2.0 * M_PI / (double)(n - 1);
    for (int i = 0; i < n; i++) {
        out[i] = 0.54 - 0.46 * cos((double)i * t);
    }
}

static void normalize_fitness(double *fitness, const SRIntervalTester *test, double interval) {
    double u = (interval - test->x_mid) / test->x_half_span;
    double u2 = u * u;
    double u3 = u2 * u;
    *fitness -= test->coefs[0] + test->coefs[1] * u + test->coefs[2] * u2 + test->coefs[3] * u3;
}

static bool solve_4x4(double a[4][5], double out[4]) {
    for (int col = 0; col < 4; col++) {
        int pivot = col;
        double max_abs = fabs(a[col][col]);
        for (int r = col + 1; r < 4; r++) {
            double v = fabs(a[r][col]);
            if (v > max_abs) {
                max_abs = v;
                pivot = r;
            }
        }
        if (max_abs < 1e-18) return false;
        if (pivot != col) {
            for (int c = col; c < 5; c++) {
                double tmp = a[col][c];
                a[col][c] = a[pivot][c];
                a[pivot][c] = tmp;
            }
        }
        double diag = a[col][col];
        for (int r = col + 1; r < 4; r++) {
            double factor = a[r][col] / diag;
            a[r][col] = 0.0;
            for (int c = col + 1; c < 5; c++) {
                a[r][c] -= factor * a[col][c];
            }
        }
    }
    for (int r = 3; r >= 0; r--) {
        double sum = a[r][4];
        for (int c = r + 1; c < 4; c++) {
            sum -= a[r][c] * out[c];
        }
        out[r] = sum / a[r][r];
    }
    return true;
}

static bool polyfit_cubic(SRIntervalTester *test) {
    double s[7] = {0};
    double rhs[4] = {0};
    int count = 0;

    test->x_mid = 0.5 * (double)(test->min_interval + test->max_interval);
    test->x_half_span = 0.5 * (double)(test->max_interval - test->min_interval);
    if (test->x_half_span < 1.0) test->x_half_span = 1.0;

    for (int i = 0; i < test->num_intervals; i += AV_INTERVAL_DELTA) {
        double y = test->fitness[i];
        if (y == 0.0) continue;
        double x = (double)(test->min_interval + i);
        double u = (x - test->x_mid) / test->x_half_span;
        double p = 1.0;
        for (int k = 0; k < 7; k++) {
            s[k] += p;
            if (k < 4) rhs[k] += p * y;
            p *= u;
        }
        count++;
    }

    if (count < 4) {
        memset(test->coefs, 0, sizeof(test->coefs));
        return false;
    }

    double mat[4][5];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            mat[r][c] = s[r + c];
        }
        mat[r][4] = rhs[r];
    }

    if (!solve_4x4(mat, test->coefs)) {
        memset(test->coefs, 0, sizeof(test->coefs));
        return false;
    }
    return true;
}

static bool gap_data_init(SRGapData *gd, int buffer_size, int downsample,
                          int samplerate, int num_onsets, const SROnset *onsets) {
    memset(gd, 0, sizeof(*gd));
    gd->onsets = onsets;
    gd->num_onsets = num_onsets;
    gd->downsample = downsample;
    gd->buffer_size = buffer_size;

    int base_win = (int)lround(2048.0 * (double)samplerate / 44100.0);
    gd->window_size = base_win >> downsample;
    if (gd->window_size < 16) gd->window_size = 16;
    if (gd->window_size > buffer_size) gd->window_size = buffer_size;

    gd->window = malloc((size_t)gd->window_size * sizeof(double));
    gd->wrapped_pos = malloc((size_t)num_onsets * sizeof(int));
    gd->wrapped_onsets = calloc((size_t)buffer_size, sizeof(double));
    if (!gd->window || !gd->wrapped_pos || !gd->wrapped_onsets) {
        free(gd->window);
        free(gd->wrapped_pos);
        free(gd->wrapped_onsets);
        memset(gd, 0, sizeof(*gd));
        return false;
    }
    create_hamming_window(gd->window, gd->window_size);
    return true;
}

static void gap_data_free(SRGapData *gd) {
    free(gd->window);
    free(gd->wrapped_pos);
    free(gd->wrapped_onsets);
    memset(gd, 0, sizeof(*gd));
}

static double gap_confidence(const SRGapData *gd, int gap_pos, int interval) {
    if (interval <= 0) return 0.0;
    int win_size = gd->window_size;
    if (win_size > interval) win_size = interval;
    int half = win_size / 2;
    const double *window = gd->window;
    const double *wrapped = gd->wrapped_onsets;
    double area = 0.0;

    int begin = gap_pos - half;
    int end = begin + win_size;

    if (begin < 0) {
        int wrapped_begin = begin + interval;
        for (int i = wrapped_begin; i < interval; i++) {
            area += wrapped[i] * window[i - wrapped_begin];
        }
        begin = 0;
    }
    if (end > interval) {
        int wrapped_end = end - interval;
        int idx_offset = win_size - wrapped_end;
        for (int i = 0; i < wrapped_end; i++) {
            area += wrapped[i] * window[i + idx_offset];
        }
        end = interval;
    }
    for (int i = begin; i < end; i++) {
        int widx = i - (gap_pos - half);
        if (widx >= 0 && widx < win_size) {
            area += wrapped[i] * window[widx];
        }
    }
    return area;
}

static double get_confidence_for_interval(SRGapData *gd, int interval) {
    int ds = gd->downsample;
    int num_onsets = gd->num_onsets;
    int reduced = interval >> ds;
    if (reduced <= 1) return 0.0;
    if (reduced > gd->buffer_size) reduced = gd->buffer_size;

    memset(gd->wrapped_onsets, 0, (size_t)reduced * sizeof(double));
    for (int i = 0; i < num_onsets; i++) {
        int pos = (gd->onsets[i].pos % interval) >> ds;
        if (pos < 0) pos = 0;
        if (pos >= reduced) pos = reduced - 1;
        gd->wrapped_pos[i] = pos;
        gd->wrapped_onsets[pos] += gd->onsets[i].strength;
    }

    double highest = 0.0;
    int half = reduced / 2;
    for (int i = 0; i < num_onsets; i++) {
        int pos = gd->wrapped_pos[i];
        double conf = gap_confidence(gd, pos, reduced);
        int off_pos = (pos + half) % reduced;
        conf += gap_confidence(gd, off_pos, reduced) * 0.5;
        if (conf > highest) highest = conf;
    }
    return highest;
}

static double get_confidence_for_bpm_raw(SRGapData *gd, int samplerate, double bpm) {
    double intervalf = (double)samplerate * 60.0 / bpm;
    int interval = (int)(intervalf + 0.5);
    if (interval <= 1 || interval > gd->buffer_size) return 0.0;

    memset(gd->wrapped_onsets, 0, (size_t)interval * sizeof(double));
    for (int i = 0; i < gd->num_onsets; i++) {
        int pos = (int)fmod((double)gd->onsets[i].pos, intervalf);
        if (pos < 0) pos = 0;
        if (pos >= interval) pos = interval - 1;
        gd->wrapped_pos[i] = pos;
        gd->wrapped_onsets[pos] += gd->onsets[i].strength;
    }

    double highest = 0.0;
    int half = interval / 2;
    for (int i = 0; i < gd->num_onsets; i++) {
        int pos = gd->wrapped_pos[i];
        double conf = gap_confidence(gd, pos, interval);
        int off_pos = (pos + half) % interval;
        conf += gap_confidence(gd, off_pos, interval) * 0.5;
        if (conf > highest) highest = conf;
    }
    return highest;
}

static double get_confidence_for_bpm(SRGapData *gd, const SRIntervalTester *test, double bpm) {
    double highest = get_confidence_for_bpm_raw(gd, test->samplerate, bpm);
    double intervalf = (double)test->samplerate * 60.0 / bpm;
    normalize_fitness(&highest, test, intervalf);
    return highest;
}

static double score_bpm_on_onsets(const SROnset *onsets, int num_onsets,
                                  int samplerate, double bpm) {
    if (num_onsets < 4 || bpm <= 0.0) return 0.0;
    int buf = (int)((double)samplerate * 60.0 / bpm + 4.0);
    if (buf < 32) return 0.0;
    SRGapData gd;
    if (!gap_data_init(&gd, buf, 1, samplerate, num_onsets, onsets)) {
        return 0.0;
    }
    int interval = (int)((double)samplerate * 60.0 / bpm + 0.5);
    double s = get_confidence_for_interval(&gd, interval);
    gap_data_free(&gd);
    return s;
}

static int compare_tempo_desc(const void *a, const void *b) {
    const SRTempoResult *ta = (const SRTempoResult *)a;
    const SRTempoResult *tb = (const SRTempoResult *)b;
    if (ta->fitness > tb->fitness) return -1;
    if (ta->fitness < tb->fitness) return 1;
    return 0;
}

static void stable_sort_tempo(SRTempoResult *arr, int n) {
    for (int i = 1; i < n; i++) {
        SRTempoResult key = arr[i];
        int j = i - 1;
        while (j >= 0 && compare_tempo_desc(&arr[j], &key) > 0) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

static int remove_duplicate_tempos(SRTempoResult *arr, int n) {
    for (int i = 0; i < n; i++) {
        double bpm = arr[i].bpm;
        double doubled = bpm * 2.0;
        double halved = bpm * 0.5;
        for (int j = n - 1; j > i; j--) {
            double v = arr[j].bpm;
            double d0 = fabs(v - bpm);
            double d1 = fabs(v - doubled);
            double d2 = fabs(v - halved);
            double dm = (d0 < d1) ? d0 : d1;
            if (d2 < dm) dm = d2;
            if (dm < 0.1) {
                for (int k = j; k < n - 1; k++) {
                    arr[k] = arr[k + 1];
                }
                n--;
            }
        }
    }
    return n;
}

static void round_bpm_values(SRGapData *gd, const SRIntervalTester *test,
                             SRTempoResult *arr, int n) {
    for (int i = 0; i < n; i++) {
        double rbpm = round(arr[i].bpm);
        double diff = fabs(arr[i].bpm - rbpm);
        if (diff < 0.01) {
            arr[i].bpm = rbpm;
        } else if (diff < 0.05) {
            double old_c = get_confidence_for_bpm(gd, test, arr[i].bpm);
            double cur_c = get_confidence_for_bpm(gd, test, rbpm);
            if (cur_c > old_c * 0.99) {
                arr[i].bpm = rbpm;
            }
        }
    }
}

static void compute_slopes(const float *samples, double *out, int num_frames, int samplerate) {
    memset(out, 0, (size_t)num_frames * sizeof(double));
    int wh = samplerate / 20;
    if (wh <= 0 || num_frames < wh * 2) return;

    double sum_l = 0.0, sum_r = 0.0;
    for (int i = 0, j = wh; i < wh; i++, j++) {
        sum_l += fabs((double)samples[i]);
        sum_r += fabs((double)samples[j]);
    }
    double inv_wh = 1.0 / (double)wh;
    int end = num_frames - wh;
    for (int i = wh; i < end; i++) {
        double d = (sum_r - sum_l) * inv_wh;
        out[i] = (d > 0.0) ? d : 0.0;
        double cur = fabs((double)samples[i]);
        sum_l -= fabs((double)samples[i - wh]);
        sum_l += cur;
        sum_r -= cur;
        sum_r += fabs((double)samples[i + wh]);
    }
}

static double get_base_offset_value(SRGapData *gd, int samplerate, double bpm) {
    double intervalf = (double)samplerate * 60.0 / bpm;
    int interval = (int)(intervalf + 0.5);
    if (interval <= 1) return 0.0;
    if (interval > gd->buffer_size) interval = gd->buffer_size;

    memset(gd->wrapped_onsets, 0, (size_t)interval * sizeof(double));
    for (int i = 0; i < gd->num_onsets; i++) {
        int pos = (int)fmod((double)gd->onsets[i].pos, intervalf);
        if (pos < 0) pos = 0;
        if (pos >= interval) pos = interval - 1;
        gd->wrapped_pos[i] = pos;
        gd->wrapped_onsets[pos] += 1.0;
    }

    double highest = 0.0;
    int offset_pos = 0;
    int half = interval / 2;
    for (int i = 0; i < gd->num_onsets; i++) {
        int pos = gd->wrapped_pos[i];
        double conf = gap_confidence(gd, pos, interval);
        int off_pos = (pos + half) % interval;
        conf += gap_confidence(gd, off_pos, interval) * 0.5;
        if (conf > highest) {
            highest = conf;
            offset_pos = pos;
        }
    }
    return (double)offset_pos / (double)samplerate;
}

static double adjust_for_offbeats(const float *samples, int num_frames,
                                  int samplerate, double offset, double bpm) {
    double *slopes = malloc((size_t)num_frames * sizeof(double));
    if (!slopes) return offset;

    compute_slopes(samples, slopes, num_frames, samplerate);

    double spb = 60.0 / bpm;
    double offbeat = offset + spb * 0.5;
    if (offbeat >= spb) offbeat -= spb;

    double end = (double)num_frames;
    double interval = spb * (double)samplerate;
    double pos_a = offset * (double)samplerate;
    double pos_b = offbeat * (double)samplerate;
    double sum_a = 0.0, sum_b = 0.0;

    while (pos_a < end && pos_b < end) {
        int ia = (int)pos_a;
        int ib = (int)pos_b;
        if (ia >= 0 && ia < num_frames) sum_a += slopes[ia];
        if (ib >= 0 && ib < num_frames) sum_b += slopes[ib];
        pos_a += interval;
        pos_b += interval;
    }
    free(slopes);

    return (sum_a >= sum_b) ? offset : offbeat;
}

/* Lightweight ArrowVortex BPM-only estimator for sliding windows */
static bool estimate_bpm_window(const SROnset *onsets, int num_onsets, int samplerate,
                                int coarse_step, double *out_bpm, double *out_fit) {
    if (num_onsets < 6) return false;
    if (coarse_step < 1) coarse_step = AV_INTERVAL_DELTA;

    SRIntervalTester test;
    memset(&test, 0, sizeof(test));
    test.samplerate = samplerate;
    test.num_onsets = num_onsets;
    test.onsets = onsets;
    test.min_interval = (int)((double)samplerate * 60.0 / AV_MAX_BPM + 0.5);
    test.max_interval = (int)((double)samplerate * 60.0 / AV_MIN_BPM + 0.5);
    test.num_intervals = test.max_interval - test.min_interval;
    if (test.num_intervals <= 16) return false;

    test.fitness = calloc((size_t)test.num_intervals, sizeof(double));
    if (!test.fitness) return false;

    SRGapData gd;
    if (!gap_data_init(&gd, test.max_interval, AV_INTERVAL_DOWNSAMPLE,
                       samplerate, num_onsets, onsets)) {
        free(test.fitness);
        return false;
    }

    for (int i = 0; i < test.num_intervals; i += coarse_step) {
        double c = get_confidence_for_interval(&gd, test.min_interval + i);
        test.fitness[i] = (c > 0.001) ? c : 0.001;
    }

    /* Fit cubic baseline using sampled points */
    double s[7] = {0}, rhs[4] = {0};
    int cnt = 0;
    test.x_mid = 0.5 * (double)(test.min_interval + test.max_interval);
    test.x_half_span = 0.5 * (double)(test.max_interval - test.min_interval);
    if (test.x_half_span < 1.0) test.x_half_span = 1.0;
    for (int i = 0; i < test.num_intervals; i += coarse_step) {
        double y = test.fitness[i];
        double u = ((double)(test.min_interval + i) - test.x_mid) / test.x_half_span;
        double p = 1.0;
        for (int k = 0; k < 7; k++) {
            s[k] += p;
            if (k < 4) rhs[k] += p * y;
            p *= u;
        }
        cnt++;
    }
    if (cnt >= 4) {
        double mat[4][5];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) mat[r][c] = s[r + c];
            mat[r][4] = rhs[r];
        }
        if (!solve_4x4(mat, test.coefs)) memset(test.coefs, 0, sizeof(test.coefs));
    }

    double max_f = 0.001;
    int peak_i = 0;
    for (int i = 0; i < test.num_intervals; i += coarse_step) {
        normalize_fitness(&test.fitness[i], &test, (double)(test.min_interval + i));
        if (test.fitness[i] > max_f) {
            max_f = test.fitness[i];
            peak_i = i;
        }
    }

    int begin = peak_i - coarse_step;
    int end = peak_i + coarse_step;
    if (begin < 0) begin = 0;
    if (end > test.num_intervals) end = test.num_intervals;

    int best_k = peak_i;
    double best_f = max_f;
    for (int k = begin; k < end; k++) {
        if (test.fitness[k] == 0.0) {
            double f = get_confidence_for_interval(&gd, test.min_interval + k);
            normalize_fitness(&f, &test, (double)(test.min_interval + k));
            test.fitness[k] = f;
        }
        if (test.fitness[k] > best_f) {
            best_f = test.fitness[k];
            best_k = k;
        }
    }

    gap_data_free(&gd);
    free(test.fitness);

    if (best_f <= 0.001) return false;
    double bpm = ((double)samplerate * 60.0) / (double)(best_k + test.min_interval);
    double rbpm = round(bpm);
    if (fabs(bpm - rbpm) < 0.05) bpm = rbpm;
    *out_bpm = bpm;
    *out_fit = best_f;
    return true;
}

static bool calculate_tempo(const float *samples, int num_frames, int samplerate,
                            const SROnset *onsets, int num_onsets,
                            double *out_bpm, double *out_offset, float *out_conf) {
    if (num_onsets < 4 || num_frames < samplerate * 3) return false;

    SRIntervalTester test;
    memset(&test, 0, sizeof(test));
    test.samplerate = samplerate;
    test.num_onsets = num_onsets;
    test.onsets = onsets;
    test.min_interval = (int)((double)samplerate * 60.0 / AV_MAX_BPM + 0.5);
    test.max_interval = (int)((double)samplerate * 60.0 / AV_MIN_BPM + 0.5);
    test.num_intervals = test.max_interval - test.min_interval;
    if (test.num_intervals <= 16) return false;

    test.fitness = calloc((size_t)test.num_intervals, sizeof(double));
    if (!test.fitness) return false;

    SRGapData gd;
    if (!gap_data_init(&gd, test.max_interval, AV_INTERVAL_DOWNSAMPLE,
                       samplerate, num_onsets, onsets)) {
        free(test.fitness);
        return false;
    }

    for (int i = 0; i < test.num_intervals; i += AV_INTERVAL_DELTA) {
        int interval = test.min_interval + i;
        double c = get_confidence_for_interval(&gd, interval);
        test.fitness[i] = (c > 0.001) ? c : 0.001;
    }

    polyfit_cubic(&test);
    double max_fitness = 0.001;
    for (int i = 0; i < test.num_intervals; i += AV_INTERVAL_DELTA) {
        normalize_fitness(&test.fitness[i], &test, (double)(test.min_interval + i));
        if (test.fitness[i] > max_fitness) {
            max_fitness = test.fitness[i];
        }
    }

    int num_cands = 0;
    int cand_cap = 64;
    SRTempoResult *cands = malloc((size_t)cand_cap * sizeof(SRTempoResult));
    if (!cands) {
        gap_data_free(&gd);
        free(test.fitness);
        return false;
    }

    double threshold = max_fitness * 0.4;
    for (int i = 0; i < test.num_intervals; i += AV_INTERVAL_DELTA) {
        if (test.fitness[i] > threshold) {
            int begin = i - AV_INTERVAL_DELTA;
            int end = i + AV_INTERVAL_DELTA;
            if (begin < 0) begin = 0;
            if (end > test.num_intervals) end = test.num_intervals;

            for (int k = begin; k < end; k++) {
                if (test.fitness[k] == 0.0) {
                    double f = get_confidence_for_interval(&gd, test.min_interval + k);
                    normalize_fitness(&f, &test, (double)(test.min_interval + k));
                    test.fitness[k] = (f > 0.1) ? f : 0.1;
                }
            }

            int best_k = begin;
            double best_f = 0.0;
            for (int k = begin; k < end; k++) {
                if (test.fitness[k] > best_f) {
                    best_f = test.fitness[k];
                    best_k = k;
                }
            }

            if (num_cands >= cand_cap) {
                int new_cap = cand_cap * 2;
                SRTempoResult *tmp = realloc(cands, (size_t)new_cap * sizeof(SRTempoResult));
                if (!tmp) break;
                cands = tmp;
                cand_cap = new_cap;
            }
            cands[num_cands].bpm = ((double)samplerate * 60.0) / (double)(best_k + test.min_interval);
            cands[num_cands].offset = 0.0;
            cands[num_cands].fitness = test.fitness[best_k];
            num_cands++;
        }
    }

    gap_data_free(&gd);

    if (num_cands == 0) {
        free(cands);
        free(test.fitness);
        return false;
    }

    if (!gap_data_init(&gd, test.max_interval + 1, 0, samplerate, num_onsets, onsets)) {
        free(cands);
        free(test.fitness);
        return false;
    }

    stable_sort_tempo(cands, num_cands);
    num_cands = remove_duplicate_tempos(cands, num_cands);
    round_bpm_values(&gd, &test, cands, num_cands);

    if (num_cands >= 2 && cands[1].fitness > 0.0 && cands[0].fitness / cands[1].fitness < 1.05) {
        for (int i = 0; i < num_cands; i++) {
            cands[i].fitness = get_confidence_for_bpm(&gd, &test, cands[i].bpm);
        }
        stable_sort_tempo(cands, num_cands);
    }

    if (num_cands > 3) num_cands = 3;

    double best_bpm = cands[0].bpm;
    double best_fit = cands[0].fitness;
    double fit_sum = 0.0;
    for (int i = 0; i < num_cands; i++) {
        if (cands[i].fitness > 0.0) fit_sum += cands[i].fitness;
    }

    gap_data_free(&gd);
    free(cands);
    free(test.fitness);

    if (best_fit <= 0.001 || best_bpm <= 0.0) {
        return false;
    }

    int max_int = (int)((double)samplerate * 60.0 / best_bpm + 2.0);
    if (!gap_data_init(&gd, max_int, 1, samplerate, num_onsets, onsets)) {
        return false;
    }
    double offset = get_base_offset_value(&gd, samplerate, best_bpm);
    gap_data_free(&gd);

    offset = adjust_for_offbeats(samples, num_frames, samplerate, offset, best_bpm);
    double spb = 60.0 / best_bpm;
    offset = fmod(offset, spb);
    if (offset < 0.0) offset += spb;

    *out_bpm = best_bpm;
    *out_offset = offset;
    *out_conf = (fit_sum > 0.0) ? (float)clampd(best_fit / fit_sum, 0.0, 1.0) : 0.0f;
    return true;
}

/* ===== Pass 2: Sliding-Window Variable-BPM Change-Point Detection ===== */

static bool bpms_match(double a, double b, double tol) {
    if (a <= 0.0 || b <= 0.0) return false;
    return fabs(a - b) / ((a < b) ? a : b) <= tol;
}

static bool is_octave_alias(double local_bpm, double ref_bpm) {
    return bpms_match(local_bpm, ref_bpm * 2.0, 0.035) ||
           bpms_match(local_bpm, ref_bpm * 0.5, 0.035);
}

static double refine_tempo_boundary(const SROnset *onsets, int num_onsets, int samplerate,
                                    double bpm_l, double bpm_r,
                                    double int_l_start, double int_l_end,
                                    double int_r_start, double int_r_end,
                                    double coarse_split_sec) {
    /* Estimate phase of left and right BPMs inside their respective interiors */
    int n_l = 0, n_r = 0;
    SROnset *sl = copy_onsets_slice(onsets, num_onsets,
                                    (int)(int_l_start * samplerate), (int)(int_l_end * samplerate),
                                    NULL, 0, false, &n_l);
    SROnset *sr_slice = copy_onsets_slice(onsets, num_onsets,
                                          (int)(int_r_start * samplerate), (int)(int_r_end * samplerate),
                                          NULL, 0, false, &n_r);
    if (!sl || n_l < 4 || !sr_slice || n_r < 4) {
        free(sl);
        free(sr_slice);
        return coarse_split_sec;
    }

    int buf_l = (int)((double)samplerate * 60.0 / bpm_l + 4.0);
    int buf_r = (int)((double)samplerate * 60.0 / bpm_r + 4.0);
    SRGapData gdl, gdr;
    if (!gap_data_init(&gdl, buf_l, 1, samplerate, n_l, sl) ||
        !gap_data_init(&gdr, buf_r, 1, samplerate, n_r, sr_slice)) {
        gap_data_free(&gdl);
        gap_data_free(&gdr);
        free(sl);
        free(sr_slice);
        return coarse_split_sec;
    }

    double ph_l = int_l_start + get_base_offset_value(&gdl, samplerate, bpm_l);
    double ph_r = int_r_start + get_base_offset_value(&gdr, samplerate, bpm_r);
    gap_data_free(&gdl);
    gap_data_free(&gdr);
    free(sl);
    free(sr_slice);

    double spb_l = 60.0 / bpm_l;
    double spb_r = 60.0 / bpm_r;
    const double inv_2sig2 = 0.5 / (0.035 * 0.035);

    double search_lo = coarse_split_sec - 6.0;
    double search_hi = coarse_split_sec + 6.0;
    if (search_lo < int_l_start) search_lo = int_l_start;
    if (search_hi > int_r_end) search_hi = int_r_end;

    double best_prefix = -1e18;
    double best_t = coarse_split_sec;
    double prefix = 0.0;

    for (int i = 0; i < num_onsets; i++) {
        double t = (double)onsets[i].pos / (double)samplerate;
        if (t < search_lo) continue;
        if (t > search_hi) break;

        double dl = fmod(t - ph_l, spb_l);
        if (dl < 0.0) dl += spb_l;
        if (dl > 0.5 * spb_l) dl = spb_l - dl;

        double dr = fmod(t - ph_r, spb_r);
        if (dr < 0.0) dr += spb_r;
        if (dr > 0.5 * spb_r) dr = spb_r - dr;

        double ml = exp(-dl * dl * inv_2sig2);
        double mr = exp(-dr * dr * inv_2sig2);
        prefix += (ml - mr);
        if (prefix > best_prefix) {
            best_prefix = prefix;
            best_t = t;
        }
    }

    return clampd(best_t, search_lo, search_hi);
}

static int detect_bpm_regions(const float *samples, float ref_rms_db,
                              const SROnset *onsets, int num_onsets,
                              int num_frames, int samplerate,
                              double global_bpm, SRBpmRegion **out_regions) {
    *out_regions = NULL;
    double duration = (double)num_frames / (double)samplerate;
    if (duration < TEMPO_MIN_TRACK_SEC || num_onsets < 24) {
        return 0;
    }

    int num_wins = (int)floor((duration - TEMPO_WIN_SEC) / TEMPO_STEP_SEC) + 1;
    if (num_wins < TEMPO_MIN_REGION_WINS * 2) {
        return 0;
    }

    double *raw_bpm = calloc((size_t)num_wins, sizeof(double));
    double *smooth_bpm = calloc((size_t)num_wins, sizeof(double));
    bool *win_valid = calloc((size_t)num_wins, sizeof(bool));
    if (!raw_bpm || !smooth_bpm || !win_valid) {
        free(raw_bpm);
        free(smooth_bpm);
        free(win_valid);
        return 0;
    }

    for (int w = 0; w < num_wins; w++) {
        double t0 = (double)w * TEMPO_STEP_SEC;
        double t1 = t0 + TEMPO_WIN_SEC;
        if (t1 > duration) t1 = duration;
        int s0 = (int)(t0 * samplerate);
        int s1 = (int)(t1 * samplerate);
        if (slice_rms_db(samples, num_frames, s0, s1) < ref_rms_db - 14.0f) {
            continue;
        }
        int n_sl = 0;
        SROnset *sl = copy_onsets_slice(onsets, num_onsets,
                                        s0, s1,
                                        NULL, 0, false, &n_sl);
        if (!sl || n_sl < 6) {
            free(sl);
            continue;
        }

        double lbpm = 0.0, lfit = 0.0;
        if (estimate_bpm_window(sl, n_sl, samplerate, 16, &lbpm, &lfit)) {
            /* Guard against octave aliasing relative to global_bpm */
            if (is_octave_alias(lbpm, global_bpm)) {
                double s_loc = score_bpm_on_onsets(sl, n_sl, samplerate, lbpm);
                double s_glb = score_bpm_on_onsets(sl, n_sl, samplerate, global_bpm);
                if (s_loc <= s_glb * 1.25) {
                    lbpm = global_bpm;
                }
            }
            raw_bpm[w] = lbpm;
            win_valid[w] = true;
        }
        free(sl);
    }

    /* 3-window median smoothing across valid windows */
    int valid_count = 0;
    for (int w = 0; w < num_wins; w++) {
        if (!win_valid[w]) continue;
        double vals[3] = { raw_bpm[w], raw_bpm[w], raw_bpm[w] };
        int k = 1;
        for (int p = w - 1; p >= 0 && k < 2; p--) {
            if (win_valid[p]) { vals[k++] = raw_bpm[p]; break; }
        }
        for (int q = w + 1; q < num_wins && k < 3; q++) {
            if (win_valid[q]) { vals[k++] = raw_bpm[q]; break; }
        }
        smooth_bpm[w] = (k == 3) ? median_double_3(vals[0], vals[1], vals[2]) : raw_bpm[w];
        valid_count++;
    }

    if (valid_count < TEMPO_MIN_REGION_WINS * 2) {
        free(raw_bpm);
        free(smooth_bpm);
        free(win_valid);
        return 0;
    }

    /* Cluster consecutive windows within +-2.5% */
    SRBpmRegion *regs = calloc((size_t)num_wins, sizeof(SRBpmRegion));
    if (!regs) {
        free(raw_bpm);
        free(smooth_bpm);
        free(win_valid);
        return 0;
    }
    int nreg = 0;
    for (int w = 0; w < num_wins; w++) {
        if (!win_valid[w]) continue;
        if (nreg == 0 || !bpms_match(smooth_bpm[w], regs[nreg - 1].bpm, TEMPO_CLUSTER_TOL)) {
            regs[nreg].start_win = w;
            regs[nreg].end_win = w + 1;
            regs[nreg].bpm = smooth_bpm[w];
            nreg++;
        } else {
            int cnt = regs[nreg - 1].end_win - regs[nreg - 1].start_win;
            regs[nreg - 1].bpm = (regs[nreg - 1].bpm * (double)cnt + smooth_bpm[w]) / (double)(cnt + 1);
            regs[nreg - 1].end_win = w + 1;
        }
    }

    free(raw_bpm);
    free(smooth_bpm);
    free(win_valid);

    /* Drop short stray regions (< TEMPO_MIN_REGION_WINS) by merging into closest neighbor */
    bool changed = true;
    while (changed && nreg > 1) {
        changed = false;
        for (int i = 0; i < nreg; i++) {
            int len = regs[i].end_win - regs[i].start_win;
            if (len < TEMPO_MIN_REGION_WINS) {
                int target = -1;
                if (i == 0) target = 1;
                else if (i == nreg - 1) target = i - 1;
                else {
                    double dl = fabs(regs[i].bpm - regs[i - 1].bpm);
                    double dr = fabs(regs[i].bpm - regs[i + 1].bpm);
                    target = (dl <= dr) ? (i - 1) : (i + 1);
                }
                if (target < i) {
                    regs[target].end_win = regs[i].end_win;
                } else {
                    regs[target].start_win = regs[i].start_win;
                }
                for (int k = i; k < nreg - 1; k++) regs[k] = regs[k + 1];
                nreg--;
                changed = true;
                break;
            }
        }
        /* Re-merge adjacent regions whose BPMs now match */
        for (int i = nreg - 1; i > 0; i--) {
            if (bpms_match(regs[i].bpm, regs[i - 1].bpm, TEMPO_CLUSTER_TOL)) {
                int cl = regs[i - 1].end_win - regs[i - 1].start_win;
                int cr = regs[i].end_win - regs[i].start_win;
                regs[i - 1].bpm = (regs[i - 1].bpm * cl + regs[i].bpm * cr) / (cl + cr);
                regs[i - 1].end_win = regs[i].end_win;
                for (int k = i; k < nreg - 1; k++) regs[k] = regs[k + 1];
                nreg--;
                changed = true;
            }
        }
    }

    if (nreg <= 1) {
        free(regs);
        return 0;
    }

    /* Require each non-global region to beat global_bpm meaningfully (prevents false splits) */
    bool any_beats_global = false;
    for (int i = 0; i < nreg; i++) {
        double t0 = (double)regs[i].start_win * TEMPO_STEP_SEC;
        double t1 = (double)(regs[i].end_win - 1) * TEMPO_STEP_SEC + TEMPO_WIN_SEC;
        if (t1 > duration) t1 = duration;
        regs[i].start_sec = (i == 0) ? 0.0 : t0;
        regs[i].end_sec = (i == nreg - 1) ? duration : t1;

        if (!bpms_match(regs[i].bpm, global_bpm, TEMPO_CLUSTER_TOL)) {
            int s0 = (int)(t0 * samplerate);
            int s1 = (int)(t1 * samplerate);
            if (slice_rms_db(samples, num_frames, s0, s1) >= ref_rms_db - 14.0f) {
                int n_sl = 0;
                SROnset *sl = copy_onsets_slice(onsets, num_onsets,
                                                s0, s1,
                                                NULL, 0, false, &n_sl);
                if (sl && n_sl >= 12) {
                    double s_reg = score_bpm_on_onsets(sl, n_sl, samplerate, regs[i].bpm);
                    double s_glb = score_bpm_on_onsets(sl, n_sl, samplerate, global_bpm);
                    if (s_reg > s_glb * 1.18) {
                        any_beats_global = true;
                    }
                }
                free(sl);
            }
        }
    }

    if (!any_beats_global) {
        free(regs);
        return 0;
    }

    /* Refine split timestamps between adjacent tempo regions */
    for (int i = 0; i < nreg - 1; i++) {
        double mid_start = (double)regs[i].end_win * TEMPO_STEP_SEC;
        double mid_end = (double)regs[i + 1].start_win * TEMPO_STEP_SEC + TEMPO_WIN_SEC;
        double coarse_split = 0.5 * (mid_start + mid_end);
        double int_l_start = regs[i].start_sec;
        double int_l_end = (coarse_split - 2.0 > int_l_start + 3.0) ? (coarse_split - 2.0) : coarse_split;
        double int_r_start = (coarse_split + 2.0 < regs[i + 1].end_sec - 3.0) ? (coarse_split + 2.0) : coarse_split;
        double int_r_end = regs[i + 1].end_sec;

        double split = refine_tempo_boundary(onsets, num_onsets, samplerate,
                                             regs[i].bpm, regs[i + 1].bpm,
                                             int_l_start, int_l_end,
                                             int_r_start, int_r_end,
                                             coarse_split);
        regs[i].end_sec = split;
        regs[i + 1].start_sec = split;
    }

    *out_regions = regs;
    return nreg;
}

/* ===== Pass 3: Beat-Grid Non-4/4 Meter & Mid-Segment Meter-Change Detection ===== */

static float sample_hf_max(const float *arr, int count, double hop_rate, double t_lo, double t_hi) {
    int h0 = (int)floor(t_lo * hop_rate);
    int h1 = (int)ceil(t_hi * hop_rate);
    if (h0 < 0) h0 = 0;
    if (h1 >= count) h1 = count - 1;
    if (h0 > h1) return 0.0f;
    float mx = 0.0f;
    for (int h = h0; h <= h1; h++) {
        if (arr[h] > mx) mx = arr[h];
    }
    return mx;
}

static float sample_hf_mean(const float *arr, int count, double hop_rate, double t_lo, double t_hi) {
    int h0 = (int)floor(t_lo * hop_rate);
    int h1 = (int)ceil(t_hi * hop_rate);
    if (h0 < 0) h0 = 0;
    if (h1 >= count) h1 = count - 1;
    if (h0 > h1) return 0.0f;
    float sum = 0.0f;
    for (int h = h0; h <= h1; h++) sum += arr[h];
    return sum / (float)(h1 - h0 + 1);
}

static void local_rms_normalize(float *arr, int n, int rad) {
    if (!arr || n <= 1 || rad <= 0) return;
    double *pref = malloc((size_t)(n + 1) * sizeof(double));
    if (!pref) return;
    pref[0] = 0.0;
    for (int i = 0; i < n; i++) {
        double v = (double)arr[i];
        pref[i + 1] = pref[i] + v * v;
    }
    double global_rms = sqrt(pref[n] / (double)n);
    if (global_rms < 1e-6) {
        free(pref);
        return;
    }
    double floor_term = 0.15 * global_rms;
    for (int i = 0; i < n; i++) {
        int a = (i - rad > 0) ? (i - rad) : 0;
        int b = (i + rad + 1 < n) ? (i + rad + 1) : n;
        double lrms = sqrt((pref[b] - pref[a]) / (double)(b - a));
        arr[i] = (float)((double)arr[i] / (lrms + floor_term));
    }
    free(pref);
}

static void zscore_normalize(float *arr, int n) {
    if (n <= 1) return;
    double sum = 0.0;
    for (int i = 0; i < n; i++) sum += (double)arr[i];
    double mean = sum / (double)n;
    double var = 0.0;
    for (int i = 0; i < n; i++) {
        double d = (double)arr[i] - mean;
        var += d * d;
    }
    double std = sqrt(var / (double)n);
    if (std < 1e-6) {
        memset(arr, 0, (size_t)n * sizeof(float));
        return;
    }
    for (int i = 0; i < n; i++) {
        arr[i] = (float)(((double)arr[i] - mean) / std);
    }
}

static double scalar_autocorr(const float *arr, int n, int lag) {
    if (lag <= 0 || lag >= n) return 0.0;
    int m = n - lag;
    double sum = 0.0;
    for (int i = 0; i < m; i++) {
        sum += (double)arr[i] * (double)arr[i + lag];
    }
    return sum / (double)m;
}

static double chroma_autocorr(const float (*chroma)[12], int n, int lag) {
    if (lag <= 0 || lag >= n) return 0.0;
    int m = n - lag;
    double sum = 0.0;
    for (int i = 0; i < m; i++) {
        double dot = 0.0;
        for (int pc = 0; pc < 12; pc++) {
            dot += (double)chroma[i][pc] * (double)chroma[i + lag][pc];
        }
        sum += dot;
    }
    return sum / (double)m;
}

static void populate_meter_metadata(SRTempoInfo *info, int num, int den,
                                    bool is_compound, int split_first) {
    info->time_sig_num = num;
    info->time_sig_den = den;
    info->beats_per_bar = (num <= SR_TEMPO_MAX_BEATS_PER_BAR) ? num : SR_TEMPO_MAX_BEATS_PER_BAR;
    info->is_compound = is_compound;
    memset(info->group_sizes, 0, sizeof(info->group_sizes));
    memset(info->beat_weights, 0, sizeof(info->beat_weights));

    if (num == 4 && den == 4) {
        info->group_count = 1;
        info->group_sizes[0] = 4;
        info->beat_weights[0] = 1.00f;
        info->beat_weights[1] = 0.36f;
        info->beat_weights[2] = 0.68f;
        info->beat_weights[3] = 0.36f;
    } else if (num == 3 && den == 4) {
        info->group_count = 1;
        info->group_sizes[0] = 3;
        info->beat_weights[0] = 1.00f;
        info->beat_weights[1] = 0.38f;
        info->beat_weights[2] = 0.38f;
    } else if (num == 6 && den == 8) {
        info->group_count = 2;
        info->group_sizes[0] = 3;
        info->group_sizes[1] = 3;
        info->beat_weights[0] = 1.00f;
        info->beat_weights[1] = 0.28f;
        info->beat_weights[2] = 0.28f;
        info->beat_weights[3] = 0.72f;
        info->beat_weights[4] = 0.28f;
        info->beat_weights[5] = 0.28f;
    } else if (num == 9 && den == 8) {
        info->group_count = 3;
        info->group_sizes[0] = 3;
        info->group_sizes[1] = 3;
        info->group_sizes[2] = 3;
        for (int i = 0; i < 9; i++) info->beat_weights[i] = 0.28f;
        info->beat_weights[0] = 1.00f;
        info->beat_weights[3] = 0.68f;
        info->beat_weights[6] = 0.62f;
    } else if (num == 5) {
        int g0 = (split_first == 2) ? 2 : 3;
        int g1 = 5 - g0;
        info->group_count = 2;
        info->group_sizes[0] = g0;
        info->group_sizes[1] = g1;
        info->beat_weights[0] = 1.00f;
        for (int i = 1; i < 5; i++) info->beat_weights[i] = 0.32f;
        info->beat_weights[g0] = 0.70f;
    } else if (num == 7) {
        int g0 = (split_first == 3) ? 3 : 4;
        int g1 = 7 - g0;
        info->group_count = 2;
        info->group_sizes[0] = g0;
        info->group_sizes[1] = g1;
        info->beat_weights[0] = 1.00f;
        for (int i = 1; i < 7; i++) info->beat_weights[i] = 0.30f;
        info->beat_weights[g0] = 0.68f;
    } else if (num == 11 || num == 13) {
        info->group_count = 1;
        info->group_sizes[0] = info->beats_per_bar;
        info->beat_weights[0] = 1.00f;
        for (int i = 1; i < info->beats_per_bar; i++) info->beat_weights[i] = 0.30f;
    } else {
        info->group_count = 1;
        info->group_sizes[0] = info->beats_per_bar;
        info->beat_weights[0] = 1.00f;
        for (int i = 1; i < info->beats_per_bar; i++) info->beat_weights[i] = 0.38f;
    }
}

static bool extract_beat_features_from_times(const float *samples, int num_frames, int samplerate,
                                             const SRHopFeatures *hf,
                                             const double *times, int num_beats,
                                             double spb_hint, bool copy_times,
                                             SRBeatFeatures *out_bf) {
    memset(out_bf, 0, sizeof(*out_bf));
    if (!times || num_beats < 8 || spb_hint <= 0.05) return false;
    double hop_rate = (double)samplerate / (double)ONSET_HOP_SIZE;

    out_bf->low = calloc((size_t)num_beats, sizeof(float));
    out_bf->mid = calloc((size_t)num_beats, sizeof(float));
    out_bf->odf = calloc((size_t)num_beats, sizeof(float));
    out_bf->harm = calloc((size_t)num_beats, sizeof(float));
    out_bf->duple = calloc((size_t)num_beats, sizeof(float));
    out_bf->triplet = calloc((size_t)num_beats, sizeof(float));
    out_bf->db_L = calloc((size_t)num_beats, sizeof(float));
    out_bf->db_B = calloc((size_t)num_beats, sizeof(float));
    out_bf->db_M = calloc((size_t)num_beats, sizeof(float));
    out_bf->db_H = calloc((size_t)num_beats, sizeof(float));
    out_bf->beat_power = calloc((size_t)num_beats, sizeof(float));
    out_bf->chroma = calloc((size_t)num_beats, sizeof(*out_bf->chroma));
    if (copy_times) {
        out_bf->beat_times = malloc((size_t)num_beats * sizeof(double));
    }
    if (!out_bf->low || !out_bf->mid || !out_bf->odf || !out_bf->harm ||
        !out_bf->duple || !out_bf->triplet ||
        !out_bf->db_L || !out_bf->db_B || !out_bf->db_M || !out_bf->db_H ||
        !out_bf->beat_power || !out_bf->chroma || (copy_times && !out_bf->beat_times)) {
        beat_features_free(out_bf);
        return false;
    }
    if (copy_times) {
        memcpy(out_bf->beat_times, times, (size_t)num_beats * sizeof(double));
    }
    out_bf->num_beats = num_beats;
    out_bf->first_beat_sec = times[0];
    out_bf->spb = spb_hint;

    /* Per-beat duple (0.5T) vs triplet (T/3, 2T/3) subdivision energy */
    for (int k = 0; k < num_beats; k++) {
        double tk = times[k];
        double spb = (k + 1 < num_beats) ? (times[k + 1] - tk) : spb_hint;
        if (spb < 0.08 || spb > 2.0) spb = spb_hint;
        double hw = 0.055 * spb;
        float d_val = sample_hf_max(hf->odf, hf->count, hop_rate, tk + 0.50 * spb - hw, tk + 0.50 * spb + hw) +
                      0.5f * sample_hf_max(hf->high_flux, hf->count, hop_rate, tk + 0.50 * spb - hw, tk + 0.50 * spb + hw);
        float t1 = sample_hf_max(hf->odf, hf->count, hop_rate, tk + spb / 3.0 - hw, tk + spb / 3.0 + hw) +
                   0.5f * sample_hf_max(hf->high_flux, hf->count, hop_rate, tk + spb / 3.0 - hw, tk + spb / 3.0 + hw);
        float t2 = sample_hf_max(hf->odf, hf->count, hop_rate, tk + 2.0 * spb / 3.0 - hw, tk + 2.0 * spb / 3.0 + hw) +
                   0.5f * sample_hf_max(hf->high_flux, hf->count, hop_rate, tk + 2.0 * spb / 3.0 - hw, tk + 2.0 * spb / 3.0 + hw);
        out_bf->duple[k] = d_val;
        out_bf->triplet[k] = 0.5f * (t1 + t2);
    }

    float *c_in = fftwf_alloc_real(CHROMA_FFT_SIZE);
    fftwf_complex *c_out = fftwf_alloc_complex(CHROMA_FFT_SIZE / 2 + 1);
    float *c_win = malloc((size_t)CHROMA_FFT_SIZE * sizeof(float));
    int *bin_pc = calloc((size_t)(CHROMA_FFT_SIZE / 2 + 1), sizeof(int));

    fftwf_plan c_plan = NULL;
    const int c_nbins = CHROMA_FFT_SIZE / 2 + 1;
    const float c_bin_hz = (float)samplerate / (float)CHROMA_FFT_SIZE;
    int c_lo = (int)ceilf(80.0f / c_bin_hz);
    int c_hi = (int)floorf(2500.0f / c_bin_hz);
    if (c_lo < 2) c_lo = 2;
    if (c_hi >= c_nbins) c_hi = c_nbins - 1;

    if (c_in && c_out && c_win && bin_pc) {
        c_plan = fftwf_plan_dft_r2c_1d(CHROMA_FFT_SIZE, c_in, c_out, FFTW_ESTIMATE);
        for (int i = 0; i < CHROMA_FFT_SIZE; i++) {
            c_win[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(CHROMA_FFT_SIZE - 1)));
        }
        for (int j = c_lo; j <= c_hi; j++) {
            float hz = (float)j * c_bin_hz;
            float midi = 69.0f + 12.0f * log2f(hz / 440.0f);
            int pc = ((int)roundf(midi)) % 12;
            if (pc < 0) pc += 12;
            bin_pc[j] = pc;
        }
    }

    for (int k = 0; k < num_beats; k++) {
        double tk = times[k];
        double spb = (k + 1 < num_beats) ? (times[k + 1] - tk) : spb_hint;
        if (spb < 0.08 || spb > 2.0) spb = spb_hint;
        double t0 = tk - 0.12 * spb;
        double t1 = tk + 0.18 * spb;
        out_bf->low[k] = sample_hf_max(hf->low_flux, hf->count, hop_rate, t0, t1) +
                         0.5f * sample_hf_mean(hf->low_energy, hf->count, hop_rate, t0, t1);
        out_bf->mid[k] = sample_hf_max(hf->mid_flux, hf->count, hop_rate, t0, t1);
        out_bf->odf[k] = sample_hf_max(hf->odf, hf->count, hop_rate, t0, t1);

        /* Onset-minus-background sub-band dB for kick-vs-snare downbeat discrimination */
        double on_lo = tk - 0.025, on_hi = tk + 0.090;
        double bg_lo = tk - 0.125, bg_hi = tk - 0.025;
        float eL_on = sample_hf_mean(hf->sub_power,  hf->count, hop_rate, on_lo, on_hi);
        float eB_on = sample_hf_mean(hf->bass_power, hf->count, hop_rate, on_lo, on_hi);
        float eM_on = sample_hf_mean(hf->mid_power,  hf->count, hop_rate, on_lo, on_hi);
        float eH_on = sample_hf_mean(hf->high_power, hf->count, hop_rate, on_lo, on_hi);
        float eL_bg = sample_hf_mean(hf->sub_power,  hf->count, hop_rate, bg_lo, bg_hi);
        float eB_bg = sample_hf_mean(hf->bass_power, hf->count, hop_rate, bg_lo, bg_hi);
        float eM_bg = sample_hf_mean(hf->mid_power,  hf->count, hop_rate, bg_lo, bg_hi);
        float eH_bg = sample_hf_mean(hf->high_power, hf->count, hop_rate, bg_lo, bg_hi);

        float dL = eL_on - 0.70f * eL_bg; if (dL < 1e-10f) dL = 1e-10f;
        float dB = eB_on - 0.70f * eB_bg; if (dB < 1e-10f) dB = 1e-10f;
        float dM = eM_on - 0.70f * eM_bg; if (dM < 1e-10f) dM = 1e-10f;
        float dH = eH_on - 0.70f * eH_bg; if (dH < 1e-10f) dH = 1e-10f;

        out_bf->db_L[k] = 10.0f * log10f(dL);
        out_bf->db_B[k] = 10.0f * log10f(dB);
        out_bf->db_M[k] = 10.0f * log10f(dM);
        out_bf->db_H[k] = 10.0f * log10f(dH);
        out_bf->beat_power[k] = eL_on + eB_on + eM_on + eH_on;

        if (c_plan) {
            double mid_t = tk + 0.5 * spb;
            int start = (int)lround(mid_t * (double)samplerate) - CHROMA_FFT_SIZE / 2;
            for (int i = 0; i < CHROMA_FFT_SIZE; i++) {
                int idx = start + i;
                float s = (idx >= 0 && idx < num_frames) ? samples[idx] : 0.0f;
                c_in[i] = s * c_win[i];
            }
            fftwf_execute(c_plan);

            for (int j = c_lo; j <= c_hi; j++) {
                float re = c_out[j][0];
                float im = c_out[j][1];
                out_bf->chroma[k][bin_pc[j]] += re * re + im * im;
            }
            float norm2 = 0.0f;
            for (int pc = 0; pc < 12; pc++) norm2 += out_bf->chroma[k][pc] * out_bf->chroma[k][pc];
            float inv = (norm2 > 1e-12f) ? (1.0f / sqrtf(norm2)) : 0.0f;
            for (int pc = 0; pc < 12; pc++) out_bf->chroma[k][pc] *= inv;

            if (k > 0) {
                float dot = 0.0f;
                for (int pc = 0; pc < 12; pc++) {
                    dot += out_bf->chroma[k][pc] * out_bf->chroma[k - 1][pc];
                }
                out_bf->harm[k] = clampf_t(1.0f - dot, 0.0f, 1.0f);
            }
        }
    }

    if (c_plan) fftwf_destroy_plan(c_plan);
    fftwf_free(c_in);
    fftwf_free(c_out);
    free(c_win);
    free(bin_pc);
    return true;
}

static bool extract_beat_features(const float *samples, int num_frames, int samplerate,
                                  const SRHopFeatures *hf,
                                  double seg_start, double seg_end,
                                  double bpm, double abs_offset,
                                  SRBeatFeatures *out_bf) {
    memset(out_bf, 0, sizeof(*out_bf));
    double spb = 60.0 / bpm;
    double first_beat = abs_offset;
    while (first_beat < seg_start) first_beat += spb;
    while (first_beat - spb >= seg_start) first_beat -= spb;

    int num_beats = (int)((seg_end - first_beat) / spb);
    if (num_beats < 8) return false;
    if (num_beats > 2400) num_beats = 2400;

    double *times = malloc((size_t)num_beats * sizeof(double));
    if (!times) return false;
    for (int k = 0; k < num_beats; k++) {
        times[k] = first_beat + (double)k * spb;
    }
    bool ok = extract_beat_features_from_times(samples, num_frames, samplerate,
                                               hf, times, num_beats, spb, false, out_bf);
    free(times);
    return ok;
}

/* Robust Beat-1 (downbeat) phase selector combining kick-vs-snare discrimination,
 * multi-beat pre/post chroma change, section-entrance energy jumps, and clean track-start anchor. */
static int refine_downbeat_phase(const SRBeatFeatures *bf, int k0, int k1,
                                 int m, bool is_track_start) {
    int n = k1 - k0;
    if (m <= 1 || n < m + 2) return 0;

    float *LM = malloc((size_t)n * sizeof(float));
    float *ML = malloc((size_t)n * sizeof(float));
    float *zL = malloc((size_t)n * sizeof(float));
    float *zB = malloc((size_t)n * sizeof(float));
    float *zM = malloc((size_t)n * sizeof(float));
    float *zH = malloc((size_t)n * sizeof(float));
    float *zLM = malloc((size_t)n * sizeof(float));
    float *zML = malloc((size_t)n * sizeof(float));
    float *scratch = malloc((size_t)n * sizeof(float));
    float *A = calloc((size_t)n, sizeof(float));
    float *DJ = calloc((size_t)n, sizeof(float));
    float *dj_buf = malloc((size_t)n * sizeof(float));
    if (!LM || !ML || !zL || !zB || !zM || !zH || !zLM || !zML ||
        !scratch || !A || !DJ || !dj_buf) {
        free(LM); free(ML); free(zL); free(zB); free(zM); free(zH);
        free(zLM); free(zML); free(scratch); free(A); free(DJ); free(dj_buf);
        return 0;
    }

    for (int i = 0; i < n; i++) {
        int k = k0 + i;
        LM[i] = bf->db_L[k] - bf->db_M[k];
        ML[i] = bf->db_M[k] - bf->db_L[k];
    }

    robust_zscore(bf->db_L + k0, zL, n, scratch);
    robust_zscore(bf->db_B + k0, zB, n, scratch);
    robust_zscore(bf->db_M + k0, zM, n, scratch);
    robust_zscore(bf->db_H + k0, zH, n, scratch);
    robust_zscore(LM, zLM, n, scratch);
    robust_zscore(ML, zML, n, scratch);

    /* Prefix sums of beat power for fast O(1) section-entrance energy jumps */
    double *pref_e = calloc((size_t)(n + 1), sizeof(double));
    if (pref_e) {
        for (int i = 0; i < n; i++) {
            pref_e[i + 1] = pref_e[i] + (double)bf->beat_power[k0 + i];
        }
    }

    int ws[3] = { 2, 4, m };
    static const float ww[3] = { 0.25f, 0.35f, 0.40f };

    for (int i = 0; i < n; i++) {
        /* (a) Kick vs snare */
        float Ki = sigmoid_f(1.4f * zL[i] + 0.5f * zB[i] + 0.8f * zLM[i]);
        float Si = sigmoid_f(0.9f * zM[i] + 0.8f * zH[i] + 0.7f * zML[i]);
        float Pi = Ki - 0.65f * Si;

        /* (b) Multi-beat pre/post chroma harmonic change */
        float Di = 0.0f;
        float wsum = 0.0f;
        for (int wi = 0; wi < 3; wi++) {
            int w = ws[wi];
            if (i < w || i + w > n) continue;
            double pre[12] = {0}, post[12] = {0};
            int c_pre = 0, c_post = 0;
            for (int j = 1; j <= w; j++) {
                const float *cp = bf->chroma[k0 + i - j];
                double n2 = 0.0;
                for (int pc = 0; pc < 12; pc++) n2 += (double)cp[pc] * (double)cp[pc];
                if (n2 > 0.01) {
                    for (int pc = 0; pc < 12; pc++) pre[pc] += (double)cp[pc];
                    c_pre++;
                }
            }
            for (int j = 0; j < w; j++) {
                const float *cq = bf->chroma[k0 + i + j];
                double n2 = 0.0;
                for (int pc = 0; pc < 12; pc++) n2 += (double)cq[pc] * (double)cq[pc];
                if (n2 > 0.01) {
                    for (int pc = 0; pc < 12; pc++) post[pc] += (double)cq[pc];
                    c_post++;
                }
            }
            if (c_pre > 0 && c_post > 0) {
                double dot = 0.0, np = 0.0, nq = 0.0;
                for (int pc = 0; pc < 12; pc++) {
                    dot += pre[pc] * post[pc];
                    np += pre[pc] * pre[pc];
                    nq += post[pc] * post[pc];
                }
                double denom = sqrt(np * nq);
                if (denom > 1e-12) {
                    float cos_s = (float)clampd(dot / denom, -1.0, 1.0);
                    Di += ww[wi] * (1.0f - cos_s);
                    wsum += ww[wi];
                }
            }
        }
        if (wsum > 1e-6f) Di /= wsum;

        /* (c) Section entrance energy jump (multi-bar RMS jump) */
        float Ji = 0.0f;
        if (pref_e && i >= m && i + m <= n) {
            double pre_e = (pref_e[i] - pref_e[i - m]) / (double)m;
            double post_e = (pref_e[i + m] - pref_e[i]) / (double)m;
            double db_j = 10.0 * log10((post_e + 1e-12) / (pre_e + 1e-12));
            Ji = (float)clampd((db_j - 3.0) / 9.0, 0.0, 1.0);
        }

        A[i] = 0.35f * Pi + 0.35f * Di + 0.30f * Ji;
        DJ[i] = Di * Ji;
    }

    free(pref_e);

    /* (d) Clean track-start anchor (avoiding quiet fades & weak pickups) */
    bool has_i0 = false;
    int i0 = 0;
    if (is_track_start) {
        memcpy(scratch, bf->beat_power + k0, (size_t)n * sizeof(float));
        qsort(scratch, (size_t)n, sizeof(float), compare_float_asc);
        int p90_idx = (int)((double)(n - 1) * 0.90);
        float p90 = scratch[p90_idx];
        float thr = p90 * 0.004f; /* -24 dB below p90 */
        int max_b = (int)ceil(2.0 / ((bf->spb > 0.05) ? bf->spb : 0.5));
        if (max_b > n) max_b = n;
        for (int i = 0; i < max_b; i++) {
            float e = bf->beat_power[k0 + i];
            if (e >= thr && (i + 1 >= n || e >= 0.45f * bf->beat_power[k0 + i + 1])) {
                i0 = i;
                has_i0 = true;
                break;
            }
        }
    }

    /* Phase voting across r = 0..m-1 */
    int best_r = 0;
    double best_v = -1e18;
    for (int r = 0; r < m; r++) {
        double sum_a = 0.0;
        int cnt = 0;
        for (int i = r; i < n; i += m) {
            sum_a += (double)A[i];
            dj_buf[cnt++] = DJ[i];
        }
        if (cnt == 0) continue;
        double mean_a = sum_a / (double)cnt;

        qsort(dj_buf, (size_t)cnt, sizeof(float), compare_float_asc);
        int top_k = (int)ceil((double)cnt * 0.20);
        if (top_k < 1) top_k = 1;
        if (top_k > 16) top_k = 16;
        if (top_k > cnt) top_k = cnt;
        double sum_dj = 0.0;
        for (int t = cnt - top_k; t < cnt; t++) sum_dj += (double)dj_buf[t];
        double top_dj = sum_dj / (double)top_k;

        double start_bonus = 0.0;
        if (has_i0) {
            int dm = abs(r - (i0 % m));
            if (dm > m - dm) dm = m - dm;
            start_bonus = 0.14 * exp(-0.5 * (double)(dm * dm));
        }

        double v = mean_a + 0.45 * top_dj + start_bonus;
        if (v > best_v) {
            best_v = v;
            best_r = r;
        }
    }

    free(LM); free(ML); free(zL); free(zB); free(zM); free(zH);
    free(zLM); free(zML); free(scratch); free(A); free(DJ); free(dj_buf);
    return best_r;
}

static SRMeterResult classify_meter_slice(const SRBeatFeatures *bf, int k0, int k1,
                                          double bpm) {
    SRMeterResult res;
    res.sig_num = 4;
    res.sig_den = 4;
    res.is_compound = false;
    res.is_dotted_q_68 = false;
    res.split_first = 4;
    res.downbeat_phase = 0;
    res.confidence = 0.0f;
    res.score = 0.0;

    int n = k1 - k0;
    if (n < 8) return res;

    double dup_sum = 0.0, tri_sum = 0.0;
    for (int k = k0; k < k1; k++) {
        dup_sum += (double)bf->duple[k];
        tri_sum += (double)bf->triplet[k];
    }
    float local_tr = (dup_sum > 1e-6) ? (float)(tri_sum / dup_sum) : 0.0f;

    float *low = malloc((size_t)n * sizeof(float));
    float *mid = malloc((size_t)n * sizeof(float));
    float *odf = malloc((size_t)n * sizeof(float));
    float *harm = malloc((size_t)n * sizeof(float));
    if (!low || !mid || !odf || !harm) {
        free(low); free(mid); free(odf); free(harm);
        return res;
    }

    memcpy(low, bf->low + k0, (size_t)n * sizeof(float));
    memcpy(mid, bf->mid + k0, (size_t)n * sizeof(float));
    memcpy(odf, bf->odf + k0, (size_t)n * sizeof(float));
    memcpy(harm, bf->harm + k0, (size_t)n * sizeof(float));
    const float (*chroma)[12] = bf->chroma + k0;

    local_rms_normalize(low, n, 24);
    local_rms_normalize(mid, n, 24);
    local_rms_normalize(odf, n, 24);
    zscore_normalize(low, n);
    zscore_normalize(mid, n);
    zscore_normalize(odf, n);
    zscore_normalize(harm, n);

    static const int cand_m[8] = { 3, 4, 5, 6, 7, 9, 11, 13 };
    static const double meter_prior[8] = { 0.05, 0.16, -0.10, 0.03, -0.12, 0.02, -0.08, -0.10 };
    double meter_score[8] = { -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9 };
    double meter_ac_m[8] = { -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9 };
    int meter_phase[8] = { 0 };
    int meter_split[8] = { 3, 4, 3, 3, 4, 3, 3, 3 };

    for (int ci = 0; ci < 8; ci++) {
        int m = cand_m[ci];
        if (m == 9 && bpm < 145.0) continue;
        if ((m == 11 || m == 13) && bpm < 150.0) continue;
        if (n < m + 3) continue;

        double ac_m = 0.30 * scalar_autocorr(low, n, m) +
                      0.25 * scalar_autocorr(mid, n, m) +
                      0.20 * scalar_autocorr(harm, n, m) +
                      0.25 * chroma_autocorr(chroma, n, m);
        double ac_score = ac_m;
        if (n >= m * 2 + 2) {
            double ac_2m = 0.30 * scalar_autocorr(low, n, m * 2) +
                           0.25 * scalar_autocorr(mid, n, m * 2) +
                           0.20 * scalar_autocorr(harm, n, m * 2) +
                           0.25 * chroma_autocorr(chroma, n, m * 2);
            ac_score = 0.58 * ac_m + 0.42 * ac_2m;
        }

        meter_ac_m[ci] = ac_m;

        double fold_low[16] = {0}, fold_mid[16] = {0}, fold_odf[16] = {0}, fold_harm[16] = {0};
        int fold_cnt[16] = {0};
        for (int k = 0; k < n; k++) {
            int r = k % m;
            fold_low[r] += low[k];
            fold_mid[r] += mid[k];
            fold_odf[r] += odf[k];
            fold_harm[r] += harm[k];
            fold_cnt[r]++;
        }
        for (int r = 0; r < m; r++) {
            double inv = (fold_cnt[r] > 0) ? (1.0 / (double)fold_cnt[r]) : 0.0;
            fold_low[r] *= inv;
            fold_mid[r] *= inv;
            fold_odf[r] *= inv;
            fold_harm[r] *= inv;
        }

        double best_p_score = -1e9;
        int best_p = 0;
        int best_split = (m == 5) ? 3 : ((m == 7) ? 4 : ((m == 6 || m == 9 || m == 11 || m == 13) ? 3 : m));

        for (int p0 = 0; p0 < m; p0++) {
            double accent[16];
            for (int j = 0; j < m; j++) {
                int r = (p0 + j) % m;
                accent[j] = 0.40 * fold_harm[r] + 0.35 * fold_low[r] + 0.25 * fold_odf[r];
            }

            double ps = 0.0;
            int split = best_split;

            if (m == 4) {
                int r1 = (p0 + 1) % 4;
                int r2 = (p0 + 2) % 4;
                int r3 = (p0 + 3) % 4;
                ps = 0.45 * accent[0] + 0.22 * accent[2] - 0.12 * (accent[1] + accent[3]) +
                     0.20 * (fold_mid[r1] + fold_mid[r3]) - 0.10 * fold_mid[r2];
            } else if (m == 3) {
                ps = 0.80 * accent[0] - 0.30 * (accent[1] + accent[2]);
            } else if (m == 6) {
                ps = 0.50 * accent[0] + 0.30 * accent[3] -
                     0.15 * (accent[1] + accent[2] + accent[4] + accent[5]);
            } else if (m == 9) {
                double s333 = 0.40 * accent[0] + 0.20 * accent[3] + 0.20 * accent[6] -
                              0.10 * (accent[1] + accent[2] + accent[4] + accent[5] + accent[7] + accent[8]);
                double s2223 = 0.38 * accent[0] + 0.14 * accent[2] + 0.14 * accent[4] + 0.14 * accent[6] -
                               0.12 * (accent[1] + accent[3] + accent[5] + accent[7] + accent[8]);
                double s3222 = 0.38 * accent[0] + 0.14 * accent[3] + 0.14 * accent[5] + 0.14 * accent[7] -
                               0.12 * (accent[1] + accent[2] + accent[4] + accent[6] + accent[8]);
                ps = s333;
                if (s2223 > ps) ps = s2223;
                if (s3222 > ps) ps = s3222;
            } else if (m == 11) {
                static const int g11[4][4] = {
                    { 0, 3, 6, 9 }, /* 3+3+3+2 */
                    { 0, 3, 6, 8 }, /* 3+3+2+3 */
                    { 0, 3, 5, 8 }, /* 3+2+3+3 */
                    { 0, 4, 8, -1 } /* 4+4+3 */
                };
                ps = -1e9;
                for (int t = 0; t < 4; t++) {
                    bool is_acc[16] = { false };
                    double s = 0.0;
                    int n_acc = 0;
                    for (int g = 0; g < 4; g++) {
                        int idx = g11[t][g];
                        if (idx >= 0) { is_acc[idx] = true; n_acc++; }
                    }
                    double w_sec = (n_acc > 1) ? (0.48 / (double)(n_acc - 1)) : 0.0;
                    double w_weak = 0.65 / (double)(11 - n_acc);
                    for (int j = 0; j < 11; j++) {
                        if (j == 0) s += 0.40 * accent[j];
                        else if (is_acc[j]) s += w_sec * accent[j];
                        else s -= w_weak * accent[j];
                    }
                    if (s > ps) ps = s;
                }
            } else if (m == 13) {
                static const int g13[4][4] = {
                    { 0, 3, 6, 9 }, /* 3+3+3+4 */
                    { 0, 4, 7, 10 }, /* 4+3+3+3 */
                    { 0, 3, 6, 10 }, /* 3+3+4+3 */
                    { 0, 4, 8, -1 }  /* 4+4+5 */
                };
                ps = -1e9;
                for (int t = 0; t < 4; t++) {
                    bool is_acc[16] = { false };
                    double s = 0.0;
                    int n_acc = 0;
                    for (int g = 0; g < 4; g++) {
                        int idx = g13[t][g];
                        if (idx >= 0) { is_acc[idx] = true; n_acc++; }
                    }
                    double w_sec = (n_acc > 1) ? (0.48 / (double)(n_acc - 1)) : 0.0;
                    double w_weak = 0.65 / (double)(13 - n_acc);
                    for (int j = 0; j < 13; j++) {
                        if (j == 0) s += 0.40 * accent[j];
                        else if (is_acc[j]) s += w_sec * accent[j];
                        else s -= w_weak * accent[j];
                    }
                    if (s > ps) ps = s;
                }
            } else if (m == 5) {
                double s32 = 0.50 * accent[0] + 0.30 * accent[3] - 0.20 * (accent[1] + accent[2] + accent[4]);
                double s23 = 0.50 * accent[0] + 0.30 * accent[2] - 0.20 * (accent[1] + accent[3] + accent[4]);
                if (s23 > s32) { ps = s23; split = 2; }
                else { ps = s32; split = 3; }
            } else if (m == 7) {
                double s43 = 0.48 * accent[0] + 0.28 * accent[4] -
                             0.16 * (accent[1] + accent[2] + accent[3] + accent[5] + accent[6]);
                double s34 = 0.48 * accent[0] + 0.28 * accent[3] -
                             0.16 * (accent[1] + accent[2] + accent[4] + accent[5] + accent[6]);
                if (s34 > s43) { ps = s34; split = 3; }
                else { ps = s43; split = 4; }
            }

            if (ps > best_p_score) {
                best_p_score = ps;
                best_p = p0;
                best_split = split;
            }
        }

        double bonus = 0.0;
        if ((m == 6 || m == 9) && bpm >= 150.0) bonus += 0.16;
        if (m == 6 && local_tr > 1.25f) bonus += 0.10;
        meter_score[ci] = ac_score + 0.45 * best_p_score + meter_prior[ci] + bonus;
        meter_phase[ci] = best_p;
        meter_split[ci] = best_split;
    }

    int best_ci = 0;
    double best_sc = meter_score[0];
    double second_sc = -1e9;
    for (int ci = 1; ci < 8; ci++) {
        if (meter_score[ci] > best_sc) {
            second_sc = best_sc;
            best_sc = meter_score[ci];
            best_ci = ci;
        } else if (meter_score[ci] > second_sc) {
            second_sc = meter_score[ci];
        }
    }

    int chosen_m = cand_m[best_ci];
    int chosen_split = meter_split[best_ci];

    /* Parsimony: prefer 3/4 over two merged bars as 6/8 at moderate/slow non-triplet tempos */
    if (chosen_m == 6 && bpm < 140.0 && local_tr <= 1.25f &&
        meter_ac_m[0] >= meter_ac_m[3] * 0.92) {
        chosen_m = 3;
        chosen_split = 3;
        best_sc = meter_score[0];
        second_sc = -1e9;
        for (int ci = 1; ci < 8; ci++) {
            if (ci == 3) continue;
            if (meter_score[ci] > second_sc) second_sc = meter_score[ci];
        }
    }

    /* Parsimony: prefer 3/4 over 9/8 at slower tempos unless 9-beat lag clearly dominates */
    if (chosen_m == 9 && bpm < 155.0 && meter_ac_m[0] >= meter_ac_m[5] * 0.95) {
        chosen_m = 3;
        chosen_split = 3;
        best_sc = meter_score[0];
    }

    res.sig_num = chosen_m;
    res.sig_den = (chosen_m == 6 || chosen_m == 7 || chosen_m == 9 ||
                   chosen_m == 11 || chosen_m == 13) ? 8 : 4;
    res.is_compound = (chosen_m == 6 || chosen_m == 9);
    res.is_dotted_q_68 = false;
    res.split_first = chosen_split;
    res.downbeat_phase = refine_downbeat_phase(bf, k0, k1, chosen_m, k0 == 0);

    /* Check for genuine triplet sub-beat energy relative to main beat ODF */
    double odf_sum = 0.0;
    for (int k = k0; k < k1; k++) odf_sum += (double)bf->odf[k];
    float tri_vs_beat = (odf_sum > 1e-6) ? (float)(tri_sum / odf_sum) : 0.0f;

    /* Compound 6/8 dotted-quarter detection for triplet grooves (up to 175 BPM) */
    if (chosen_m == 4 && local_tr > 1.32f && tri_vs_beat >= 0.18f && bpm <= 175.0) {
        res.sig_num = 6;
        res.sig_den = 8;
        res.is_compound = true;
        res.is_dotted_q_68 = true;
        res.split_first = 3;
        res.downbeat_phase = refine_downbeat_phase(bf, k0, k1, 2, k0 == 0);
    }

    double margin = (second_sc > -1e8) ? (best_sc - second_sc) : 0.5;
    res.confidence = (float)clampd(0.35 + margin * 1.4, 0.0, 1.0);
    res.score = best_sc;

    free(low);
    free(mid);
    free(odf);
    free(harm);
    return res;
}

static void build_segment_info_from_meter(SRTempoInfo *info, double bpm, double abs_offset,
                                          float bpm_conf, const SRBeatFeatures *bf,
                                          int k0, const SRMeterResult *mr) {
    double step_spb = bf->spb;
    double bar_period = mr->is_dotted_q_68 ? (2.0 * step_spb) : ((double)mr->sig_num * step_spb);
    double db_abs = bf->first_beat_sec + (double)(k0 + mr->downbeat_phase) * step_spb;

    info->valid = true;
    info->bpm = bpm;
    info->offset_sec = abs_offset;
    info->confidence = bpm_conf;
    info->bar_period_sec = bar_period;
    info->downbeat_sec = db_abs;
    info->meter_confidence = mr->confidence;
    populate_meter_metadata(info, mr->sig_num, mr->sig_den, mr->is_compound, mr->split_first);
}

/* Detect odd-/8 meters (5/8, 7/8, 9/8, 11/8, 13/8) on the eighth-note sub-beat grid (spb / 2) */
static bool try_detect_subbeat_odd_meter(const float *samples, int num_frames, int samplerate,
                                         const SRHopFeatures *hf,
                                         double run_t0, double run_t1,
                                         double bpm, double abs_offset,
                                         SRBeatFeatures *out_bf8, SRMeterResult *out_mr) {
    memset(out_bf8, 0, sizeof(*out_bf8));
    memset(out_mr, 0, sizeof(*out_mr));
    if (bpm > 145.0) return false;

    if (!extract_beat_features(samples, num_frames, samplerate, hf,
                               run_t0, run_t1, bpm * 2.0, abs_offset, out_bf8)) {
        return false;
    }

    int n = out_bf8->num_beats;
    if (n < 48) {
        beat_features_free(out_bf8);
        return false;
    }

    float *low = malloc((size_t)n * sizeof(float));
    float *mid = malloc((size_t)n * sizeof(float));
    float *odf = malloc((size_t)n * sizeof(float));
    float *harm = malloc((size_t)n * sizeof(float));
    if (!low || !mid || !odf || !harm) {
        free(low); free(mid); free(odf); free(harm);
        beat_features_free(out_bf8);
        return false;
    }

    memcpy(low, out_bf8->low, (size_t)n * sizeof(float));
    memcpy(mid, out_bf8->mid, (size_t)n * sizeof(float));
    memcpy(odf, out_bf8->odf, (size_t)n * sizeof(float));
    memcpy(harm, out_bf8->harm, (size_t)n * sizeof(float));
    const float (*chroma)[12] = out_bf8->chroma;

    local_rms_normalize(low, n, 24);
    local_rms_normalize(mid, n, 24);
    local_rms_normalize(odf, n, 24);
    zscore_normalize(low, n);
    zscore_normalize(mid, n);
    zscore_normalize(odf, n);
    zscore_normalize(harm, n);

    double ac_m[15] = {0};
    double ac_2m[15] = {0};
    double sc[15];
    for (int i = 0; i < 15; i++) sc[i] = -1e9;

    for (int m = 5; m <= 14; m++) {
        double a1 = 0.28 * scalar_autocorr(low, n, m) +
                    0.22 * scalar_autocorr(mid, n, m) +
                    0.15 * scalar_autocorr(odf, n, m) +
                    0.15 * scalar_autocorr(harm, n, m) +
                    0.20 * chroma_autocorr(chroma, n, m);
        ac_m[m] = a1;
        if (n >= m * 2 + 4) {
            double a2 = 0.28 * scalar_autocorr(low, n, m * 2) +
                        0.22 * scalar_autocorr(mid, n, m * 2) +
                        0.15 * scalar_autocorr(odf, n, m * 2) +
                        0.15 * scalar_autocorr(harm, n, m * 2) +
                        0.20 * chroma_autocorr(chroma, n, m * 2);
            ac_2m[m] = a2;
            sc[m] = 0.50 * a1 + 0.50 * a2;
        } else {
            ac_2m[m] = a1;
            sc[m] = a1;
        }
    }

    static const int even_ms[5] = { 6, 8, 10, 12, 14 };
    static const int odd_ms[5] = { 5, 7, 9, 11, 13 };
    static const double tiny_prior[5] = { 0.0, 0.0, 0.0, 0.005, 0.010 };
    int best_odd_m = -1;
    double best_odd_sc = -1e9;
    double best_nonmult_even_sc = -1e9;
    for (int i = 0; i < 5; i++) {
        int m = odd_ms[i];
        double v = sc[m] - tiny_prior[i];
        if (v > best_odd_sc) {
            best_odd_sc = v;
            best_odd_m = m;
        }
    }
    if (best_odd_m > 0) {
        for (int i = 0; i < 5; i++) {
            int e = even_ms[i];
            if (e == best_odd_m * 2) continue;
            if (sc[e] > best_nonmult_even_sc) best_nonmult_even_sc = sc[e];
        }
    }

    bool accepted = false;
    if (best_odd_m > 0 &&
        best_odd_sc > 0.08 &&
        best_odd_sc > best_nonmult_even_sc + 0.06 &&
        (ac_m[best_odd_m] > 0.02 || ac_2m[best_odd_m] > 0.18)) {
        accepted = true;
        if (best_odd_m == 5 && !(ac_m[5] >= ac_m[10] * 0.85 && ac_m[5] > 0.15)) accepted = false;
        if (best_odd_m == 7 && !(ac_m[7] >= ac_m[14] * 0.85 && ac_m[7] > 0.15)) accepted = false;
    }

    if (!accepted) {
        free(low); free(mid); free(odf); free(harm);
        beat_features_free(out_bf8);
        return false;
    }

    int m = best_odd_m;
    double fold_low[16] = {0}, fold_odf[16] = {0}, fold_harm[16] = {0};
    int fold_cnt[16] = {0};
    for (int k = 0; k < n; k++) {
        int r = k % m;
        fold_low[r] += low[k];
        fold_odf[r] += odf[k];
        fold_harm[r] += harm[k];
        fold_cnt[r]++;
    }
    for (int r = 0; r < m; r++) {
        double inv = (fold_cnt[r] > 0) ? (1.0 / (double)fold_cnt[r]) : 0.0;
        fold_low[r] *= inv;
        fold_odf[r] *= inv;
        fold_harm[r] *= inv;
    }

    double best_p_score = -1e9;
    int best_split = (m == 5) ? 3 : ((m == 7) ? 4 : 3);

    for (int p0 = 0; p0 < m; p0++) {
        double accent[16];
        for (int j = 0; j < m; j++) {
            int r = (p0 + j) % m;
            accent[j] = 0.40 * fold_harm[r] + 0.35 * fold_low[r] + 0.25 * fold_odf[r];
        }

        double ps = -1e9;
        int split = best_split;

        if (m == 5) {
            double s32 = 0.50 * accent[0] + 0.30 * accent[3] - 0.20 * (accent[1] + accent[2] + accent[4]);
            double s23 = 0.50 * accent[0] + 0.30 * accent[2] - 0.20 * (accent[1] + accent[3] + accent[4]);
            if (s23 > s32) { ps = s23; split = 2; }
            else { ps = s32; split = 3; }
        } else if (m == 7) {
            double s43 = 0.48 * accent[0] + 0.28 * accent[4] -
                         0.16 * (accent[1] + accent[2] + accent[3] + accent[5] + accent[6]);
            double s34 = 0.48 * accent[0] + 0.28 * accent[3] -
                         0.16 * (accent[1] + accent[2] + accent[4] + accent[5] + accent[6]);
            if (s34 > s43) { ps = s34; split = 3; }
            else { ps = s43; split = 4; }
        } else if (m == 9) {
            double s333 = 0.40 * accent[0] + 0.22 * accent[3] + 0.20 * accent[6] -
                          0.14 * (accent[1] + accent[2] + accent[4] + accent[5] + accent[7] + accent[8]);
            double s2223 = 0.40 * accent[0] + 0.18 * accent[2] + 0.16 * accent[4] + 0.18 * accent[6] -
                           0.14 * (accent[1] + accent[3] + accent[5] + accent[7] + accent[8]);
            double s3222 = 0.40 * accent[0] + 0.18 * accent[3] + 0.16 * accent[5] + 0.18 * accent[7] -
                           0.14 * (accent[1] + accent[2] + accent[4] + accent[6] + accent[8]);
            ps = s333;
            if (s2223 > ps) ps = s2223;
            if (s3222 > ps) ps = s3222;
        } else if (m == 11) {
            static const int g11[4][4] = {
                { 0, 3, 6, 9 },
                { 0, 3, 6, 8 },
                { 0, 3, 5, 8 },
                { 0, 4, 8, -1 }
            };
            for (int t = 0; t < 4; t++) {
                bool is_acc[16] = { false };
                double s = 0.0;
                int n_acc = 0;
                for (int g = 0; g < 4; g++) {
                    int idx = g11[t][g];
                    if (idx >= 0) { is_acc[idx] = true; n_acc++; }
                }
                double w_sec = (n_acc > 1) ? (0.48 / (double)(n_acc - 1)) : 0.0;
                double w_weak = 0.65 / (double)(11 - n_acc);
                for (int j = 0; j < 11; j++) {
                    if (j == 0) s += 0.40 * accent[j];
                    else if (is_acc[j]) s += w_sec * accent[j];
                    else s -= w_weak * accent[j];
                }
                if (s > ps) ps = s;
            }
        } else if (m == 13) {
            static const int g13[4][4] = {
                { 0, 3, 6, 9 },
                { 0, 4, 7, 10 },
                { 0, 3, 6, 10 },
                { 0, 4, 8, -1 }
            };
            for (int t = 0; t < 4; t++) {
                bool is_acc[16] = { false };
                double s = 0.0;
                int n_acc = 0;
                for (int g = 0; g < 4; g++) {
                    int idx = g13[t][g];
                    if (idx >= 0) { is_acc[idx] = true; n_acc++; }
                }
                double w_sec = (n_acc > 1) ? (0.48 / (double)(n_acc - 1)) : 0.0;
                double w_weak = 0.65 / (double)(13 - n_acc);
                for (int j = 0; j < 13; j++) {
                    if (j == 0) s += 0.40 * accent[j];
                    else if (is_acc[j]) s += w_sec * accent[j];
                    else s -= w_weak * accent[j];
                }
                if (s > ps) ps = s;
            }
        }

        if (ps > best_p_score) {
            best_p_score = ps;
            best_split = split;
        }
    }

    out_mr->sig_num = m;
    out_mr->sig_den = 8;
    out_mr->is_compound = (m == 9);
    out_mr->is_dotted_q_68 = false;
    out_mr->split_first = best_split;
    out_mr->downbeat_phase = refine_downbeat_phase(out_bf8, 0, n, m, run_t0 < 1.0);
    out_mr->confidence = (float)clampd(0.45 + (best_odd_sc - best_nonmult_even_sc) * 1.8, 0.45, 1.0);
    out_mr->score = best_odd_sc;

    free(low); free(mid); free(odf); free(harm);
    return true;
}

/* Sub-stage B: responsive bar-length meter-change detection inside a duple run [run_k0, run_k1) */
static bool append_duple_meter_run(const float *samples, int num_frames, int samplerate,
                                   const SRHopFeatures *hf,
                                   const SRBeatFeatures *bf, int run_k0, int run_k1,
                                   double run_t0, double run_t1,
                                   double bpm, double abs_offset, float bpm_conf,
                                   SRTempoSegment **segs, int *seg_count, int *seg_cap) {
    int nb = run_k1 - run_k0;
    if (nb <= 0) return true;

    if (bpm <= 145.0 && nb >= 24) {
        SRBeatFeatures bf8;
        SRMeterResult mr8;
        if (try_detect_subbeat_odd_meter(samples, num_frames, samplerate, hf,
                                         run_t0, run_t1, bpm, abs_offset,
                                         &bf8, &mr8)) {
            SRTempoSegment seg;
            memset(&seg, 0, sizeof(seg));
            seg.start_sec = run_t0;
            seg.end_sec = run_t1;
            build_segment_info_from_meter(&seg.info, bpm, abs_offset, bpm_conf, &bf8, 0, &mr8);
            beat_features_free(&bf8);
            return map_push_segment(segs, seg_count, seg_cap, &seg);
        }
    }

    int win_beats = (bpm >= 150.0) ? 36 : 24;
    int step_beats = (bpm >= 150.0) ? 9 : 6;
    int min_seg_beats = (bpm >= 150.0) ? 18 : 12;
    int min_total_beats = win_beats + step_beats * 2;

    if (nb < min_total_beats) {
        SRMeterResult mr = classify_meter_slice(bf, run_k0, run_k1, bpm);
        /* Already classified as duple by Viterbi; keep bar-length detection clean */
        if (mr.is_dotted_q_68) {
            mr.sig_num = 4; mr.sig_den = 4; mr.is_compound = false; mr.is_dotted_q_68 = false;
        }
        SRTempoSegment seg;
        memset(&seg, 0, sizeof(seg));
        seg.start_sec = run_t0;
        seg.end_sec = run_t1;
        build_segment_info_from_meter(&seg.info, bpm, abs_offset, bpm_conf, bf, run_k0, &mr);
        return map_push_segment(segs, seg_count, seg_cap, &seg);
    }

    int n_wins = (nb - win_beats) / step_beats + 1;
    int *win_num = calloc((size_t)n_wins, sizeof(int));
    int *win_smooth = calloc((size_t)n_wins, sizeof(int));
    float *win_conf = calloc((size_t)n_wins, sizeof(float));
    if (!win_num || !win_smooth || !win_conf) {
        free(win_num); free(win_smooth); free(win_conf);
        SRMeterResult mr = classify_meter_slice(bf, run_k0, run_k1, bpm);
        SRTempoSegment seg;
        memset(&seg, 0, sizeof(seg));
        seg.start_sec = run_t0;
        seg.end_sec = run_t1;
        build_segment_info_from_meter(&seg.info, bpm, abs_offset, bpm_conf, bf, run_k0, &mr);
        return map_push_segment(segs, seg_count, seg_cap, &seg);
    }

    for (int w = 0; w < n_wins; w++) {
        int k0 = run_k0 + w * step_beats;
        int k1 = k0 + win_beats;
        if (k1 > run_k1) k1 = run_k1;
        SRMeterResult wr = classify_meter_slice(bf, k0, k1, bpm);
        if (wr.is_dotted_q_68) {
            wr.sig_num = 4; wr.sig_den = 4; wr.is_compound = false; wr.is_dotted_q_68 = false;
        }
        win_num[w] = wr.sig_num;
        win_conf[w] = wr.confidence;
    }

    for (int w = 0; w < n_wins; w++) {
        if (w == 0 || w == n_wins - 1) {
            win_smooth[w] = win_num[w];
        } else {
            int a = win_num[w - 1], b = win_num[w], c = win_num[w + 1];
            win_smooth[w] = (a == c) ? a : b;
        }
    }

    int *grp_start = calloc((size_t)n_wins, sizeof(int));
    int *grp_end = calloc((size_t)n_wins, sizeof(int));
    int *grp_num = calloc((size_t)n_wins, sizeof(int));
    int ngrp = 0;
    for (int w = 0; w < n_wins; w++) {
        if (ngrp == 0 || win_smooth[w] != grp_num[ngrp - 1]) {
            grp_start[ngrp] = w;
            grp_end[ngrp] = w + 1;
            grp_num[ngrp] = win_smooth[w];
            ngrp++;
        } else {
            grp_end[ngrp - 1] = w + 1;
        }
    }

    bool do_split = false;
    if (ngrp >= 2) {
        int valid_grps = 0;
        for (int g = 0; g < ngrp; g++) {
            int k0 = (g == 0) ? 0 : (grp_start[g] * step_beats + win_beats / 2);
            int k1 = (g == ngrp - 1) ? nb : (grp_end[g] * step_beats + win_beats / 2);
            if (k1 - k0 < min_seg_beats) continue;
            float avg_c = 0.0f;
            for (int w = grp_start[g]; w < grp_end[g]; w++) avg_c += win_conf[w];
            avg_c /= (float)(grp_end[g] - grp_start[g]);
            if (avg_c >= METER_MIN_CONF) valid_grps++;
        }
        if (valid_grps == ngrp) do_split = true;
    }

    bool ok = true;
    if (!do_split) {
        SRMeterResult mr = classify_meter_slice(bf, run_k0, run_k1, bpm);
        if (mr.is_dotted_q_68) {
            mr.sig_num = 4; mr.sig_den = 4; mr.is_compound = false; mr.is_dotted_q_68 = false;
        }
        SRTempoSegment seg;
        memset(&seg, 0, sizeof(seg));
        seg.start_sec = run_t0;
        seg.end_sec = run_t1;
        build_segment_info_from_meter(&seg.info, bpm, abs_offset, bpm_conf, bf, run_k0, &mr);
        ok = map_push_segment(segs, seg_count, seg_cap, &seg);
    } else {
        int prev_rel = 0;
        for (int g = 0; g < ngrp; g++) {
            int rel0 = prev_rel;
            int rel1 = (g == ngrp - 1) ? nb : (grp_start[g + 1] * step_beats + win_beats / 2);
            if (rel1 <= rel0) continue;
            if (rel1 > nb) rel1 = nb;
            prev_rel = rel1;

            int abs_k0 = run_k0 + rel0;
            int abs_k1 = run_k0 + rel1;
            SRMeterResult mr = classify_meter_slice(bf, abs_k0, abs_k1, bpm);
            if (mr.is_dotted_q_68) {
                mr.sig_num = 4; mr.sig_den = 4; mr.is_compound = false; mr.is_dotted_q_68 = false;
            }
            double sub_t0 = (g == 0) ? run_t0 : (bf->first_beat_sec + (double)abs_k0 * bf->spb);
            double sub_t1 = (g == ngrp - 1) ? run_t1 : (bf->first_beat_sec + (double)abs_k1 * bf->spb);

            if (*seg_count > 0 && g > 0 &&
                (*segs)[*seg_count - 1].info.time_sig_num == mr.sig_num &&
                (*segs)[*seg_count - 1].info.time_sig_den == mr.sig_den &&
                fabs((*segs)[*seg_count - 1].info.bpm - bpm) < 1e-4) {
                (*segs)[*seg_count - 1].end_sec = sub_t1;
                continue;
            }

            SRTempoSegment seg;
            memset(&seg, 0, sizeof(seg));
            seg.start_sec = sub_t0;
            seg.end_sec = sub_t1;
            build_segment_info_from_meter(&seg.info, bpm, abs_offset, bpm_conf, bf, abs_k0, &mr);
            if (!map_push_segment(segs, seg_count, seg_cap, &seg)) {
                ok = false;
                break;
            }
        }
    }

    free(grp_start);
    free(grp_end);
    free(grp_num);
    free(win_num);
    free(win_smooth);
    free(win_conf);
    return ok;
}

static bool append_meter_subsegments(const float *samples, int num_frames, int samplerate,
                                     const SRHopFeatures *hf,
                                     double seg_start, double seg_end,
                                     double bpm, double abs_offset, float bpm_conf,
                                     SRTempoSegment **segs, int *seg_count, int *seg_cap) {
    SRBeatFeatures bf;
    if (!extract_beat_features(samples, num_frames, samplerate, hf,
                               seg_start, seg_end, bpm, abs_offset, &bf)) {
        SRTempoSegment seg;
        memset(&seg, 0, sizeof(seg));
        seg.start_sec = seg_start;
        seg.end_sec = seg_end;
        seg.info.valid = true;
        seg.info.bpm = bpm;
        seg.info.offset_sec = abs_offset;
        seg.info.confidence = bpm_conf;
        seg.info.bar_period_sec = 4.0 * (60.0 / bpm);
        seg.info.downbeat_sec = abs_offset;
        seg.info.meter_confidence = 0.0f;
        populate_meter_metadata(&seg.info, 4, 4, false, 4);
        return map_push_segment(segs, seg_count, seg_cap, &seg);
    }

    int nb = bf.num_beats;
    if (nb < 16 || bpm > 175.0) {
        bool ok = append_duple_meter_run(samples, num_frames, samplerate, hf,
                                         &bf, 0, nb, seg_start, seg_end,
                                         bpm, abs_offset, bpm_conf,
                                         segs, seg_count, seg_cap);
        beat_features_free(&bf);
        return ok;
    }

    /* Sub-stage A: Per-beat 2-state Viterbi duple (0) vs compound 6/8 (1) segmenter */
    double sub_sum = 0.0;
    for (int k = 0; k < nb; k++) {
        sub_sum += (double)(bf.duple[k] + bf.triplet[k]);
    }
    float mean_sub = (float)(sub_sum / (double)nb);

    float *ll = calloc((size_t)nb, sizeof(float));
    int *state = calloc((size_t)nb, sizeof(int));
    uint8_t *bp = calloc((size_t)nb * 2u, sizeof(uint8_t));
    if (!ll || !state || !bp) {
        free(ll); free(state); free(bp);
        bool ok = append_duple_meter_run(samples, num_frames, samplerate, hf,
                                         &bf, 0, nb, seg_start, seg_end,
                                         bpm, abs_offset, bpm_conf,
                                         segs, seg_count, seg_cap);
        beat_features_free(&bf);
        return ok;
    }

    for (int k = 0; k < nb; k++) {
        float tri3 = 0.0f, dup3 = 0.0f;
        int lo = (k > 0) ? (k - 1) : 0;
        int hi = (k + 1 < nb) ? (k + 1) : (nb - 1);
        for (int j = lo; j <= hi; j++) {
            tri3 += bf.triplet[j];
            dup3 += bf.duple[j];
        }
        float w = clampf_t((tri3 + dup3) / (mean_sub * 3.0f + 1e-6f), 0.15f, 1.5f);
        float ratio = (tri3 + 1e-4f) / (dup3 + 1e-4f);
        ll[k] = clampf_t(logf(ratio / 1.24f), -1.1f, 1.1f) * w;
    }

    const float trans_penalty = 2.8f;
    float dp0 = -ll[0];
    float dp1 =  ll[0];
    bp[0] = 0;
    bp[1] = 1;
    for (int k = 1; k < nb; k++) {
        /* Transition into state 0 (duple) */
        float c00 = dp0;
        float c10 = dp1 - trans_penalty;
        float next0;
        if (c00 >= c10) { next0 = c00 - ll[k]; bp[k * 2 + 0] = 0; }
        else            { next0 = c10 - ll[k]; bp[k * 2 + 0] = 1; }

        /* Transition into state 1 (compound 6/8) */
        float c01 = dp0 - trans_penalty;
        float c11 = dp1;
        float next1;
        if (c11 >= c01) { next1 = c11 + ll[k]; bp[k * 2 + 1] = 1; }
        else            { next1 = c01 + ll[k]; bp[k * 2 + 1] = 0; }

        dp0 = next0;
        dp1 = next1;
    }

    state[nb - 1] = (dp1 > dp0) ? 1 : 0;
    for (int k = nb - 2; k >= 0; k--) {
        state[k] = (int)bp[(k + 1) * 2 + state[k + 1]];
    }
    free(bp);

    /* Merge any run shorter than 8 beats into its neighbor */
    typedef struct { int k0; int k1; int st; } SRStateRun;
    SRStateRun *runs = calloc((size_t)nb, sizeof(SRStateRun));
    int nruns = 0;
    if (!runs) {
        free(ll); free(state);
        bool ok = append_duple_meter_run(samples, num_frames, samplerate, hf,
                                         &bf, 0, nb, seg_start, seg_end,
                                         bpm, abs_offset, bpm_conf,
                                         segs, seg_count, seg_cap);
        beat_features_free(&bf);
        return ok;
    }

    for (int k = 0; k < nb; k++) {
        if (nruns == 0 || state[k] != runs[nruns - 1].st) {
            runs[nruns].k0 = k;
            runs[nruns].k1 = k + 1;
            runs[nruns].st = state[k];
            nruns++;
        } else {
            runs[nruns - 1].k1 = k + 1;
        }
    }
    free(state);

    bool changed = true;
    while (changed && nruns > 1) {
        changed = false;
        for (int i = 0; i < nruns; i++) {
            if (runs[i].k1 - runs[i].k0 < 8) {
                if (i == 0) runs[1].k0 = runs[0].k0;
                else runs[i - 1].k1 = runs[i].k1;
                for (int j = i; j < nruns - 1; j++) runs[j] = runs[j + 1];
                nruns--;
                changed = true;
                break;
            }
        }
        for (int i = nruns - 1; i > 0; i--) {
            if (runs[i].st == runs[i - 1].st) {
                runs[i - 1].k1 = runs[i].k1;
                for (int j = i; j < nruns - 1; j++) runs[j] = runs[j + 1];
                nruns--;
                changed = true;
            }
        }
    }

    bool ok = true;
    for (int i = 0; i < nruns && ok; i++) {
        int k0 = runs[i].k0;
        int k1 = runs[i].k1;
        double rt0 = (i == 0) ? seg_start : (bf.first_beat_sec + (double)k0 * bf.spb);
        double rt1 = (i == nruns - 1) ? seg_end : (bf.first_beat_sec + (double)k1 * bf.spb);

        if (runs[i].st == 1) {
            /* Reject decay-noise false positives when triplet sub-beats are weak vs main beats
             * or when a run clearly has strong odd-meter (5/4, 7/8) or triple (3/4) bar periodicity. */
            double odf_s = 0.0, dup_s = 0.0, tri_s = 0.0;
            for (int k = k0; k < k1; k++) {
                odf_s += (double)bf.odf[k];
                dup_s += (double)bf.duple[k];
                tri_s += (double)bf.triplet[k];
            }
            float tri_vs_beat = (odf_s > 1e-6) ? (float)(tri_s / odf_s) : 0.0f;
            float avg_tr = (dup_s > 1e-6) ? (float)(tri_s / dup_s) : 0.0f;

            if (tri_vs_beat < 0.18f || avg_tr <= 1.24f) {
                ok = append_duple_meter_run(samples, num_frames, samplerate, hf,
                                            &bf, k0, k1, rt0, rt1,
                                            bpm, abs_offset, bpm_conf,
                                            segs, seg_count, seg_cap);
                continue;
            }

            SRMeterResult mr;
            memset(&mr, 0, sizeof(mr));
            mr.sig_num = 6;
            mr.sig_den = 8;
            mr.is_compound = true;
            mr.is_dotted_q_68 = true;
            mr.split_first = 3;
            mr.downbeat_phase = refine_downbeat_phase(&bf, k0, k1, 2, k0 == 0);
            mr.confidence = clampf_t(0.45f + (avg_tr - 1.24f) * 0.40f, 0.45f, 1.0f);

            SRTempoSegment seg;
            memset(&seg, 0, sizeof(seg));
            seg.start_sec = rt0;
            seg.end_sec = rt1;
            build_segment_info_from_meter(&seg.info, bpm, abs_offset, bpm_conf, &bf, k0, &mr);
            ok = map_push_segment(segs, seg_count, seg_cap, &seg);
        } else {
            ok = append_duple_meter_run(samples, num_frames, samplerate, hf,
                                        &bf, k0, k1, rt0, rt1,
                                        bpm, abs_offset, bpm_conf,
                                        segs, seg_count, seg_cap);
        }
    }

    free(runs);
    free(ll);
    beat_features_free(&bf);
    return ok;
}

/* ===== Pass 2b: Automated Gradual BPM Ramp Detection & Continuous Warpmap ===== */

static double onset_alignment_score_uniform(const SROnset *onsets, int num_onsets,
                                            int samplerate, double bpm, double abs_offset,
                                            double t_lo, double t_hi) {
    if (num_onsets <= 0 || bpm <= 0.0) return 0.0;
    double spb = 60.0 / bpm;
    const double inv_2s2 = 0.5 / (0.030 * 0.030);
    double sum = 0.0;
    int cnt = 0;
    for (int i = 0; i < num_onsets; i++) {
        double t = (double)onsets[i].pos / (double)samplerate;
        if (t < t_lo || t > t_hi) continue;
        double d = fmod(t - abs_offset, spb);
        if (d < 0.0) d += spb;
        if (d > 0.5 * spb) d = spb - d;
        sum += exp(-d * d * inv_2s2);
        cnt++;
    }
    return (cnt > 0) ? (sum / (double)cnt) : 0.0;
}

static double onset_alignment_score_times(const SROnset *onsets, int num_onsets,
                                          int samplerate, const double *beat_times, int num_beats,
                                          double t_lo, double t_hi) {
    if (num_onsets <= 0 || num_beats < 2) return 0.0;
    const double inv_2s2 = 0.5 / (0.030 * 0.030);
    double sum = 0.0;
    int cnt = 0;
    int j = 0;
    for (int i = 0; i < num_onsets; i++) {
        double t = (double)onsets[i].pos / (double)samplerate;
        if (t < t_lo || t > t_hi) continue;
        while (j + 1 < num_beats && beat_times[j + 1] < t) j++;
        double d = fabs(t - beat_times[j]);
        if (j + 1 < num_beats) {
            double d2 = fabs(beat_times[j + 1] - t);
            if (d2 < d) d = d2;
        }
        sum += exp(-d * d * inv_2s2);
        cnt++;
    }
    return (cnt > 0) ? (sum / (double)cnt) : 0.0;
}

static bool detect_and_track_bpm_ramp(const float *samples, int num_frames, int samplerate,
                                      float ref_rms_db,
                                      const SROnset *onsets, int num_onsets,
                                      const SRHopFeatures *hf,
                                      double global_bpm, double global_offset,
                                      const SRBpmRegion *step_regions, int num_step_regions,
                                      SRTempoSegment **out_segs, int *out_seg_count,
                                      SRTempoKnot **out_knots, int *out_knot_count) {
    *out_segs = NULL;
    *out_seg_count = 0;
    *out_knots = NULL;
    *out_knot_count = 0;

    double duration = (double)num_frames / (double)samplerate;
    if (duration < 16.0 || num_onsets < 24 || hf->count < 200) return false;

    /* Stage 1: 1s-hop Viterbi local tempo curve across 168 log-spaced BPM states */
    const double win_sec = 6.0;
    const double hop_sec = 1.0;
    int n_wins = (int)floor((duration - win_sec) / hop_sec) + 1;
    if (n_wins < 8) return false;

    const int n_states = 168;
    double *state_bpm = malloc((size_t)n_states * sizeof(double));
    int *state_int = malloc((size_t)n_states * sizeof(int));
    double *state_log2 = malloc((size_t)n_states * sizeof(double));
    double *obs = calloc((size_t)n_wins * (size_t)n_states, sizeof(double));
    bool *win_active = calloc((size_t)n_wins, sizeof(bool));
    if (!state_bpm || !state_int || !state_log2 || !obs || !win_active) {
        free(state_bpm); free(state_int); free(state_log2); free(obs); free(win_active);
        return false;
    }

    int max_int = 0;
    for (int s = 0; s < n_states; s++) {
        double u = (double)s / (double)(n_states - 1);
        double bpm = AV_MIN_BPM * pow(AV_MAX_BPM / AV_MIN_BPM, u);
        state_bpm[s] = bpm;
        state_log2[s] = log2(bpm);
        state_int[s] = (int)((double)samplerate * 60.0 / bpm + 0.5);
        if (state_int[s] > max_int) max_int = state_int[s];
    }

    for (int w = 0; w < n_wins; w++) {
        double t0 = (double)w * hop_sec;
        double t1 = t0 + win_sec;
        if (t1 > duration) t1 = duration;
        int s0 = (int)(t0 * samplerate);
        int s1 = (int)(t1 * samplerate);
        if (slice_rms_db(samples, num_frames, s0, s1) < ref_rms_db - 14.0f) continue;

        int n_sl = 0;
        SROnset *sl = copy_onsets_slice(onsets, num_onsets, s0, s1, NULL, 0, false, &n_sl);
        if (!sl || n_sl < 5) { free(sl); continue; }

        SRGapData gd;
        if (!gap_data_init(&gd, max_int + 2, AV_INTERVAL_DOWNSAMPLE, samplerate, n_sl, sl)) {
            free(sl);
            continue;
        }
        double min_o = 1e18, max_o = -1e18, mean_o = 0.0;
        double *row = obs + (size_t)w * (size_t)n_states;
        for (int s = 0; s < n_states; s++) {
            double c = get_confidence_for_interval(&gd, state_int[s]);
            row[s] = c;
            mean_o += c;
            if (c < min_o) min_o = c;
            if (c > max_o) max_o = c;
        }
        gap_data_free(&gd);
        free(sl);

        mean_o /= (double)n_states;
        double denom = max_o - mean_o;
        if (denom > 1e-4) {
            for (int s = 0; s < n_states; s++) {
                double v = (row[s] - mean_o) / denom;
                row[s] = (v > 0.0) ? v : 0.0;
            }
            win_active[w] = true;
        } else {
            for (int s = 0; s < n_states; s++) row[s] = 0.0;
        }
    }

    double *dp_prev = calloc((size_t)n_states, sizeof(double));
    double *dp_curr = calloc((size_t)n_states, sizeof(double));
    int *bp = calloc((size_t)n_wins * (size_t)n_states, sizeof(int));
    double *v_bpm = calloc((size_t)n_wins, sizeof(double));
    if (!dp_prev || !dp_curr || !bp || !v_bpm) {
        free(dp_prev); free(dp_curr); free(bp); free(v_bpm);
        free(state_bpm); free(state_int); free(state_log2); free(obs); free(win_active);
        return false;
    }

    for (int s = 0; s < n_states; s++) dp_prev[s] = obs[s];
    for (int w = 1; w < n_wins; w++) {
        const double *row = obs + (size_t)w * (size_t)n_states;
        int *bprow = bp + (size_t)w * (size_t)n_states;
        for (int s = 0; s < n_states; s++) {
            double best = -1e18;
            int best_p = s;
            double ls = state_log2[s];
            for (int p = 0; p < n_states; p++) {
                double d = ls - state_log2[p];
                double val = dp_prev[p] - 65.0 * d * d;
                if (val > best) {
                    best = val;
                    best_p = p;
                }
            }
            dp_curr[s] = best + row[s];
            bprow[s] = best_p;
        }
        memcpy(dp_prev, dp_curr, (size_t)n_states * sizeof(double));
    }

    int end_s = 0;
    for (int s = 1; s < n_states; s++) {
        if (dp_prev[s] > dp_prev[end_s]) end_s = s;
    }
    v_bpm[n_wins - 1] = state_bpm[end_s];
    int cur_s = end_s;
    for (int w = n_wins - 2; w >= 0; w--) {
        cur_s = bp[(size_t)(w + 1) * (size_t)n_states + (size_t)cur_s];
        v_bpm[w] = state_bpm[cur_s];
    }

    free(dp_prev); free(dp_curr); free(bp);
    free(state_bpm); free(state_int); free(state_log2); free(obs);

    /* Stage 2: Monotonic gradual ramp gate (reject constant-BPM tracks and abrupt step switches) */
    double vmin = 1e9, vmax = -1e9;
    int active_cnt = 0;
    for (int w = 1; w < n_wins - 1; w++) {
        if (!win_active[w]) continue;
        if (v_bpm[w] < vmin) vmin = v_bpm[w];
        if (v_bpm[w] > vmax) vmax = v_bpm[w];
        active_cnt++;
    }
    if (active_cnt < 6 || vmin <= 0.0 || (vmax - vmin) / vmin < 0.06) {
        free(win_active); free(v_bpm);
        return false;
    }

    bool has_ramp = false;
    double ramp_t0 = 0.0, ramp_t1 = duration;
    for (int dir = 0; dir < 2 && !has_ramp; dir++) {
        int sign = (dir == 0) ? 1 : -1;
        int start = 0;
        while (start < n_wins) {
            if (!win_active[start]) { start++; continue; }
            int end = start;
            while (end + 1 < n_wins && win_active[end + 1]) {
                double diff_rel = (v_bpm[end + 1] - v_bpm[end]) / v_bpm[end];
                if (sign * diff_rel >= -0.005) end++;
                else break;
            }
            if (end - start >= 4) {
                double b0 = v_bpm[start], b1 = v_bpm[end];
                double lo_b = (b0 < b1) ? b0 : b1;
                double hi_b = (b0 < b1) ? b1 : b0;
                if (lo_b > 0.0 && (hi_b - lo_b) / lo_b >= 0.05) {
                    /* Require >= 3 consecutive interior windows strictly between 15% and 85% */
                    double mlo = lo_b + 0.15 * (hi_b - lo_b);
                    double mhi = hi_b - 0.15 * (hi_b - lo_b);
                    int run = 0, max_run = 0;
                    for (int k = start; k <= end; k++) {
                        if (v_bpm[k] > mlo && v_bpm[k] < mhi) {
                            run++;
                            if (run > max_run) max_run = run;
                        } else {
                            run = 0;
                        }
                    }
                    if (max_run >= 3) {
                        has_ramp = true;
                        ramp_t0 = (double)start * hop_sec + 0.5 * win_sec;
                        ramp_t1 = (double)end * hop_sec + 0.5 * win_sec;
                        break;
                    }
                }
            }
            start = end + 1;
        }
    }
    free(win_active);

    if (!has_ramp) {
        free(v_bpm);
        return false;
    }

    /* Smooth v_bpm with a 5-point triangular kernel for DP guidance */
    double *bpm_sm = malloc((size_t)n_wins * sizeof(double));
    if (!bpm_sm) { free(v_bpm); return false; }
    for (int w = 0; w < n_wins; w++) {
        static const double kw[5] = { 1.0, 2.0, 3.0, 2.0, 1.0 };
        double num = 0.0, den = 0.0;
        for (int j = -2; j <= 2; j++) {
            int idx = w + j;
            if (idx < 0) idx = 0;
            if (idx >= n_wins) idx = n_wins - 1;
            num += kw[j + 2] * v_bpm[idx];
            den += kw[j + 2];
        }
        bpm_sm[w] = num / den;
    }
    free(v_bpm);

    /* Stage 3: Guided Ellis DP beat tracker over hop-rate onset function */
    int nh = hf->count;
    double hop_rate = (double)samplerate / (double)ONSET_HOP_SIZE;
    float *o_fn = malloc((size_t)nh * sizeof(float));
    float *l_fn = malloc((size_t)nh * sizeof(float));
    double *dp = calloc((size_t)nh, sizeof(double));
    int *dp_bp = calloc((size_t)nh, sizeof(int));
    if (!o_fn || !l_fn || !dp || !dp_bp) {
        free(o_fn); free(l_fn); free(dp); free(dp_bp); free(bpm_sm);
        return false;
    }
    memcpy(o_fn, hf->odf, (size_t)nh * sizeof(float));
    memcpy(l_fn, hf->low_flux, (size_t)nh * sizeof(float));
    local_rms_normalize(o_fn, nh, 64);
    local_rms_normalize(l_fn, nh, 64);
    for (int h = 0; h < nh; h++) {
        float v = 0.60f * o_fn[h] + 0.40f * l_fn[h];
        o_fn[h] = (v > 0.0f) ? v : 0.0f;
    }
    free(l_fn);

    for (int h = 0; h < nh; h++) {
        double t = (double)h / hop_rate;
        double wf = (t - 0.5 * win_sec) / hop_sec;
        double bpm_h;
        if (wf <= 0.0) bpm_h = bpm_sm[0];
        else if (wf >= (double)(n_wins - 1)) bpm_h = bpm_sm[n_wins - 1];
        else {
            int wi = (int)floor(wf);
            double frac = wf - (double)wi;
            bpm_h = bpm_sm[wi] * (1.0 - frac) + bpm_sm[wi + 1] * frac;
        }
        double P = (60.0 / bpm_h) * hop_rate;
        int d_lo = (int)lround(0.65 * P);
        int d_hi = (int)lround(1.45 * P);
        if (d_lo < 20) d_lo = 20;

        double best = 0.0;
        int best_p = -1;
        for (int d = d_lo; d <= d_hi; d++) {
            int p = h - d;
            if (p < 0) break;
            double ratio = log((double)d / P);
            double sc = dp[p] - 4.5 * ratio * ratio;
            if (best_p < 0 || sc > best) {
                best = sc;
                best_p = p;
            }
        }
        dp[h] = (double)o_fn[h] + ((best_p >= 0) ? best : 0.0);
        dp_bp[h] = best_p;
    }
    free(o_fn);
    free(bpm_sm);

    int tail_start = nh - (int)lround(2.0 * hop_rate);
    if (tail_start < 0) tail_start = 0;
    int end_h = tail_start;
    for (int h = tail_start + 1; h < nh; h++) {
        if (dp[h] > dp[end_h]) end_h = h;
    }
    free(dp);

    int *rev_h = malloc((size_t)nh * sizeof(int));
    if (!rev_h) { free(dp_bp); return false; }
    int nb = 0;
    for (int h = end_h; h >= 0 && nb < nh; ) {
        rev_h[nb++] = h;
        int p = dp_bp[h];
        if (p < 0 || p >= h) break;
        h = p;
    }
    free(dp_bp);

    if (nb < 16) {
        free(rev_h);
        return false;
    }

    double *beat_times = malloc((size_t)nb * sizeof(double));
    if (!beat_times) { free(rev_h); return false; }
    for (int i = 0; i < nb; i++) {
        beat_times[i] = (double)rev_h[nb - 1 - i] / hop_rate;
    }
    free(rev_h);

    /* Stage 4: Held-out onset alignment regression gate */
    double dp_full = onset_alignment_score_times(onsets, num_onsets, samplerate,
                                                 beat_times, nb, 0.0, duration);
    double glb_full = onset_alignment_score_uniform(onsets, num_onsets, samplerate,
                                                    global_bpm, global_offset, 0.0, duration);
    bool pass_gate = (dp_full >= glb_full * 1.25 && dp_full > 0.30);

    if (pass_gate && num_step_regions >= 2 && step_regions != NULL) {
        double dp_ramp = onset_alignment_score_times(onsets, num_onsets, samplerate,
                                                     beat_times, nb, ramp_t0, ramp_t1);
        double step_ramp_sum = 0.0;
        int step_ramp_cnt = 0;
        for (int r = 0; r < num_step_regions; r++) {
            double lo = (step_regions[r].start_sec > ramp_t0) ? step_regions[r].start_sec : ramp_t0;
            double hi = (step_regions[r].end_sec < ramp_t1) ? step_regions[r].end_sec : ramp_t1;
            if (hi <= lo) continue;
            int n_sl = 0;
            SROnset *sl = copy_onsets_slice(onsets, num_onsets,
                                            (int)(lo * samplerate), (int)(hi * samplerate),
                                            NULL, 0, false, &n_sl);
            if (sl && n_sl >= 4) {
                SRGapData gd;
                int buf = (int)((double)samplerate * 60.0 / step_regions[r].bpm + 4.0);
                double off_r = lo;
                if (gap_data_init(&gd, buf, 1, samplerate, n_sl, sl)) {
                    off_r = lo + get_base_offset_value(&gd, samplerate, step_regions[r].bpm);
                    gap_data_free(&gd);
                }
                double sc_r = onset_alignment_score_uniform(onsets, num_onsets, samplerate,
                                                            step_regions[r].bpm, off_r, lo, hi);
                step_ramp_sum += sc_r * (double)n_sl;
                step_ramp_cnt += n_sl;
            }
            free(sl);
        }
        if (step_ramp_cnt > 0) {
            double step_ramp = step_ramp_sum / (double)step_ramp_cnt;
            if (dp_ramp < step_ramp * 1.08) {
                pass_gate = false;
            }
        }
    }

    if (!pass_gate) {
        free(beat_times);
        return false;
    }

    /* Stage 5: Meter, downbeat & analytic piecewise-linear-rate SRTempoKnot construction */
    float *ibis = malloc((size_t)(nb - 1) * sizeof(float));
    float *ibi_scr = malloc((size_t)(nb - 1) * sizeof(float));
    if (!ibis || !ibi_scr) {
        free(ibis); free(ibi_scr); free(beat_times);
        return false;
    }
    for (int i = 0; i < nb - 1; i++) ibis[i] = (float)(beat_times[i + 1] - beat_times[i]);
    double med_spb = (double)float_median_qsort(ibis, nb - 1, ibi_scr);
    free(ibis); free(ibi_scr);
    if (med_spb < 0.25 || med_spb > 1.0) med_spb = 60.0 / global_bpm;
    double med_bpm = 60.0 / med_spb;

    SRBeatFeatures bf;
    if (!extract_beat_features_from_times(samples, num_frames, samplerate, hf,
                                          beat_times, nb, med_spb, false, &bf)) {
        free(beat_times);
        return false;
    }
    SRMeterResult mr = classify_meter_slice(&bf, 0, bf.num_beats, med_bpm);
    int m = (mr.sig_num >= 2 && mr.sig_num <= SR_TEMPO_MAX_BEATS_PER_BAR) ? mr.sig_num : 4;
    if (mr.is_dotted_q_68) m = 2;
    int db_phase = refine_downbeat_phase(&bf, 0, bf.num_beats, m, true);
    beat_features_free(&bf);

    /* Sample one knot per bar (every m beats), plus boundary knots at 0.0 and duration */
    int max_knots = nb / m + 4;
    int *bar_bi = malloc((size_t)max_knots * sizeof(int));
    if (!bar_bi) { free(beat_times); return false; }
    int nbars = 0;
    for (int bi = db_phase; bi < nb; bi += m) {
        bar_bi[nbars++] = bi;
    }
    if (nbars < 3) {
        free(bar_bi);
        free(beat_times);
        return false;
    }

    int nk = nbars + 2;
    SRTempoKnot *knots = calloc((size_t)nk, sizeof(SRTempoKnot));
    double *r_bar = calloc((size_t)nk, sizeof(double));
    if (!knots || !r_bar) {
        free(knots); free(r_bar); free(bar_bi); free(beat_times);
        return false;
    }

    int kcount = 0;
    /* Interior bar knots */
    for (int j = 0; j < nbars; j++) {
        int bi = bar_bi[j];
        knots[1 + j].t = beat_times[bi];
        knots[1 + j].phase = (double)(bi - db_phase) / (double)m;
    }
    /* Compute average bar rate per bar interval */
    for (int j = 0; j < nbars - 1; j++) {
        double dt = knots[1 + j + 1].t - knots[1 + j].t;
        if (dt < 0.2) dt = 0.2;
        r_bar[1 + j] = (knots[1 + j + 1].phase - knots[1 + j].phase) / dt;
    }
    /* Leading knot at t = 0.0 */
    double r_lead = r_bar[1];
    double r_tail = r_bar[nbars - 1];
    if (knots[1].t > 1e-4) {
        knots[0].t = 0.0;
        knots[0].phase = knots[1].phase - r_lead * knots[1].t;
        r_bar[0] = r_lead;
        kcount = 1;
    }
    if (kcount == 0) {
        memmove(knots, knots + 1, (size_t)nbars * sizeof(SRTempoKnot));
        memmove(r_bar, r_bar + 1, (size_t)nbars * sizeof(double));
        kcount = nbars;
    } else {
        kcount = nbars + 1;
    }
    /* Trailing knot at t = duration */
    if (duration > knots[kcount - 1].t + 1e-4) {
        double dt_end = duration - knots[kcount - 1].t;
        knots[kcount].t = duration;
        knots[kcount].phase = knots[kcount - 1].phase + r_tail * dt_end;
        r_bar[kcount - 1] = r_tail;
        kcount++;
    }

    /* Assign smooth, positive, zero-drift rate & slope on every interval */
    for (int k = 0; k < kcount; k++) {
        double rk;
        if (k == 0) rk = r_bar[0];
        else if (k == kcount - 1) rk = r_bar[kcount - 2];
        else rk = 0.5 * (r_bar[k - 1] + r_bar[k]);
        if (k < kcount - 1) {
            if (rk < 0.75 * r_bar[k]) rk = 0.75 * r_bar[k];
            if (rk > 1.25 * r_bar[k]) rk = 1.25 * r_bar[k];
        }
        knots[k].rate = (rk > 0.05) ? rk : 0.05;
        knots[k].bpm = knots[k].rate * (double)m * 60.0;
    }
    for (int k = 0; k < kcount - 1; k++) {
        double dt = knots[k + 1].t - knots[k].t;
        if (dt > 1e-4) {
            knots[k].slope = 2.0 * (r_bar[k] - knots[k].rate) / dt;
        } else {
            knots[k].slope = 0.0;
        }
    }
    knots[kcount - 1].slope = 0.0;

    free(r_bar);
    free(bar_bi);

    SRTempoSegment *segs = calloc(1, sizeof(SRTempoSegment));
    if (!segs) { free(knots); free(beat_times); return false; }
    segs[0].start_sec = 0.0;
    segs[0].end_sec = duration;
    segs[0].info.valid = true;
    segs[0].info.bpm = med_bpm;
    segs[0].info.offset_sec = beat_times[db_phase];
    segs[0].info.downbeat_sec = beat_times[db_phase];
    segs[0].info.bar_period_sec = (double)m * med_spb;
    segs[0].info.confidence = 0.85f;
    segs[0].info.meter_confidence = mr.confidence;
    populate_meter_metadata(&segs[0].info, mr.sig_num, mr.sig_den, mr.is_compound, mr.split_first);

    free(beat_times);
    *out_segs = segs;
    *out_seg_count = 1;
    *out_knots = knots;
    *out_knot_count = kcount;
    return true;
}

/* ===== Public API ===== */

void sr_tempo_map_free(SRTempoMap *map) {
    if (!map) return;
    free(map->segments);
    free(map->knots);
    memset(map, 0, sizeof(*map));
}

bool sr_tempo_map_copy(SRTempoMap *dst, const SRTempoMap *src) {
    if (!dst) return false;
    sr_tempo_map_free(dst);
    if (!src || !src->valid || !src->segments || src->count <= 0) {
        return true;
    }
    dst->segments = malloc((size_t)src->count * sizeof(SRTempoSegment));
    if (!dst->segments) return false;
    memcpy(dst->segments, src->segments, (size_t)src->count * sizeof(SRTempoSegment));
    if (src->knots && src->knot_count > 0) {
        dst->knots = malloc((size_t)src->knot_count * sizeof(SRTempoKnot));
        if (!dst->knots) {
            free(dst->segments);
            dst->segments = NULL;
            return false;
        }
        memcpy(dst->knots, src->knots, (size_t)src->knot_count * sizeof(SRTempoKnot));
        dst->knot_count = src->knot_count;
    }
    dst->valid = true;
    dst->count = src->count;
    dst->duration_sec = src->duration_sec;
    dst->min_bpm = src->min_bpm;
    dst->max_bpm = src->max_bpm;
    dst->ref_rms_db = src->ref_rms_db;
    return true;
}

bool sr_tempo_map_eval(const SRTempoMap *map, double time_sec, SRTempoEval *out_eval) {
    if (!out_eval) return false;
    memset(out_eval, 0, sizeof(*out_eval));
    int seg_idx = -1;
    const SRTempoSegment *seg = sr_tempo_map_segment_at(map, time_sec, &seg_idx);
    if (!seg || !seg->info.valid || seg->info.beats_per_bar < 2 || seg->info.bar_period_sec <= 0.05) {
        return false;
    }

    const SRTempoInfo *tp = &seg->info;
    out_eval->valid = true;
    out_eval->segment_index = seg_idx;
    out_eval->beats_per_bar = tp->beats_per_bar;
    out_eval->time_sig_num = tp->time_sig_num;
    out_eval->time_sig_den = tp->time_sig_den;

    if (map->knots && map->knot_count >= 2) {
        int lo = 0, hi = map->knot_count - 2;
        if (time_sec <= map->knots[0].t) lo = 0;
        else if (time_sec >= map->knots[hi + 1].t) lo = hi;
        else {
            while (lo < hi) {
                int mid = (lo + hi + 1) / 2;
                if (map->knots[mid].t <= time_sec) lo = mid;
                else hi = mid - 1;
            }
        }
        const SRTempoKnot *kn = &map->knots[lo];
        double u = time_sec - kn->t;
        double phase = kn->phase + kn->rate * u + 0.5 * kn->slope * u * u;
        double inst_rate = kn->rate + kn->slope * u;
        if (inst_rate < 0.05) inst_rate = 0.05;
        double bp = fmod(phase, 1.0);
        if (bp < 0.0) bp += 1.0;
        if (bp >= 1.0) bp = 0.0;
        out_eval->bar_phase = bp;
        out_eval->bar_period_sec = 1.0 / inst_rate;
        out_eval->bpm = inst_rate * (double)tp->beats_per_bar * 60.0;
        return true;
    }

    double bp = fmod(time_sec - tp->downbeat_sec, tp->bar_period_sec);
    if (bp < 0.0) bp += tp->bar_period_sec;
    bp /= tp->bar_period_sec;
    if (bp >= 1.0) bp = 0.0;
    out_eval->bar_phase = bp;
    out_eval->bar_period_sec = tp->bar_period_sec;
    out_eval->bpm = tp->bpm;
    return true;
}

const SRTempoSegment *sr_tempo_map_segment_at(const SRTempoMap *map,
                                              double time_sec,
                                              int *out_index) {
    if (out_index) *out_index = -1;
    if (!map || !map->valid || !map->segments || map->count <= 0) return NULL;
    if (time_sec <= map->segments[0].start_sec) {
        if (out_index) *out_index = 0;
        return &map->segments[0];
    }
    for (int i = 0; i < map->count; i++) {
        if (time_sec < map->segments[i].end_sec || i == map->count - 1) {
            if (out_index) *out_index = i;
            return &map->segments[i];
        }
    }
    if (out_index) *out_index = map->count - 1;
    return &map->segments[map->count - 1];
}

bool sr_tempo_map_analyze_pcm(const float *mono_samples, int num_frames,
                              int sample_rate, SRTempoMap *out_map) {
    if (!out_map) return false;
    memset(out_map, 0, sizeof(*out_map));

    if (!mono_samples || sample_rate <= 0 || num_frames < sample_rate * 3) {
        return false;
    }

    double duration_sec = (double)num_frames / (double)sample_rate;

    SROnsetArray onsets;
    SRHopFeatures hf;
    if (!find_onsets(mono_samples, sample_rate, num_frames, &onsets, &hf)) {
        return false;
    }

    /* Pass 1: Global ArrowVortex tempo & offset */
    int gn = 0;
    SROnset *global_onsets = copy_onsets_slice(onsets.data, onsets.count,
                                               0, num_frames,
                                               mono_samples, num_frames, true, &gn);
    double global_bpm = 0.0;
    double global_offset = 0.0;
    float global_conf = 0.0f;
    bool global_ok = (global_onsets != NULL) &&
                     calculate_tempo(mono_samples, num_frames, sample_rate,
                                     global_onsets, gn,
                                     &global_bpm, &global_offset, &global_conf);
    free(global_onsets);

    if (!global_ok) {
        free(onsets.data);
        hop_features_free(&hf);
        return false;
    }

    /* Pass 2: Variable-BPM sliding window detection (skip quiet intros/outros) */
    float ref_rms_db = compute_ref_rms_db(mono_samples, num_frames, sample_rate);
    SRBpmRegion *regions = NULL;
    int num_regions = detect_bpm_regions(mono_samples, ref_rms_db,
                                         onsets.data, onsets.count,
                                         num_frames, sample_rate,
                                         global_bpm, &regions);

    SRTempoSegment *segs = NULL;
    int seg_count = 0;
    int seg_cap = 0;
    SRTempoKnot *knots = NULL;
    int knot_count = 0;

    /* Pass 2b: Check for genuine automated gradual BPM ramps (falls through to constant/step if none) */
    bool used_ramp = detect_and_track_bpm_ramp(mono_samples, num_frames, sample_rate,
                                               ref_rms_db, onsets.data, onsets.count, &hf,
                                               global_bpm, global_offset,
                                               regions, num_regions,
                                               &segs, &seg_count, &knots, &knot_count);

    if (used_ramp) {
        /* Ramp warpmap built cleanly; skip piecewise-constant segmentation */
    } else if (num_regions <= 1) {
        append_meter_subsegments(mono_samples, num_frames, sample_rate, &hf,
                                 0.0, duration_sec,
                                 global_bpm, global_offset, global_conf,
                                 &segs, &seg_count, &seg_cap);
    } else {
        for (int r = 0; r < num_regions; r++) {
            double t0 = regions[r].start_sec;
            double t1 = regions[r].end_sec;
            int s0 = (int)(t0 * (double)sample_rate);
            int s1 = (int)(t1 * (double)sample_rate);
            if (s0 < 0) s0 = 0;
            if (s1 > num_frames) s1 = num_frames;
            int sl_frames = s1 - s0;

            double seg_bpm = regions[r].bpm;
            double seg_offset = t0;
            float seg_conf = 0.5f;

            int rn = 0;
            SROnset *r_onsets = copy_onsets_slice(onsets.data, onsets.count,
                                                  s0, s1,
                                                  NULL, 0, false, &rn);
            if (r_onsets && rn >= 4 && sl_frames >= sample_rate * 3) {
                double local_bpm = 0.0, local_off = 0.0;
                float local_conf = 0.0f;
                if (calculate_tempo(mono_samples + s0, sl_frames, sample_rate,
                                    r_onsets, rn,
                                    &local_bpm, &local_off, &local_conf)) {
                    /* Keep local BPM if consistent with the region cluster (avoids octave flip) */
                    if (bpms_match(local_bpm, regions[r].bpm, 0.08)) {
                        seg_bpm = local_bpm;
                        seg_offset = t0 + local_off;
                        seg_conf = local_conf;
                    } else {
                        int buf = (int)((double)sample_rate * 60.0 / regions[r].bpm + 4.0);
                        SRGapData gd;
                        if (gap_data_init(&gd, buf, 1, sample_rate, rn, r_onsets)) {
                            double lo = get_base_offset_value(&gd, sample_rate, regions[r].bpm);
                            gap_data_free(&gd);
                            lo = adjust_for_offbeats(mono_samples + s0, sl_frames,
                                                     sample_rate, lo, regions[r].bpm);
                            seg_offset = t0 + lo;
                        }
                    }
                }
            }
            free(r_onsets);

            append_meter_subsegments(mono_samples, num_frames, sample_rate, &hf,
                                     t0, t1, seg_bpm, seg_offset, seg_conf,
                                     &segs, &seg_count, &seg_cap);
        }
    }

    free(regions);
    free(onsets.data);
    hop_features_free(&hf);

    if (seg_count <= 0 || !segs) {
        free(segs);
        free(knots);
        return false;
    }

    out_map->valid = true;
    out_map->segments = segs;
    out_map->count = seg_count;
    out_map->knots = knots;
    out_map->knot_count = knot_count;
    out_map->duration_sec = duration_sec;
    out_map->min_bpm = segs[0].info.bpm;
    out_map->max_bpm = segs[0].info.bpm;
    out_map->ref_rms_db = ref_rms_db;
    if (knots && knot_count >= 2) {
        out_map->min_bpm = knots[0].bpm;
        out_map->max_bpm = knots[0].bpm;
        for (int k = 1; k < knot_count; k++) {
            if (knots[k].bpm < out_map->min_bpm) out_map->min_bpm = knots[k].bpm;
            if (knots[k].bpm > out_map->max_bpm) out_map->max_bpm = knots[k].bpm;
        }
    } else {
        for (int i = 1; i < seg_count; i++) {
            if (segs[i].info.bpm < out_map->min_bpm) out_map->min_bpm = segs[i].info.bpm;
            if (segs[i].info.bpm > out_map->max_bpm) out_map->max_bpm = segs[i].info.bpm;
        }
    }

    return true;
}

bool sr_tempo_map_analyze_file(const char *filepath, SRTempoMap *out_map) {
    if (!out_map) return false;
    memset(out_map, 0, sizeof(*out_map));
    if (!filepath || !*filepath) return false;

    AVFormatContext *fmt_ctx = NULL;
    AVCodecContext *codec_ctx = NULL;
    SwrContext *swr_ctx = NULL;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    float *pcm = NULL;
    bool result = false;

    if (avformat_open_input(&fmt_ctx, filepath, NULL, NULL) < 0) goto cleanup;
    if (avformat_find_stream_info(fmt_ctx, NULL) < 0) goto cleanup;

    int stream_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (stream_idx < 0) goto cleanup;

    AVCodecParameters *codecpar = fmt_ctx->streams[stream_idx]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(codecpar->codec_id);
    if (!codec) goto cleanup;

    codec_ctx = avcodec_alloc_context3(codec);
    if (!codec_ctx) goto cleanup;
    if (avcodec_parameters_to_context(codec_ctx, codecpar) < 0) goto cleanup;
    if (avcodec_open2(codec_ctx, codec, NULL) < 0) goto cleanup;

    AVChannelLayout mono_layout;
    av_channel_layout_default(&mono_layout, 1);
    if (swr_alloc_set_opts2(&swr_ctx,
                            &mono_layout, AV_SAMPLE_FMT_FLT, TARGET_SR,
                            &codec_ctx->ch_layout, codec_ctx->sample_fmt, codec_ctx->sample_rate,
                            0, NULL) < 0 || !swr_ctx) {
        goto cleanup;
    }
    if (swr_init(swr_ctx) < 0) goto cleanup;

    frame = av_frame_alloc();
    pkt = av_packet_alloc();
    if (!frame || !pkt) goto cleanup;

    int max_frames = MAX_ANALYZE_SECONDS * TARGET_SR;
    int cap = INIT_ALLOC_SECONDS * TARGET_SR;
    int count = 0;
    pcm = malloc((size_t)cap * sizeof(float));
    if (!pcm) goto cleanup;

    bool hit_cap = false;
    while (!hit_cap && av_read_frame(fmt_ctx, pkt) >= 0) {
        if (pkt->stream_index != stream_idx) {
            av_packet_unref(pkt);
            continue;
        }
        if (avcodec_send_packet(codec_ctx, pkt) >= 0) {
            while (!hit_cap && avcodec_receive_frame(codec_ctx, frame) >= 0) {
                int out_n = swr_get_out_samples(swr_ctx, frame->nb_samples);
                if (count + out_n > cap) {
                    int new_cap = cap * 2;
                    while (new_cap < count + out_n) new_cap *= 2;
                    if (new_cap > max_frames + 8192) new_cap = max_frames + 8192;
                    if (count + out_n > new_cap) out_n = new_cap - count;
                    if (out_n <= 0) {
                        av_frame_unref(frame);
                        hit_cap = true;
                        break;
                    }
                    float *tmp = realloc(pcm, (size_t)new_cap * sizeof(float));
                    if (!tmp) {
                        av_frame_unref(frame);
                        hit_cap = true;
                        break;
                    }
                    pcm = tmp;
                    cap = new_cap;
                }
                uint8_t *out_ptr = (uint8_t *)(pcm + count);
                int conv = swr_convert(swr_ctx, &out_ptr, out_n,
                                       (const uint8_t **)frame->extended_data,
                                       frame->nb_samples);
                if (conv > 0) {
                    count += conv;
                    if (count >= max_frames) {
                        count = max_frames;
                        hit_cap = true;
                    }
                }
                av_frame_unref(frame);
            }
        }
        av_packet_unref(pkt);
    }

    if (!hit_cap) {
        avcodec_send_packet(codec_ctx, NULL);
        while (count < max_frames && avcodec_receive_frame(codec_ctx, frame) >= 0) {
            int out_n = swr_get_out_samples(swr_ctx, frame->nb_samples);
            if (count + out_n > max_frames) out_n = max_frames - count;
            if (count + out_n > cap) {
                int new_cap = count + out_n;
                float *tmp = realloc(pcm, (size_t)new_cap * sizeof(float));
                if (!tmp) {
                    av_frame_unref(frame);
                    break;
                }
                pcm = tmp;
                cap = new_cap;
            }
            uint8_t *out_ptr = (uint8_t *)(pcm + count);
            int conv = swr_convert(swr_ctx, &out_ptr, out_n,
                                   (const uint8_t **)frame->extended_data,
                                   frame->nb_samples);
            if (conv > 0) count += conv;
            av_frame_unref(frame);
        }
    }

    av_packet_free(&pkt);
    av_frame_free(&frame);
    swr_free(&swr_ctx);
    avcodec_free_context(&codec_ctx);
    avformat_close_input(&fmt_ctx);

    if (count >= TARGET_SR * 3) {
        result = sr_tempo_map_analyze_pcm(pcm, count, TARGET_SR, out_map);
    }

cleanup:
    free(pcm);
    if (pkt) av_packet_free(&pkt);
    if (frame) av_frame_free(&frame);
    if (swr_ctx) swr_free(&swr_ctx);
    if (codec_ctx) avcodec_free_context(&codec_ctx);
    if (fmt_ctx) avformat_close_input(&fmt_ctx);
    return result;
}

bool sr_tempo_analyze_pcm(const float *mono_samples, int num_frames,
                          int sample_rate, SRTempoInfo *out_info) {
    if (!out_info) return false;
    memset(out_info, 0, sizeof(*out_info));
    SRTempoMap map;
    if (!sr_tempo_map_analyze_pcm(mono_samples, num_frames, sample_rate, &map)) {
        return false;
    }
    *out_info = map.segments[0].info;
    sr_tempo_map_free(&map);
    return true;
}

bool sr_tempo_analyze_file(const char *filepath, SRTempoInfo *out_info) {
    if (!out_info) return false;
    memset(out_info, 0, sizeof(*out_info));
    SRTempoMap map;
    if (!sr_tempo_map_analyze_file(filepath, &map)) {
        return false;
    }
    *out_info = map.segments[0].info;
    sr_tempo_map_free(&map);
    return true;
}
