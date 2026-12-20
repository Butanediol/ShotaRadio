/**
 * @file sr_utils.c
 * @brief Internal utilities implementation
 */

#include "sr_utils.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef _WIN32
#include <malloc.h>
#endif

/* ===== Thread-Local Error Buffer ===== */

#define SR_ERROR_BUFFER_SIZE 1024

static _Thread_local char sr_error_buffer[SR_ERROR_BUFFER_SIZE] = {0};

const char *sr_get_last_error(void) {
    return sr_error_buffer[0] ? sr_error_buffer : "No error";
}

void sr_set_error(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(sr_error_buffer, SR_ERROR_BUFFER_SIZE, fmt, args);
    va_end(args);
}

SRError sr_set_error_code(SRError error, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(sr_error_buffer, SR_ERROR_BUFFER_SIZE, fmt, args);
    va_end(args);
    return error;
}

/* ===== Logging ===== */

static SRLogLevel sr_log_level = SR_LOG_WARN;

void sr_set_log_level(SRLogLevel level) {
    sr_log_level = level;
}

void sr_log(SRLogLevel level, const char *fmt, ...) {
    if (level < sr_log_level) {
        return;
    }

    static const char *level_names[] = {
        "DEBUG", "INFO", "WARN", "ERROR"
    };

    FILE *out = (level >= SR_LOG_WARN) ? stderr : stdout;

    fprintf(out, "[shotaradio] %s: ", level_names[level]);

    va_list args;
    va_start(args, fmt);
    vfprintf(out, fmt, args);
    va_end(args);

    fprintf(out, "\n");
    fflush(out);
}

/* ===== Memory Allocation ===== */

void *sr_alloc_aligned(size_t size, size_t alignment) {
#ifdef _WIN32
    void *ptr = _aligned_malloc(size, alignment);
    if (!ptr) {
        sr_set_error("Failed to allocate %zu bytes with %zu alignment", size, alignment);
    }
    return ptr;
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, alignment, size) != 0) {
        sr_set_error("Failed to allocate %zu bytes with %zu alignment", size, alignment);
        return NULL;
    }
    return ptr;
#endif
}

void sr_free_aligned(void *ptr) {
#ifdef _WIN32
    _aligned_free(ptr);
#else
    free(ptr);  /* posix_memalign memory can be freed with free() */
#endif
}

/* ===== String Utilities ===== */

char *sr_strlcpy(char *dst, const char *src, size_t size) {
    if (size == 0) {
        return dst;
    }
    size_t i;
    for (i = 0; i < size - 1 && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
    return dst;
}

bool sr_has_extension(const char *filename, const char **extensions) {
    if (!filename || !extensions) {
        return false;
    }

    const char *dot = strrchr(filename, '.');
    if (!dot || dot == filename) {
        return false;
    }

    const char *ext = dot + 1;

    for (const char **e = extensions; *e != NULL; e++) {
        /* Case-insensitive comparison */
        const char *a = ext;
        const char *b = *e;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0') {
            return true;
        }
    }

    return false;
}

/* ===== Common Audio Extensions ===== */

const char *SR_AUDIO_EXTENSIONS[] = {
    "mp3", "flac", "ogg", "opus", "m4a", "aac", "wav", "wma", "ape", "wv", NULL
};
