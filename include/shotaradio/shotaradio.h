/**
 * @file shotaradio.h
 * @brief ShotaRadio - Audio-to-video stream generator library
 *
 * A pure C library that generates video streams from audio files with
 * visualizations. Outputs raw video (YUV420p, NV12, RGBA, or YUV444p) +
 * PCM audio in NUT container to stdout for piping to FFmpeg, OBS, or other tools.
 *
 * @example
 * ```c
 * SRConfig config = sr_config_default();
 * SRRadio *radio = sr_radio_create(&config);
 * sr_radio_add_directory(radio, "./music", true);
 * sr_radio_set_shuffle(radio, true);
 * sr_radio_run(radio);  // Outputs NUT to stdout
 * sr_radio_destroy(radio);
 * ```
 */

#ifndef SHOTARADIO_H
#define SHOTARADIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Library version */
#define SHOTARADIO_VERSION_MAJOR 1
#define SHOTARADIO_VERSION_MINOR 0
#define SHOTARADIO_VERSION_PATCH 0

/* Symbol visibility */
#if defined(_WIN32) || defined(__CYGWIN__)
    #ifdef SHOTARADIO_BUILDING
        #define SR_API __declspec(dllexport)
    #elif defined(SHOTARADIO_STATIC)
        #define SR_API
    #else
        #define SR_API __declspec(dllimport)
    #endif
#elif __GNUC__ >= 4
    #define SR_API __attribute__((visibility("default")))
#else
    #define SR_API
#endif

/* ===== Error Codes ===== */

typedef enum SRError {
    SR_OK = 0,
    SR_ERROR_INVALID_ARGUMENT = -1,
    SR_ERROR_OUT_OF_MEMORY = -2,
    SR_ERROR_FILE_NOT_FOUND = -3,
    SR_ERROR_UNSUPPORTED_FORMAT = -4,
    SR_ERROR_DECODE_FAILED = -5,
    SR_ERROR_ENCODE_FAILED = -6,
    SR_ERROR_IO = -7,
    SR_ERROR_FONT_LOAD = -8,
    SR_ERROR_IMAGE_LOAD = -9,
    SR_ERROR_FFT_INIT = -10,
    SR_ERROR_MUXER_INIT = -11,
    SR_ERROR_NO_TRACKS = -12,
    SR_ERROR_ALREADY_RUNNING = -13,
} SRError;

/* ===== Video Pixel Formats ===== */

/** Output video pixel format for the NUT stream */
typedef enum SRPixelFormat {
    SR_PIX_FMT_YUV420P = 0,       /* Planar YUV 4:2:0 (default, lowest bandwidth) */
    SR_PIX_FMT_NV12,              /* Semi-planar YUV 4:2:0 (hardware encoder friendly) */
    SR_PIX_FMT_RGBA,              /* Packed 32-bit RGBA (zero conversion CPU) */
    SR_PIX_FMT_YUV444P,           /* Planar YUV 4:4:4 (full chroma resolution) */
} SRPixelFormat;

/* ===== Spectrum Mapping Modes ===== */

/** Spectrum bar height mapping model */
typedef enum SRSpectrumMode {
    SR_SPECTRUM_PSYCHOACOUSTIC = 0, /* Multi-feature psychoacoustic foreground shaping (default) */
    SR_SPECTRUM_SIMPLE,             /* Legacy simple dB + salience clarity-dip mapping */
} SRSpectrumMode;

/* ===== Opaque Types ===== */

/** Opaque handle for the radio instance */
typedef struct SRRadio SRRadio;

/* ===== Configuration Structures ===== */

/** Visual layout configuration */
typedef struct SRLayout {
    /* Cover art */
    int cover_x;
    int cover_y;
    int cover_size;
    int cover_max_width;      /* Maximum width constraint for aspect ratio preservation */
    int cover_max_height;     /* Maximum height constraint for aspect ratio preservation */

    /* Title text */
    int title_x;
    int title_y;
    float title_font_size;

    /* Artist text */
    int artist_x;
    int artist_y;
    float artist_font_size;

    /* Spectrum visualizer */
    int spectrum_x;
    int spectrum_y;
    int spectrum_width;
    int spectrum_height;
    bool spectrum_fullscreen;  /* Whether spectrum covers entire screen as background */

    /* Progress bar */
    int progress_bar_height;      /* Height in pixels (default: 8) */
    bool progress_bar_enabled;    /* Enable/disable progress bar (default: true) */
} SRLayout;

/** Color configuration (ARGB format: 0xAARRGGBB) */
typedef struct SRColors {
    uint32_t background;
    uint32_t text;
    uint32_t spectrum;
    uint32_t spectrum_peak;
} SRColors;

/** Main configuration for creating a radio instance */
typedef struct SRConfig {
    /* Video output settings */
    int video_width;              /* Output video width (default: 1920) */
    int video_height;             /* Output video height (default: 1080) */
    int video_fps;                /* Frames per second (default: 30) */
    SRPixelFormat pixel_format;   /* Output video pixel format (default: SR_PIX_FMT_YUV420P) */

    /* Audio settings */
    int audio_sample_rate;        /* Audio sample rate (default: 48000) */
    int audio_channels;           /* Audio channels (default: 2) */

    /* FFT settings */
    int fft_size;                 /* FFT window size (default: 2048) */
    int spectrum_bars;            /* Number of spectrum bars (default: 64) */
    float spectrum_smoothing;     /* Temporal smoothing 0.0-1.0 (default: 0.7) */
    SRSpectrumMode spectrum_mode; /* Spectrum mapping model (default: SR_SPECTRUM_PSYCHOACOUSTIC) */

    /* Visual settings */
    const char *font_path;          /* Optional TTF/TTC/OTF font file. NULL discovers a system font */
    const char *fallback_font_path; /* Optional font tried before automatic system fallback */
    SRLayout layout;                /* Visual layout configuration */
    SRColors colors;                /* Color configuration */

    /* Dynamic color extraction */
    bool enable_dynamic_colors;     /* Extract colors from cover art (default: true) */

    /* Synchronized lyrics (sidecar -> LRCLIB -> embedded) */
    bool enable_lyrics;             /* Enable lyrics fetching and display (default: true) */

    /* Realtime mode */
    bool realtime;                /* Enable frame pacing for live streaming (default: false) */

    /* Output settings */
    int output_fd;                /* Output file descriptor (default: 1 = stdout) */
} SRConfig;

/** Track metadata information */
typedef struct SRTrackInfo {
    char title[256];
    char artist[256];
    char album[256];
    int64_t duration_ms;

    /* Cover art (may be NULL if no cover embedded) */
    uint8_t *cover_data;          /* Decoded RGBA image data */
    int cover_width;
    int cover_height;
} SRTrackInfo;

/* ===== Callback Types ===== */

/** Callback invoked when track changes */
typedef void (*SRTrackChangeCallback)(void *user_data, const SRTrackInfo *info);

/** Callback invoked on errors */
typedef void (*SRErrorCallback)(void *user_data, SRError error, const char *message);

/* ===== Default Configuration ===== */

/**
 * Get default configuration with sensible values.
 * font_path and fallback_font_path are NULL, which selects automatic system
 * font discovery and automatic system fallback for missing glyphs.
 *
 * @return Default configuration structure
 */
SR_API SRConfig sr_config_default(void);

/**
 * Get default layout for the given video dimensions.
 *
 * @param width Video width
 * @param height Video height
 * @return Default layout configuration
 */
SR_API SRLayout sr_layout_default(int width, int height);

/**
 * Get default color scheme.
 *
 * @return Default colors configuration
 */
SR_API SRColors sr_colors_default(void);

/**
 * Get the canonical string name for a pixel format (e.g., "yuv420p", "rgba").
 *
 * @param fmt Pixel format enum value
 * @return Canonical name string, or NULL if unknown
 */
SR_API const char *sr_pixel_format_name(SRPixelFormat fmt);

/**
 * Parse a pixel format name (case-insensitive).
 *
 * @param name Format name ("yuv420p", "nv12", "rgba", "yuv444p")
 * @param out_fmt Output pixel format enum value
 * @return true if valid, false otherwise
 */
SR_API bool sr_pixel_format_from_name(const char *name, SRPixelFormat *out_fmt);

/**
 * Get the canonical string name for a spectrum mapping mode ("psychoacoustic", "simple").
 *
 * @param mode Spectrum mode enum value
 * @return Canonical name string, or NULL if unknown
 */
SR_API const char *sr_spectrum_mode_name(SRSpectrumMode mode);

/**
 * Parse a spectrum mapping mode name (case-insensitive).
 *
 * @param name Mode name ("psychoacoustic", "simple")
 * @param out_mode Output spectrum mode enum value
 * @return true if valid, false otherwise
 */
SR_API bool sr_spectrum_mode_from_name(const char *name, SRSpectrumMode *out_mode);

/* ===== Lifecycle Functions ===== */

/**
 * Create a new radio instance.
 *
 * @param config Configuration settings (font_path and fallback_font_path may be NULL)
 * @return New radio instance, or NULL on error (check sr_get_last_error())
 *
 * A primary font load failure is fatal. A fallback font load failure logs a
 * warning and continues. System fallback remains active even with overrides.
 */
SR_API SRRadio *sr_radio_create(const SRConfig *config);

/**
 * Destroy a radio instance and free all resources.
 *
 * @param radio Radio instance to destroy (safe to pass NULL)
 */
SR_API void sr_radio_destroy(SRRadio *radio);

/* ===== Playlist Management ===== */

/**
 * Add an audio file to the playlist.
 *
 * @param radio Radio instance
 * @param filepath Path to audio file
 * @return SR_OK on success, negative error code on failure
 */
SR_API SRError sr_radio_add_track(SRRadio *radio, const char *filepath);

/**
 * Add multiple tracks from a directory.
 *
 * @param radio Radio instance
 * @param dirpath Directory containing audio files
 * @param recursive Search subdirectories if true
 * @return Number of tracks added, or negative error code
 */
SR_API int sr_radio_add_directory(SRRadio *radio, const char *dirpath, bool recursive);

/**
 * Clear the playlist.
 *
 * @param radio Radio instance
 */
SR_API void sr_radio_clear_playlist(SRRadio *radio);

/**
 * Get the number of tracks in the playlist.
 *
 * @param radio Radio instance
 * @return Number of tracks
 */
SR_API int sr_radio_get_track_count(SRRadio *radio);

/**
 * Set playlist shuffle mode.
 *
 * @param radio Radio instance
 * @param shuffle Enable shuffle if true
 */
SR_API void sr_radio_set_shuffle(SRRadio *radio, bool shuffle);

/**
 * Set playlist repeat mode.
 *
 * @param radio Radio instance
 * @param repeat Enable repeat if true
 */
SR_API void sr_radio_set_repeat(SRRadio *radio, bool repeat);

/* ===== Output Configuration ===== */

/**
 * Set output file descriptor.
 * Default is stdout (fd 1).
 *
 * @param radio Radio instance
 * @param fd File descriptor for output
 * @return SR_OK on success, negative error code on failure
 */
SR_API SRError sr_radio_set_output_fd(SRRadio *radio, int fd);

/* ===== Playback Control ===== */

/**
 * Start generating video stream.
 * This function blocks until stopped or playlist ends.
 * Output is written to the configured file descriptor.
 *
 * @param radio Radio instance
 * @return SR_OK on success, negative error code on failure
 */
SR_API SRError sr_radio_run(SRRadio *radio);

/**
 * Signal the radio to stop.
 * Can be called from another thread or signal handler.
 *
 * @param radio Radio instance
 */
SR_API void sr_radio_stop(SRRadio *radio);

/**
 * Check if the radio is currently running.
 *
 * @param radio Radio instance
 * @return true if running
 */
SR_API bool sr_radio_is_running(SRRadio *radio);

/**
 * Skip to the next track.
 * Can be called while running.
 *
 * @param radio Radio instance
 */
SR_API void sr_radio_next_track(SRRadio *radio);

/* ===== Status and Information ===== */

/**
 * Get information about the currently playing track.
 *
 * @param radio Radio instance
 * @param info Output track info structure (caller must free cover_data if not NULL)
 * @return SR_OK on success, SR_ERROR_NO_TRACKS if no track playing
 */
SR_API SRError sr_radio_get_current_track(SRRadio *radio, SRTrackInfo *info);

/**
 * Get the current playback position in milliseconds.
 *
 * @param radio Radio instance
 * @return Position in ms, or negative on error
 */
SR_API int64_t sr_radio_get_position(SRRadio *radio);

/**
 * Get the last error message.
 * Thread-local, valid until next API call on the same thread.
 *
 * @return Error message string
 */
SR_API const char *sr_get_last_error(void);

/* ===== Callbacks ===== */

/**
 * Set callback for track changes.
 *
 * @param radio Radio instance
 * @param callback Callback function (NULL to disable)
 * @param user_data User data passed to callback
 */
SR_API void sr_radio_on_track_change(SRRadio *radio, SRTrackChangeCallback callback, void *user_data);

/**
 * Set callback for errors.
 *
 * @param radio Radio instance
 * @param callback Callback function (NULL to disable)
 * @param user_data User data passed to callback
 */
SR_API void sr_radio_on_error(SRRadio *radio, SRErrorCallback callback, void *user_data);

/* ===== Version Information ===== */

/**
 * Get library version string.
 *
 * @return Version string (e.g., "1.0.0")
 */
SR_API const char *sr_version(void);

/**
 * Get library version as integers.
 *
 * @param major Output for major version (may be NULL)
 * @param minor Output for minor version (may be NULL)
 * @param patch Output for patch version (may be NULL)
 */
SR_API void sr_version_info(int *major, int *minor, int *patch);

#ifdef __cplusplus
}
#endif

#endif /* SHOTARADIO_H */
