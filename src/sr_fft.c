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
     * Map frequency bins to bars using logarithmic scaling.
     * Human hearing is logarithmic, so we use log-spaced bands.
     */
    float min_freq = 20.0f;    /* 20 Hz */
    float max_freq = (float)spectrum->sample_rate / 2.0f;  /* Nyquist */

    /* Limit max_freq to avoid aliasing issues */
    if (max_freq > 20000.0f) {
        max_freq = 20000.0f;
    }

    float log_min = log10f(min_freq);
    float log_max = log10f(max_freq);
    float log_range = log_max - log_min;

    int max_bin = spectrum->fft_size / 2;

    /* Track the last bin used to ensure no overlap */
    int last_bin_end = 1;

    for (int bar = 0; bar < spectrum->num_bars; bar++) {
        /* Calculate frequency range for this bar (log-spaced) */
        float t0 = (float)bar / spectrum->num_bars;
        float t1 = (float)(bar + 1) / spectrum->num_bars;

        float freq_lo = powf(10.0f, log_min + t0 * log_range);
        float freq_hi = powf(10.0f, log_min + t1 * log_range);

        /* Convert frequency to bin index with proper rounding */
        int bin_lo = (int)roundf(freq_lo * spectrum->fft_size / spectrum->sample_rate);
        int bin_hi = (int)roundf(freq_hi * spectrum->fft_size / spectrum->sample_rate);

        /* Ensure bin_lo starts after the previous bar's range */
        if (bin_lo < last_bin_end) {
            bin_lo = last_bin_end;
        }

        /* Ensure each bar has at least one bin */
        if (bin_hi <= bin_lo) {
            bin_hi = bin_lo + 1;
        }

        /* Clamp to valid range */
        if (bin_lo < 1) bin_lo = 1;
        if (bin_hi > max_bin) bin_hi = max_bin;
        if (bin_lo >= max_bin) bin_lo = max_bin - 1;
        if (bin_hi <= bin_lo) bin_hi = bin_lo + 1;

        spectrum->bar_bin_start[bar] = bin_lo;
        spectrum->bar_bin_end[bar] = bin_hi;

        /* Update last_bin_end for next iteration */
        last_bin_end = bin_hi;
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
    spectrum->min_db = -60.0f;
    spectrum->max_db = 0.0f;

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
    spectrum->smoothed = calloc(fft_size / 2 + 1, sizeof(float));
    spectrum->bars = calloc(num_bars, sizeof(float));
    spectrum->bar_bin_start = calloc(num_bars, sizeof(int));
    spectrum->bar_bin_end = calloc(num_bars, sizeof(int));

    if (!spectrum->magnitude || !spectrum->smoothed || !spectrum->bars ||
        !spectrum->bar_bin_start || !spectrum->bar_bin_end) {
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
    free(spectrum->smoothed);
    free(spectrum->bars);
    free(spectrum->bar_bin_start);
    free(spectrum->bar_bin_end);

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

    /* Compute magnitude spectrum in dB */
    int num_bins = spectrum->fft_size / 2 + 1;
    float db_range = spectrum->max_db - spectrum->min_db;

    for (int i = 0; i < num_bins; i++) {
        float re = spectrum->fft_output[i][0];
        float im = spectrum->fft_output[i][1];
        float mag = sqrtf(re * re + im * im) / spectrum->fft_size;

        /* Convert to dB */
        float db = (mag > 1e-10f) ? 20.0f * log10f(mag) : -120.0f;

        /* Normalize to 0.0 - 1.0 */
        float normalized = (db - spectrum->min_db) / db_range;
        if (normalized < 0.0f) normalized = 0.0f;
        if (normalized > 1.0f) normalized = 1.0f;

        spectrum->magnitude[i] = normalized;

        /* Temporal smoothing */
        float alpha = spectrum->smoothing;
        if (normalized > spectrum->smoothed[i]) {
            /* Fast attack */
            spectrum->smoothed[i] = normalized * (1.0f - alpha * 0.5f) +
                                    spectrum->smoothed[i] * (alpha * 0.5f);
        } else {
            /* Slow decay */
            spectrum->smoothed[i] = normalized * (1.0f - alpha) +
                                    spectrum->smoothed[i] * alpha;
        }
    }

    /* Map bins to bars */
    for (int bar = 0; bar < spectrum->num_bars; bar++) {
        int bin_start = spectrum->bar_bin_start[bar];
        int bin_end = spectrum->bar_bin_end[bar];

        /* Find max in this bin range (or use average) */
        float max_val = 0.0f;
        for (int bin = bin_start; bin < bin_end; bin++) {
            if (spectrum->smoothed[bin] > max_val) {
                max_val = spectrum->smoothed[bin];
            }
        }

        spectrum->bars[bar] = max_val;
    }
}

const float *sr_spectrum_get_bars(SRSpectrum *spectrum) {
    if (!spectrum) return NULL;
    return spectrum->bars;
}

void sr_spectrum_reset(SRSpectrum *spectrum) {
    if (!spectrum) return;

    memset(spectrum->magnitude, 0, (spectrum->fft_size / 2 + 1) * sizeof(float));
    memset(spectrum->history, 0, spectrum->fft_size * sizeof(float));
    spectrum->history_filled = 0;
    memset(spectrum->smoothed, 0, (spectrum->fft_size / 2 + 1) * sizeof(float));
    memset(spectrum->bars, 0, spectrum->num_bars * sizeof(float));
}
