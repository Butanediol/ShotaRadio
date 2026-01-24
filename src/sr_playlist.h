/**
 * @file sr_playlist.h
 * @brief Playlist management
 */

#ifndef SR_PLAYLIST_H
#define SR_PLAYLIST_H

#include <stdbool.h>

/* ===== Playlist ===== */

typedef struct SRPlaylist {
    char **tracks;        /* Array of file paths */
    int count;            /* Number of tracks */
    int capacity;         /* Allocated capacity */

    int *play_order;      /* Order to play (indices into tracks) */
    int current_index;    /* Current position in play_order */

    bool shuffle;
    bool repeat;

    /* Source directory for rescanning */
    char *source_dir;     /* Directory path (NULL if tracks added individually) */
    bool source_recursive;
} SRPlaylist;

/**
 * Create a new playlist.
 *
 * @return New playlist, or NULL on error
 */
SRPlaylist *sr_playlist_create(void);

/**
 * Destroy a playlist.
 *
 * @param playlist Playlist to destroy (safe to pass NULL)
 */
void sr_playlist_destroy(SRPlaylist *playlist);

/**
 * Add a track to the playlist.
 *
 * @param playlist Playlist instance
 * @param filepath Path to audio file
 * @return 0 on success, -1 on error
 */
int sr_playlist_add(SRPlaylist *playlist, const char *filepath);

/**
 * Add all audio files from a directory.
 *
 * @param playlist Playlist instance
 * @param dirpath Directory path
 * @param recursive Search subdirectories
 * @return Number of tracks added, or -1 on error
 */
int sr_playlist_add_directory(SRPlaylist *playlist, const char *dirpath, bool recursive);

/**
 * Clear all tracks from the playlist.
 *
 * @param playlist Playlist instance
 */
void sr_playlist_clear(SRPlaylist *playlist);

/**
 * Get the number of tracks.
 *
 * @param playlist Playlist instance
 * @return Number of tracks
 */
int sr_playlist_count(SRPlaylist *playlist);

/**
 * Set shuffle mode.
 *
 * @param playlist Playlist instance
 * @param shuffle Enable shuffle
 */
void sr_playlist_set_shuffle(SRPlaylist *playlist, bool shuffle);

/**
 * Set repeat mode.
 *
 * @param playlist Playlist instance
 * @param repeat Enable repeat
 */
void sr_playlist_set_repeat(SRPlaylist *playlist, bool repeat);

/**
 * Reset playback to beginning (re-shuffles if shuffle is enabled).
 *
 * @param playlist Playlist instance
 */
void sr_playlist_reset(SRPlaylist *playlist);

/**
 * Get the current track path.
 *
 * @param playlist Playlist instance
 * @return Current track path, or NULL if playlist is empty or exhausted
 */
const char *sr_playlist_current(SRPlaylist *playlist);

/**
 * Advance to the next track.
 *
 * @param playlist Playlist instance
 * @return Next track path, or NULL if end reached (and repeat is off)
 */
const char *sr_playlist_next(SRPlaylist *playlist);

/**
 * Check if there are more tracks to play.
 *
 * @param playlist Playlist instance
 * @return true if more tracks available
 */
bool sr_playlist_has_next(SRPlaylist *playlist);

/**
 * Rescan the source directory and rebuild the playlist.
 * Only works if the playlist was populated via sr_playlist_add_directory.
 *
 * @param playlist Playlist instance
 * @return Number of tracks after rescan, or -1 if no source directory
 */
int sr_playlist_rescan(SRPlaylist *playlist);

#endif /* SR_PLAYLIST_H */
