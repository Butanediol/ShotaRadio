/**
 * @file shotaradio.c
 * @brief Main integration - ties all modules together
 */

#include <shotaradio/shotaradio.h>
#include "sr_utils.h"
#include "sr_audio.h"
#include "sr_fft.h"
#include "sr_tempo.h"
#include "sr_lyrics.h"
#include "sr_render.h"
#include "sr_muxer.h"
#include "sr_playlist.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#ifdef _WIN32
#include <io.h>
#ifndef STDOUT_FILENO
#define STDOUT_FILENO _fileno(stdout)
#endif
#else
#include <unistd.h>
#endif
#include <time.h>

/* ===== Internal Radio Structure ===== */

struct SRRadio {
    SRConfig config;

    /* Modules */
    SRAudioDecoder *audio;
    SRSpectrum *spectrum;
    SRRenderer *renderer;
    SRMuxer *muxer;
    SRPlaylist *playlist;

    /* State */
    volatile sig_atomic_t running;
    volatile sig_atomic_t skip_track;

    /* Current track info (copy for thread safety) */
    SRTrackInfo current_track;

    /* Audio buffer for one video frame */
    float *audio_buffer;
    int audio_buffer_size;

    /* Callbacks */
    SRTrackChangeCallback track_change_cb;
    void *track_change_data;
    SRErrorCallback error_cb;
    void *error_data;

    /* Error message */
    char error_message[1024];
};

/* ===== Default Configuration ===== */

SRLayout sr_layout_default(int width, int height) {
    SRLayout layout = {0};

    /* Editorial split layout proportional to frame size */
    int margin_x = (int)(width * 0.075f);
    int cover_h = (int)(height * 0.35f);
    layout.cover_max_width = (int)(height * 0.42f);
    layout.cover_max_height = cover_h;
    layout.cover_x = margin_x + cover_h / 2;
    layout.cover_y = (int)(height * 0.30f);
    layout.cover_size = cover_h;

    /* Title/Artist: positioned beside cover (or centered when no cover) */
    layout.title_x = width / 2;
    layout.title_y = (int)(height * 0.25f);
    layout.title_font_size = height * 0.062f;

    layout.artist_x = width / 2;
    layout.artist_y = (int)(height * 0.34f);
    layout.artist_font_size = height * 0.032f;

    /* Spectrum: framed horizontal stage with header & frequency/telemetry space */
    layout.spectrum_x = margin_x;
    layout.spectrum_y = (int)(height * 0.560f);
    layout.spectrum_width = width - 2 * margin_x;
    layout.spectrum_height = (int)(height * 0.310f);
    layout.spectrum_fullscreen = false;

    /* Progress bar: sleek hairline under track metadata */
    layout.progress_bar_height = (height >= 900) ? 4 : 3;
    layout.progress_bar_enabled = true;

    return layout;
}

SRColors sr_colors_default(void) {
    SRColors colors = {0};

    colors.background = 0xFF10131C;    /* Deep obsidian-indigo */
    colors.text = 0xFFF5F7FA;          /* Porcelain off-white */
    colors.spectrum = 0xFF5B9CF6;      /* Luminous azure */
    colors.spectrum_peak = 0xFFB8D8FF; /* Ice highlight */

    return colors;
}

SRConfig sr_config_default(void) {
    SRConfig config = {0};

    config.video_width = 1920;
    config.video_height = 1080;
    config.video_fps = 30;
    config.pixel_format = SR_PIX_FMT_YUV420P;

    config.audio_sample_rate = 48000;
    config.audio_channels = 2;

    config.fft_size = 2048;
    config.spectrum_bars = 64;
    config.spectrum_smoothing = 0.7f;
    config.spectrum_mode = SR_SPECTRUM_PSYCHOACOUSTIC;

    config.font_path = NULL;
    config.fallback_font_path = NULL;

    config.layout = sr_layout_default(1920, 1080);
    config.colors = sr_colors_default();

    config.enable_dynamic_colors = true;  /* Enabled by default */
    config.enable_lyrics = true;          /* Enabled by default */
    config.realtime = false;  /* Disabled by default (max speed for file output) */

    config.output_fd = STDOUT_FILENO;

    return config;
}

static bool sr_strieq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

const char *sr_pixel_format_name(SRPixelFormat fmt) {
    switch (fmt) {
        case SR_PIX_FMT_YUV420P: return "yuv420p";
        case SR_PIX_FMT_NV12:    return "nv12";
        case SR_PIX_FMT_RGBA:    return "rgba";
        case SR_PIX_FMT_YUV444P: return "yuv444p";
        default:                 return NULL;
    }
}

bool sr_pixel_format_from_name(const char *name, SRPixelFormat *out_fmt) {
    if (!name || !out_fmt) return false;

    if (sr_strieq(name, "yuv420p")) {
        *out_fmt = SR_PIX_FMT_YUV420P;
        return true;
    }
    if (sr_strieq(name, "nv12")) {
        *out_fmt = SR_PIX_FMT_NV12;
        return true;
    }
    if (sr_strieq(name, "rgba")) {
        *out_fmt = SR_PIX_FMT_RGBA;
        return true;
    }
    if (sr_strieq(name, "yuv444p")) {
        *out_fmt = SR_PIX_FMT_YUV444P;
        return true;
    }

    return false;
}

const char *sr_spectrum_mode_name(SRSpectrumMode mode) {
    switch (mode) {
        case SR_SPECTRUM_PSYCHOACOUSTIC: return "psychoacoustic";
        case SR_SPECTRUM_SIMPLE:         return "simple";
        default:                         return NULL;
    }
}

bool sr_spectrum_mode_from_name(const char *name, SRSpectrumMode *out_mode) {
    if (!name || !out_mode) return false;

    if (sr_strieq(name, "psychoacoustic")) {
        *out_mode = SR_SPECTRUM_PSYCHOACOUSTIC;
        return true;
    }
    if (sr_strieq(name, "simple")) {
        *out_mode = SR_SPECTRUM_SIMPLE;
        return true;
    }

    return false;
}

/* ===== Lifecycle Functions ===== */

SRRadio *sr_radio_create(const SRConfig *config) {
    if (!config) {
        sr_set_error("Config is required");
        return NULL;
    }

    SRRadio *radio = calloc(1, sizeof(SRRadio));
    if (!radio) {
        sr_set_error("Failed to allocate radio");
        return NULL;
    }

    /* Copy config */
    radio->config = *config;
    /* Font paths are consumed only during renderer creation. */
    radio->config.font_path = NULL;
    radio->config.fallback_font_path = NULL;

    /* Create audio decoder */
    radio->audio = sr_audio_decoder_create(
        config->audio_sample_rate,
        config->audio_channels
    );
    if (!radio->audio) {
        sr_radio_destroy(radio);
        return NULL;
    }

    /* Create spectrum analyzer */
    radio->spectrum = sr_spectrum_create(
        config->fft_size,
        config->spectrum_bars,
        config->audio_sample_rate
    );
    if (!radio->spectrum) {
        sr_radio_destroy(radio);
        return NULL;
    }
    sr_spectrum_set_smoothing(radio->spectrum, config->spectrum_smoothing);
    sr_spectrum_set_channels(radio->spectrum, config->audio_channels);
    sr_spectrum_set_mode(radio->spectrum, config->spectrum_mode);

    /* Create renderer */
    radio->renderer = sr_renderer_create(
        config->video_width, config->video_height,
        &config->layout, &config->colors,
        config->font_path, config->fallback_font_path,
        config->enable_dynamic_colors
    );
    if (!radio->renderer) {
        sr_radio_destroy(radio);
        return NULL;
    }
    sr_renderer_set_fps(radio->renderer, config->video_fps);

    /* Create muxer */
    radio->muxer = sr_muxer_create(
        config->video_width, config->video_height, config->video_fps,
        config->pixel_format,
        config->audio_sample_rate, config->audio_channels,
        config->output_fd, config->realtime
    );
    if (!radio->muxer) {
        sr_radio_destroy(radio);
        return NULL;
    }

    /* Create playlist */
    radio->playlist = sr_playlist_create();
    if (!radio->playlist) {
        sr_radio_destroy(radio);
        return NULL;
    }

    /* Allocate audio buffer (samples per video frame) */
    radio->audio_buffer_size = config->audio_sample_rate / config->video_fps * config->audio_channels;
    radio->audio_buffer = malloc(radio->audio_buffer_size * sizeof(float));
    if (!radio->audio_buffer) {
        sr_set_error("Failed to allocate audio buffer");
        sr_radio_destroy(radio);
        return NULL;
    }

    SR_LOG_INFO("Created radio: %dx%d@%dfps",
                config->video_width, config->video_height, config->video_fps);

    return radio;
}

void sr_radio_destroy(SRRadio *radio) {
    if (!radio) return;

    sr_audio_decoder_destroy(radio->audio);
    sr_spectrum_destroy(radio->spectrum);
    sr_renderer_destroy(radio->renderer);
    sr_muxer_destroy(radio->muxer);
    sr_playlist_destroy(radio->playlist);

    free(radio->audio_buffer);

    /* Note: cover_data is owned by the audio decoder and was already freed
     * by sr_audio_decoder_destroy() above. Don't free it here. */

    free(radio);
}

/* ===== Playlist Management ===== */

SRError sr_radio_add_track(SRRadio *radio, const char *filepath) {
    if (!radio || !filepath) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid radio or filepath");
    }

    if (sr_playlist_add(radio->playlist, filepath) != 0) {
        return sr_set_error_code(SR_ERROR_FILE_NOT_FOUND, "Failed to add track");
    }

    return SR_OK;
}

int sr_radio_add_directory(SRRadio *radio, const char *dirpath, bool recursive) {
    if (!radio || !dirpath) {
        sr_set_error("Invalid radio or dirpath");
        return -1;
    }

    return sr_playlist_add_directory(radio->playlist, dirpath, recursive);
}

void sr_radio_clear_playlist(SRRadio *radio) {
    if (!radio) return;
    sr_playlist_clear(radio->playlist);
}

int sr_radio_get_track_count(SRRadio *radio) {
    if (!radio) return 0;
    return sr_playlist_count(radio->playlist);
}

void sr_radio_set_shuffle(SRRadio *radio, bool shuffle) {
    if (!radio) return;
    sr_playlist_set_shuffle(radio->playlist, shuffle);
}

void sr_radio_set_repeat(SRRadio *radio, bool repeat) {
    if (!radio) return;
    sr_playlist_set_repeat(radio->playlist, repeat);
}

/* ===== Output Configuration ===== */

SRError sr_radio_set_output_fd(SRRadio *radio, int fd) {
    if (!radio) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid radio");
    }

    if (radio->running) {
        return sr_set_error_code(SR_ERROR_ALREADY_RUNNING, "Cannot change output while running");
    }

    /* Recreate muxer with new fd */
    sr_muxer_destroy(radio->muxer);
    radio->muxer = sr_muxer_create(
        radio->config.video_width, radio->config.video_height, radio->config.video_fps,
        radio->config.pixel_format,
        radio->config.audio_sample_rate, radio->config.audio_channels,
        fd, radio->config.realtime
    );

    if (!radio->muxer) {
        return SR_ERROR_MUXER_INIT;
    }

    radio->config.output_fd = fd;
    return SR_OK;
}

/* ===== Internal: Load Track ===== */

static bool load_next_track(SRRadio *radio) {
    const char *filepath;

    if (radio->current_track.title[0] == '\0') {
        /* First track */
        filepath = sr_playlist_current(radio->playlist);
    } else {
        filepath = sr_playlist_next(radio->playlist);
    }

    if (!filepath && radio->playlist->repeat) {
        /* Playlist exhausted in repeat mode - rescan source directory for updates */
        int count = sr_playlist_rescan(radio->playlist);
        if (count > 0) {
            filepath = sr_playlist_current(radio->playlist);
        }
    }

    if (!filepath) {
        return false;  /* No more tracks */
    }

    SRError err = sr_audio_decoder_open(radio->audio, filepath);
    if (err != SR_OK) {
        SR_LOG_ERROR("Failed to open track: %s", filepath);
        /* Try next track */
        return load_next_track(radio);
    }

    /* Get track info */
    const SRTrackInfo *info = sr_audio_decoder_get_track_info(radio->audio);

    /* Copy to radio's current track */
    memset(&radio->current_track, 0, sizeof(radio->current_track));
    sr_strlcpy(radio->current_track.title, info->title, sizeof(radio->current_track.title));
    sr_strlcpy(radio->current_track.artist, info->artist, sizeof(radio->current_track.artist));
    sr_strlcpy(radio->current_track.album, info->album, sizeof(radio->current_track.album));
    radio->current_track.duration_ms = info->duration_ms;
    /* Note: cover_data pointer is borrowed from decoder, don't free */
    radio->current_track.cover_data = info->cover_data;
    radio->current_track.cover_width = info->cover_width;
    radio->current_track.cover_height = info->cover_height;

    /* Update renderer with new track */
    sr_renderer_set_track(radio->renderer, info);

    /* Load synchronized lyrics (sidecar -> LRCLIB -> embedded tag fallback) */
    if (radio->config.enable_lyrics) {
        SRLyrics lyrics = {0};
        bool has_lyrics = sr_lyrics_load_for_track(filepath, info, true, &lyrics);
        if (!has_lyrics && !lyrics.instrumental) {
            const char *embedded = sr_audio_decoder_get_embedded_lyrics(radio->audio);
            if (embedded && *embedded) {
                if (sr_lyrics_parse_lrc(embedded, info->duration_ms, &lyrics) &&
                    lyrics.line_count > 0) {
                    sr_strlcpy(lyrics.source, "embedded", sizeof(lyrics.source));
                    has_lyrics = true;
                }
            }
        }
        if (has_lyrics) {
            sr_renderer_set_lyrics(radio->renderer, &lyrics);
            SR_LOG_INFO("Loaded %s lyrics (%d lines, source: %s)",
                        lyrics.sync_mode == SR_LYRICS_WORD_SYNC ? "word-synced" : "line-synced",
                        lyrics.line_count,
                        lyrics.source[0] ? lyrics.source : "unknown");
        } else {
            sr_renderer_set_lyrics(radio->renderer, NULL);
            if (lyrics.instrumental) {
                SR_LOG_INFO("Track marked instrumental (no lyrics)");
            } else {
                SR_LOG_DEBUG("No synchronized lyrics found for: %s - %s",
                             info->artist, info->title);
            }
        }
        sr_lyrics_free(&lyrics);
    } else {
        sr_renderer_set_lyrics(radio->renderer, NULL);
    }

    /* Analyze variable-BPM & non-4/4 meter timeline (ArrowVortex-based) */
    SRTempoMap tempo_map;
    if (sr_tempo_map_analyze_file(filepath, &tempo_map)) {
        sr_renderer_set_tempo_map(radio->renderer, &tempo_map);
        if (tempo_map.count == 1) {
            const SRTempoInfo *t = &tempo_map.segments[0].info;
            SR_LOG_INFO("Detected tempo: %.2f BPM, %d/%d, offset %.3fs, downbeat %.3fs (conf %.2f / meter %.2f)",
                        t->bpm, t->time_sig_num, t->time_sig_den,
                        t->offset_sec, t->downbeat_sec,
                        t->confidence, t->meter_confidence);
        } else {
            SR_LOG_INFO("Detected %d tempo segments (%.2f - %.2f BPM):",
                        tempo_map.count, tempo_map.min_bpm, tempo_map.max_bpm);
            for (int i = 0; i < tempo_map.count; i++) {
                const SRTempoSegment *s = &tempo_map.segments[i];
                SR_LOG_INFO("  [%.2fs - %.2fs] %.2f BPM, %d/%d (db %.3fs, conf %.2f / meter %.2f)",
                            s->start_sec, s->end_sec, s->info.bpm,
                            s->info.time_sig_num, s->info.time_sig_den,
                            s->info.downbeat_sec, s->info.confidence,
                            s->info.meter_confidence);
            }
        }
        sr_tempo_map_free(&tempo_map);
    } else {
        sr_renderer_set_tempo_map(radio->renderer, NULL);
        SR_LOG_DEBUG("Tempo detection unavailable for: %s", filepath);
    }

    /* Reset spectrum */
    sr_spectrum_reset(radio->spectrum);

    /* Invoke callback */
    if (radio->track_change_cb) {
        radio->track_change_cb(radio->track_change_data, info);
    }

    SR_LOG_INFO("Now playing: %s - %s", info->artist, info->title);

    return true;
}

/* ===== Playback Control ===== */

static inline int64_t sr_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

SRError sr_radio_run(SRRadio *radio) {
    if (!radio) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid radio");
    }

    if (radio->running) {
        return sr_set_error_code(SR_ERROR_ALREADY_RUNNING, "Radio is already running");
    }

    if (sr_playlist_count(radio->playlist) == 0) {
        return sr_set_error_code(SR_ERROR_NO_TRACKS, "No tracks in playlist");
    }

    radio->running = 1;
    radio->skip_track = 0;

    /* Load first track */
    if (!load_next_track(radio)) {
        radio->running = 0;
        return sr_set_error_code(SR_ERROR_NO_TRACKS, "Failed to load first track");
    }

    int samples_per_frame = radio->config.audio_sample_rate / radio->config.video_fps;

    /* Frame timing for realtime mode */
    int64_t frame_duration_ns = 1000000000LL / radio->config.video_fps;
    int64_t start_ns = 0;
    int64_t frame_index = 0;
    struct timespec sleep_time;

    if (radio->config.realtime) {
        start_ns = sr_now_ns();
    }

    /* Main loop */
    while (radio->running) {
        bool skip_video = false;

        /* Check for skip request */
        if (radio->skip_track) {
            radio->skip_track = 0;
            sr_audio_decoder_close(radio->audio);
            if (!load_next_track(radio)) {
                break;
            }
        }

        /* Read audio samples */
        int frames_read = sr_audio_decoder_read(
            radio->audio,
            radio->audio_buffer,
            samples_per_frame
        );

        if (frames_read <= 0 || sr_audio_decoder_eof(radio->audio)) {
            /* Track ended, load next */
            sr_audio_decoder_close(radio->audio);
            if (!load_next_track(radio)) {
                break;  /* No more tracks */
            }

            /* Read from new track */
            frames_read = sr_audio_decoder_read(
                radio->audio,
                radio->audio_buffer,
                samples_per_frame
            );

            if (frames_read <= 0) {
                continue;  /* Try next track */
            }
        }

        /* Pad with silence if not enough samples */
        int total_samples = frames_read * radio->config.audio_channels;
        if (total_samples < radio->audio_buffer_size) {
            memset(radio->audio_buffer + total_samples, 0,
                   (radio->audio_buffer_size - total_samples) * sizeof(float));
            total_samples = radio->audio_buffer_size;
        }

        if (!skip_video) {
            /* Get current position for progress bar and sub-ms beat sequencer */
            int64_t position_ms = sr_audio_decoder_get_position(radio->audio);
            sr_renderer_set_position(radio->renderer, position_ms, radio->current_track.duration_ms);
            double pos_sec = sr_audio_decoder_get_position_sec(radio->audio) -
                             0.5 * (double)samples_per_frame / (double)radio->config.audio_sample_rate;
            if (pos_sec < 0.0) pos_sec = 0.0;
            sr_renderer_set_tempo_time(radio->renderer, pos_sec);
            sr_renderer_set_lyrics_time(radio->renderer, pos_sec * 1000.0);

            /* Analyze spectrum */
            sr_spectrum_analyze(radio->spectrum, radio->audio_buffer, total_samples);

            /* Render frame */
            const float *bars = sr_spectrum_get_bars(radio->spectrum);
            const SRSpectrumElements *elements = sr_spectrum_get_elements(radio->spectrum);
            const float *bar_perc = sr_spectrum_get_bar_percussive(radio->spectrum);
            sr_renderer_set_elements(radio->renderer, elements, bar_perc, radio->config.spectrum_bars);
            sr_renderer_draw_frame(radio->renderer, bars, radio->config.spectrum_bars);

            /* Get RGBA data */
            const uint8_t *rgba_data;
            int stride;
            sr_renderer_get_rgba(radio->renderer, &rgba_data, &stride);

            /* Write video frame */
            SRError err = sr_muxer_write_video(radio->muxer, rgba_data, stride,
                                               radio->renderer->frame.band_flags,
                                               radio->renderer->cache_generation);
            if (err != SR_OK) {
                SR_LOG_ERROR("Failed to write video frame");
                break;
            }
        } else {
            sr_muxer_skip_video(radio->muxer, 1);
        }

        /* Write audio samples */
        SRError err = sr_muxer_write_audio(radio->muxer, radio->audio_buffer, samples_per_frame);
        if (err != SR_OK) {
            SR_LOG_ERROR("Failed to write audio frame");
            break;
        }

        /* Frame pacing for realtime mode */
        if (radio->config.realtime) {
            frame_index++;
            int64_t next_ns = start_ns + frame_index * frame_duration_ns;
            int64_t now_ns = sr_now_ns();
            int64_t sleep_ns = next_ns - now_ns;
            if (sleep_ns > 0) {
                sleep_time.tv_sec = sleep_ns / 1000000000LL;
                sleep_time.tv_nsec = sleep_ns % 1000000000LL;
                nanosleep(&sleep_time, NULL);
            }
        }
    }

    /* Flush muxer */
    sr_muxer_flush(radio->muxer);

    radio->running = 0;
    SR_LOG_INFO("Radio stopped");

    return SR_OK;
}

void sr_radio_stop(SRRadio *radio) {
    if (!radio) return;
    radio->running = 0;
}

bool sr_radio_is_running(SRRadio *radio) {
    if (!radio) return false;
    return radio->running != 0;
}

void sr_radio_next_track(SRRadio *radio) {
    if (!radio) return;
    radio->skip_track = 1;
}

/* ===== Status and Information ===== */

SRError sr_radio_get_current_track(SRRadio *radio, SRTrackInfo *info) {
    if (!radio || !info) {
        return sr_set_error_code(SR_ERROR_INVALID_ARGUMENT, "Invalid radio or info");
    }

    if (radio->current_track.title[0] == '\0') {
        return sr_set_error_code(SR_ERROR_NO_TRACKS, "No track playing");
    }

    /* Copy track info (without cover data - caller would need to free it) */
    memcpy(info, &radio->current_track, sizeof(SRTrackInfo));
    info->cover_data = NULL;  /* Don't expose internal pointer */

    return SR_OK;
}

int64_t sr_radio_get_position(SRRadio *radio) {
    if (!radio) return -1;
    return sr_audio_decoder_get_position(radio->audio);
}

/* ===== Callbacks ===== */

void sr_radio_on_track_change(SRRadio *radio, SRTrackChangeCallback callback, void *user_data) {
    if (!radio) return;
    radio->track_change_cb = callback;
    radio->track_change_data = user_data;
}

void sr_radio_on_error(SRRadio *radio, SRErrorCallback callback, void *user_data) {
    if (!radio) return;
    radio->error_cb = callback;
    radio->error_data = user_data;
}

/* ===== Version Information ===== */

const char *sr_version(void) {
    static char version[32];
    snprintf(version, sizeof(version), "%d.%d.%d",
             SHOTARADIO_VERSION_MAJOR,
             SHOTARADIO_VERSION_MINOR,
             SHOTARADIO_VERSION_PATCH);
    return version;
}

void sr_version_info(int *major, int *minor, int *patch) {
    if (major) *major = SHOTARADIO_VERSION_MAJOR;
    if (minor) *minor = SHOTARADIO_VERSION_MINOR;
    if (patch) *patch = SHOTARADIO_VERSION_PATCH;
}
