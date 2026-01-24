/**
 * @file sr_playlist.c
 * @brief Playlist management implementation
 */

#include "sr_playlist.h"
#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

#define INITIAL_CAPACITY 64

/* ===== Helper Functions ===== */

static void fisher_yates_shuffle(int *array, int n) {
    /* Seed random if not yet done */
    static int seeded = 0;
    if (!seeded) {
        srand((unsigned int)time(NULL));
        seeded = 1;
    }

    for (int i = n - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        int tmp = array[i];
        array[i] = array[j];
        array[j] = tmp;
    }
}

static void rebuild_play_order(SRPlaylist *playlist) {
    /* Allocate or reallocate play_order array */
    int *new_order = realloc(playlist->play_order, playlist->count * sizeof(int));
    if (!new_order && playlist->count > 0) {
        SR_LOG_ERROR("Failed to allocate play order");
        return;
    }
    playlist->play_order = new_order;

    /* Initialize with sequential order */
    for (int i = 0; i < playlist->count; i++) {
        playlist->play_order[i] = i;
    }

    /* Shuffle if enabled */
    if (playlist->shuffle && playlist->count > 1) {
        fisher_yates_shuffle(playlist->play_order, playlist->count);
    }

    playlist->current_index = 0;
}

static int add_file(SRPlaylist *playlist, const char *filepath) {
    /* Ensure capacity */
    if (playlist->count >= playlist->capacity) {
        int new_capacity = playlist->capacity * 2;
        char **new_tracks = realloc(playlist->tracks, new_capacity * sizeof(char *));
        if (!new_tracks) {
            SR_LOG_ERROR("Failed to expand playlist");
            return -1;
        }
        playlist->tracks = new_tracks;
        playlist->capacity = new_capacity;
    }

    /* Duplicate the path */
    playlist->tracks[playlist->count] = strdup(filepath);
    if (!playlist->tracks[playlist->count]) {
        SR_LOG_ERROR("Failed to duplicate filepath");
        return -1;
    }

    playlist->count++;
    return 0;
}

static int scan_directory(SRPlaylist *playlist, const char *dirpath, bool recursive, int depth) {
    if (depth > 10) {  /* Prevent infinite recursion */
        return 0;
    }

    DIR *dir = opendir(dirpath);
    if (!dir) {
        SR_LOG_WARN("Cannot open directory: %s", dirpath);
        return 0;
    }

    int added = 0;
    struct dirent *entry;

    while ((entry = readdir(dir)) != NULL) {
        /* Skip . and .. */
        if (entry->d_name[0] == '.') {
            continue;
        }

        /* Build full path */
        size_t path_len = strlen(dirpath) + strlen(entry->d_name) + 2;
        char *fullpath = malloc(path_len);
        if (!fullpath) continue;

        snprintf(fullpath, path_len, "%s/%s", dirpath, entry->d_name);

        struct stat st;
        if (stat(fullpath, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                /* Recurse into subdirectory */
                if (recursive) {
                    added += scan_directory(playlist, fullpath, recursive, depth + 1);
                }
            } else if (S_ISREG(st.st_mode)) {
                /* Check if it's an audio file */
                if (sr_has_extension(entry->d_name, SR_AUDIO_EXTENSIONS)) {
                    if (add_file(playlist, fullpath) == 0) {
                        added++;
                    }
                }
            }
        }

        free(fullpath);
    }

    closedir(dir);
    return added;
}

/* ===== Public API ===== */

SRPlaylist *sr_playlist_create(void) {
    SRPlaylist *playlist = calloc(1, sizeof(SRPlaylist));
    if (!playlist) {
        sr_set_error("Failed to allocate playlist");
        return NULL;
    }

    playlist->tracks = malloc(INITIAL_CAPACITY * sizeof(char *));
    if (!playlist->tracks) {
        sr_set_error("Failed to allocate track array");
        free(playlist);
        return NULL;
    }

    playlist->capacity = INITIAL_CAPACITY;
    playlist->count = 0;
    playlist->play_order = NULL;
    playlist->current_index = 0;
    playlist->shuffle = false;
    playlist->repeat = false;

    return playlist;
}

void sr_playlist_destroy(SRPlaylist *playlist) {
    if (!playlist) return;

    for (int i = 0; i < playlist->count; i++) {
        free(playlist->tracks[i]);
    }
    free(playlist->tracks);
    free(playlist->play_order);
    free(playlist->source_dir);
    free(playlist);
}

int sr_playlist_add(SRPlaylist *playlist, const char *filepath) {
    if (!playlist || !filepath) return -1;

    int result = add_file(playlist, filepath);
    if (result == 0) {
        /* Rebuild play order when tracks change */
        rebuild_play_order(playlist);
    }
    return result;
}

int sr_playlist_add_directory(SRPlaylist *playlist, const char *dirpath, bool recursive) {
    if (!playlist || !dirpath) return -1;

    /* Store source directory for later rescanning */
    free(playlist->source_dir);
    playlist->source_dir = strdup(dirpath);
    playlist->source_recursive = recursive;

    int added = scan_directory(playlist, dirpath, recursive, 0);

    if (added > 0) {
        /* Rebuild play order */
        rebuild_play_order(playlist);
    }

    SR_LOG_INFO("Added %d tracks from %s", added, dirpath);
    return added;
}

void sr_playlist_clear(SRPlaylist *playlist) {
    if (!playlist) return;

    for (int i = 0; i < playlist->count; i++) {
        free(playlist->tracks[i]);
        playlist->tracks[i] = NULL;
    }
    playlist->count = 0;

    free(playlist->play_order);
    playlist->play_order = NULL;
    playlist->current_index = 0;
}

int sr_playlist_count(SRPlaylist *playlist) {
    return playlist ? playlist->count : 0;
}

void sr_playlist_set_shuffle(SRPlaylist *playlist, bool shuffle) {
    if (!playlist) return;

    bool was_shuffle = playlist->shuffle;
    playlist->shuffle = shuffle;

    /* If shuffle mode changed, rebuild play order */
    if (shuffle != was_shuffle && playlist->count > 0) {
        rebuild_play_order(playlist);
    }
}

void sr_playlist_set_repeat(SRPlaylist *playlist, bool repeat) {
    if (!playlist) return;
    playlist->repeat = repeat;
}

void sr_playlist_reset(SRPlaylist *playlist) {
    if (!playlist) return;
    rebuild_play_order(playlist);
}

const char *sr_playlist_current(SRPlaylist *playlist) {
    if (!playlist || playlist->count == 0 || !playlist->play_order) {
        return NULL;
    }

    if (playlist->current_index < 0 || playlist->current_index >= playlist->count) {
        return NULL;
    }

    int track_idx = playlist->play_order[playlist->current_index];
    return playlist->tracks[track_idx];
}

const char *sr_playlist_next(SRPlaylist *playlist) {
    if (!playlist || playlist->count == 0) {
        return NULL;
    }

    playlist->current_index++;

    if (playlist->current_index >= playlist->count) {
        if (playlist->repeat) {
            /* Restart (and re-shuffle if shuffle is on) */
            rebuild_play_order(playlist);
        } else {
            /* End of playlist */
            return NULL;
        }
    }

    return sr_playlist_current(playlist);
}

bool sr_playlist_has_next(SRPlaylist *playlist) {
    if (!playlist || playlist->count == 0) {
        return false;
    }

    if (playlist->repeat) {
        return true;
    }

    return playlist->current_index < playlist->count - 1;
}

int sr_playlist_rescan(SRPlaylist *playlist) {
    if (!playlist || !playlist->source_dir) {
        return -1;
    }

    SR_LOG_INFO("Rescanning directory: %s", playlist->source_dir);

    /* Clear existing tracks but keep source_dir */
    for (int i = 0; i < playlist->count; i++) {
        free(playlist->tracks[i]);
        playlist->tracks[i] = NULL;
    }
    playlist->count = 0;

    free(playlist->play_order);
    playlist->play_order = NULL;
    playlist->current_index = 0;

    /* Rescan the directory */
    int added = scan_directory(playlist, playlist->source_dir, playlist->source_recursive, 0);

    if (added > 0) {
        rebuild_play_order(playlist);
    }

    SR_LOG_INFO("Rescan complete: %d tracks found", added);
    return added;
}
