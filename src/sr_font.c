#include "sr_font.h"
#include "sr_utils.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef FT_CONFIG_OPTION_USE_PNG
#error "ShotaRadio needs FreeType built with PNG support for bitmap emoji"
#endif

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <dwrite.h>
#elif defined(__APPLE__)
#include <CoreText/CoreText.h>
#include <limits.h>
#else
#include <fontconfig/fontconfig.h>
#endif

typedef struct SRFontFace {
    FT_Face ft;
    float px, scale;
#ifdef _WIN32
    void *mapping;
#endif
    struct SRFontFace *next;
} SRFontFace;

typedef struct {
    int cp;
    SRFontFace *face;
    FT_UInt index;
    float px, advance;
} SRGlyph;

#define GLYPH_CACHE_SIZE 1024
struct SRFonts {
    FT_Library library;
    SRFontFace *primary, *fallback, *system, *faces;
    SRGlyph cache[GLYPH_CACHE_SIZE];
#ifdef _WIN32
    IDWriteFontCollection *collection;
#elif defined(__APPLE__)
    CTFontRef ui;
#else
    FcFontSet *matches;
#endif
};

#ifdef _WIN32
/* FreeType's narrow fopen cannot reliably open Unicode Windows paths. */
static SRFontFace *open_face(SRFonts *fonts, const WCHAR *path, long index) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    HANDLE mapping = NULL;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= LONG_MAX)
        mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(file);
    if (!mapping) return NULL;
    void *data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    if (!data) return NULL;
    FT_Face ft;
    if (FT_New_Memory_Face(fonts->library, data, (long)size.QuadPart, index, &ft)) {
        UnmapViewOfFile(data);
        return NULL;
    }
#else
static SRFontFace *open_face(SRFonts *fonts, const char *path, long index) {
    FT_Face ft;
    if (FT_New_Face(fonts->library, path, index, &ft)) return NULL;
#endif
    SRFontFace *face = NULL;
    if (!FT_Select_Charmap(ft, FT_ENCODING_UNICODE) &&
        (FT_IS_SCALABLE(ft) || FT_HAS_FIXED_SIZES(ft))) face = calloc(1, sizeof(*face));
    if (!face) {
        FT_Done_Face(ft);
#ifdef _WIN32
        UnmapViewOfFile(data);
#endif
        return NULL;
    }
#ifdef _WIN32
    face->mapping = data;
#endif
    face->ft = ft;
    face->next = fonts->faces;
    fonts->faces = face;
    return face;
}

static SRFontFace *manual_face(SRFonts *fonts, const char *path) {
#ifdef _WIN32
    WCHAR wide[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, MAX_PATH) &&
        !MultiByteToWideChar(CP_ACP, 0, path, -1, wide, MAX_PATH)) return NULL;
    return open_face(fonts, wide, 0);
#else
    return open_face(fonts, path, 0);
#endif
}

#ifdef _WIN32
static SRFontFace *load_dwrite_face(SRFonts *fonts, IDWriteFontFace *face) {
    IDWriteFontFile *file = NULL;
    UINT32 count = 1;
    if (FAILED(IDWriteFontFace_GetFiles(face, &count, &file)) || !file) return NULL;
    IDWriteFontFileLoader *loader = NULL;
    IDWriteLocalFontFileLoader *local = NULL;
    const void *key;
    UINT32 size;
    WCHAR path[MAX_PATH];
    SRFontFace *result = NULL;
    if (SUCCEEDED(IDWriteFontFile_GetReferenceKey(file, &key, &size)) &&
        SUCCEEDED(IDWriteFontFile_GetLoader(file, &loader)) &&
        SUCCEEDED(IDWriteFontFileLoader_QueryInterface(loader, &IID_IDWriteLocalFontFileLoader, (void **)&local)) &&
        SUCCEEDED(IDWriteLocalFontFileLoader_GetFilePathFromKey(local, key, size, path, MAX_PATH)))
        result = open_face(fonts, path, IDWriteFontFace_GetIndex(face));
    if (local) IDWriteLocalFontFileLoader_Release(local);
    if (loader) IDWriteFontFileLoader_Release(loader);
    IDWriteFontFile_Release(file);
    return result;
}

static SRFontFace *family_face(SRFonts *fonts, UINT32 index, int cp) {
    IDWriteFontFamily *family;
    if (FAILED(IDWriteFontCollection_GetFontFamily(fonts->collection, index, &family))) return NULL;
    IDWriteFont *font = NULL;
    SRFontFace *result = NULL;
    if (SUCCEEDED(IDWriteFontFamily_GetFirstMatchingFont(family, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font))) {
        BOOL present = FALSE;
        IDWriteFontFace *face;
        if ((!cp || (SUCCEEDED(IDWriteFont_HasCharacter(font, cp, &present)) && present)) &&
            SUCCEEDED(IDWriteFont_CreateFontFace(font, &face))) {
            result = load_dwrite_face(fonts, face);
            IDWriteFontFace_Release(face);
        }
        IDWriteFont_Release(font);
    }
    IDWriteFontFamily_Release(family);
    return result;
}

static SRFontFace *named_face(SRFonts *fonts, const WCHAR *name, int cp) {
    UINT32 index;
    BOOL found;
    if (SUCCEEDED(IDWriteFontCollection_FindFamilyName(fonts->collection, name, &index, &found)) && found)
        return family_face(fonts, index, cp);
    return NULL;
}

static SRFontFace *system_default(SRFonts *fonts) {
    IDWriteFactory *factory;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, &IID_IDWriteFactory, (IUnknown **)&factory))) return NULL;
    HRESULT hr = IDWriteFactory_GetSystemFontCollection(factory, &fonts->collection, FALSE);
    IDWriteFactory_Release(factory);
    if (FAILED(hr)) return NULL;
    NONCLIENTMETRICSW metrics = {0};
    metrics.cbSize = sizeof(metrics);
    SRFontFace *ui = NULL;
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
        ui = named_face(fonts, metrics.lfMessageFont.lfFaceName, 0);
    return ui ? ui : named_face(fonts, L"Segoe UI", 0);
}

static SRFontFace *system_match(SRFonts *fonts, int cp) {
    if (!fonts->collection) return NULL;
    SRFontFace *face = named_face(fonts, L"Segoe UI Emoji", cp);
    if (face) return face;
    UINT32 count = IDWriteFontCollection_GetFontFamilyCount(fonts->collection);
    for (UINT32 i = 0; i < count; ++i) {
        face = family_face(fonts, i, cp);
        if (face) return face;
    }
    return NULL;
}
#elif defined(__APPLE__)
static SRFontFace *load_ct_face(SRFonts *fonts, CTFontRef font, int cp) {
    CFURLRef url = CTFontCopyAttribute(font, kCTFontURLAttribute);
    if (!url) return NULL;
    UInt8 path[PATH_MAX];
    bool ok = CFURLGetFileSystemRepresentation(url, true, path, sizeof(path));
    CFRelease(url);
    if (!ok) return NULL;
    /* CoreText exposes a PostScript name, not a collection index. */
    CFStringRef name = CTFontCopyPostScriptName(font);
    char ps[256];
    bool named = name && CFStringGetCString(name, ps, sizeof(ps), kCFStringEncodingUTF8);
    if (name) CFRelease(name);
    long selected = -1;
    for (long i = 0, count = 1; i < count; ++i) {
        FT_Face ft;
        if (FT_New_Face(fonts->library, (const char *)path, i, &ft)) break;
        count = ft->num_faces;
        const char *candidate = FT_Get_Postscript_Name(ft);
        bool exact = named && candidate && strcmp(candidate, ps) == 0;
        if ((!cp || FT_Get_Char_Index(ft, cp)) && (selected < 0 || exact)) selected = i;
        FT_Done_Face(ft);
        if (exact && selected == i) break;
    }
    return selected < 0 ? NULL : open_face(fonts, (const char *)path, selected);
}

static SRFontFace *system_default(SRFonts *fonts) {
    fonts->ui = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 0, NULL);
    return fonts->ui ? load_ct_face(fonts, fonts->ui, 0) : NULL;
}

/* A cascade match can point to an unavailable asset. Ask CoreText for
 * installed alternatives and let FreeType verify the actual file coverage. */
static SRFontFace *match_installed_face(SRFonts *fonts, int cp) {
    CFCharacterSetRef chars = CFCharacterSetCreateWithCharactersInRange(NULL, CFRangeMake(cp, 1));
    if (!chars) return NULL;
    const void *keys[] = {kCTFontCharacterSetAttribute};
    const void *values[] = {chars};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, values, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(chars);
    CTFontDescriptorRef query = CTFontDescriptorCreateWithAttributes(attrs);
    CFRelease(attrs);
    CFSetRef required = CFSetCreate(NULL, keys, 1, &kCFTypeSetCallBacks);
    CFArrayRef matches = CTFontDescriptorCreateMatchingFontDescriptors(query, required);
    CFRelease(required);
    CFRelease(query);
    if (!matches) return NULL;
    SRFontFace *face = NULL;
    for (CFIndex i = 0, n = CFArrayGetCount(matches); i < n && !face; ++i) {
        CTFontDescriptorRef desc = CFArrayGetValueAtIndex(matches, i);
        CTFontRef font = CTFontCreateWithFontDescriptor(desc, 0, NULL);
        if (!font) continue;
        face = load_ct_face(fonts, font, cp);
        CFRelease(font);
    }
    CFRelease(matches);
    return face;
}

static SRFontFace *system_match(SRFonts *fonts, int cp) {
    if ((unsigned)cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return NULL;
    if (!fonts->ui) return match_installed_face(fonts, cp);
    UniChar chars[2];
    if (cp <= 0xFFFF) chars[0] = (UniChar)cp;
    else CFStringGetSurrogatePairForLongCharacter(cp, chars);
    CFStringRef text = CFStringCreateWithCharacters(NULL, chars, cp <= 0xFFFF ? 1 : 2);
    if (!text) return NULL;
    CTFontRef font = CTFontCreateForString(fonts->ui, text, CFRangeMake(0, CFStringGetLength(text)));
    CFRelease(text);
    SRFontFace *face = NULL;
    if (font) {
        face = load_ct_face(fonts, font, cp);
        CFRelease(font);
    }
    return face ? face : match_installed_face(fonts, cp);
}
#else
static SRFontFace *system_match(SRFonts *fonts, int cp) {
    if (!fonts->matches) return NULL;
    for (int i = 0; i < fonts->matches->nfont; ++i) {
        FcPattern *pattern = fonts->matches->fonts[i];
        FcCharSet *chars;
        FcChar8 *file;
        int index = 0;
        if (cp && (FcPatternGetCharSet(pattern, FC_CHARSET, 0, &chars) != FcResultMatch ||
                   !FcCharSetHasChar(chars, cp))) continue;
        if (FcPatternGetString(pattern, FC_FILE, 0, &file) != FcResultMatch) continue;
        FcPatternGetInteger(pattern, FC_INDEX, 0, &index);
        SRFontFace *face = open_face(fonts, (const char *)file, index);
        if (face && (!cp || FT_Get_Char_Index(face->ft, cp))) return face;
    }
    return NULL;
}

static SRFontFace *system_default(SRFonts *fonts) {
    FcPattern *pattern = FcNameParse((const FcChar8 *)"sans-serif");
    if (!pattern) return NULL;
    FcConfigSubstitute(NULL, pattern, FcMatchPattern);
    FcDefaultSubstitute(pattern);
    FcResult result;
    fonts->matches = FcFontSort(NULL, pattern, FcTrue, NULL, &result);
    FcPatternDestroy(pattern);
    return system_match(fonts, 0);
}
#endif

void sr_fonts_destroy(SRFonts *fonts) {
    if (!fonts) return;
    while (fonts->faces) {
        SRFontFace *face = fonts->faces;
        fonts->faces = face->next;
        FT_Done_Face(face->ft);
#ifdef _WIN32
        UnmapViewOfFile(face->mapping);
#endif
        free(face);
    }
#ifdef _WIN32
    if (fonts->collection) IDWriteFontCollection_Release(fonts->collection);
#elif defined(__APPLE__)
    if (fonts->ui) CFRelease(fonts->ui);
#else
    if (fonts->matches) FcFontSetDestroy(fonts->matches);
#endif
    FT_Done_FreeType(fonts->library);
    free(fonts);
}

SRFonts *sr_fonts_create(const char *primary, const char *fallback) {
    SRFonts *fonts = calloc(1, sizeof(*fonts));
    if (!fonts || FT_Init_FreeType(&fonts->library)) {
        free(fonts);
        sr_set_error("Cannot initialize FreeType");
        return NULL;
    }
    fonts->system = system_default(fonts);
    bool manual = primary && *primary;
    fonts->primary = manual ? manual_face(fonts, primary) : fonts->system;
    if (!fonts->primary) {
        if (manual) sr_set_error("Cannot load font file: %s", primary);
        else sr_set_error("Cannot load system font. Install a system font or specify font_path");
        sr_fonts_destroy(fonts);
        return NULL;
    }
    if (fallback && *fallback) {
        fonts->fallback = manual_face(fonts, fallback);
        if (!fonts->fallback) SR_LOG_WARN("Failed to load fallback font: %s", fallback);
    }
    return fonts;
}

static SRGlyph *resolve(SRFonts *fonts, int cp) {
    SRGlyph *glyph = &fonts->cache[(unsigned)cp % GLYPH_CACHE_SIZE];
    if (glyph->face && glyph->cp == cp) return glyph;
    SRFontFace *preferred[] = {fonts->primary, fonts->fallback, fonts->system};
    SRFontFace *face = NULL;
    FT_UInt index = 0;
    for (unsigned i = 0; i < 3 && !index; ++i) {
        face = preferred[i];
        if (face) index = FT_Get_Char_Index(face->ft, cp);
    }
    if (!index) {
        for (face = fonts->faces; face; face = face->next) {
            index = FT_Get_Char_Index(face->ft, cp);
            if (index) break;
        }
        if (!face) {
            face = system_match(fonts, cp);
            if (face) index = FT_Get_Char_Index(face->ft, cp);
        }
    }
    *glyph = (SRGlyph){cp, index ? face : fonts->primary, index, 0, 0};
    return glyph;
}

bool sr_fonts_has(SRFonts *fonts, int cp) {
    return resolve(fonts, cp)->index != 0;
}

static bool set_size(SRFontFace *face, float px) {
    if (px <= 0) return false;
    if (face->px == px) return true;
    FT_Face ft = face->ft;
    if (FT_HAS_FIXED_SIZES(ft) && (!FT_IS_SCALABLE(ft) || FT_HAS_COLOR(ft))) {
        int best = 0;
        for (int i = 1; i < ft->num_fixed_sizes; ++i) {
            if (fabsf(ft->available_sizes[i].y_ppem - px * 64) <
                fabsf(ft->available_sizes[best].y_ppem - px * 64)) best = i;
        }
        if (FT_Select_Size(ft, best) || !ft->size->metrics.y_ppem) return false;
        face->scale = px / ft->size->metrics.y_ppem;
    } else {
        if (FT_Set_Char_Size(ft, 0, (FT_F26Dot6)lroundf(px * 64), 72, 72)) return false;
        face->scale = 1;
    }
    face->px = px;
    return true;
}

int sr_font_line_height(SRFonts *fonts, float px, int *ascent) {
    SRFontFace *face = fonts->primary;
    *ascent = 0;
    if (!set_size(face, px)) return 0;
    FT_Size_Metrics m = face->ft->size->metrics;
    *ascent = (int)ceilf(m.ascender * face->scale / 64);
    return *ascent - (int)floorf(m.descender * face->scale / 64);
}

static uint8_t coverage(const FT_Bitmap *bmp, int x, int y) {
    const uint8_t *row = bmp->buffer + y * bmp->pitch;
    if (bmp->pixel_mode == FT_PIXEL_MODE_GRAY) return row[x];
    if (bmp->pixel_mode == FT_PIXEL_MODE_MONO) return row[x / 8] & (128 >> (x % 8)) ? 255 : 0;
    if (bmp->pixel_mode == FT_PIXEL_MODE_BGRA) {
        /* Premultiplied luma preserves facial features. Keep dark colors visible. */
        const uint8_t *p = row + x * 4;
        return (uint8_t)((14 * p[0] + 137 * p[1] + 41 * p[2] + 64 * p[3]) >> 8);
    }
    return 0;
}

static void paint(SRFontFace *face, uint8_t *mask, int width, int height,
                  int x, int y, int *ink) {
    const FT_Bitmap *bmp = &face->ft->glyph->bitmap;
    float scale = face->scale;
    int w = (int)lroundf(bmp->width * scale);
    int h = (int)lroundf(bmp->rows * scale);
    /* Keep a common baseline wherever possible. A tall fallback strike can
       exceed a short primary line even with the renderer's vertical padding. */
    if (h > height) {
        scale = (float)height / bmp->rows;
        int fitted = (int)lroundf(bmp->width * scale);
        x += (w - fitted) / 2;
        w = fitted;
        h = height;
    }
    if (y < 0) y = 0;
    if (y + h > height) y = height - h;
    for (int j = 0; j < h; ++j) {
        uint8_t *row = mask + (size_t)(y + j) * width;
        int sy = scale == 1 ? j : (int)((size_t)j * bmp->rows / h);
        int bottom = scale < 1 ? (int)((size_t)(j + 1) * bmp->rows / h) : sy + 1;
        for (int i = 0; i < w; ++i) {
            if (x + i < 0 || x + i >= width) continue;
            uint8_t a;
            if (scale == 1) {
                a = coverage(bmp, i, j);
            } else {
                /* Box filter large emoji strikes so small features survive downsampling. */
                int sx = (int)((size_t)i * bmp->width / w);
                int right = scale < 1 ? (int)((size_t)(i + 1) * bmp->width / w) : sx + 1;
                unsigned sum = 0;
                for (int by = sy; by < bottom; ++by)
                    for (int bx = sx; bx < right; ++bx) sum += coverage(bmp, bx, by);
                a = (uint8_t)(sum / ((bottom - sy) * (right - sx)));
            }
            uint8_t *dst = &row[x + i];
            if (a > *dst) *dst = a;
            if (a && ink && x + i + 1 > *ink) *ink = x + i + 1;
        }
    }
}

#define LOAD_FLAGS (FT_LOAD_COLOR | FT_LOAD_NO_HINTING)

void sr_font_step(SRFonts *fonts, float px, int cp, SRTextPen *pen,
                  uint8_t *mask, int width, int height, int baseline, int *ink) {
    if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xE0100 && cp <= 0xE01EF) || (cp >= 0xE0020 && cp <= 0xE007F) || cp == 0xFEFF) return;
    SRGlyph *glyph = resolve(fonts, cp);
    SRFontFace *face = glyph->face;
    if (!set_size(face, px)) return;
    FT_Face ft = face->ft;
    if (pen->previous == face && FT_HAS_KERNING(ft)) {
        FT_Vector kerning;
        if (!FT_Get_Kerning(ft, pen->glyph, glyph->index, FT_KERNING_UNFITTED, &kerning))
            pen->x += kerning.x * face->scale / 64;
    }
    if (mask || glyph->px != px) {
        int flags = LOAD_FLAGS | (mask ? FT_LOAD_RENDER : FT_LOAD_BITMAP_METRICS_ONLY);
        if (FT_Load_Glyph(ft, glyph->index, flags)) return;
        glyph->advance = ft->glyph->advance.x * face->scale / 64;
        glyph->px = px;
        if (mask) {
            int x = (int)lroundf(pen->x + ft->glyph->bitmap_left * face->scale);
            int y = baseline - (int)lroundf(ft->glyph->bitmap_top * face->scale);
            paint(face, mask, width, height, x, y, ink);
        }
    }
    pen->x += glyph->advance;
    pen->previous = face;
    pen->glyph = glyph->index;
}

uint8_t *sr_font_atlas_glyph(SRFonts *fonts, float px, int cp, int *advance,
                             int *width, int *height, int *left, int *top) {
    SRGlyph *glyph = resolve(fonts, cp);
    SRFontFace *face = glyph->face;
    *advance = 0;
    if (!set_size(face, px) || FT_Load_Glyph(face->ft, glyph->index, LOAD_FLAGS | FT_LOAD_RENDER)) return NULL;
    FT_GlyphSlot slot = face->ft->glyph;
    *advance = (int)ceilf(slot->advance.x * face->scale / 64);
    *width = (int)lroundf(slot->bitmap.width * face->scale);
    *height = (int)lroundf(slot->bitmap.rows * face->scale);
    *left = (int)lroundf(slot->bitmap_left * face->scale);
    *top = -(int)lroundf(slot->bitmap_top * face->scale);
    if (!*width || !*height) return NULL;
    uint8_t *mask = calloc((size_t)*width, *height);
    if (mask) paint(face, mask, *width, *height, 0, 0, NULL);
    return mask;
}
