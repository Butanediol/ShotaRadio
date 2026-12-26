/**
 * @file sr_lyrics.h
 * @brief Synchronized lyrics data structures, parsers (Lyricsfile YAML / LRC / Enhanced LRC), and LRCLIB client
 */

#ifndef SR_LYRICS_H
#define SR_LYRICS_H

#include <shotaradio/shotaradio.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct SRLyricWord {
    char *text;          /* Word text, preserving trailing whitespace when present */
    int64_t start_ms;
    int64_t end_ms;
} SRLyricWord;

typedef struct SRLyricLine {
    char *text;
    int64_t start_ms;
    int64_t end_ms;
    SRLyricWord *words;
    int word_count;
} SRLyricLine;

typedef enum SRLyricsSyncMode {
    SR_LYRICS_NONE = 0,
    SR_LYRICS_LINE_SYNC,
    SR_LYRICS_WORD_SYNC,
} SRLyricsSyncMode;

typedef struct SRLyrics {
    SRLyricLine *lines;
    int line_count;
    SRLyricsSyncMode sync_mode;
    bool instrumental;
    char source[64];     /* e.g. "sidecar", "lrclib", "embedded" */
} SRLyrics;

/** Free all memory owned by a lyrics struct and reset it to empty. (NULL-safe) */
void sr_lyrics_free(SRLyrics *lyrics);

/** Deep-copy lyrics from src into dst. Frees any existing contents of dst first. */
bool sr_lyrics_copy(SRLyrics *dst, const SRLyrics *src);

/**
 * Parse a LRCLIB Lyricsfile YAML 1.0 document (line-synced and/or word-synced).
 * Returns true if at least one synced lyric line was parsed (or sets out->instrumental).
 */
bool sr_lyrics_parse_lyricsfile(const char *yaml, int64_t duration_ms, SRLyrics *out);

/**
 * Parse standard LRC or Enhanced LRC (with inline <mm:ss.xx> word timestamps).
 * Returns true if at least one synced lyric line was parsed.
 */
bool sr_lyrics_parse_lrc(const char *lrc, int64_t duration_ms, SRLyrics *out);

/**
 * Load synchronized lyrics for a track.
 * Order: local sidecar (.lyricsfile.yaml, .lyricsfile.yml, .lrc) -> LRCLIB API (if allow_network).
 * Returns true if synced lyrics were loaded into out.
 */
bool sr_lyrics_load_for_track(const char *audio_filepath,
                              const SRTrackInfo *info,
                              bool allow_network,
                              SRLyrics *out);

#endif /* SR_LYRICS_H */
