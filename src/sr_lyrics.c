/**
 * @file sr_lyrics.c
 * @brief Lyricsfile YAML 1.0 / LRC / Enhanced LRC parsers and LRCLIB HTTPS client
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "sr_lyrics.h"
#include "sr_utils.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#ifdef SR_HAVE_WINHTTP
#include <winhttp.h>
#endif
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef SR_HAVE_LIBCURL
#include <curl/curl.h>
#endif

#define SR_LYRICS_MAX_RESPONSE_BYTES (2u * 1024u * 1024u)
#define SR_LYRICS_MAX_FILE_BYTES     (1u * 1024u * 1024u)
#define SR_LYRICS_THROTTLE_MS        250LL
#define SR_LYRICS_MAX_RETRY_WAIT_SEC 5

/* ===== String / Dynamic Buffer Helpers ===== */

typedef struct SRBuf {
    char *data;
    size_t len;
    size_t cap;
} SRBuf;

static void buf_free(SRBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static bool buf_reserve(SRBuf *b, size_t extra) {
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return true;
    size_t new_cap = b->cap ? b->cap : 64;
    while (new_cap < need) {
        if (new_cap > (size_t)-1 / 2) return false;
        new_cap *= 2;
    }
    char *p = realloc(b->data, new_cap);
    if (!p) return false;
    b->data = p;
    b->cap = new_cap;
    return true;
}

static bool buf_append_mem(SRBuf *b, const char *src, size_t n) {
    if (!buf_reserve(b, n)) return false;
    if (n > 0) memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static bool buf_append_char(SRBuf *b, char c) {
    return buf_append_mem(b, &c, 1);
}

static bool buf_append_str(SRBuf *b, const char *s) {
    return s ? buf_append_mem(b, s, strlen(s)) : true;
}

static bool buf_append_utf8(SRBuf *b, uint32_t cp) {
    char tmp[4];
    size_t n = 0;
    if (cp <= 0x7Fu) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FFu) {
        tmp[0] = (char)(0xC0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        tmp[0] = (char)(0xE0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (char)(0xF0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    } else {
        return buf_append_utf8(b, 0xFFFDu);
    }
    return buf_append_mem(b, tmp, n);
}

static char *sr_strdup_len(const char *s, size_t len) {
    char *p = malloc(len + 1);
    if (!p) return NULL;
    if (len > 0) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static char *sr_strdup_safe(const char *s) {
    return s ? sr_strdup_len(s, strlen(s)) : NULL;
}

static int sr_strcasecmp_ascii(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (int)(unsigned char)tolower((unsigned char)*a) -
           (int)(unsigned char)tolower((unsigned char)*b);
}

static bool sr_strcasestr_ascii(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t i = 0;
        while (i < nlen && h[i] &&
               tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool is_blank_utf8(const char *s) {
    if (!s) return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
    }
    return true;
}

static bool parse_hex4(const char *p, uint32_t *out) {
    uint32_t val = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p[i];
        val <<= 4;
        if (c >= '0' && c <= '9') val |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') val |= (uint32_t)(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') val |= (uint32_t)(10 + c - 'A');
        else return false;
    }
    *out = val;
    return true;
}

static bool parse_i64_strict(const char *s, int64_t *out) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return false;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (end == s || errno != 0) return false;
    while (*end == ' ' || *end == '\t' || *end == '\r') end++;
    if (*end != '\0') return false;
    *out = (int64_t)v;
    return true;
}

/* ===== Public Memory Lifecycle ===== */

void sr_lyrics_free(SRLyrics *lyrics) {
    if (!lyrics) return;
    for (int i = 0; i < lyrics->line_count; i++) {
        SRLyricLine *line = &lyrics->lines[i];
        free(line->text);
        for (int j = 0; j < line->word_count; j++) {
            free(line->words[j].text);
        }
        free(line->words);
    }
    free(lyrics->lines);
    memset(lyrics, 0, sizeof(*lyrics));
}

bool sr_lyrics_copy(SRLyrics *dst, const SRLyrics *src) {
    if (!dst) return false;
    sr_lyrics_free(dst);
    if (!src) return true;

    dst->sync_mode = src->sync_mode;
    dst->instrumental = src->instrumental;
    sr_strlcpy(dst->source, src->source, sizeof(dst->source));

    if (src->line_count <= 0 || !src->lines) {
        return true;
    }

    dst->lines = calloc((size_t)src->line_count, sizeof(SRLyricLine));
    if (!dst->lines) {
        sr_lyrics_free(dst);
        return false;
    }
    dst->line_count = src->line_count;

    for (int i = 0; i < src->line_count; i++) {
        const SRLyricLine *sl = &src->lines[i];
        SRLyricLine *dl = &dst->lines[i];
        dl->start_ms = sl->start_ms;
        dl->end_ms = sl->end_ms;
        dl->text = sr_strdup_safe(sl->text ? sl->text : "");
        if (!dl->text) {
            sr_lyrics_free(dst);
            return false;
        }
        if (sl->word_count > 0 && sl->words) {
            dl->words = calloc((size_t)sl->word_count, sizeof(SRLyricWord));
            if (!dl->words) {
                sr_lyrics_free(dst);
                return false;
            }
            dl->word_count = sl->word_count;
            for (int j = 0; j < sl->word_count; j++) {
                dl->words[j].start_ms = sl->words[j].start_ms;
                dl->words[j].end_ms = sl->words[j].end_ms;
                dl->words[j].text = sr_strdup_safe(sl->words[j].text ? sl->words[j].text : "");
                if (!dl->words[j].text) {
                    sr_lyrics_free(dst);
                    return false;
                }
            }
        }
    }
    return true;
}

/* ===== Dynamic Line / Word Array Helpers ===== */

static SRLyricLine *push_line(SRLyrics *ly, int *cap) {
    if (ly->line_count >= *cap) {
        int new_cap = (*cap == 0) ? 32 : (*cap * 2);
        SRLyricLine *p = realloc(ly->lines, (size_t)new_cap * sizeof(SRLyricLine));
        if (!p) return NULL;
        ly->lines = p;
        *cap = new_cap;
    }
    SRLyricLine *line = &ly->lines[ly->line_count++];
    memset(line, 0, sizeof(*line));
    line->start_ms = -1;
    line->end_ms = -1;
    return line;
}

static SRLyricWord *push_word(SRLyricLine *line, int *cap) {
    if (line->word_count >= *cap) {
        int new_cap = (*cap == 0) ? 8 : (*cap * 2);
        SRLyricWord *p = realloc(line->words, (size_t)new_cap * sizeof(SRLyricWord));
        if (!p) return NULL;
        line->words = p;
        *cap = new_cap;
    }
    SRLyricWord *w = &line->words[line->word_count++];
    memset(w, 0, sizeof(*w));
    w->start_ms = -1;
    w->end_ms = -1;
    return w;
}

/* ===== Normalization ===== */

typedef struct SRLineSortItem {
    SRLyricLine line;
    int orig_index;
} SRLineSortItem;

static int cmp_line_sort(const void *a, const void *b) {
    const SRLineSortItem *la = (const SRLineSortItem *)a;
    const SRLineSortItem *lb = (const SRLineSortItem *)b;
    if (la->line.start_ms < lb->line.start_ms) return -1;
    if (la->line.start_ms > lb->line.start_ms) return 1;
    return (la->orig_index < lb->orig_index) ? -1 : (la->orig_index > lb->orig_index ? 1 : 0);
}

typedef struct SRWordSortItem {
    SRLyricWord word;
    int orig_index;
} SRWordSortItem;

static int cmp_word_sort(const void *a, const void *b) {
    const SRWordSortItem *wa = (const SRWordSortItem *)a;
    const SRWordSortItem *wb = (const SRWordSortItem *)b;
    if (wa->word.start_ms < wb->word.start_ms) return -1;
    if (wa->word.start_ms > wb->word.start_ms) return 1;
    return (wa->orig_index < wb->orig_index) ? -1 : (wa->orig_index > wb->orig_index ? 1 : 0);
}

static void free_line_contents(SRLyricLine *line) {
    free(line->text);
    for (int j = 0; j < line->word_count; j++) {
        free(line->words[j].text);
    }
    free(line->words);
    memset(line, 0, sizeof(*line));
}

static void normalize_lyrics(SRLyrics *ly, int64_t duration_ms) {
    if (!ly) return;

    /* Drop lines with invalid start_ms and reconstruct line text from words if empty */
    int write_idx = 0;
    for (int i = 0; i < ly->line_count; i++) {
        SRLyricLine *line = &ly->lines[i];
        if (line->start_ms < 0) {
            free_line_contents(line);
            continue;
        }
        if ((!line->text || is_blank_utf8(line->text)) && line->word_count > 0) {
            SRBuf joined = {0};
            for (int j = 0; j < line->word_count; j++) {
                if (line->words[j].text) buf_append_str(&joined, line->words[j].text);
            }
            if (joined.data && !is_blank_utf8(joined.data)) {
                free(line->text);
                line->text = joined.data;
            } else {
                buf_free(&joined);
            }
        }
        if (write_idx != i) ly->lines[write_idx] = *line;
        write_idx++;
    }
    ly->line_count = write_idx;

    if (ly->line_count <= 0) {
        free(ly->lines);
        ly->lines = NULL;
        ly->sync_mode = SR_LYRICS_NONE;
        return;
    }

    /* Stable sort lines by start_ms */
    if (ly->line_count > 1) {
        SRLineSortItem *items = malloc((size_t)ly->line_count * sizeof(SRLineSortItem));
        if (items) {
            for (int i = 0; i < ly->line_count; i++) {
                items[i].line = ly->lines[i];
                items[i].orig_index = i;
            }
            qsort(items, (size_t)ly->line_count, sizeof(SRLineSortItem), cmp_line_sort);
            for (int i = 0; i < ly->line_count; i++) {
                ly->lines[i] = items[i].line;
            }
            free(items);
        }
    }

    /* Empty text lines serve as explicit vocal-end markers (triggering interlude gap) */
    int kept = 0;
    for (int i = 0; i < ly->line_count; i++) {
        SRLyricLine *line = &ly->lines[i];
        bool empty = (!line->text || is_blank_utf8(line->text));
        if (empty) {
            if (kept > 0) {
                SRLyricLine *prev = &ly->lines[kept - 1];
                if (line->start_ms > prev->start_ms &&
                    (prev->end_ms <= prev->start_ms || line->start_ms < prev->end_ms)) {
                    prev->end_ms = line->start_ms;
                }
            }
            free_line_contents(line);
            continue;
        }
        if (kept != i) ly->lines[kept] = *line;
        kept++;
    }
    ly->line_count = kept;

    if (ly->line_count <= 0) {
        free(ly->lines);
        ly->lines = NULL;
        ly->sync_mode = SR_LYRICS_NONE;
        return;
    }

    bool has_any_words = false;

    for (int i = 0; i < ly->line_count; i++) {
        SRLyricLine *line = &ly->lines[i];
        if (line->end_ms <= line->start_ms) {
            if (i + 1 < ly->line_count) {
                int64_t next_start = ly->lines[i + 1].start_ms;
                int64_t span = next_start - line->start_ms;
                if (span > 8000) span = 8000;
                line->end_ms = line->start_ms + (span > 0 ? span : 2000);
            } else if (duration_ms > line->start_ms) {
                int64_t rem = duration_ms - line->start_ms;
                if (rem > 6000) rem = 6000;
                line->end_ms = line->start_ms + (rem > 0 ? rem : 2000);
            } else {
                line->end_ms = line->start_ms + 4000;
            }
        }

        if (line->word_count > 0 && line->words) {
            /* Filter invalid words and sort stably by start_ms */
            int wkept = 0;
            for (int j = 0; j < line->word_count; j++) {
                SRLyricWord *w = &line->words[j];
                if (!w->text || w->text[0] == '\0' || w->start_ms < 0) {
                    free(w->text);
                    continue;
                }
                if (wkept != j) line->words[wkept] = *w;
                wkept++;
            }
            line->word_count = wkept;

            if (line->word_count > 1) {
                SRWordSortItem *witems = malloc((size_t)line->word_count * sizeof(SRWordSortItem));
                if (witems) {
                    for (int j = 0; j < line->word_count; j++) {
                        witems[j].word = line->words[j];
                        witems[j].orig_index = j;
                    }
                    qsort(witems, (size_t)line->word_count, sizeof(SRWordSortItem), cmp_word_sort);
                    for (int j = 0; j < line->word_count; j++) {
                        line->words[j] = witems[j].word;
                    }
                    free(witems);
                }
            }

            /* Ensure monotonic word times and valid end_ms >= start_ms + 60 */
            for (int j = 0; j < line->word_count; j++) {
                SRLyricWord *w = &line->words[j];
                if (j > 0 && w->start_ms < line->words[j - 1].start_ms) {
                    w->start_ms = line->words[j - 1].start_ms;
                }
                if (w->end_ms <= w->start_ms) {
                    if (j + 1 < line->word_count && line->words[j + 1].start_ms > w->start_ms) {
                        w->end_ms = line->words[j + 1].start_ms;
                    } else if (line->end_ms > w->start_ms) {
                        w->end_ms = line->end_ms;
                    } else {
                        w->end_ms = w->start_ms + 350;
                    }
                }
                if (w->end_ms < w->start_ms + 60) {
                    w->end_ms = w->start_ms + 60;
                }
            }

            if (line->word_count > 0) {
                has_any_words = true;
                int64_t last_end = line->words[line->word_count - 1].end_ms;
                if (last_end > line->end_ms) {
                    line->end_ms = last_end;
                }
            } else {
                free(line->words);
                line->words = NULL;
            }
        }
    }

    ly->sync_mode = has_any_words ? SR_LYRICS_WORD_SYNC : SR_LYRICS_LINE_SYNC;
}

/* ===== Lyricsfile YAML 1.0 Parser ===== */

static char *decode_yaml_scalar(const char *val, size_t len) {
    while (len > 0 && (val[0] == ' ' || val[0] == '\t')) {
        val++;
        len--;
    }
    while (len > 0 && (val[len - 1] == ' ' || val[len - 1] == '\t' || val[len - 1] == '\r')) {
        len--;
    }
    if (len == 0) return sr_strdup_len("", 0);

    /* Single-quoted scalar: '' decodes to literal ' */
    if (val[0] == '\'' && len >= 2 && val[len - 1] == '\'') {
        SRBuf b = {0};
        for (size_t i = 1; i + 1 < len; i++) {
            if (val[i] == '\'' && i + 2 < len && val[i + 1] == '\'') {
                buf_append_char(&b, '\'');
                i++;
            } else {
                buf_append_char(&b, val[i]);
            }
        }
        return b.data ? b.data : sr_strdup_len("", 0);
    }

    /* Double-quoted scalar: standard escapes + \uXXXX / surrogate pairs */
    if (val[0] == '"' && len >= 2 && val[len - 1] == '"') {
        SRBuf b = {0};
        for (size_t i = 1; i + 1 < len; i++) {
            if (val[i] == '\\' && i + 2 < len) {
                i++;
                switch (val[i]) {
                    case '"':  buf_append_char(&b, '"'); break;
                    case '\\': buf_append_char(&b, '\\'); break;
                    case '/':  buf_append_char(&b, '/'); break;
                    case 'n':  buf_append_char(&b, '\n'); break;
                    case 'r':  buf_append_char(&b, '\r'); break;
                    case 't':  buf_append_char(&b, '\t'); break;
                    case 'u':
                        if (i + 4 < len - 1) {
                            uint32_t cp = 0;
                            if (parse_hex4(val + i + 1, &cp)) {
                                i += 4;
                                if (cp >= 0xD800u && cp <= 0xDBFFu &&
                                    i + 6 < len - 1 && val[i + 1] == '\\' && val[i + 2] == 'u') {
                                    uint32_t lo = 0;
                                    if (parse_hex4(val + i + 3, &lo) && lo >= 0xDC00u && lo <= 0xDFFFu) {
                                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                                        i += 6;
                                    }
                                }
                                buf_append_utf8(&b, cp);
                                break;
                            }
                        }
                        buf_append_char(&b, 'u');
                        break;
                    default:
                        buf_append_char(&b, val[i]);
                        break;
                }
            } else {
                buf_append_char(&b, val[i]);
            }
        }
        return b.data ? b.data : sr_strdup_len("", 0);
    }

    return sr_strdup_len(val, len);
}

static bool split_yaml_kv(const char *s, size_t len,
                          const char **key, size_t *key_len,
                          const char **val, size_t *val_len) {
    /* Find ':' followed by whitespace or end-of-line */
    for (size_t i = 0; i < len; i++) {
        if (s[i] == ':' && (i + 1 == len || s[i + 1] == ' ' || s[i + 1] == '\t' || s[i + 1] == '\r')) {
            *key = s;
            *key_len = i;
            while (*key_len > 0 && (s[*key_len - 1] == ' ' || s[*key_len - 1] == '\t')) {
                (*key_len)--;
            }
            size_t vpos = i + 1;
            while (vpos < len && (s[vpos] == ' ' || s[vpos] == '\t')) vpos++;
            *val = s + vpos;
            *val_len = len - vpos;
            while (*val_len > 0 && ((*val)[*val_len - 1] == ' ' ||
                                    (*val)[*val_len - 1] == '\t' ||
                                    (*val)[*val_len - 1] == '\r')) {
                (*val_len)--;
            }
            return *key_len > 0;
        }
    }
    return false;
}

static bool key_eq(const char *k, size_t klen, const char *lit) {
    size_t l = strlen(lit);
    return klen == l && memcmp(k, lit, l) == 0;
}

bool sr_lyrics_parse_lyricsfile(const char *yaml, int64_t duration_ms, SRLyrics *out) {
    if (!out) return false;
    sr_lyrics_free(out);
    if (!yaml || !*yaml) return false;

    enum {
        SEC_ROOT = 0,
        SEC_METADATA,
        SEC_LINES,
        SEC_PLAIN,
    } section = SEC_ROOT;

    int line_cap = 0;
    int word_cap = 0;
    SRLyricLine *cur_line = NULL;
    SRLyricWord *cur_word = NULL;
    int lines_item_indent = -1;
    int words_key_indent = -1;
    int words_item_indent = -1;

    const char *p = yaml;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n') eol++;
        size_t raw_len = (size_t)(eol - p);
        if (raw_len > 0 && p[raw_len - 1] == '\r') raw_len--;

        /* Count leading spaces */
        size_t indent_sz = 0;
        while (indent_sz < raw_len && p[indent_sz] == ' ') indent_sz++;
        int indent = (int)indent_sz;
        const char *trim = p + indent_sz;
        size_t tlen = raw_len - indent_sz;

        p = (*eol == '\n') ? (eol + 1) : eol;

        /* Skip blank lines and comments */
        if (tlen == 0 || trim[0] == '#') continue;

        /* Top-level section switching */
        if (indent == 0 && trim[0] != '-') {
            const char *k = NULL, *v = NULL;
            size_t klen = 0, vlen = 0;
            if (split_yaml_kv(trim, tlen, &k, &klen, &v, &vlen)) {
                cur_line = NULL;
                cur_word = NULL;
                lines_item_indent = -1;
                words_key_indent = -1;
                words_item_indent = -1;
                if (key_eq(k, klen, "metadata")) {
                    section = SEC_METADATA;
                } else if (key_eq(k, klen, "lines")) {
                    section = SEC_LINES;
                } else if (key_eq(k, klen, "plain")) {
                    section = SEC_PLAIN;
                } else {
                    section = SEC_ROOT;
                }
                continue;
            }
        }

        if (section == SEC_METADATA) {
            const char *k = NULL, *v = NULL;
            size_t klen = 0, vlen = 0;
            if (split_yaml_kv(trim, tlen, &k, &klen, &v, &vlen)) {
                if (key_eq(k, klen, "instrumental")) {
                    char *dec = decode_yaml_scalar(v, vlen);
                    if (dec && sr_strcasecmp_ascii(dec, "true") == 0) {
                        out->instrumental = true;
                    }
                    free(dec);
                } else if (key_eq(k, klen, "duration_ms") && duration_ms <= 0) {
                    char *dec = decode_yaml_scalar(v, vlen);
                    int64_t ms = 0;
                    if (dec && parse_i64_strict(dec, &ms) && ms > 0) {
                        duration_ms = ms;
                    }
                    free(dec);
                }
            }
            continue;
        }

        if (section != SEC_LINES) continue;

        /* Handle YAML sequence item marker "- " */
        bool is_item = (tlen >= 2 && trim[0] == '-' && (trim[1] == ' ' || trim[1] == '\t'));
        if (tlen == 1 && trim[0] == '-') is_item = true;

        if (is_item) {
            /* Determine whether this item starts a line or a word */
            bool is_word_item = false;
            if (words_key_indent >= 0 && cur_line != NULL) {
                if (words_item_indent >= 0) {
                    is_word_item = (indent >= words_item_indent);
                } else {
                    is_word_item = (indent >= words_key_indent &&
                                    (lines_item_indent < 0 || indent > lines_item_indent));
                }
            }

            if (is_word_item) {
                if (words_item_indent < 0) words_item_indent = indent;
                cur_word = push_word(cur_line, &word_cap);
            } else {
                if (lines_item_indent < 0) lines_item_indent = indent;
                words_key_indent = -1;
                words_item_indent = -1;
                word_cap = 0;
                cur_word = NULL;
                cur_line = push_line(out, &line_cap);
            }

            /* Parse inline key: value right after "- " */
            if (tlen >= 2) {
                size_t skip = 1;
                while (skip < tlen && (trim[skip] == ' ' || trim[skip] == '\t')) skip++;
                trim += skip;
                tlen -= skip;
            } else {
                continue;
            }
        }

        if (!cur_line) continue;

        const char *k = NULL, *v = NULL;
        size_t klen = 0, vlen = 0;
        if (!split_yaml_kv(trim, tlen, &k, &klen, &v, &vlen)) continue;

        bool inside_word = (cur_word != NULL && words_item_indent >= 0 &&
                            (is_item || indent > words_item_indent));

        if (inside_word) {
            if (key_eq(k, klen, "text")) {
                free(cur_word->text);
                cur_word->text = decode_yaml_scalar(v, vlen);
            } else if (key_eq(k, klen, "start_ms")) {
                char *dec = decode_yaml_scalar(v, vlen);
                int64_t ms = 0;
                if (dec && parse_i64_strict(dec, &ms)) cur_word->start_ms = ms;
                free(dec);
            } else if (key_eq(k, klen, "end_ms")) {
                char *dec = decode_yaml_scalar(v, vlen);
                int64_t ms = 0;
                if (dec && parse_i64_strict(dec, &ms)) cur_word->end_ms = ms;
                free(dec);
            }
        } else {
            if (key_eq(k, klen, "text")) {
                free(cur_line->text);
                cur_line->text = decode_yaml_scalar(v, vlen);
            } else if (key_eq(k, klen, "start_ms")) {
                char *dec = decode_yaml_scalar(v, vlen);
                int64_t ms = 0;
                if (dec && parse_i64_strict(dec, &ms)) cur_line->start_ms = ms;
                free(dec);
            } else if (key_eq(k, klen, "end_ms")) {
                char *dec = decode_yaml_scalar(v, vlen);
                int64_t ms = 0;
                if (dec && parse_i64_strict(dec, &ms)) cur_line->end_ms = ms;
                free(dec);
            } else if (key_eq(k, klen, "words")) {
                words_key_indent = indent;
                words_item_indent = -1;
                cur_word = NULL;
            }
        }
    }

    normalize_lyrics(out, duration_ms);
    if (out->line_count > 0) {
        return true;
    }
    return false;
}

/* ===== LRC & Enhanced LRC Parser ===== */

static bool parse_lrc_timestamp(const char *s, size_t len, char open_ch, char close_ch,
                                int64_t *out_ms, size_t *out_consumed) {
    if (len < 6 || s[0] != open_ch) return false;
    size_t i = 1;
    int64_t mins = 0;
    int dcount = 0;
    while (i < len && isdigit((unsigned char)s[i])) {
        mins = mins * 10 + (s[i] - '0');
        dcount++;
        i++;
        if (dcount > 4) return false;
    }
    if (dcount == 0 || i >= len || s[i] != ':') return false;
    i++;

    int64_t secs = 0;
    dcount = 0;
    while (i < len && isdigit((unsigned char)s[i])) {
        secs = secs * 10 + (s[i] - '0');
        dcount++;
        i++;
        if (dcount > 2) return false;
    }
    if (dcount == 0) return false;

    int64_t frac_ms = 0;
    if (i < len && (s[i] == '.' || s[i] == ':')) {
        i++;
        int fdigits = 0;
        int64_t fval = 0;
        while (i < len && isdigit((unsigned char)s[i])) {
            if (fdigits < 3) {
                fval = fval * 10 + (s[i] - '0');
            }
            fdigits++;
            i++;
        }
        if (fdigits == 0) return false;
        if (fdigits == 1) frac_ms = fval * 100;
        else if (fdigits == 2) frac_ms = fval * 10;
        else frac_ms = fval;
    }

    if (i >= len || s[i] != close_ch) return false;
    i++;

    *out_ms = mins * 60000LL + secs * 1000LL + frac_ms;
    *out_consumed = i;
    return true;
}

static void parse_enhanced_lrc_words(SRLyricLine *line, const char *text, size_t len, int64_t offset_ms) {
    /* Quick check if any <mm:ss...> tag exists */
    bool has_angle = false;
    for (size_t i = 0; i < len; i++) {
        int64_t dummy = 0;
        size_t cons = 0;
        if (text[i] == '<' && parse_lrc_timestamp(text + i, len - i, '<', '>', &dummy, &cons)) {
            has_angle = true;
            break;
        }
    }
    if (!has_angle) return;

    int word_cap = 0;
    SRBuf plain = {0};
    int64_t cur_ts = line->start_ms;
    size_t pos = 0;

    while (pos < len) {
        int64_t ts = 0;
        size_t cons = 0;
        if (text[pos] == '<' && parse_lrc_timestamp(text + pos, len - pos, '<', '>', &ts, &cons)) {
            ts += offset_ms;
            if (ts < 0) ts = 0;
            cur_ts = ts;
            pos += cons;
            continue;
        }

        size_t seg_start = pos;
        while (pos < len) {
            int64_t next_ts = 0;
            size_t next_cons = 0;
            if (text[pos] == '<' && parse_lrc_timestamp(text + pos, len - pos, '<', '>', &next_ts, &next_cons)) {
                break;
            }
            pos++;
        }

        if (pos > seg_start) {
            /* If this segment ends with a trailing space followed by next <ts>, keep it in word text */
            SRLyricWord *w = push_word(line, &word_cap);
            if (w) {
                w->text = sr_strdup_len(text + seg_start, pos - seg_start);
                w->start_ms = cur_ts;
                w->end_ms = -1;
            }
            buf_append_mem(&plain, text + seg_start, pos - seg_start);
        }
    }

    if (plain.data) {
        free(line->text);
        line->text = plain.data;
    } else {
        buf_free(&plain);
    }
}

bool sr_lyrics_parse_lrc(const char *lrc, int64_t duration_ms, SRLyrics *out) {
    if (!out) return false;
    sr_lyrics_free(out);
    if (!lrc || !*lrc) return false;

    int line_cap = 0;
    int64_t offset_ms = 0;

    const char *p = lrc;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n') eol++;
        size_t raw_len = (size_t)(eol - p);
        if (raw_len > 0 && p[raw_len - 1] == '\r') raw_len--;
        const char *cur = p;
        p = (*eol == '\n') ? (eol + 1) : eol;

        while (raw_len > 0 && (*cur == ' ' || *cur == '\t')) {
            cur++;
            raw_len--;
        }
        if (raw_len == 0) continue;

        /* Metadata tags like [offset:+/-ms] */
        if (raw_len >= 9 && cur[0] == '[' &&
            tolower((unsigned char)cur[1]) == 'o' &&
            tolower((unsigned char)cur[2]) == 'f' &&
            tolower((unsigned char)cur[3]) == 'f' &&
            tolower((unsigned char)cur[4]) == 's' &&
            tolower((unsigned char)cur[5]) == 'e' &&
            tolower((unsigned char)cur[6]) == 't' &&
            cur[7] == ':') {
            const char *close = memchr(cur + 8, ']', raw_len - 8);
            if (close) {
                char numbuf[32];
                size_t nlen = (size_t)(close - (cur + 8));
                if (nlen < sizeof(numbuf)) {
                    memcpy(numbuf, cur + 8, nlen);
                    numbuf[nlen] = '\0';
                    int64_t v = 0;
                    if (parse_i64_strict(numbuf, &v)) offset_ms = v;
                }
            }
            continue;
        }

        /* Collect one or more leading [mm:ss.xx] timestamps */
        int64_t stamps[16];
        int stamp_count = 0;
        size_t pos = 0;
        while (pos < raw_len && stamp_count < 16) {
            int64_t ts = 0;
            size_t cons = 0;
            if (parse_lrc_timestamp(cur + pos, raw_len - pos, '[', ']', &ts, &cons)) {
                ts += offset_ms;
                if (ts < 0) ts = 0;
                stamps[stamp_count++] = ts;
                pos += cons;
            } else {
                break;
            }
        }
        if (stamp_count == 0) continue;

        /* Trim leading single space after timestamp block (keep empty lines as end markers) */
        const char *text = cur + pos;
        size_t tlen = raw_len - pos;
        while (tlen > 0 && (*text == ' ' || *text == '\t')) {
            text++;
            tlen--;
        }
        while (tlen > 0 && (text[tlen - 1] == ' ' || text[tlen - 1] == '\t')) {
            tlen--;
        }

        for (int s = 0; s < stamp_count; s++) {
            SRLyricLine *line = push_line(out, &line_cap);
            if (!line) break;
            line->start_ms = stamps[s];
            line->end_ms = -1;
            line->text = sr_strdup_len(text, tlen);
            if (tlen > 0) {
                parse_enhanced_lrc_words(line, text, tlen, offset_ms);
            }
        }
    }

    normalize_lyrics(out, duration_ms);
    return out->line_count > 0;
}

/* ===== Minimal RFC 8259 JSON Reader ===== */

static void json_skip_ws(const char **pp, const char *end) {
    const char *p = *pp;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    *pp = p;
}

static bool json_parse_string(const char **pp, const char *end, SRBuf *out) {
    const char *p = *pp;
    if (p >= end || *p != '"') return false;
    p++;
    if (out) {
        out->len = 0;
        if (out->data) out->data[0] = '\0';
    }
    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        if (c == '"') {
            *pp = p;
            return true;
        }
        if (c == '\\') {
            if (p >= end) return false;
            char esc = *p++;
            switch (esc) {
                case '"':  if (out) buf_append_char(out, '"'); break;
                case '\\': if (out) buf_append_char(out, '\\'); break;
                case '/':  if (out) buf_append_char(out, '/'); break;
                case 'b':  if (out) buf_append_char(out, '\b'); break;
                case 'f':  if (out) buf_append_char(out, '\f'); break;
                case 'n':  if (out) buf_append_char(out, '\n'); break;
                case 'r':  if (out) buf_append_char(out, '\r'); break;
                case 't':  if (out) buf_append_char(out, '\t'); break;
                case 'u': {
                    if (end - p < 4) return false;
                    uint32_t cp = 0;
                    if (!parse_hex4(p, &cp)) return false;
                    p += 4;
                    if (cp >= 0xD800u && cp <= 0xDBFFu && end - p >= 6 &&
                        p[0] == '\\' && p[1] == 'u') {
                        uint32_t lo = 0;
                        if (parse_hex4(p + 2, &lo) && lo >= 0xDC00u && lo <= 0xDFFFu) {
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                            p += 6;
                        }
                    }
                    if (out) buf_append_utf8(out, cp);
                    break;
                }
                default:
                    return false;
            }
        } else {
            if (out) buf_append_char(out, (char)c);
        }
    }
    return false;
}

static bool json_skip_value(const char **pp, const char *end) {
    json_skip_ws(pp, end);
    const char *p = *pp;
    if (p >= end) return false;

    if (*p == '"') {
        return json_parse_string(pp, end, NULL);
    }
    if (*p == '{') {
        p++;
        json_skip_ws(&p, end);
        if (p < end && *p == '}') {
            *pp = p + 1;
            return true;
        }
        while (p < end) {
            if (!json_parse_string(&p, end, NULL)) return false;
            json_skip_ws(&p, end);
            if (p >= end || *p != ':') return false;
            p++;
            if (!json_skip_value(&p, end)) return false;
            json_skip_ws(&p, end);
            if (p < end && *p == ',') {
                p++;
                json_skip_ws(&p, end);
                continue;
            }
            if (p < end && *p == '}') {
                *pp = p + 1;
                return true;
            }
            return false;
        }
        return false;
    }
    if (*p == '[') {
        p++;
        json_skip_ws(&p, end);
        if (p < end && *p == ']') {
            *pp = p + 1;
            return true;
        }
        while (p < end) {
            if (!json_skip_value(&p, end)) return false;
            json_skip_ws(&p, end);
            if (p < end && *p == ',') {
                p++;
                json_skip_ws(&p, end);
                continue;
            }
            if (p < end && *p == ']') {
                *pp = p + 1;
                return true;
            }
            return false;
        }
        return false;
    }
    if (end - p >= 4 && memcmp(p, "true", 4) == 0) { *pp = p + 4; return true; }
    if (end - p >= 5 && memcmp(p, "false", 5) == 0) { *pp = p + 5; return true; }
    if (end - p >= 4 && memcmp(p, "null", 4) == 0) { *pp = p + 4; return true; }

    /* Number */
    const char *num_start = p;
    if (*p == '-') p++;
    while (p < end && (isdigit((unsigned char)*p) || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-')) {
        p++;
    }
    if (p == num_start) return false;
    *pp = p;
    return true;
}

static bool json_obj_find_field(const char *obj, size_t obj_len, const char *field,
                                const char **out_val, const char **out_end) {
    const char *p = obj;
    const char *end = obj + obj_len;
    json_skip_ws(&p, end);
    if (p >= end || *p != '{') return false;
    p++;
    json_skip_ws(&p, end);
    if (p < end && *p == '}') return false;

    SRBuf key = {0};
    bool found = false;
    while (p < end) {
        if (!json_parse_string(&p, end, &key)) break;
        json_skip_ws(&p, end);
        if (p >= end || *p != ':') break;
        p++;
        json_skip_ws(&p, end);
        const char *val_start = p;
        if (!json_skip_value(&p, end)) break;
        if (key.data && strcmp(key.data, field) == 0) {
            *out_val = val_start;
            *out_end = p;
            found = true;
            break;
        }
        json_skip_ws(&p, end);
        if (p < end && *p == ',') {
            p++;
            json_skip_ws(&p, end);
            continue;
        }
        break;
    }
    buf_free(&key);
    return found;
}

static char *json_obj_get_string(const char *obj, size_t obj_len, const char *field) {
    const char *v = NULL, *ve = NULL;
    if (!json_obj_find_field(obj, obj_len, field, &v, &ve)) return NULL;
    if (*v != '"') return NULL;
    SRBuf b = {0};
    if (!json_parse_string(&v, ve, &b)) {
        buf_free(&b);
        return NULL;
    }
    return b.data ? b.data : sr_strdup_len("", 0);
}

static bool json_obj_get_bool(const char *obj, size_t obj_len, const char *field, bool def) {
    const char *v = NULL, *ve = NULL;
    if (!json_obj_find_field(obj, obj_len, field, &v, &ve)) return def;
    size_t n = (size_t)(ve - v);
    if (n == 4 && memcmp(v, "true", 4) == 0) return true;
    if (n == 5 && memcmp(v, "false", 5) == 0) return false;
    return def;
}

static bool json_obj_get_double(const char *obj, size_t obj_len, const char *field, double *out) {
    const char *v = NULL, *ve = NULL;
    if (!json_obj_find_field(obj, obj_len, field, &v, &ve)) return false;
    size_t n = (size_t)(ve - v);
    if (n == 0 || n >= 64) return false;
    char tmp[64];
    memcpy(tmp, v, n);
    tmp[n] = '\0';
    char *end = NULL;
    errno = 0;
    double val = strtod(tmp, &end);
    if (end == tmp || errno != 0) return false;
    *out = val;
    return true;
}

static bool json_array_next_object(const char **cursor, const char *end,
                                   const char **out_obj, size_t *out_len) {
    const char *p = *cursor;
    json_skip_ws(&p, end);
    if (p >= end) return false;
    if (*p == ']') {
        *cursor = p + 1;
        return false;
    }
    const char *start = p;
    if (!json_skip_value(&p, end)) return false;
    *out_obj = start;
    *out_len = (size_t)(p - start);
    json_skip_ws(&p, end);
    if (p < end && *p == ',') p++;
    *cursor = p;
    return true;
}

/* ===== URL Encoder ===== */

static char *url_encode(const char *s) {
    if (!s) return sr_strdup_len("", 0);
    static const char hex[] = "0123456789ABCDEF";
    SRBuf b = {0};
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            buf_append_char(&b, (char)c);
        } else {
            char enc[3] = { '%', hex[(c >> 4) & 0xFu], hex[c & 0xFu] };
            buf_append_mem(&b, enc, 3);
        }
    }
    return b.data ? b.data : sr_strdup_len("", 0);
}

/* ===== Throttling & Sleep ===== */

static int64_t now_monotonic_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
#endif
}

static void sleep_ms(int64_t ms) {
    if (ms <= 0) return;
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000LL);
    req.tv_nsec = (long)((ms % 1000LL) * 1000000LL);
    nanosleep(&req, NULL);
#endif
}

static int64_t g_last_request_ms = 0;

static void throttle_request(void) {
    int64_t now = now_monotonic_ms();
    if (g_last_request_ms > 0) {
        int64_t elapsed = now - g_last_request_ms;
        if (elapsed < SR_LYRICS_THROTTLE_MS) {
            sleep_ms(SR_LYRICS_THROTTLE_MS - elapsed);
        }
    }
    g_last_request_ms = now_monotonic_ms();
}

static int parse_retry_after_header(const char *hdr_line, size_t len) {
    static const char prefix[] = "retry-after:";
    size_t plen = sizeof(prefix) - 1;
    if (len < plen) return -1;
    for (size_t i = 0; i < plen; i++) {
        if (tolower((unsigned char)hdr_line[i]) != prefix[i]) return -1;
    }
    size_t pos = plen;
    while (pos < len && (hdr_line[pos] == ' ' || hdr_line[pos] == '\t')) pos++;
    int val = 0;
    bool any = false;
    while (pos < len && isdigit((unsigned char)hdr_line[pos])) {
        val = val * 10 + (hdr_line[pos] - '0');
        any = true;
        pos++;
        if (val > 3600) break;
    }
    return any ? val : -1;
}

/* ===== Cross-Platform HTTPS GET ===== */

#ifdef SR_HAVE_LIBCURL

typedef struct CurlWriteState {
    SRBuf body;
    bool overflow;
} CurlWriteState;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    CurlWriteState *st = (CurlWriteState *)userdata;
    size_t total = size * nmemb;
    if (st->body.len + total > SR_LYRICS_MAX_RESPONSE_BYTES) {
        st->overflow = true;
        return 0;
    }
    if (!buf_append_mem(&st->body, ptr, total)) {
        st->overflow = true;
        return 0;
    }
    return total;
}

static size_t curl_header_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    int *retry_after = (int *)userdata;
    size_t total = size * nmemb;
    int ra = parse_retry_after_header(ptr, total);
    if (ra >= 0) *retry_after = ra;
    return total;
}

static bool http_get_once(const char *url, const char *user_agent,
                          long *out_status, int *out_retry_after,
                          char **out_body, size_t *out_len) {
    *out_status = 0;
    *out_retry_after = -1;
    *out_body = NULL;
    *out_len = 0;

    static bool curl_inited = false;
    if (!curl_inited) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        curl_inited = true;
    }

    CURL *curl = curl_easy_init();
    if (!curl) return false;

    CurlWriteState st = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, out_retry_after);

    CURLcode res = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || st.overflow) {
        SR_LOG_DEBUG("LRCLIB curl request failed: %s (status=%ld)", curl_easy_strerror(res), status);
        buf_free(&st.body);
        return false;
    }

    *out_status = status;
    *out_body = st.body.data ? st.body.data : sr_strdup_len("", 0);
    *out_len = st.body.len;
    return true;
}

#elif defined(SR_HAVE_WINHTTP)

static bool http_get_once(const char *url, const char *user_agent,
                          long *out_status, int *out_retry_after,
                          char **out_body, size_t *out_len) {
    *out_status = 0;
    *out_retry_after = -1;
    *out_body = NULL;
    *out_len = 0;

    int wurl_len = MultiByteToWideChar(CP_UTF8, 0, url, -1, NULL, 0);
    int wua_len = MultiByteToWideChar(CP_UTF8, 0, user_agent, -1, NULL, 0);
    if (wurl_len <= 0 || wua_len <= 0) return false;

    wchar_t *wurl = calloc((size_t)wurl_len, sizeof(wchar_t));
    wchar_t *wua = calloc((size_t)wua_len, sizeof(wchar_t));
    if (!wurl || !wua) {
        free(wurl);
        free(wua);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, wurl_len);
    MultiByteToWideChar(CP_UTF8, 0, user_agent, -1, wua, wua_len);

    URL_COMPONENTS uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0};
    wchar_t path[2048] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;

    bool ok = false;
    HINTERNET hSession = NULL, hConnect = NULL, hRequest = NULL;
    SRBuf body = {0};

    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) goto cleanup;

    hSession = WinHttpOpen(wua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) goto cleanup;
    WinHttpSetTimeouts(hSession, 4000, 4000, 8000, 8000);

    hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) goto cleanup;

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    hRequest = WinHttpOpenRequest(hConnect, L"GET", path, NULL,
                                  WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) goto cleanup;

    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto cleanup;
    if (!WinHttpReceiveResponse(hRequest, NULL)) goto cleanup;

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz,
                            WINHTTP_NO_HEADER_INDEX)) {
        *out_status = (long)status;
    }

    DWORD retry_val = 0;
    DWORD retry_sz = sizeof(retry_val);
    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RETRY_AFTER | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &retry_val, &retry_sz,
                            WINHTTP_NO_HEADER_INDEX)) {
        *out_retry_after = (int)retry_val;
    }

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;
        if (body.len + avail > SR_LYRICS_MAX_RESPONSE_BYTES) goto cleanup;
        char *tmp = malloc(avail);
        if (!tmp) goto cleanup;
        DWORD read_n = 0;
        bool rok = WinHttpReadData(hRequest, tmp, avail, &read_n) != FALSE;
        if (rok && read_n > 0) {
            rok = buf_append_mem(&body, tmp, read_n);
        }
        free(tmp);
        if (!rok) goto cleanup;
    }

    *out_body = body.data ? body.data : sr_strdup_len("", 0);
    *out_len = body.len;
    body.data = NULL;
    ok = true;

cleanup:
    buf_free(&body);
    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    if (hSession) WinHttpCloseHandle(hSession);
    free(wurl);
    free(wua);
    return ok;
}

#else

/* POSIX fallback using fork() + execvp("curl", ...) without a shell */
static bool http_get_once(const char *url, const char *user_agent,
                          long *out_status, int *out_retry_after,
                          char **out_body, size_t *out_len) {
    *out_status = 0;
    *out_retry_after = -1;
    *out_body = NULL;
    *out_len = 0;

    int fds[2];
    if (pipe(fds) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }

    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        /* Discard curl stderr so we never pollute logs */
        FILE *devnull = fopen("/dev/null", "w");
        if (devnull) {
            dup2(fileno(devnull), STDERR_FILENO);
            fclose(devnull);
        }
        char *const argv[] = {
            "curl", "-s", "-S", "-L", "-i",
            "--connect-timeout", "4",
            "--max-time", "8",
            "-A", (char *)user_agent,
            "--", (char *)url,
            NULL
        };
        execvp("curl", argv);
        _exit(127);
    }

    close(fds[1]);
    SRBuf raw = {0};
    char chunk[8192];
    bool overflow = false;
    for (;;) {
        ssize_t n = read(fds[0], chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (raw.len + (size_t)n > SR_LYRICS_MAX_RESPONSE_BYTES + 65536u) {
            overflow = true;
            break;
        }
        if (!buf_append_mem(&raw, chunk, (size_t)n)) {
            overflow = true;
            break;
        }
    }
    close(fds[0]);

    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}

    if (overflow || !WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0 || !raw.data) {
        buf_free(&raw);
        return false;
    }

    /* Walk HTTP header blocks (handles redirects) */
    const char *p = raw.data;
    const char *end = raw.data + raw.len;
    long status = 0;
    int retry_after = -1;
    const char *body_start = raw.data;

    while (end - p >= 5 && memcmp(p, "HTTP/", 5) == 0) {
        const char *hdr_end = NULL;
        size_t sep_len = 0;
        const char *s = p;
        while (s < end) {
            if (end - s >= 4 && s[0] == '\r' && s[1] == '\n' && s[2] == '\r' && s[3] == '\n') {
                hdr_end = s;
                sep_len = 4;
                break;
            }
            if (end - s >= 2 && s[0] == '\n' && s[1] == '\n') {
                hdr_end = s;
                sep_len = 2;
                break;
            }
            s++;
        }
        if (!hdr_end) break;

        /* Parse status code from status line */
        const char *sp = memchr(p, ' ', (size_t)(hdr_end - p));
        if (sp) status = strtol(sp + 1, NULL, 10);
        retry_after = -1;

        /* Scan header lines for Retry-After */
        const char *hl = p;
        while (hl < hdr_end) {
            const char *nl = memchr(hl, '\n', (size_t)(hdr_end - hl));
            size_t hlen = nl ? (size_t)(nl - hl) : (size_t)(hdr_end - hl);
            if (hlen > 0 && hl[hlen - 1] == '\r') hlen--;
            int ra = parse_retry_after_header(hl, hlen);
            if (ra >= 0) retry_after = ra;
            hl = nl ? (nl + 1) : hdr_end;
        }

        body_start = hdr_end + sep_len;
        p = body_start;
    }

    size_t blen = (size_t)(end - body_start);
    if (blen > SR_LYRICS_MAX_RESPONSE_BYTES) {
        buf_free(&raw);
        return false;
    }

    char *body = sr_strdup_len(body_start, blen);
    buf_free(&raw);
    if (!body) return false;

    *out_status = status;
    *out_retry_after = retry_after;
    *out_body = body;
    *out_len = blen;
    return true;
}

#endif

static bool lrclib_http_get(const char *url, long *out_status, char **out_body, size_t *out_len) {
    char ua[160];
    snprintf(ua, sizeof(ua), "ShotaRadio v%s (https://github.com/butanediol/ShotaRadio)", sr_version());

    for (int attempt = 0; attempt < 2; attempt++) {
        throttle_request();
        int retry_after = -1;
        bool ok = http_get_once(url, ua, out_status, &retry_after, out_body, out_len);
        if (!ok) return false;

        if ((*out_status == 429 || *out_status == 503) && attempt == 0 &&
            retry_after >= 0 && retry_after <= SR_LYRICS_MAX_RETRY_WAIT_SEC) {
            free(*out_body);
            *out_body = NULL;
            *out_len = 0;
            /* Honor Retry-After with up to 30% random jitter */
            double jitter = 1.0 + 0.30 * ((double)(rand() % 1001) / 1000.0);
            int64_t wait_ms = (int64_t)((double)(retry_after > 0 ? retry_after : 1) * 1000.0 * jitter);
            SR_LOG_DEBUG("LRCLIB rate-limited (%ld); retrying after %lldms",
                         *out_status, (long long)wait_ms);
            sleep_ms(wait_ms);
            continue;
        }
        return true;
    }
    return false;
}

/* ===== Local File Loading ===== */

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || (size_t)sz > SR_LYRICS_MAX_FILE_BYTES) {
        fclose(f);
        return NULL;
    }

    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }

    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';

    /* Strip UTF-8 BOM if present */
    if (got >= 3 && (unsigned char)buf[0] == 0xEF &&
        (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF) {
        memmove(buf, buf + 3, got - 2);
    }
    return buf;
}

static size_t audio_stem_length(const char *audio_filepath) {
    const char *slash = strrchr(audio_filepath, '/');
#ifdef _WIN32
    const char *bslash = strrchr(audio_filepath, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    const char *dot = strrchr(audio_filepath, '.');
    return (dot && (!slash || dot > slash))
        ? (size_t)(dot - audio_filepath)
        : strlen(audio_filepath);
}

static bool buf_append_yaml_quoted(SRBuf *b, const char *s) {
    if (!s) s = "";
    bool has_ctrl = false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20u) {
            has_ctrl = true;
            break;
        }
    }
    if (has_ctrl) {
        if (!buf_append_char(b, '"')) return false;
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':  if (!buf_append_str(b, "\\\"")) return false; break;
                case '\\': if (!buf_append_str(b, "\\\\")) return false; break;
                case '\n': if (!buf_append_str(b, "\\n")) return false; break;
                case '\r': if (!buf_append_str(b, "\\r")) return false; break;
                case '\t': if (!buf_append_str(b, "\\t")) return false; break;
                default:   if (!buf_append_char(b, (char)*p)) return false; break;
            }
        }
        return buf_append_char(b, '"');
    }

    if (!buf_append_char(b, '\'')) return false;
    for (const char *p = s; *p; p++) {
        if (*p == '\'') {
            if (!buf_append_str(b, "''")) return false;
        } else {
            if (!buf_append_char(b, *p)) return false;
        }
    }
    return buf_append_char(b, '\'');
}

static bool buf_append_i64(SRBuf *b, int64_t v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    return buf_append_str(b, tmp);
}

static char *serialize_lyricsfile_yaml(const SRTrackInfo *info, const SRLyrics *lyrics) {
    SRBuf b = {0};
    if (!buf_append_str(&b, "version: '1.0'\nmetadata:\n")) goto fail;

    if (!buf_append_str(&b, "  title: ") ||
        !buf_append_yaml_quoted(&b, info ? info->title : "") ||
        !buf_append_char(&b, '\n')) goto fail;

    if (!buf_append_str(&b, "  artist: ") ||
        !buf_append_yaml_quoted(&b, info ? info->artist : "") ||
        !buf_append_char(&b, '\n')) goto fail;

    if (info && info->album[0]) {
        if (!buf_append_str(&b, "  album: ") ||
            !buf_append_yaml_quoted(&b, info->album) ||
            !buf_append_char(&b, '\n')) goto fail;
    }

    if (info && info->duration_ms > 0) {
        if (!buf_append_str(&b, "  duration_ms: ") ||
            !buf_append_i64(&b, info->duration_ms) ||
            !buf_append_char(&b, '\n')) goto fail;
    }

    if (!buf_append_str(&b, (lyrics && lyrics->instrumental)
                            ? "  instrumental: true\n"
                            : "  instrumental: false\n")) goto fail;

    if (lyrics && lyrics->line_count > 0 && lyrics->lines) {
        if (!buf_append_str(&b, "lines:\n")) goto fail;
        for (int i = 0; i < lyrics->line_count; i++) {
            const SRLyricLine *line = &lyrics->lines[i];
            if (!buf_append_str(&b, "- text: ") ||
                !buf_append_yaml_quoted(&b, line->text ? line->text : "") ||
                !buf_append_char(&b, '\n')) goto fail;
            if (!buf_append_str(&b, "  start_ms: ") ||
                !buf_append_i64(&b, line->start_ms) ||
                !buf_append_char(&b, '\n')) goto fail;
            if (line->end_ms > line->start_ms) {
                if (!buf_append_str(&b, "  end_ms: ") ||
                    !buf_append_i64(&b, line->end_ms) ||
                    !buf_append_char(&b, '\n')) goto fail;
            }
            if (line->word_count > 0 && line->words) {
                if (!buf_append_str(&b, "  words:\n")) goto fail;
                for (int j = 0; j < line->word_count; j++) {
                    const SRLyricWord *w = &line->words[j];
                    if (!buf_append_str(&b, "  - text: ") ||
                        !buf_append_yaml_quoted(&b, w->text ? w->text : "") ||
                        !buf_append_char(&b, '\n')) goto fail;
                    if (!buf_append_str(&b, "    start_ms: ") ||
                        !buf_append_i64(&b, w->start_ms) ||
                        !buf_append_char(&b, '\n')) goto fail;
                    if (w->end_ms > w->start_ms) {
                        if (!buf_append_str(&b, "    end_ms: ") ||
                            !buf_append_i64(&b, w->end_ms) ||
                            !buf_append_char(&b, '\n')) goto fail;
                    }
                }
            }
        }
    }

    return b.data;

fail:
    buf_free(&b);
    return NULL;
}

static bool save_sidecar_yaml(const char *audio_filepath,
                              const SRTrackInfo *info,
                              const char *raw_yaml,
                              const SRLyrics *lyrics) {
    if (!audio_filepath || !*audio_filepath) return false;

    size_t stem_len = audio_stem_length(audio_filepath);
    const char *ext = ".yaml";
    size_t ext_len = 5;
    char *yaml_path = malloc(stem_len + ext_len + 1);
    char *tmp_path = malloc(stem_len + ext_len + 5);
    if (!yaml_path || !tmp_path) {
        free(yaml_path);
        free(tmp_path);
        return false;
    }

    memcpy(yaml_path, audio_filepath, stem_len);
    memcpy(yaml_path + stem_len, ext, ext_len + 1);
    memcpy(tmp_path, yaml_path, stem_len + ext_len);
    memcpy(tmp_path + stem_len + ext_len, ".tmp", 5);

    /* Never overwrite an existing user file */
    FILE *existing = fopen(yaml_path, "rb");
    if (existing) {
        fclose(existing);
        free(yaml_path);
        free(tmp_path);
        return false;
    }

    char *generated = NULL;
    const char *content = (raw_yaml && *raw_yaml) ? raw_yaml : NULL;
    if (!content) {
        generated = serialize_lyricsfile_yaml(info, lyrics);
        content = generated;
    }
    if (!content || !*content) {
        free(generated);
        free(yaml_path);
        free(tmp_path);
        return false;
    }

    size_t clen = strlen(content);
    bool add_nl = (content[clen - 1] != '\n');

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        SR_LOG_DEBUG("Cannot write lyrics cache file %s: %s", tmp_path, strerror(errno));
        free(generated);
        free(yaml_path);
        free(tmp_path);
        return false;
    }

    bool ok = (fwrite(content, 1, clen, f) == clen);
    if (ok && add_nl) {
        ok = (fputc('\n', f) == '\n');
    }
    if (fflush(f) != 0) ok = false;
    if (fclose(f) != 0) ok = false;

    free(generated);

    if (!ok || rename(tmp_path, yaml_path) != 0) {
        SR_LOG_DEBUG("Failed to finalize lyrics file %s: %s", yaml_path, strerror(errno));
        remove(tmp_path);
        free(yaml_path);
        free(tmp_path);
        return false;
    }

    SR_LOG_INFO("Saved lyrics to %s", yaml_path);
    free(yaml_path);
    free(tmp_path);
    return true;
}

typedef enum SRSidecarResult {
    SIDECAR_NONE = 0,
    SIDECAR_LOADED,
    SIDECAR_INSTRUMENTAL,
} SRSidecarResult;

static SRSidecarResult try_load_sidecar(const char *audio_filepath, int64_t duration_ms, SRLyrics *out) {
    if (!audio_filepath || !*audio_filepath) return SIDECAR_NONE;

    size_t stem_len = audio_stem_length(audio_filepath);

    static const char *const exts[5] = {
        ".yaml", ".yml", ".lyricsfile.yaml", ".lyricsfile.yml", ".lrc"
    };
    for (int i = 0; i < 5; i++) {
        size_t elen = strlen(exts[i]);
        char *path = malloc(stem_len + elen + 1);
        if (!path) continue;
        memcpy(path, audio_filepath, stem_len);
        memcpy(path + stem_len, exts[i], elen + 1);

        char *content = read_text_file(path);
        if (content) {
            bool is_yaml = (i < 4);
            bool ok = is_yaml
                ? sr_lyrics_parse_lyricsfile(content, duration_ms, out)
                : sr_lyrics_parse_lrc(content, duration_ms, out);
            free(content);
            if (ok && out->line_count > 0) {
                sr_strlcpy(out->source, "sidecar", sizeof(out->source));
                SR_LOG_DEBUG("Loaded sidecar lyrics from %s", path);
                free(path);
                return SIDECAR_LOADED;
            }
            if (is_yaml && out->instrumental) {
                sr_strlcpy(out->source, "sidecar", sizeof(out->source));
                SR_LOG_DEBUG("Sidecar marks track instrumental: %s", path);
                free(path);
                return SIDECAR_INSTRUMENTAL;
            }
            sr_lyrics_free(out);
        }
        free(path);
    }
    return SIDECAR_NONE;
}

/* ===== LRCLIB Record Parsing & Search Scoring ===== */

static bool parse_lrclib_record(const char *json, size_t len, int64_t duration_ms,
                                bool *out_has_word_sync, char **out_raw_yaml, SRLyrics *out) {
    if (out_raw_yaml) *out_raw_yaml = NULL;

    bool instrumental = json_obj_get_bool(json, len, "instrumental", false);
    bool has_word_sync = json_obj_get_bool(json, len, "hasWordSync", false);
    if (out_has_word_sync) *out_has_word_sync = has_word_sync;

    char *lyricsfile = json_obj_get_string(json, len, "lyricsfile");

    if (instrumental) {
        sr_lyrics_free(out);
        out->instrumental = true;
        sr_strlcpy(out->source, "lrclib", sizeof(out->source));
        if (out_raw_yaml && lyricsfile && *lyricsfile) {
            *out_raw_yaml = lyricsfile;
        } else {
            free(lyricsfile);
        }
        return false;
    }

    char *synced_lrc = json_obj_get_string(json, len, "syncedLyrics");

    bool ok = false;
    if (has_word_sync && lyricsfile && *lyricsfile) {
        ok = sr_lyrics_parse_lyricsfile(lyricsfile, duration_ms, out);
    }
    if (!ok && synced_lrc && *synced_lrc) {
        ok = sr_lyrics_parse_lrc(synced_lrc, duration_ms, out);
    }
    if (!ok && lyricsfile && *lyricsfile) {
        ok = sr_lyrics_parse_lyricsfile(lyricsfile, duration_ms, out);
    }

    free(synced_lrc);

    if (ok && out->line_count > 0) {
        sr_strlcpy(out->source, "lrclib", sizeof(out->source));
        if (out_raw_yaml && lyricsfile && *lyricsfile) {
            *out_raw_yaml = lyricsfile;
        } else {
            free(lyricsfile);
        }
        return true;
    }

    free(lyricsfile);
    sr_lyrics_free(out);
    return false;
}

static bool lrclib_fetch_by_id(int64_t id, int64_t duration_ms, char **out_raw_yaml, SRLyrics *out) {
    if (out_raw_yaml) *out_raw_yaml = NULL;

    char url[128];
    snprintf(url, sizeof(url), "https://lrclib.net/api/get/%lld", (long long)id);

    long status = 0;
    char *body = NULL;
    size_t blen = 0;
    if (!lrclib_http_get(url, &status, &body, &blen)) return false;

    bool ok = false;
    if (status == 200 && body && blen > 0) {
        ok = parse_lrclib_record(body, blen, duration_ms, NULL, out_raw_yaml, out);
    }
    free(body);
    return ok;
}

static int score_search_candidate(const char *obj, size_t len,
                                  const SRTrackInfo *info, bool has_artist,
                                  bool *out_has_word_sync, int64_t *out_id) {
    *out_has_word_sync = false;
    *out_id = -1;

    double id_d = 0.0;
    if (!json_obj_get_double(obj, len, "id", &id_d) || id_d <= 0.0) return -1000;
    *out_id = (int64_t)llround(id_d);

    bool instrumental = json_obj_get_bool(obj, len, "instrumental", false);
    bool has_word = json_obj_get_bool(obj, len, "hasWordSync", false);
    bool has_sync = json_obj_get_bool(obj, len, "hasSyncedLyrics", false);
    *out_has_word_sync = has_word;

    if (!has_word && !has_sync) return -1000;

    char *tname = json_obj_get_string(obj, len, "trackName");
    char *aname = json_obj_get_string(obj, len, "artistName");
    char *album = json_obj_get_string(obj, len, "albumName");
    double dur_sec = 0.0;
    bool has_dur = json_obj_get_double(obj, len, "duration", &dur_sec);

    bool exact_title = (tname && info->title[0] && sr_strcasecmp_ascii(tname, info->title) == 0);
    bool exact_artist = (has_artist && aname && sr_strcasecmp_ascii(aname, info->artist) == 0);
    double dur_diff = (has_dur && info->duration_ms >= 1000)
        ? fabs(dur_sec - (double)info->duration_ms / 1000.0)
        : -1.0;

    if (instrumental && !(exact_title && exact_artist && dur_diff >= 0.0 && dur_diff <= 2.0)) {
        free(tname);
        free(aname);
        free(album);
        return -1000;
    }

    int score = 0;
    if (has_word) score += 60;
    else if (has_sync) score += 20;

    if (dur_diff >= 0.0) {
        if (dur_diff <= 2.0) score += 45;
        else if (dur_diff <= 5.0) score += 25;
        else if (dur_diff <= 10.0) score += 10;
        else if (dur_diff > 20.0) score -= 40;
    }

    if (exact_title) score += 35;
    else if (tname && info->title[0] &&
             (sr_strcasestr_ascii(tname, info->title) || sr_strcasestr_ascii(info->title, tname))) {
        score += 15;
    }

    if (has_artist && aname) {
        if (exact_artist) score += 30;
        else if (sr_strcasestr_ascii(aname, info->artist) || sr_strcasestr_ascii(info->artist, aname)) {
            score += 12;
        }
    }

    if (info->album[0] && album && sr_strcasecmp_ascii(album, info->album) == 0) {
        score += 10;
    }

    free(tname);
    free(aname);
    free(album);
    return score;
}

static bool lrclib_search_v2(const SRTrackInfo *info, bool has_artist,
                             bool require_word_sync_match, char **out_raw_yaml, SRLyrics *out) {
    if (out_raw_yaml) *out_raw_yaml = NULL;

    char *enc_title = url_encode(info->title);
    char *enc_artist = has_artist ? url_encode(info->artist) : NULL;

    SRBuf url = {0};
    buf_append_str(&url, "https://lrclib.net/api/v2/search?");
    if (has_artist) {
        buf_append_str(&url, "track_name=");
        buf_append_str(&url, enc_title);
        buf_append_str(&url, "&artist_name=");
        buf_append_str(&url, enc_artist);
    } else {
        buf_append_str(&url, "q=");
        buf_append_str(&url, enc_title);
    }

    free(enc_title);
    free(enc_artist);
    if (!url.data) return false;

    long status = 0;
    char *body = NULL;
    size_t blen = 0;
    bool ok_http = lrclib_http_get(url.data, &status, &body, &blen);
    buf_free(&url);
    if (!ok_http || status != 200 || !body || blen == 0) {
        free(body);
        return false;
    }

    const char *p = body;
    const char *end = body + blen;
    json_skip_ws(&p, end);
    if (p >= end || *p != '[') {
        free(body);
        return false;
    }
    p++;

    int64_t best_id = -1;
    int best_score = -1000;

    while (p < end) {
        const char *obj = NULL;
        size_t obj_len = 0;
        if (!json_array_next_object(&p, end, &obj, &obj_len)) break;
        if (!obj || obj[0] != '{') continue;

        bool has_word = false;
        int64_t id = -1;

        if (require_word_sync_match) {
            bool instrumental = json_obj_get_bool(obj, obj_len, "instrumental", false);
            has_word = json_obj_get_bool(obj, obj_len, "hasWordSync", false);
            if (instrumental || !has_word) continue;

            char *tname = json_obj_get_string(obj, obj_len, "trackName");
            char *aname = json_obj_get_string(obj, obj_len, "artistName");
            double dur_sec = 0.0;
            bool has_dur = json_obj_get_double(obj, obj_len, "duration", &dur_sec);
            double dur_diff = (has_dur && info->duration_ms >= 1000)
                ? fabs(dur_sec - (double)info->duration_ms / 1000.0)
                : 0.0;
            bool match = tname && aname &&
                sr_strcasecmp_ascii(tname, info->title) == 0 &&
                sr_strcasecmp_ascii(aname, info->artist) == 0 &&
                (!has_dur || info->duration_ms < 1000 || dur_diff <= 3.0);
            free(tname);
            free(aname);
            if (!match) continue;

            double id_d = 0.0;
            if (json_obj_get_double(obj, obj_len, "id", &id_d) && id_d > 0.0) {
                best_id = (int64_t)llround(id_d);
                best_score = 100;
                break;
            }
            continue;
        }

        int score = score_search_candidate(obj, obj_len, info, has_artist, &has_word, &id);
        if (score > best_score) {
            best_score = score;
            best_id = id;
        }
    }

    free(body);

    if (best_id > 0 && best_score >= 40) {
        return lrclib_fetch_by_id(best_id, info->duration_ms, out_raw_yaml, out);
    }
    return false;
}

bool sr_lyrics_load_for_track(const char *audio_filepath,
                              const SRTrackInfo *info,
                              bool allow_network,
                              SRLyrics *out) {
    if (!out) return false;
    sr_lyrics_free(out);
    if (!info) return false;

    /* 1. Local sidecar files next to audio track (.yaml, .yml, .lyricsfile.yaml, .lyricsfile.yml, .lrc) */
    SRSidecarResult sidecar = try_load_sidecar(audio_filepath, info->duration_ms, out);
    if (sidecar == SIDECAR_LOADED) {
        return true;
    }
    if (sidecar == SIDECAR_INSTRUMENTAL) {
        return false;
    }

    if (!allow_network || !info->title[0]) {
        return false;
    }

    bool has_artist = (info->artist[0] != '\0' &&
                       sr_strcasecmp_ascii(info->artist, "Unknown Artist") != 0);

    /* 2A. Exact signature lookup via GET /api/get */
    if (has_artist) {
        char *enc_title = url_encode(info->title);
        char *enc_artist = url_encode(info->artist);
        char *enc_album = info->album[0] ? url_encode(info->album) : NULL;

        SRBuf url = {0};
        buf_append_str(&url, "https://lrclib.net/api/get?track_name=");
        buf_append_str(&url, enc_title);
        buf_append_str(&url, "&artist_name=");
        buf_append_str(&url, enc_artist);
        if (enc_album && *enc_album) {
            buf_append_str(&url, "&album_name=");
            buf_append_str(&url, enc_album);
        }
        if (info->duration_ms >= 1000 && info->duration_ms <= 3600000) {
            char dur_buf[32];
            snprintf(dur_buf, sizeof(dur_buf), "&duration=%lld",
                     (long long)((info->duration_ms + 500) / 1000));
            buf_append_str(&url, dur_buf);
        }

        free(enc_title);
        free(enc_artist);
        free(enc_album);

        if (url.data) {
            long status = 0;
            char *body = NULL;
            size_t blen = 0;
            bool ok_http = lrclib_http_get(url.data, &status, &body, &blen);
            buf_free(&url);

            if (ok_http && status == 200 && body && blen > 0) {
                bool has_word_sync = false;
                char *raw_yaml = NULL;
                SRLyrics fallback = {0};
                bool parsed = parse_lrclib_record(body, blen, info->duration_ms,
                                                  &has_word_sync, &raw_yaml, &fallback);
                free(body);

                if (fallback.instrumental) {
                    out->instrumental = true;
                    sr_strlcpy(out->source, "lrclib", sizeof(out->source));
                    save_sidecar_yaml(audio_filepath, info, raw_yaml, out);
                    free(raw_yaml);
                    return false;
                }

                if (parsed && fallback.sync_mode == SR_LYRICS_WORD_SYNC) {
                    save_sidecar_yaml(audio_filepath, info, raw_yaml, &fallback);
                    free(raw_yaml);
                    *out = fallback;
                    return true;
                }

                if (parsed) {
                    /* Attempt lightweight v2 search upgrade to a word-synced match */
                    char *upgraded_yaml = NULL;
                    SRLyrics upgraded = {0};
                    if (lrclib_search_v2(info, true, true, &upgraded_yaml, &upgraded) &&
                        upgraded.sync_mode == SR_LYRICS_WORD_SYNC) {
                        save_sidecar_yaml(audio_filepath, info, upgraded_yaml, &upgraded);
                        free(upgraded_yaml);
                        free(raw_yaml);
                        sr_lyrics_free(&fallback);
                        *out = upgraded;
                        return true;
                    }
                    free(upgraded_yaml);
                    sr_lyrics_free(&upgraded);
                    save_sidecar_yaml(audio_filepath, info, raw_yaml, &fallback);
                    free(raw_yaml);
                    *out = fallback;
                    return true;
                }
                free(raw_yaml);
                sr_lyrics_free(&fallback);
            } else {
                free(body);
            }
        }
    }

    /* 2B. Fallback candidate search via GET /api/v2/search */
    char *search_yaml = NULL;
    bool found = lrclib_search_v2(info, has_artist, false, &search_yaml, out);
    if (found || out->instrumental) {
        save_sidecar_yaml(audio_filepath, info, search_yaml, out);
    }
    free(search_yaml);
    return found;
}
