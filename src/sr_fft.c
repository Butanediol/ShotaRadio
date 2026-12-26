/**
 * @file sr_fft.c
 * @brief FFT-based perceptual spectrum analysis and component extraction
 */

#include "sr_fft.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HPSS_TIME_SLICES 9
#define HPSS_SLICE_INTERVAL_SEC 0.018f
#define HPSS_FREQ_HALF_WINDOW 4

/* ===== Helper Functions ===== */

static inline float clampf_fft(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float median_small(float *vals, int n) {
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
    return vals[n / 2];
}

/* Smooth trapezoidal band weight in log-frequency space */
static float band_weight_log(float freq_hz, float lo_start, float lo_full,
                             float hi_full, float hi_end) {
    if (freq_hz <= lo_start || freq_hz >= hi_end) return 0.0f;
    if (freq_hz >= lo_full && freq_hz <= hi_full) return 1.0f;
    if (freq_hz < lo_full) {
        float t = logf(freq_hz / lo_start) / logf(lo_full / lo_start);
        t = clampf_fft(t, 0.0f, 1.0f);
        return 0.5f - 0.5f * cosf(t * (float)M_PI);
    }
    float t = logf(hi_end / freq_hz) / logf(hi_end / hi_full);
    t = clampf_fft(t, 0.0f, 1.0f);
    return 0.5f - 0.5f * cosf(t * (float)M_PI);
}

/* ISO-226-inspired perceptual equal-loudness + pink-noise balance curve */
static float compute_perceptual_eq_db(float freq_hz) {
    float tilt = clampf_fft(2.4f * log2f(freq_hz / 240.0f), -4.0f, 12.0f);

    float sub_roll = 0.0f;
    if (freq_hz < 48.0f) {
        float u = clampf_fft(1.0f - (freq_hz - 32.0f) / 16.0f, 0.0f, 1.0f);
        sub_roll = -5.0f * u;
    }

    float z = log2f(freq_hz / 2800.0f) / 1.15f;
    float presence = 2.8f * expf(-0.5f * z * z);

    float air_taper = -2.0f * clampf_fft((freq_hz - 11000.0f) / 4500.0f, 0.0f, 1.0f);

    return tilt + sub_roll + presence + air_taper;
}

/* Krumhansl-Schmuckler pitch-class key profiles (C..B) */
static const float KS_MAJOR[12] = {
    6.35f, 2.23f, 3.48f, 2.33f, 4.38f, 4.09f,
    2.52f, 5.19f, 2.39f, 3.66f, 2.29f, 2.88f
};
static const float KS_MINOR[12] = {
    6.33f, 2.68f, 3.52f, 5.38f, 2.60f, 3.53f,
    2.54f, 4.75f, 3.98f, 2.69f, 3.34f, 3.17f
};

static float pearson_corr_shifted(const float chroma[12], const float profile[12], int shift) {
    float mean_c = 0.0f, mean_p = 0.0f;
    for (int i = 0; i < 12; i++) {
        mean_c += chroma[i];
        mean_p += profile[i];
    }
    mean_c /= 12.0f;
    mean_p /= 12.0f;

    float num = 0.0f, dc2 = 0.0f, dp2 = 0.0f;
    for (int i = 0; i < 12; i++) {
        float c = chroma[(i + shift) % 12] - mean_c;
        float p = profile[i] - mean_p;
        num += c * p;
        dc2 += c * c;
        dp2 += p * p;
    }
    float denom = sqrtf(dc2 * dp2);
    return (denom > 1e-9f) ? (num / denom) : 0.0f;
}

static float log_interp_bar_freq(const SRSpectrum *spectrum, float bar_pos) {
    int n = spectrum->num_bars;
    if (n <= 0) return 0.0f;
    if (n == 1) return spectrum->bar_freq[0];
    bar_pos = clampf_fft(bar_pos, 0.0f, (float)(n - 1));
    int i0 = (int)floorf(bar_pos);
    int i1 = (i0 + 1 < n) ? (i0 + 1) : i0;
    float frac = bar_pos - (float)i0;
    float f0 = spectrum->bar_freq[i0];
    float f1 = spectrum->bar_freq[i1];
    if (f0 <= 0.0f || f1 <= 0.0f) return f0;
    return f0 * powf(f1 / f0, frac);
}

static inline float smooth_env(float current, float target, float dt,
                               float attack_tau, float decay_tau) {
    float tau = (target > current) ? attack_tau : decay_tau;
    float alpha = expf(-dt / tau);
    return target * (1.0f - alpha) + current * alpha;
}

static void compute_hann_window(float *window, int size) {
    for (int i = 0; i < size; i++) {
        window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * i / (size - 1)));
    }
}

static void compute_frequency_mapping(SRSpectrum *spectrum) {
    /*
     * Map frequency bins to bars using logarithmic scaling with fractional
     * band edges and ISO-226-inspired perceptual equal-loudness weighting.
     */
    float min_freq = 32.0f;
    float max_freq = fminf(15500.0f, (float)spectrum->sample_rate * 0.45f);
    if (max_freq <= min_freq) {
        max_freq = min_freq * 2.0f;
    }

    float log_min = log10f(min_freq);
    float log_max = log10f(max_freq);
    float log_range = log_max - log_min;

    float max_bin = (float)(spectrum->fft_size / 2);

    for (int bar = 0; bar < spectrum->num_bars; bar++) {
        float t0 = (float)bar / (float)spectrum->num_bars;
        float t1 = (float)(bar + 1) / (float)spectrum->num_bars;

        float freq_lo = powf(10.0f, log_min + t0 * log_range);
        float freq_hi = powf(10.0f, log_min + t1 * log_range);

        float bin_lo = freq_lo * (float)spectrum->fft_size / (float)spectrum->sample_rate;
        float bin_hi = freq_hi * (float)spectrum->fft_size / (float)spectrum->sample_rate;

        if (bin_lo < 1.0f) bin_lo = 1.0f;
        if (bin_lo > max_bin - 1.0f) bin_lo = max_bin - 1.0f;
        if (bin_hi < bin_lo) bin_hi = bin_lo;
        if (bin_hi > max_bin) bin_hi = max_bin;

        float freq_center = sqrtf(freq_lo * freq_hi);

        spectrum->bar_bin_lo[bar] = bin_lo;
        spectrum->bar_bin_hi[bar] = bin_hi;
        spectrum->bar_freq[bar] = freq_center;
        spectrum->bar_eq_db[bar] = compute_perceptual_eq_db(freq_center);
    }
}

/* ===== Public API ===== */

static float compute_bar_boost_db(float f, const SRSpectrumElements *el,
                                  float onset_b, float sustain_b,
                                  float tonal_b, float broadband_b) {
    float w_kick   = band_weight_log(f, 32.0f,  42.0f,   125.0f,  210.0f);
    float w_bass   = band_weight_log(f, 32.0f,  45.0f,   155.0f,  260.0f);
    float w_chords = band_weight_log(f, 130.0f, 200.0f, 3400.0f, 5200.0f);
    float w_snare  = band_weight_log(f, 180.0f, 260.0f, 4800.0f, 7000.0f);
    float w_hats   = band_weight_log(f, 4200.0f, 6200.0f, 15000.0f, 20000.0f);

    float boost_db =
        w_kick   * el->kick_boost_db   * clampf_fft(onset_b * 2.5f + 0.20f, 0.0f, 1.0f) +
        w_bass   * el->bass_boost_db   * sustain_b +
        w_chords * el->chords_boost_db * clampf_fft(0.35f * sustain_b + 2.2f * tonal_b, 0.0f, 1.0f) +
        w_snare  * el->snare_boost_db  * clampf_fft(onset_b * 2.5f * broadband_b + 0.15f, 0.0f, 1.0f) +
        w_hats   * el->hats_boost_db   * clampf_fft(onset_b * 2.5f + 0.25f * broadband_b, 0.0f, 1.0f);
    return clampf_fft(boost_db, 0.0f, 7.0f);
}

SRSpectrum *sr_spectrum_create(int fft_size, int num_bars, int sample_rate) {
    /* Validate fft_size is power of 2 */
    if (fft_size <= 0 || (fft_size & (fft_size - 1)) != 0 || num_bars <= 0) {
        sr_set_error("FFT size must be a power of 2 and num_bars positive");
        return NULL;
    }

    SRSpectrum *spectrum = calloc(1, sizeof(SRSpectrum));
    if (!spectrum) {
        sr_set_error("Failed to allocate spectrum analyzer");
        return NULL;
    }

    spectrum->fft_size = fft_size;
    spectrum->num_bars = num_bars;
    spectrum->sample_rate = sample_rate;
    spectrum->channels = 2;
    spectrum->smoothing = 0.7f;
    spectrum->mode = SR_SPECTRUM_PSYCHOACOUSTIC;
    spectrum->min_db = -55.0f;
    spectrum->max_db = -5.0f;
    spectrum->elements.harmonic_ratio = 0.5f;
    spectrum->elements.percussive_ratio = 0.5f;
    spectrum->elements.key_root = -1;
    spectrum->elements.chord_root = -1;
    spectrum->elements.loudness_db = -60.0f;
    spectrum->key_corr_current = -2.0f;
    spectrum->chord_score_current = -2.0f;

    /* Allocate FFTW buffers (16-byte aligned for SIMD) */
    spectrum->fft_input = fftwf_alloc_real(fft_size);
    spectrum->fft_output = fftwf_alloc_complex(fft_size / 2 + 1);
    spectrum->window = fftwf_alloc_real(fft_size);
    spectrum->history = calloc((size_t)fft_size, sizeof(float));

    if (!spectrum->fft_input || !spectrum->fft_output || !spectrum->window || !spectrum->history) {
        sr_set_error("Failed to allocate FFT buffers");
        sr_spectrum_destroy(spectrum);
        return NULL;
    }

    /* Create FFTW plan */
    spectrum->fft_plan = fftwf_plan_dft_r2c_1d(
        fft_size, spectrum->fft_input, spectrum->fft_output, FFTW_MEASURE
    );
    if (!spectrum->fft_plan) {
        sr_set_error("Failed to create FFTW plan");
        sr_spectrum_destroy(spectrum);
        return NULL;
    }

    /* Allocate spectrum arrays */
    size_t nb = (size_t)num_bars;
    spectrum->magnitude = calloc((size_t)(fft_size / 2 + 1), sizeof(float));
    spectrum->bar_smoothed = calloc(nb, sizeof(float));
    spectrum->bar_temp = calloc(nb, sizeof(float));
    spectrum->bars = calloc(nb, sizeof(float));
    spectrum->bar_bin_lo = calloc(nb, sizeof(float));
    spectrum->bar_bin_hi = calloc(nb, sizeof(float));
    spectrum->bar_freq = calloc(nb, sizeof(float));
    spectrum->bar_eq_db = calloc(nb, sizeof(float));

    /* HPSS & component extraction buffers */
    spectrum->hpss_ring = calloc((size_t)HPSS_TIME_SLICES * nb, sizeof(float));
    spectrum->bar_prev_slice = calloc(nb, sizeof(float));
    spectrum->bar_percussive = calloc(nb, sizeof(float));
    spectrum->bar_raw_db = calloc(nb, sizeof(float));
    spectrum->bar_norm_x = calloc(nb, sizeof(float));
    spectrum->bar_h_med = calloc(nb, sizeof(float));
    spectrum->bar_p_med = calloc(nb, sizeof(float));
    spectrum->bar_onset = calloc(nb, sizeof(float));
    spectrum->bar_tonal = calloc(nb, sizeof(float));
    spectrum->bar_sustain = calloc(nb, sizeof(float));
    spectrum->bar_broadband = calloc(nb, sizeof(float));
    spectrum->bar_perc_score = calloc(nb, sizeof(float));
    spectrum->bar_harm_score = calloc(nb, sizeof(float));
    spectrum->bar_bark = calloc(nb, sizeof(float));
    spectrum->mask_kernel = calloc(nb * nb, sizeof(float));
    spectrum->bar_ema_db = calloc(nb, sizeof(float));
    spectrum->bar_tonality = calloc(nb, sizeof(float));
    spectrum->bar_q = calloc(nb, sizeof(float));
    spectrum->side_history = calloc((size_t)fft_size, sizeof(float));
    spectrum->side_magnitude = calloc((size_t)(fft_size / 2 + 1), sizeof(float));
    spectrum->bar_center = calloc(nb, sizeof(float));
    spectrum->bar_vocal_ema = calloc(nb, sizeof(float));

    if (!spectrum->magnitude || !spectrum->bar_smoothed || !spectrum->bar_temp ||
        !spectrum->bars || !spectrum->bar_bin_lo || !spectrum->bar_bin_hi ||
        !spectrum->bar_freq || !spectrum->bar_eq_db || !spectrum->hpss_ring ||
        !spectrum->bar_prev_slice || !spectrum->bar_percussive ||
        !spectrum->bar_raw_db || !spectrum->bar_norm_x || !spectrum->bar_h_med ||
        !spectrum->bar_p_med || !spectrum->bar_onset || !spectrum->bar_tonal ||
        !spectrum->bar_sustain || !spectrum->bar_broadband ||
        !spectrum->bar_perc_score || !spectrum->bar_harm_score ||
        !spectrum->bar_bark || !spectrum->mask_kernel ||
        !spectrum->bar_ema_db || !spectrum->bar_tonality || !spectrum->bar_q ||
        !spectrum->side_history || !spectrum->side_magnitude || !spectrum->bar_center ||
        !spectrum->bar_vocal_ema) {
        sr_set_error("Failed to allocate spectrum arrays");
        sr_spectrum_destroy(spectrum);
        return NULL;
    }

    for (int i = 0; i < num_bars; i++) {
        spectrum->bar_ema_db[i] = spectrum->min_db;
        spectrum->bar_center[i] = 1.0f;
    }
    spectrum->vocal_floor = 0.0f;
    spectrum->vocal_floor_init = false;
    spectrum->vocal_env_fast = 0.0f;
    spectrum->vocal_env_slow = 0.0f;
    spectrum->vocal_flux_floor = 0.0f;
    spectrum->bg_floor_db = spectrum->min_db;
    spectrum->bg_floor_init = false;

    /* Initialize window function */
    compute_hann_window(spectrum->window, fft_size);

    /* Compute frequency-to-bar mapping */
    compute_frequency_mapping(spectrum);

    /* Precompute Bark scale & asymmetric simultaneous masking spreading matrix */
    for (int i = 0; i < num_bars; i++) {
        float f = spectrum->bar_freq[i];
        float r75 = f / 7500.0f;
        spectrum->bar_bark[i] = 13.0f * atanf(0.00076f * f) + 3.5f * atanf(r75 * r75);
    }
    for (int i = 0; i < num_bars; i++) {
        float zi = spectrum->bar_bark[i];
        for (int j = 0; j < num_bars; j++) {
            if (i == j) {
                spectrum->mask_kernel[(size_t)i * nb + (size_t)j] = 0.0f;
            } else {
                float delta = zi - spectrum->bar_bark[j];
                float slope = (delta > 0.0f) ? 12.0f : 27.0f;
                spectrum->mask_kernel[(size_t)i * nb + (size_t)j] =
                    powf(10.0f, (-10.0f - slope * fabsf(delta)) / 10.0f);
            }
        }
    }

    SR_LOG_DEBUG("Created spectrum analyzer: %d-point FFT, %d bars", fft_size, num_bars);

    return spectrum;
}

void sr_spectrum_destroy(SRSpectrum *spectrum) {
    if (!spectrum) return;

    if (spectrum->fft_plan) {
        fftwf_destroy_plan(spectrum->fft_plan);
    }

    fftwf_free(spectrum->fft_input);
    fftwf_free(spectrum->fft_output);
    fftwf_free(spectrum->window);
    free(spectrum->history);

    free(spectrum->magnitude);
    free(spectrum->bar_smoothed);
    free(spectrum->bar_temp);
    free(spectrum->bars);
    free(spectrum->bar_bin_lo);
    free(spectrum->bar_bin_hi);
    free(spectrum->bar_freq);
    free(spectrum->bar_eq_db);

    free(spectrum->hpss_ring);
    free(spectrum->bar_prev_slice);
    free(spectrum->bar_percussive);
    free(spectrum->bar_raw_db);
    free(spectrum->bar_norm_x);
    free(spectrum->bar_h_med);
    free(spectrum->bar_p_med);
    free(spectrum->bar_onset);
    free(spectrum->bar_tonal);
    free(spectrum->bar_sustain);
    free(spectrum->bar_broadband);
    free(spectrum->bar_perc_score);
    free(spectrum->bar_harm_score);
    free(spectrum->bar_bark);
    free(spectrum->mask_kernel);
    free(spectrum->bar_ema_db);
    free(spectrum->bar_tonality);
    free(spectrum->bar_q);
    free(spectrum->side_history);
    free(spectrum->side_magnitude);
    free(spectrum->bar_center);
    free(spectrum->bar_vocal_ema);

    free(spectrum);
}

void sr_spectrum_set_channels(SRSpectrum *spectrum, int channels) {
    if (!spectrum || channels <= 0) return;
    spectrum->channels = channels;
}

void sr_spectrum_set_smoothing(SRSpectrum *spectrum, float smoothing) {
    if (!spectrum) return;
    if (smoothing < 0.0f) smoothing = 0.0f;
    if (smoothing > 1.0f) smoothing = 1.0f;
    spectrum->smoothing = smoothing;
}

void sr_spectrum_set_db_range(SRSpectrum *spectrum, float min_db, float max_db) {
    if (!spectrum) return;
    spectrum->min_db = min_db;
    spectrum->max_db = max_db;
}

void sr_spectrum_set_mode(SRSpectrum *spectrum, SRSpectrumMode mode) {
    if (!spectrum) return;
    spectrum->mode = (mode == SR_SPECTRUM_SIMPLE)
                         ? SR_SPECTRUM_SIMPLE
                         : SR_SPECTRUM_PSYCHOACOUSTIC;
}

void sr_spectrum_analyze(SRSpectrum *spectrum, const float *samples, int num_samples) {
    if (!spectrum || !samples || num_samples <= 0) return;

    int channels = spectrum->channels;
    int num_frames = num_samples / channels;
    int n = spectrum->num_bars;

    /* Fill FFT input with windowed mono samples */
    int copy_frames = (num_frames < spectrum->fft_size) ? num_frames : spectrum->fft_size;

    /* Compute frame mono RMS loudness for adaptive beat-bar height scaling */
    float rms_sum_sq = 0.0f;
    for (int i = 0; i < num_frames; i++) {
        const float *frame = samples + i * channels;
        float mono = 0.0f;
        for (int channel = 0; channel < channels; channel++) {
            mono += frame[channel];
        }
        mono /= (float)channels;
        rms_sum_sq += mono * mono;
    }
    float frame_rms = (num_frames > 0) ? sqrtf(rms_sum_sq / (float)num_frames) : 0.0f;
    float inst_loud_db = (frame_rms > 1e-6f) ? (20.0f * log10f(frame_rms)) : -80.0f;

    /* Keep a rolling analysis window so visual motion stays stable at high FPS. */
    if (copy_frames < spectrum->fft_size) {
        memmove(spectrum->history,
                spectrum->history + copy_frames,
                (size_t)(spectrum->fft_size - copy_frames) * sizeof(float));
        if (channels >= 2) {
            memmove(spectrum->side_history,
                    spectrum->side_history + copy_frames,
                    (size_t)(spectrum->fft_size - copy_frames) * sizeof(float));
        }
    }
    for (int i = 0; i < copy_frames; i++) {
        const float *frame = samples + i * channels;
        float mono = 0.0f;
        for (int channel = 0; channel < channels; channel++) {
            mono += frame[channel];
        }
        mono /= (float)channels;
        spectrum->history[spectrum->fft_size - copy_frames + i] = mono;
        if (channels >= 2) {
            spectrum->side_history[spectrum->fft_size - copy_frames + i] =
                0.5f * (frame[0] - frame[1]);
        }
    }
    spectrum->history_filled += copy_frames;
    if (spectrum->history_filled > spectrum->fft_size) {
        spectrum->history_filled = spectrum->fft_size;
    }
    memcpy(spectrum->fft_input, spectrum->history,
           (size_t)spectrum->fft_size * sizeof(float));
    for (int i = 0; i < spectrum->fft_size; i++) {
        spectrum->fft_input[i] *= spectrum->window[i];
    }

    /* Execute FFT */
    fftwf_execute(spectrum->fft_plan);

    /* Compute single-sided Hann-compensated linear magnitude per bin */
    int num_bins = spectrum->fft_size / 2 + 1;
    int max_bin = spectrum->fft_size / 2;
    float mag_scale = 4.0f / (float)spectrum->fft_size;

    for (int i = 0; i < num_bins; i++) {
        float re = spectrum->fft_output[i][0];
        float im = spectrum->fft_output[i][1];
        spectrum->magnitude[i] = sqrtf(re * re + im * im) * mag_scale;
    }

    /* Stereo side-channel FFT for center-focused vocal isolation */
    if (channels >= 2) {
        for (int i = 0; i < spectrum->fft_size; i++) {
            spectrum->fft_input[i] = spectrum->side_history[i] * spectrum->window[i];
        }
        fftwf_execute(spectrum->fft_plan);
        for (int i = 0; i < num_bins; i++) {
            float re = spectrum->fft_output[i][0];
            float im = spectrum->fft_output[i][1];
            spectrum->side_magnitude[i] = sqrtf(re * re + im * im) * mag_scale;
        }
    }

    /* Frame delta time & FPS-independent smoothing factors */
    float dt = (float)num_frames / (float)spectrum->sample_rate;
    if (dt < 0.001f) dt = 0.001f;
    if (dt > 0.25f) dt = 0.25f;
    float fps_scale = clampf_fft(dt * 30.0f, 0.05f, 4.0f);

    float db_range = spectrum->max_db - spectrum->min_db;
    if (db_range < 1.0f) db_range = 1.0f;

    float *raw_db = spectrum->bar_raw_db;
    float *x = spectrum->bar_norm_x;

    /* 1 & 2. Map fractional log bands to perceptually weighted dB & normalized level */
    for (int bar = 0; bar < n; bar++) {
        float lo = spectrum->bar_bin_lo[bar];
        float hi = spectrum->bar_bin_hi[bar];
        float span = hi - lo;
        float band_mag = 0.0f;

        if (span < 1.0f) {
            float fbin_mid = 0.5f * (lo + hi);
            int idx0 = (int)floorf(fbin_mid);
            int idx1 = idx0 + 1;
            if (idx0 < 1) idx0 = 1;
            if (idx0 > max_bin) idx0 = max_bin;
            if (idx1 > max_bin) idx1 = max_bin;
            float frac = fbin_mid - floorf(fbin_mid);
            band_mag = spectrum->magnitude[idx0] * (1.0f - frac) +
                       spectrum->magnitude[idx1] * frac;
        } else {
            int k_start = (int)floorf(lo);
            int k_end = (int)ceilf(hi) - 1;
            if (k_start < 1) k_start = 1;
            if (k_end > max_bin) k_end = max_bin;

            float sum_sq = 0.0f;
            float sum_w = 0.0f;
            float peak_mag = 0.0f;
            for (int k = k_start; k <= k_end; k++) {
                float bin_a = (float)k;
                float bin_b = (float)(k + 1);
                float ov_lo = (lo > bin_a) ? lo : bin_a;
                float ov_hi = (hi < bin_b) ? hi : bin_b;
                float w = ov_hi - ov_lo;
                if (w <= 0.0f) continue;
                float m = spectrum->magnitude[k];
                sum_sq += w * m * m;
                sum_w += w;
                if (m > peak_mag) peak_mag = m;
            }
            float rms_mag = (sum_w > 0.0f) ? sqrtf(sum_sq / sum_w) : 0.0f;
            band_mag = 0.50f * rms_mag + 0.50f * peak_mag;
        }

        float db = (band_mag > 1e-10f ? 20.0f * log10f(band_mag) : -120.0f) +
                   spectrum->bar_eq_db[bar];
        raw_db[bar] = db;
        x[bar] = clampf_fft((db - spectrum->min_db) / db_range, 0.0f, 1.0f);

        /* Per-bar center-focus weight for stereo vocal isolation */
        spectrum->bar_center[bar] = 1.0f;
        if (channels >= 2 &&
            spectrum->bar_freq[bar] >= 200.0f &&
            spectrum->bar_freq[bar] <= 4600.0f) {
            float mid_p = 0.0f;
            float side_p = 0.0f;
            if (span < 1.0f) {
                float fbin_mid = 0.5f * (lo + hi);
                int idx0 = (int)floorf(fbin_mid);
                int idx1 = idx0 + 1;
                if (idx0 < 1) idx0 = 1;
                if (idx0 > max_bin) idx0 = max_bin;
                if (idx1 > max_bin) idx1 = max_bin;
                float frac = fbin_mid - floorf(fbin_mid);
                float mm = spectrum->magnitude[idx0] * (1.0f - frac) +
                           spectrum->magnitude[idx1] * frac;
                float sm = spectrum->side_magnitude[idx0] * (1.0f - frac) +
                           spectrum->side_magnitude[idx1] * frac;
                mid_p = mm * mm;
                side_p = sm * sm;
            } else {
                int k_start = (int)floorf(lo);
                int k_end = (int)ceilf(hi) - 1;
                if (k_start < 1) k_start = 1;
                if (k_end > max_bin) k_end = max_bin;
                for (int k = k_start; k <= k_end; k++) {
                    float bin_a = (float)k;
                    float bin_b = (float)(k + 1);
                    float ov_lo = (lo > bin_a) ? lo : bin_a;
                    float ov_hi = (hi < bin_b) ? hi : bin_b;
                    float w = ov_hi - ov_lo;
                    if (w <= 0.0f) continue;
                    float mm = spectrum->magnitude[k];
                    float sm = spectrum->side_magnitude[k];
                    mid_p += w * mm * mm;
                    side_p += w * sm * sm;
                }
            }
            float center_ratio = mid_p / (mid_p + side_p + 1e-12f);
            float center_purity = clampf_fft((center_ratio - 0.52f) / 0.40f, 0.0f, 1.0f);
            spectrum->bar_center[bar] = 0.14f + 0.86f * center_purity;
        }

        if (spectrum->mode == SR_SPECTRUM_PSYCHOACOUSTIC) {
            /* Per-bar FFT spectral tonality (1 - SFM) over at least 5 bins centered on the bar */
            int tk0 = (int)floorf(lo);
            int tk1 = (int)ceilf(hi);
            int mid_k = (int)lroundf(0.5f * (lo + hi));
            if (tk1 - tk0 + 1 < 5) {
                tk0 = mid_k - 2;
                tk1 = mid_k + 2;
            }
            if (tk0 < 1) tk0 = 1;
            if (tk1 > max_bin) tk1 = max_bin;
            int tcnt = tk1 - tk0 + 1;
            if (tcnt >= 2) {
                double sum_ln = 0.0, sum_p = 0.0;
                for (int k = tk0; k <= tk1; k++) {
                    float p = spectrum->magnitude[k] * spectrum->magnitude[k] + 1e-12f;
                    sum_ln += log((double)p);
                    sum_p += (double)p;
                }
                double gm = exp(sum_ln / (double)tcnt);
                double am = sum_p / (double)tcnt;
                float sfm = (am > 1e-12) ? (float)(gm / am) : 1.0f;
                spectrum->bar_tonality[bar] = clampf_fft(1.0f - sfm, 0.0f, 1.0f);
            } else {
                spectrum->bar_tonality[bar] = 0.0f;
            }
        }
    }

    /* 3. Update FPS-independent rolling HPSS ring buffer (~162 ms window) */
    spectrum->hpss_slice_accum += dt;
    if (spectrum->hpss_count == 0 || spectrum->hpss_slice_accum >= HPSS_SLICE_INTERVAL_SEC) {
        if (spectrum->hpss_count > 0) {
            int prev_idx = (spectrum->hpss_head + HPSS_TIME_SLICES - 1) % HPSS_TIME_SLICES;
            memcpy(spectrum->bar_prev_slice,
                   spectrum->hpss_ring + (size_t)prev_idx * (size_t)n,
                   (size_t)n * sizeof(float));
        } else {
            memcpy(spectrum->bar_prev_slice, x, (size_t)n * sizeof(float));
        }
        memcpy(spectrum->hpss_ring + (size_t)spectrum->hpss_head * (size_t)n,
               x, (size_t)n * sizeof(float));
        spectrum->hpss_head = (spectrum->hpss_head + 1) % HPSS_TIME_SLICES;
        if (spectrum->hpss_count < HPSS_TIME_SLICES) {
            spectrum->hpss_count++;
        }
        if (spectrum->hpss_slice_accum >= HPSS_SLICE_INTERVAL_SEC) {
            spectrum->hpss_slice_accum -= HPSS_SLICE_INTERVAL_SEC;
            if (spectrum->hpss_slice_accum > HPSS_SLICE_INTERVAL_SEC) {
                spectrum->hpss_slice_accum = 0.0f;
            }
        }
    }

    /* 4. Per-bar causal HPSS medians & perceptual salience features */
    float *h_med = spectrum->bar_h_med;
    float *p_med = spectrum->bar_p_med;
    float *onset = spectrum->bar_onset;
    float *tonal = spectrum->bar_tonal;
    float *sustain = spectrum->bar_sustain;
    float *broadband = spectrum->bar_broadband;
    float *perc_score = spectrum->bar_perc_score;
    float *harm_score = spectrum->bar_harm_score;

    float perc_smooth = expf(-dt / 0.055f);
    float total_perc_sq = 0.0f;
    float total_harm_sq = 0.0f;

    for (int b = 0; b < n; b++) {
        float t_vals[HPSS_TIME_SLICES];
        int tc = spectrum->hpss_count;
        if (tc <= 0) {
            h_med[b] = x[b];
        } else {
            for (int s = 0; s < tc; s++) {
                t_vals[s] = spectrum->hpss_ring[(size_t)s * (size_t)n + (size_t)b];
            }
            h_med[b] = median_small(t_vals, tc);
        }

        float f_vals[HPSS_FREQ_HALF_WINDOW * 2 + 1];
        int fc = 0;
        for (int k = b - HPSS_FREQ_HALF_WINDOW; k <= b + HPSS_FREQ_HALF_WINDOW; k++) {
            int idx = k;
            if (idx < 0) idx = 0;
            if (idx >= n) idx = n - 1;
            f_vals[fc++] = x[idx];
        }
        p_med[b] = median_small(f_vals, fc);

        float onset_med = x[b] - h_med[b];
        if (onset_med < 0.0f) onset_med = 0.0f;
        float onset_fast = x[b] - spectrum->bar_prev_slice[b];
        if (onset_fast < 0.0f) onset_fast = 0.0f;
        onset[b] = 0.65f * onset_med + 0.35f * onset_fast;

        tonal[b] = x[b] - p_med[b];
        if (tonal[b] < 0.0f) tonal[b] = 0.0f;

        sustain[b] = (x[b] < h_med[b]) ? x[b] : h_med[b];
        broadband[b] = p_med[b] / (x[b] + 0.08f);

        float ps = onset[b] * 2.4f + 0.35f * broadband[b] * onset_med * 2.0f;
        if (ps > 1.0f) ps = 1.0f;
        float hs = 0.55f * sustain[b] + 1.50f * tonal[b];
        if (hs > 1.0f) hs = 1.0f;

        perc_score[b] = ps;
        harm_score[b] = hs;
        total_perc_sq += ps * ps;
        total_harm_sq += hs * hs;

        float inst_perc = ps / (ps + hs + 0.08f);
        spectrum->bar_percussive[b] = inst_perc * (1.0f - perc_smooth) +
                                      spectrum->bar_percussive[b] * perc_smooth;
    }

    /* 5. Aggregate the 5 musical elements & track live peak bar anchors */
    float kick_sum = 0.0f, kick_w = 0.0f;
    float bass_sum = 0.0f, bass_w = 0.0f;
    float chord_sum = 0.0f, chord_w = 0.0f;
    int chord_peaks = 0;
    float snare_hi_sum = 0.0f, snare_hi_w = 0.0f;
    float snare_lo_sum = 0.0f, snare_lo_w = 0.0f;
    float hats_sum = 0.0f, hats_w = 0.0f;
    float vocal_sq_sum = 0.0f, vocal_w = 0.0f;
    float vocal_top[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float syl_flux_sum = 0.0f, syl_flux_w = 0.0f;
    float syl_energy_sum = 0.0f, syl_energy_w = 0.0f;
    float syl_top[3] = { 0.0f, 0.0f, 0.0f };
    float vocal_ema_a = expf(-dt / 0.085f);

    float best_val[5] = { -1.0f, -1.0f, -1.0f, -1.0f, -1.0f };
    int best_bar[5] = { 0, 0, 0, 0, 0 };
    int mid_bar[5] = { 0, 0, n / 2, n / 2, n - 1 };
    int mid_cnt[5] = { 0, 0, 0, 0, 0 };
    int mid_sum[5] = { 0, 0, 0, 0, 0 };

    float cent_num = 0.0f, cent_den = 0.0f;

    for (int b = 0; b < n; b++) {
        float f = spectrum->bar_freq[b];
        float e2 = x[b] * x[b];
        cent_num += (float)b * e2;
        cent_den += e2;

        if (f >= 35.0f && f <= 145.0f) {
            float v = x[b] * onset[b] * 3.2f;
            kick_sum += v;
            kick_w += 1.0f;
            mid_sum[0] += b; mid_cnt[0]++;
            if (v > best_val[0]) { best_val[0] = v; best_bar[0] = b; }
        }
        if (f >= 35.0f && f <= 180.0f) {
            float v = sustain[b] * (1.0f - 0.6f * perc_score[b]);
            bass_sum += v;
            bass_w += 1.0f;
            mid_sum[1] += b; mid_cnt[1]++;
            if (v > best_val[1]) { best_val[1] = v; best_bar[1] = b; }
        }
        if (f >= 180.0f && f <= 3800.0f) {
            float v = 0.55f * sustain[b] + 1.45f * tonal[b];
            chord_sum += v;
            chord_w += 1.0f;
            mid_sum[2] += b; mid_cnt[2]++;
            if (v > best_val[2]) { best_val[2] = v; best_bar[2] = b; }
            if (b > 0 && b < n - 1 &&
                x[b] > x[b - 1] && x[b] >= x[b + 1] &&
                tonal[b] > 0.04f && x[b] > 0.18f) {
                chord_peaks++;
            }
        }
        if (f >= 950.0f && f <= 5500.0f) {
            float v = x[b] * onset[b] * broadband[b] * 4.2f;
            snare_hi_sum += v;
            snare_hi_w += 1.0f;
            mid_sum[3] += b; mid_cnt[3]++;
            if (v > best_val[3]) { best_val[3] = v; best_bar[3] = b; }
        }
        if (f >= 200.0f && f <= 500.0f) {
            snare_lo_sum += x[b] * onset[b] * 2.8f;
            snare_lo_w += 1.0f;
        }
        if (f >= 6000.0f && f <= 15000.0f) {
            float v = x[b] * (0.75f * onset[b] * 3.6f + 0.25f * broadband[b] * x[b]);
            hats_sum += v;
            hats_w += 1.0f;
            mid_sum[4] += b; mid_cnt[4]++;
            if (v > best_val[4]) { best_val[4] = v; best_bar[4] = b; }
        }
        float w_voc = band_weight_log(f, 220.0f, 340.0f, 2800.0f, 4400.0f);
        if (w_voc > 0.001f) {
            float anti_perc = clampf_fft(1.0f - 0.85f * perc_score[b], 0.12f, 1.0f);
            float noise_rej = clampf_fft(1.20f - 0.90f * broadband[b], 0.15f, 1.0f);
            float tonality_w = (spectrum->mode == SR_SPECTRUM_PSYCHOACOUSTIC)
                ? (clampf_fft((spectrum->bar_tonality[b] - 0.25f) / 0.45f, 0.08f, 1.0f) * noise_rej)
                : noise_rej;
            float v_inst = w_voc * spectrum->bar_center[b] * tonality_w * x[b];
            float prev_v = spectrum->bar_vocal_ema[b];
            spectrum->bar_vocal_ema[b] = v_inst * (1.0f - vocal_ema_a) + prev_v * vocal_ema_a;
            float dv = v_inst - prev_v;
            if (dv > 0.0f) {
                syl_flux_sum += dv * dv;
                syl_flux_w += w_voc;
                if (dv > syl_top[2]) {
                    syl_top[2] = dv;
                    for (int k = 2; k > 0 && syl_top[k] > syl_top[k - 1]; k--) {
                        float tmp = syl_top[k - 1];
                        syl_top[k - 1] = syl_top[k];
                        syl_top[k] = tmp;
                    }
                }
            }
            syl_energy_sum += v_inst * v_inst;
            syl_energy_w += w_voc;
            float harm_sal = clampf_fft(0.55f * sustain[b] + 1.50f * tonal[b] + 0.25f * x[b], 0.0f, 1.35f);
            float v = w_voc * spectrum->bar_center[b] * anti_perc * tonality_w * harm_sal;
            vocal_sq_sum += v * v;
            vocal_w += w_voc;
            if (v > vocal_top[3]) {
                vocal_top[3] = v;
                for (int k = 3; k > 0 && vocal_top[k] > vocal_top[k - 1]; k--) {
                    float tmp = vocal_top[k - 1];
                    vocal_top[k - 1] = vocal_top[k];
                    vocal_top[k] = tmp;
                }
            }
        }
    }

    float kick_raw = (kick_w > 0.0f) ? clampf_fft(kick_sum / kick_w, 0.0f, 1.0f) : 0.0f;
    float bass_raw = (bass_w > 0.0f) ? clampf_fft(bass_sum / bass_w, 0.0f, 1.0f) : 0.0f;
    float poly_mult = clampf_fft(0.55f + 0.15f * (float)chord_peaks, 0.55f, 1.25f);
    float chords_raw = (chord_w > 0.0f)
        ? clampf_fft((chord_sum / chord_w) * poly_mult, 0.0f, 1.0f)
        : 0.0f;
    float snare_hi = (snare_hi_w > 0.0f) ? (snare_hi_sum / snare_hi_w) : 0.0f;
    float snare_lo = (snare_lo_w > 0.0f) ? (snare_lo_sum / snare_lo_w) : 0.0f;
    float snare_raw = clampf_fft(0.70f * snare_hi + 0.30f * snare_lo, 0.0f, 1.0f);
    float hats_raw = (hats_w > 0.0f) ? clampf_fft(hats_sum / hats_w, 0.0f, 1.0f) : 0.0f;

    float vocal_rms = (vocal_w > 0.0f) ? sqrtf(vocal_sq_sum / vocal_w) : 0.0f;
    float vocal_peak4 = 0.25f * (vocal_top[0] + vocal_top[1] + vocal_top[2] + vocal_top[3]);
    float vocal_score = 0.58f * vocal_peak4 + 0.42f * vocal_rms;
    float vocal_raw = clampf_fft((vocal_score - 0.14f) / 0.56f, 0.0f, 1.0f);
    if (spectrum->hpss_count < 3) {
        vocal_raw = 0.0f;
    }

    if (!spectrum->vocal_floor_init) {
        spectrum->vocal_floor = vocal_raw;
        spectrum->vocal_floor_init = true;
    } else {
        spectrum->vocal_floor = smooth_env(spectrum->vocal_floor, vocal_raw, dt, 1.60f, 0.85f);
    }
    float vocal_rel = clampf_fft((vocal_raw - spectrum->vocal_floor * 0.68f) / 0.44f, 0.0f, 1.0f);
    float vocal_gate = clampf_fft(vocal_raw / 0.16f, 0.0f, 1.0f);
    float vocal_dyn_raw = clampf_fft((0.48f * vocal_raw + 0.52f * vocal_rel) * vocal_gate, 0.0f, 1.0f);

    SRSpectrumElements *el = &spectrum->elements;
    el->kick           = smooth_env(el->kick,           kick_raw,      dt, 0.015f, 0.140f);
    el->bass           = smooth_env(el->bass,           bass_raw,      dt, 0.035f, 0.220f);
    el->chords         = smooth_env(el->chords,         chords_raw,    dt, 0.035f, 0.220f);
    el->snare          = smooth_env(el->snare,          snare_raw,     dt, 0.015f, 0.140f);
    el->hats           = smooth_env(el->hats,           hats_raw,      dt, 0.015f, 0.140f);
    el->vocal          = smooth_env(el->vocal,          vocal_raw,     dt, 0.024f, 0.145f);
    el->vocal_dynamics = smooth_env(el->vocal_dynamics, vocal_dyn_raw, dt, 0.020f, 0.135f);

    float syl_rms = (syl_flux_w > 0.0f) ? sqrtf(syl_flux_sum / syl_flux_w) : 0.0f;
    float syl_peak3 = (syl_top[0] + syl_top[1] + syl_top[2]) / 3.0f;
    float syl_flux = 0.65f * syl_peak3 + 0.35f * syl_rms;

    float syl_cur_e = (syl_energy_w > 0.0f) ? sqrtf(syl_energy_sum / syl_energy_w) : 0.0f;
    spectrum->vocal_env_fast = smooth_env(spectrum->vocal_env_fast, syl_cur_e, dt, 0.012f, 0.055f);
    spectrum->vocal_env_slow = smooth_env(spectrum->vocal_env_slow, syl_cur_e, dt, 0.110f, 0.140f);
    float syl_amp_onset = spectrum->vocal_env_fast - spectrum->vocal_env_slow;
    if (syl_amp_onset < 0.0f) syl_amp_onset = 0.0f;

    float syl_comb = 0.75f * syl_flux + 0.85f * syl_amp_onset;
    spectrum->vocal_flux_floor = smooth_env(spectrum->vocal_flux_floor, syl_comb, dt, 0.80f, 0.45f);
    float syl_above = syl_comb - spectrum->vocal_flux_floor * 0.55f;
    if (syl_above < 0.0f) syl_above = 0.0f;

    float snare_guard = clampf_fft(1.0f - 1.35f * snare_raw, 0.15f, 1.0f);
    float syl_raw = clampf_fft((syl_above - 0.055f) / 0.24f, 0.0f, 1.0f) * snare_guard;
    if (spectrum->hpss_count < 3) {
        syl_raw = 0.0f;
    }
    el->vocal_syllable = smooth_env(el->vocal_syllable, syl_raw, dt, 0.008f, 0.055f);

    /* Smooth element spectral anchors & frequencies */
    bool first_slice = (spectrum->hpss_count <= 1);
    for (int e = 0; e < 5; e++) {
        if (mid_cnt[e] > 0) mid_bar[e] = mid_sum[e] / mid_cnt[e];
        float target_bar = (best_val[e] > 0.001f) ? (float)best_bar[e] : (float)mid_bar[e];
        if (first_slice) {
            el->elem_bar[e] = target_bar;
        } else {
            el->elem_bar[e] = smooth_env(el->elem_bar[e], target_bar, dt, 0.090f, 0.090f);
        }
        el->elem_freq_hz[e] = log_interp_bar_freq(spectrum, el->elem_bar[e]);
    }

    /* 5b. Parabolic-interpolated pitch-class chromagram & dominant harmonic peak */
    spectrum->track_elapsed_sec += dt;
    float chroma_inst[12] = { 0 };
    int k_min = (int)(95.0f * (float)spectrum->fft_size / (float)spectrum->sample_rate);
    int k_max = (int)(4200.0f * (float)spectrum->fft_size / (float)spectrum->sample_rate);
    if (k_min < 2) k_min = 2;
    if (k_max > max_bin - 1) k_max = max_bin - 1;

    float dom_score = 0.0f;
    float dom_freq = 0.0f;
    int dom_midi = 0;

    for (int k = k_min; k <= k_max; k++) {
        float mk = spectrum->magnitude[k];
        if (mk <= 1e-4f || mk <= spectrum->magnitude[k - 1] || mk < spectrum->magnitude[k + 1]) {
            continue;
        }
        float la = logf(spectrum->magnitude[k - 1] + 1e-9f);
        float lb = logf(mk + 1e-9f);
        float lc = logf(spectrum->magnitude[k + 1] + 1e-9f);
        float denom = la - 2.0f * lb + lc;
        float delta = (fabsf(denom) > 1e-9f)
            ? clampf_fft(0.5f * (la - lc) / denom, -0.5f, 0.5f)
            : 0.0f;

        float freq = ((float)k + delta) * (float)spectrum->sample_rate / (float)spectrum->fft_size;
        if (freq < 60.0f) continue;

        float midi_f = 69.0f + 12.0f * log2f(freq / 440.0f);
        float pc_f = fmodf(midi_f, 12.0f);
        if (pc_f < 0.0f) pc_f += 12.0f;
        int pc0 = ((int)floorf(pc_f)) % 12;
        int pc1 = (pc0 + 1) % 12;
        float frac = pc_f - floorf(pc_f);

        float w = mk * mk * band_weight_log(freq, 95.0f, 180.0f, 2600.0f, 4200.0f);
        chroma_inst[pc0] += w * (1.0f - frac);
        chroma_inst[pc1] += w * frac;

        if (freq >= 120.0f && freq <= 3500.0f) {
            float sc = mk * powf(10.0f, compute_perceptual_eq_db(freq) * 0.05f);
            if (sc > dom_score) {
                dom_score = sc;
                dom_freq = freq;
                dom_midi = (int)roundf(midi_f);
            }
        }
    }

    float max_c = 0.0f;
    for (int i = 0; i < 12; i++) {
        if (chroma_inst[i] > max_c) max_c = chroma_inst[i];
    }
    if (max_c > 1e-7f) {
        float key_tau = fminf(8.0f, spectrum->track_elapsed_sec + 1.2f);
        for (int i = 0; i < 12; i++) {
            float cn = chroma_inst[i] / max_c;
            spectrum->chroma_short[i] = smooth_env(spectrum->chroma_short[i], cn, dt, 0.120f, 0.450f);
            spectrum->chroma_key[i] = smooth_env(spectrum->chroma_key[i], cn, dt, key_tau, key_tau);
        }
    } else {
        for (int i = 0; i < 12; i++) {
            spectrum->chroma_short[i] = smooth_env(spectrum->chroma_short[i], 0.0f, dt, 0.120f, 0.450f);
        }
    }

    float max_short = 0.0f;
    for (int i = 0; i < 12; i++) {
        if (spectrum->chroma_short[i] > max_short) max_short = spectrum->chroma_short[i];
    }
    for (int i = 0; i < 12; i++) {
        el->chroma[i] = (max_short > 1e-5f) ? (spectrum->chroma_short[i] / max_short) : 0.0f;
    }

    /* Key detection (Krumhansl-Schmuckler with hysteresis) */
    float best_corr = -2.0f, second_corr = -2.0f;
    int best_key_root = -1;
    bool best_key_minor = false;
    float cur_key_corr = -2.0f;

    float key_energy = 0.0f;
    for (int i = 0; i < 12; i++) key_energy += spectrum->chroma_key[i];
    if (key_energy > 1e-4f) {
        for (int r = 0; r < 12; r++) {
            for (int m = 0; m < 2; m++) {
                float corr = pearson_corr_shifted(spectrum->chroma_key,
                                                  m ? KS_MINOR : KS_MAJOR, r);
                if (el->key_root == r && (int)el->key_is_minor == m) {
                    cur_key_corr = corr;
                }
                if (corr > best_corr) {
                    second_corr = best_corr;
                    best_corr = corr;
                    best_key_root = r;
                    best_key_minor = (m != 0);
                } else if (corr > second_corr) {
                    second_corr = corr;
                }
            }
        }
        if (el->key_root < 0 || best_corr > cur_key_corr + 0.06f) {
            el->key_root = best_key_root;
            el->key_is_minor = best_key_minor;
            spectrum->key_corr_current = best_corr;
        } else {
            spectrum->key_corr_current = cur_key_corr;
        }
        el->key_confidence = clampf_fft((best_corr - second_corr) * 3.5f +
                                        fmaxf(0.0f, best_corr) * 0.55f,
                                        0.0f, 1.0f);
    }

    /* Live short-term chord triad detection */
    if (max_short > 1e-4f) {
        float best_sc = -10.0f, second_sc = -10.0f;
        int best_cr = -1;
        bool best_cm = false;
        float cur_sc = -10.0f;

        for (int r = 0; r < 12; r++) {
            for (int m = 0; m < 2; m++) {
                int third = (r + (m ? 3 : 4)) % 12;
                int fifth = (r + 7) % 12;
                float sc = 1.0f * el->chroma[r] +
                           0.85f * el->chroma[third] +
                           0.90f * el->chroma[fifth];
                float non_chord = 0.0f;
                for (int pc = 0; pc < 12; pc++) {
                    if (pc == r || pc == third || pc == fifth) continue;
                    non_chord += el->chroma[pc];
                }
                sc -= 0.22f * non_chord;
                if (el->chord_root == r && (int)el->chord_is_minor == m) {
                    cur_sc = sc;
                }
                if (sc > best_sc) {
                    second_sc = best_sc;
                    best_sc = sc;
                    best_cr = r;
                    best_cm = (m != 0);
                } else if (sc > second_sc) {
                    second_sc = sc;
                }
            }
        }
        if (el->chord_root < 0 || best_sc > cur_sc + 0.09f) {
            el->chord_root = best_cr;
            el->chord_is_minor = best_cm;
            spectrum->chord_score_current = best_sc;
        } else {
            spectrum->chord_score_current = cur_sc;
        }
        el->chord_confidence = clampf_fft((best_sc - second_sc) * 2.5f +
                                          fmaxf(0.0f, best_sc) * 0.35f,
                                          0.0f, 1.0f);
    } else {
        el->chord_confidence = smooth_env(el->chord_confidence, 0.0f, dt, 0.080f, 0.250f);
    }

    /* Dominant harmonic pitch */
    if (dom_freq > 0.0f) {
        if (el->dominant_freq_hz <= 0.0f) {
            el->dominant_freq_hz = dom_freq;
        } else {
            float semitones = fabsf(12.0f * log2f(dom_freq / el->dominant_freq_hz));
            if (semitones > 2.0f) {
                el->dominant_freq_hz = dom_freq;
            } else {
                el->dominant_freq_hz = smooth_env(el->dominant_freq_hz, dom_freq, dt, 0.120f, 0.120f);
            }
        }
        el->dominant_midi = dom_midi;
    }

    /* Perceptual spectral centroid */
    if (cent_den > 1e-6f && n > 1) {
        float c_bar = cent_num / cent_den;
        if (first_slice) {
            el->centroid_bar = c_bar;
        } else {
            el->centroid_bar = smooth_env(el->centroid_bar, c_bar, dt, 0.140f, 0.140f);
        }
        float max_freq = fminf(15500.0f, (float)spectrum->sample_rate * 0.45f);
        if (max_freq <= 32.0f) max_freq = 64.0f;
        el->centroid_hz = 32.0f * powf(max_freq / 32.0f,
                                       clampf_fft(el->centroid_bar / (float)(n - 1), 0.0f, 1.0f));
    }

    float total_energy = total_harm_sq + total_perc_sq;
    float h_ratio_raw = (total_energy > 1e-4f) ? (total_harm_sq / total_energy) : 0.5f;
    el->harmonic_ratio = smooth_env(el->harmonic_ratio, h_ratio_raw, dt, 0.120f, 0.120f);
    el->percussive_ratio = 1.0f - el->harmonic_ratio;
    el->loudness_db = smooth_env(el->loudness_db, inst_loud_db, dt, 0.045f, 0.200f);

    /* 6. Active dB boost values */
    el->kick_boost_db   = el->kick   * 5.5f;
    el->bass_boost_db   = el->bass   * 2.2f;
    el->chords_boost_db = el->chords * 5.0f;
    el->snare_boost_db  = el->snare  * 5.0f;
    el->hats_boost_db   = el->hats   * 4.5f;

    /* 7. Bar height mapping & smoothing */
    if (spectrum->mode == SR_SPECTRUM_SIMPLE) {
        /* Legacy simple dB + salience clarity-dip mapping */
        float smoothing = spectrum->smoothing;
        float attack_alpha = 0.0f;
        float decay_alpha = 0.0f;
        if (smoothing > 0.0f) {
            decay_alpha = powf(fminf(0.92f, smoothing * 0.86f), fps_scale);
            attack_alpha = powf(smoothing * 0.12f, fps_scale);
        }

        for (int b = 0; b < n; b++) {
            float boost_db = compute_bar_boost_db(
                spectrum->bar_freq[b], el, onset[b], sustain[b], tonal[b], broadband[b]);

            float salience = perc_score[b] + harm_score[b];
            if (salience > 1.0f) salience = 1.0f;
            float clarity_dip = -2.0f * (1.0f - salience);

            float normalized = (raw_db[b] + boost_db + clarity_dip - spectrum->min_db) / db_range;
            normalized = clampf_fft(normalized, 0.0f, 1.0f);
            normalized = powf(normalized, 1.22f);

            float prev = spectrum->bar_smoothed[b];
            float alpha = (normalized > prev) ? attack_alpha : decay_alpha;
            spectrum->bar_smoothed[b] = normalized * (1.0f - alpha) + prev * alpha;
        }

        /* Subtle 1-pass spatial smoothing [0.06, 0.88, 0.06] with clamped edges */
        for (int bar = 0; bar < n; bar++) {
            float left = spectrum->bar_smoothed[bar > 0 ? bar - 1 : 0];
            float center = spectrum->bar_smoothed[bar];
            float right = spectrum->bar_smoothed[bar < n - 1 ? bar + 1 : n - 1];
            spectrum->bar_temp[bar] = 0.06f * left + 0.88f * center + 0.06f * right;
        }
        memcpy(spectrum->bars, spectrum->bar_temp, (size_t)n * sizeof(float));
    } else {
        /* Psychoacoustic foreground shaping: asymmetric Bark masking, tonality,
         * harmonic fundamental support, transient novelty, and adaptive figure-ground contrast */
        float *p_lin = spectrum->bar_norm_x; /* Reuse scratch safely (HPSS & elements done) */
        float *q_vals = spectrum->bar_q;
        float *q_sorted = spectrum->bar_temp;
        float max_raw_db = -120.0f;
        for (int b = 0; b < n; b++) {
            p_lin[b] = powf(10.0f, clampf_fft(raw_db[b], -120.0f, 12.0f) * 0.1f);
            if (raw_db[b] > max_raw_db) max_raw_db = raw_db[b];
        }

        float min_f = spectrum->bar_freq[0];
        float max_f = spectrum->bar_freq[n - 1];
        float log_span = (max_f > min_f && min_f > 0.0f) ? logf(max_f / min_f) : 1.0f;
        float ema_alpha = expf(-dt / 0.120f);
        float attack_alpha = expf(-dt / 0.015f);
        float decay_alpha = expf(-dt / 0.140f);
        if (spectrum->smoothing <= 0.001f) {
            attack_alpha = 0.0f;
            decay_alpha = 0.0f;
        }

        for (int b = 0; b < n; b++) {
            float f = spectrum->bar_freq[b];
            float boost_db = compute_bar_boost_db(
                f, el, onset[b], sustain[b], tonal[b], broadband[b]);

            /* Simultaneous masking threshold M_b (asymmetric Bark spreading) */
            const float *mk = spectrum->mask_kernel + (size_t)b * (size_t)n;
            float mask_pow = 1e-12f;
            for (int j = 0; j < n; j++) {
                mask_pow += p_lin[j] * mk[j];
            }
            float m_db = 10.0f * log10f(mask_pow);

            /* Harmonic fundamental support H_b from 2f, 3f, 4f */
            float h_sup = 0.0f;
            if (f <= 4200.0f && min_f > 0.0f) {
                float w_sum = 0.0f;
                static const float mults[3] = { 2.0f, 3.0f, 4.0f };
                static const float hw[3] = { 0.50f, 0.333333f, 0.25f };
                for (int m = 0; m < 3; m++) {
                    float hf = f * mults[m];
                    if (hf > max_f) break;
                    int hi = (int)lroundf((logf(hf / min_f) / log_span) * (float)(n - 1));
                    if (hi < 0 || hi >= n) continue;
                    float loc_med_db = spectrum->min_db + p_med[hi] * db_range;
                    float prom = clampf_fft((raw_db[hi] - loc_med_db) / 10.0f, 0.0f, 1.0f);
                    h_sup += hw[m] * prom * spectrum->bar_tonality[hi];
                    w_sum += hw[m];
                }
                if (w_sum > 0.0f) h_sup /= w_sum;
            }

            /* Transient novelty F_b relative to 120ms EMA */
            float prev_ema = spectrum->bar_ema_db[b];
            float cur_ema = raw_db[b] * (1.0f - ema_alpha) + prev_ema * ema_alpha;
            spectrum->bar_ema_db[b] = cur_ema;
            float f_nov = clampf_fft((raw_db[b] - prev_ema) / 12.0f, 0.0f, 1.0f);

            float mask_pen = m_db - raw_db[b];
            if (mask_pen < 0.0f) mask_pen = 0.0f;

            q_vals[b] = raw_db[b] +
                        5.5f * spectrum->bar_tonality[b] +
                        4.5f * h_sup +
                        6.5f * f_nov +
                        0.45f * boost_db -
                        0.85f * mask_pen;
            q_sorted[b] = q_vals[b];
        }

        /* Update adaptive background floor: 500ms EMA of 65th percentile of Q */
        for (int i = 1; i < n; i++) {
            float key = q_sorted[i];
            int j = i - 1;
            while (j >= 0 && q_sorted[j] > key) {
                q_sorted[j + 1] = q_sorted[j];
                j--;
            }
            q_sorted[j + 1] = key;
        }
        int p65_idx = (int)lroundf((float)(n - 1) * 0.65f);
        if (p65_idx < 0) p65_idx = 0;
        if (p65_idx >= n) p65_idx = n - 1;
        float q65 = q_sorted[p65_idx];

        if (max_raw_db > spectrum->min_db + 3.0f) {
            if (!spectrum->bg_floor_init) {
                spectrum->bg_floor_db = q65;
                spectrum->bg_floor_init = true;
            } else {
                float bg_alpha = expf(-dt / 0.500f);
                spectrum->bg_floor_db = q65 * (1.0f - bg_alpha) + spectrum->bg_floor_db * bg_alpha;
            }
        }

        for (int b = 0; b < n; b++) {
            float r_rel = q_vals[b] - spectrum->bg_floor_db;
            float fg = 1.0f / (1.0f + expf(-clampf_fft((r_rel - 3.5f) / 5.2f, -12.0f, 12.0f)));
            float abs_gate = clampf_fft((raw_db[b] - (spectrum->min_db + 2.0f)) / 14.0f, 0.0f, 1.0f);
            float level_floor = clampf_fft((raw_db[b] - spectrum->min_db) / db_range, 0.0f, 1.0f);
            float normalized = fg * abs_gate * (0.25f + 0.75f * powf(level_floor, 0.55f));
            normalized = clampf_fft(normalized, 0.0f, 1.0f);

            float prev = spectrum->bar_smoothed[b];
            float alpha = (normalized > prev) ? attack_alpha : decay_alpha;
            spectrum->bar_smoothed[b] = normalized * (1.0f - alpha) + prev * alpha;
        }

        /* Gentle 1-pass spatial smoothing [0.04, 0.92, 0.04] with clamped edges */
        for (int bar = 0; bar < n; bar++) {
            float left = spectrum->bar_smoothed[bar > 0 ? bar - 1 : 0];
            float center = spectrum->bar_smoothed[bar];
            float right = spectrum->bar_smoothed[bar < n - 1 ? bar + 1 : n - 1];
            spectrum->bar_temp[bar] = 0.04f * left + 0.92f * center + 0.04f * right;
        }
        memcpy(spectrum->bars, spectrum->bar_temp, (size_t)n * sizeof(float));
    }
}

const float *sr_spectrum_get_bars(SRSpectrum *spectrum) {
    if (!spectrum) return NULL;
    return spectrum->bars;
}

const SRSpectrumElements *sr_spectrum_get_elements(const SRSpectrum *spectrum) {
    if (!spectrum) return NULL;
    return &spectrum->elements;
}

const float *sr_spectrum_get_bar_percussive(const SRSpectrum *spectrum) {
    if (!spectrum) return NULL;
    return spectrum->bar_percussive;
}

void sr_spectrum_reset(SRSpectrum *spectrum) {
    if (!spectrum) return;

    size_t nb = (size_t)spectrum->num_bars;
    memset(spectrum->magnitude, 0, (size_t)(spectrum->fft_size / 2 + 1) * sizeof(float));
    memset(spectrum->history, 0, (size_t)spectrum->fft_size * sizeof(float));
    memset(spectrum->side_history, 0, (size_t)spectrum->fft_size * sizeof(float));
    memset(spectrum->side_magnitude, 0, (size_t)(spectrum->fft_size / 2 + 1) * sizeof(float));
    spectrum->history_filled = 0;
    memset(spectrum->bar_smoothed, 0, nb * sizeof(float));
    memset(spectrum->bar_temp, 0, nb * sizeof(float));
    memset(spectrum->bars, 0, nb * sizeof(float));
    memset(spectrum->hpss_ring, 0, (size_t)HPSS_TIME_SLICES * nb * sizeof(float));
    spectrum->hpss_head = 0;
    spectrum->hpss_count = 0;
    for (int i = 0; i < spectrum->num_bars; i++) {
        spectrum->bar_ema_db[i] = spectrum->min_db;
        spectrum->bar_center[i] = 1.0f;
    }
    spectrum->vocal_floor = 0.0f;
    spectrum->vocal_floor_init = false;
    spectrum->bg_floor_db = spectrum->min_db;
    spectrum->bg_floor_init = false;
    memset(spectrum->bar_vocal_ema, 0, nb * sizeof(float));
    spectrum->vocal_env_fast = 0.0f;
    spectrum->vocal_env_slow = 0.0f;
    spectrum->vocal_flux_floor = 0.0f;
    spectrum->hpss_slice_accum = 0.0f;
    memset(spectrum->bar_prev_slice, 0, nb * sizeof(float));
    memset(spectrum->bar_percussive, 0, nb * sizeof(float));
    memset(spectrum->chroma_short, 0, sizeof(spectrum->chroma_short));
    memset(spectrum->chroma_key, 0, sizeof(spectrum->chroma_key));
    spectrum->track_elapsed_sec = 0.0f;
    spectrum->key_corr_current = -2.0f;
    spectrum->chord_score_current = -2.0f;
    memset(&spectrum->elements, 0, sizeof(spectrum->elements));
    spectrum->elements.harmonic_ratio = 0.5f;
    spectrum->elements.percussive_ratio = 0.5f;
    spectrum->elements.key_root = -1;
    spectrum->elements.chord_root = -1;
    spectrum->elements.loudness_db = -60.0f;
}
