/**
 * @file sr_utils.h
 * @brief Internal utilities for ShotaRadio (error handling, logging, memory)
 */

#ifndef SR_UTILS_H
#define SR_UTILS_H

#include <shotaradio/shotaradio.h>
#include <stdarg.h>
#include <stdio.h>

/* ===== Error Handling ===== */

/**
 * Set the last error message (thread-local).
 * Use sr_get_last_error() to retrieve.
 *
 * @param fmt Printf-style format string
 * @param ... Format arguments
 */
void sr_set_error(const char *fmt, ...);

/**
 * Set error with error code.
 *
 * @param error Error code
 * @param fmt Printf-style format string
 * @param ... Format arguments
 * @return The error code passed in (for convenient return)
 */
SRError sr_set_error_code(SRError error, const char *fmt, ...);

/* ===== Logging ===== */

typedef enum SRLogLevel {
    SR_LOG_DEBUG = 0,
    SR_LOG_INFO = 1,
    SR_LOG_WARN = 2,
    SR_LOG_ERROR = 3,
    SR_LOG_NONE = 4,
} SRLogLevel;

/**
 * Set minimum log level. Messages below this level are not printed.
 * Default is SR_LOG_WARN.
 *
 * @param level Minimum log level
 */
void sr_set_log_level(SRLogLevel level);

/**
 * Log a message.
 *
 * @param level Log level
 * @param fmt Printf-style format string
 * @param ... Format arguments
 */
void sr_log(SRLogLevel level, const char *fmt, ...);

/* Convenience macros */
#define SR_LOG_DEBUG(...) sr_log(SR_LOG_DEBUG, __VA_ARGS__)
#define SR_LOG_INFO(...)  sr_log(SR_LOG_INFO, __VA_ARGS__)
#define SR_LOG_WARN(...)  sr_log(SR_LOG_WARN, __VA_ARGS__)
#define SR_LOG_ERROR(...) sr_log(SR_LOG_ERROR, __VA_ARGS__)

/* ===== Memory Allocation ===== */

/**
 * Allocate memory with alignment.
 * Required for SIMD-friendly buffers.
 *
 * @param size Size in bytes
 * @param alignment Alignment in bytes (must be power of 2)
 * @return Aligned pointer, or NULL on failure
 */
void *sr_alloc_aligned(size_t size, size_t alignment);

/**
 * Free aligned memory.
 *
 * @param ptr Pointer returned by sr_alloc_aligned (safe to pass NULL)
 */
void sr_free_aligned(void *ptr);

/* ===== String Utilities ===== */

/**
 * Safe string copy with truncation.
 *
 * @param dst Destination buffer
 * @param src Source string
 * @param size Size of destination buffer
 * @return dst
 */
char *sr_strlcpy(char *dst, const char *src, size_t size);

/**
 * Check if a file has one of the given extensions.
 *
 * @param filename Filename to check
 * @param extensions NULL-terminated array of extensions (without dots)
 * @return true if filename has one of the extensions
 */
bool sr_has_extension(const char *filename, const char **extensions);

/* ===== Common Audio Extensions ===== */

extern const char *SR_AUDIO_EXTENSIONS[];

#endif /* SR_UTILS_H */
