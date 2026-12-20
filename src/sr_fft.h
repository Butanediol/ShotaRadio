/**
 * @file sr_fft.h
 * @brief FFT-based spectrum analysis
 */

#ifndef SR_FFT_H
#define SR_FFT_H

#include <fftw3.h>
#include <stdbool.h>

/* ===== Spectrum Analyzer ===== */

typedef struct SRSpectrum {
    /* FFTW resources */
    float *fft_input;
    fftwf_complex *fft_output;
    fftwf_plan fft_plan;
    int fft_size;

    /* Window function */
    float *window;
    float *history;
    int history_filled;

    /* Spectrum data */
    float *magnitude;          /* Linear magnitude per bin (Hann-compensated) */
    float *bar_smoothed;       /* Temporally smoothed bar levels (0.0 - 1.0) */
    float *bar_temp;           /* Scratch buffer for spatial smoothing */
    float *bars;               /* Final bar heights (0.0 - 1.0) */
    int num_bars;

    /* Frequency mapping */
    float *bar_bin_lo;         /* Fractional start bin for each bar */
    float *bar_bin_hi;         /* Fractional end bin for each bar */
    float *bar_tilt_db;        /* Perceptual pink-noise tilt compensation (dB) */

    /* Parameters */
    float smoothing;           /* Temporal smoothing factor (0.0 - 1.0) */
    float min_db;              /* Minimum dB for scaling (e.g., -60) */
    float max_db;              /* Maximum dB for scaling (e.g., 0) */
    int sample_rate;           /* For frequency calculations */
    int channels;              /* Input channel count */
} SRSpectrum;

/**
 * Create a new spectrum analyzer.
 *
 * @param fft_size FFT window size (must be power of 2, e.g., 2048)
 * @param num_bars Number of spectrum bars to output
 * @param sample_rate Audio sample rate (for frequency mapping)
 * @return New spectrum analyzer, or NULL on error
 */
SRSpectrum *sr_spectrum_create(int fft_size, int num_bars, int sample_rate);

/**
 * Destroy a spectrum analyzer.
 *
 * @param spectrum Analyzer to destroy (safe to pass NULL)
 */
void sr_spectrum_destroy(SRSpectrum *spectrum);

/**
 * Set smoothing factor.
 *
 * @param spectrum Analyzer instance
 * @param smoothing Smoothing factor 0.0 (no smoothing) to 1.0 (max smoothing)
 */
void sr_spectrum_set_smoothing(SRSpectrum *spectrum, float smoothing);
void sr_spectrum_set_channels(SRSpectrum *spectrum, int channels);

/**
 * Set dB range for scaling.
 *
 * @param spectrum Analyzer instance
 * @param min_db Minimum dB (e.g., -60)
 * @param max_db Maximum dB (e.g., 0)
 */
void sr_spectrum_set_db_range(SRSpectrum *spectrum, float min_db, float max_db);

/**
 * Process audio samples and update spectrum.
 * Call this once per frame with the audio samples for that frame.
 *
 * @param spectrum Analyzer instance
 * @param samples Interleaved stereo float samples (will be averaged to mono)
 * @param num_samples Total number of samples (including both channels)
 */
void sr_spectrum_analyze(SRSpectrum *spectrum, const float *samples, int num_samples);

/**
 * Get the current bar heights.
 *
 * @param spectrum Analyzer instance
 * @return Array of bar heights (0.0 - 1.0), valid until next analyze call
 */
const float *sr_spectrum_get_bars(SRSpectrum *spectrum);

/**
 * Reset spectrum to zero (use when changing tracks).
 *
 * @param spectrum Analyzer instance
 */
void sr_spectrum_reset(SRSpectrum *spectrum);

#endif /* SR_FFT_H */
