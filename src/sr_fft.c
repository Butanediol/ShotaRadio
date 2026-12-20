/**
 * @file sr_fft.c
 * @brief FFT-based spectrum analysis implementation
 */

#include "sr_fft.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ===== Helper Functions ===== */

static void compute_hann_window(float *window, int size) {
    for (int i = 0; i < size; i++) {
        window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * i / (size - 1)));
    }
}

static void compute_frequency_mapping(SRSpectrum *spectrum) {
    /*
     * Map frequency bins to bars using logarithmic scaling with fractional
     * band edges and perceptual pink-noise tilt compensation.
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
        float tilt = 2.7f * log2f(freq_center / 240.0f);
        if (tilt < -3.0f) tilt = -3.0f;
        if (tilt > 13.5f) tilt = 13.5f;

        spectrum->bar_bin_lo[bar] = bin_lo;
        spectrum->bar_bin_hi[bar] = bin_hi;
        spectrum->bar_tilt_db[bar] = tilt;
    }
}

/* ===== Public API ===== */

SRSpectrum *sr_spectrum_create(int fft_size, int num_bars, int sample_rate) {
    /* Validate fft_size is power of 2 */
    if (fft_size <= 0 || (fft_size & (fft_size - 1)) != 0) {
        sr_set_error("FFT size must be a power of 2");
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
    spectrum->min_db = -55.0f;
    spectrum->max_db = -5.0f;

    /* Allocate FFTW buffers (16-byte aligned for SIMD) */
    spectrum->fft_input = fftwf_alloc_real(fft_size);
    spectrum->fft_output = fftwf_alloc_complex(fft_size / 2 + 1);
    spectrum->window = fftwf_alloc_real(fft_size);
    spectrum->history = calloc(fft_size, sizeof(float));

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
    spectrum->magnitude = calloc(fft_size / 2 + 1, sizeof(float));
    spectrum->bar_smoothed = calloc(num_bars, sizeof(float));
    spectrum->bar_temp = calloc(num_bars, sizeof(float));
    spectrum->bars = calloc(num_bars, sizeof(float));
    spectrum->bar_bin_lo = calloc(num_bars, sizeof(float));
    spectrum->bar_bin_hi = calloc(num_bars, sizeof(float));
    spectrum->bar_tilt_db = calloc(num_bars, sizeof(float));

    if (!spectrum->magnitude || !spectrum->bar_smoothed || !spectrum->bar_temp ||
        !spectrum->bars || !spectrum->bar_bin_lo || !spectrum->bar_bin_hi ||
        !spectrum->bar_tilt_db) {
        sr_set_error("Failed to allocate spectrum arrays");
        sr_spectrum_destroy(spectrum);
        return NULL;
    }

    /* Initialize window function */
    compute_hann_window(spectrum->window, fft_size);

    /* Compute frequency-to-bar mapping */
    compute_frequency_mapping(spectrum);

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
    free(spectrum->bar_tilt_db);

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

void sr_spectrum_analyze(SRSpectrum *spectrum, const float *samples, int num_samples) {
    if (!spectrum || !samples || num_samples <= 0) return;

    int channels = spectrum->channels;
    int num_frames = num_samples / channels;

    /* Fill FFT input with windowed mono samples */
    int copy_frames = (num_frames < spectrum->fft_size) ? num_frames : spectrum->fft_size;

    /* Keep a rolling analysis window so visual motion stays stable at high FPS. */
    if (copy_frames < spectrum->fft_size) {
        memmove(spectrum->history,
                spectrum->history + copy_frames,
                (spectrum->fft_size - copy_frames) * sizeof(float));
    }
    for (int i = 0; i < copy_frames; i++) {
        const float *frame = samples + i * channels;
        float mono = 0.0f;
        for (int channel = 0; channel < channels; channel++) {
            mono += frame[channel];
        }
        mono /= (float)channels;
        spectrum->history[spectrum->fft_size - copy_frames + i] = mono;
    }
    spectrum->history_filled += copy_frames;
    if (spectrum->history_filled > spectrum->fft_size) {
        spectrum->history_filled = spectrum->fft_size;
    }
    memcpy(spectrum->fft_input, spectrum->history,
           spectrum->fft_size * sizeof(float));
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

    /* FPS-independent temporal smoothing factors */
    float dt = (float)num_frames / (float)spectrum->sample_rate;
    float fps_scale = fminf(4.0f, fmaxf(0.05f, dt * 30.0f));
    float smoothing = spectrum->smoothing;
    float attack_alpha = 0.0f;
    float decay_alpha = 0.0f;
    if (smoothing > 0.0f) {
        decay_alpha = powf(fminf(0.92f, smoothing * 0.86f), fps_scale);
        attack_alpha = powf(smoothing * 0.12f, fps_scale);
    }

    float db_range = spectrum->max_db - spectrum->min_db;
    if (db_range < 1.0f) db_range = 1.0f;

    /* Map fractional bands to bars with RMS+peak blend and tilt compensation */
    for (int bar = 0; bar < spectrum->num_bars; bar++) {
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
                   spectrum->bar_tilt_db[bar];
        float normalized = (db - spectrum->min_db) / db_range;
        if (normalized < 0.0f) normalized = 0.0f;
        if (normalized > 1.0f) normalized = 1.0f;
        normalized = powf(normalized, 1.25f);

        float prev = spectrum->bar_smoothed[bar];
        float alpha = (normalized > prev) ? attack_alpha : decay_alpha;
        spectrum->bar_smoothed[bar] = normalized * (1.0f - alpha) + prev * alpha;
    }

    /* Subtle 1-pass spatial smoothing [0.07, 0.86, 0.07] with clamped edges */
    int n = spectrum->num_bars;
    for (int bar = 0; bar < n; bar++) {
        float left = spectrum->bar_smoothed[bar > 0 ? bar - 1 : 0];
        float center = spectrum->bar_smoothed[bar];
        float right = spectrum->bar_smoothed[bar < n - 1 ? bar + 1 : n - 1];
        spectrum->bar_temp[bar] = 0.07f * left + 0.86f * center + 0.07f * right;
    }
    memcpy(spectrum->bars, spectrum->bar_temp, (size_t)n * sizeof(float));
}

const float *sr_spectrum_get_bars(SRSpectrum *spectrum) {
    if (!spectrum) return NULL;
    return spectrum->bars;
}

void sr_spectrum_reset(SRSpectrum *spectrum) {
    if (!spectrum) return;

    memset(spectrum->magnitude, 0, (size_t)(spectrum->fft_size / 2 + 1) * sizeof(float));
    memset(spectrum->history, 0, (size_t)spectrum->fft_size * sizeof(float));
    spectrum->history_filled = 0;
    memset(spectrum->bar_smoothed, 0, (size_t)spectrum->num_bars * sizeof(float));
    memset(spectrum->bar_temp, 0, (size_t)spectrum->num_bars * sizeof(float));
    memset(spectrum->bars, 0, (size_t)spectrum->num_bars * sizeof(float));
}
