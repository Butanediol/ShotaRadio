/**
 * @file sr_fft.h
 * @brief FFT-based perceptual spectrum analysis and component extraction
 */

#ifndef SR_FFT_H
#define SR_FFT_H

#include <shotaradio/shotaradio.h>
#include <fftw3.h>
#include <stdbool.h>

/* ===== Perceptual Musical Elements ===== */

typedef struct SRSpectrumElements {
    float kick;             /* 35-145 Hz percussive impact (0.0 - 1.0) */
    float bass;             /* 35-180 Hz sustained tonal bass (0.0 - 1.0) */
    float chords;           /* 180-3800 Hz polyphonic tonal harmonic body (0.0 - 1.0) */
    float snare;            /* 200-5500 Hz broadband percussive snap (0.0 - 1.0) */
    float hats;             /* 6000-15000 Hz high percussive shimmer (0.0 - 1.0) */
    float vocal;            /* 300-3800 Hz center-focused tonal vocal presence (0.0 - 1.0) */
    float vocal_dynamics;   /* Expressive vocal phrase/syllable surge (0.0 - 1.0) */
    float vocal_syllable;   /* Vocal syllable/formant-change transient pulse (0.0 - 1.0) */
    float harmonic_ratio;   /* Overall harmonic share (0.0 - 1.0) */
    float percussive_ratio; /* Overall percussive share (0.0 - 1.0) */
    float kick_boost_db;    /* Active dB boost applied to kick */
    float bass_boost_db;    /* Active dB boost applied to bass */
    float chords_boost_db;  /* Active dB boost applied to chords */
    float snare_boost_db;   /* Active dB boost applied to snare */
    float hats_boost_db;    /* Active dB boost applied to hats */

    /* Live spectral anchors for on-spectrogram annotations (kick, bass, chords, snare, hats) */
    float elem_bar[5];      /* Smoothed bar index (0 .. num_bars-1) of peak activity */
    float elem_freq_hz[5];  /* Frequency in Hz at each element's peak anchor */

    /* Pitch, chord, musical key & frequency-distribution metadata */
    float chroma[12];       /* Live normalized 12-semitone pitch-class energy (C..B) */
    int key_root;           /* Detected musical key root 0..11 (C..B), -1 if unknown */
    bool key_is_minor;      /* false = Major, true = Minor */
    float key_confidence;   /* 0.0 - 1.0 */
    int chord_root;         /* Live short-term chord root 0..11, -1 if unknown */
    bool chord_is_minor;    /* false = Major triad, true = Minor triad */
    float chord_confidence; /* 0.0 - 1.0 */
    float dominant_freq_hz; /* Parabolic-interpolated dominant harmonic peak Hz */
    int dominant_midi;      /* Nearest MIDI note of dominant peak (0 if silent) */
    float centroid_hz;      /* Perceptual spectral centroid in Hz */
    float centroid_bar;     /* Smoothed spectral centroid position in bar units */
    float loudness_db;      /* Smoothed frame RMS loudness in dBFS */
} SRSpectrumElements;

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

    /* Frequency mapping & perceptual EQ */
    float *bar_bin_lo;         /* Fractional start bin for each bar */
    float *bar_bin_hi;         /* Fractional end bin for each bar */
    float *bar_freq;           /* Log-center frequency in Hz for each bar */
    float *bar_eq_db;          /* ISO-226-inspired perceptual EQ curve (dB) */

    /* Causal HPSS & component extraction */
    float *hpss_ring;          /* Rolling time-slice spectrogram (HPSS_TIME_SLICES * num_bars) */
    int hpss_head;
    int hpss_count;
    float hpss_slice_accum;
    float *bar_prev_slice;     /* Previous time-slice perceptual levels for onset flux */
    float *bar_percussive;     /* Per-bar smoothed percussive share (0.0 - 1.0) */

    /* Reusable scratch buffers for analysis (avoids VLAs and per-frame malloc) */
    float *bar_raw_db;
    float *bar_norm_x;
    float *bar_h_med;
    float *bar_p_med;
    float *bar_onset;
    float *bar_tonal;
    float *bar_sustain;
    float *bar_broadband;
    float *bar_perc_score;
    float *bar_harm_score;

    /* Perceptual foreground shaping buffers (Bark masking, tonality, novelty, adaptive floor) */
    float *side_history;       /* Rolling stereo side (L-R)/2 history for center-vocal isolation */
    float *side_magnitude;     /* Single-sided linear magnitude of side channel per bin */
    float *bar_center;         /* Per-bar center-focus weight (0.0 - 1.0) */
    float vocal_floor;         /* Slow adaptive vocal-band floor for phrase contrast */
    bool vocal_floor_init;
    float *bar_vocal_ema;      /* Short-term (~85ms) per-bar centered vocal EMA for syllable flux */
    float vocal_env_fast;      /* Fast (~12ms) vocal band RMS envelope */
    float vocal_env_slow;      /* Slow (~110ms) vocal band RMS envelope */
    float vocal_flux_floor;    /* Adaptive local vocal flux floor */
    float *bar_bark;
    float *mask_kernel;
    float *bar_ema_db;
    float *bar_tonality;
    float *bar_q;
    float bg_floor_db;
    bool bg_floor_init;

    /* Detected & enhanced musical elements */
    SRSpectrumElements elements;

    /* Pitch-class chromagram & key/chord tracking */
    float chroma_short[12];
    float chroma_key[12];
    float track_elapsed_sec;
    float key_corr_current;
    float chord_score_current;

    /* Parameters */
    float smoothing;           /* Temporal smoothing factor (0.0 - 1.0) */
    SRSpectrumMode mode;       /* Bar height mapping model */
    float min_db;              /* Minimum dB for scaling (e.g., -55) */
    float max_db;              /* Maximum dB for scaling (e.g., -5) */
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
 * @param min_db Minimum dB (e.g., -55)
 * @param max_db Maximum dB (e.g., -5)
 */
void sr_spectrum_set_db_range(SRSpectrum *spectrum, float min_db, float max_db);

/**
 * Set spectrum bar height mapping mode.
 *
 * @param spectrum Analyzer instance
 * @param mode SR_SPECTRUM_PSYCHOACOUSTIC (default) or SR_SPECTRUM_SIMPLE
 */
void sr_spectrum_set_mode(SRSpectrum *spectrum, SRSpectrumMode mode);

/**
 * Process audio samples and update spectrum.
 * Call this once per frame with the audio samples for that frame.
 *
 * @param spectrum Analyzer instance
 * @param samples Interleaved float samples (will be averaged to mono)
 * @param num_samples Total number of samples (including all channels)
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
 * Get the currently detected/enhanced musical element telemetry.
 *
 * @param spectrum Analyzer instance
 * @return Pointer to element state, valid until next analyze call
 */
const SRSpectrumElements *sr_spectrum_get_elements(const SRSpectrum *spectrum);

/**
 * Get the per-bar smoothed percussive share (0.0 - 1.0).
 *
 * @param spectrum Analyzer instance
 * @return Array of percussive ratios, valid until next analyze call
 */
const float *sr_spectrum_get_bar_percussive(const SRSpectrum *spectrum);

/**
 * Reset spectrum to zero (use when changing tracks).
 *
 * @param spectrum Analyzer instance
 */
void sr_spectrum_reset(SRSpectrum *spectrum);

#endif /* SR_FFT_H */
