// Fonts come from fontconfig, so any family the user has works and other scripts fall back.
#include <SDL3_ttf/SDL_ttf.h>
#include <fontconfig/fontconfig.h>
#include "scene.h"

#define NEXT "vampire.fallback" // font property: the fallback opened after this one

static TTF_Font *open_match(const char *family, FcChar32 sample, float size, char *seen[], int *count) {
    FcPattern *want = FcPatternCreate(), *got = NULL;
    FcCharSet *chars = FcCharSetCreate();
    TTF_Font *font = NULL;
    FcResult result;
    if (want && chars) {
        FcPatternAddString(want, FC_FAMILY, (const FcChar8 *)family);
        FcPatternAddBool(want, FC_SCALABLE, FcTrue);
        FcPatternAddBool(want, FC_COLOR, FcFalse);
        if (sample) {
            FcCharSetAddChar(chars, sample);
            FcPatternAddCharSet(want, FC_CHARSET, chars);
        }
        FcConfigSubstitute(NULL, want, FcMatchPattern);
        FcDefaultSubstitute(want);
        got = FcFontMatch(NULL, want, &result);
    }
    FcChar8 *path = NULL;
    int face = 0;
    if (got && FcPatternGetString(got, FC_FILE, 0, &path) == FcResultMatch) {
        FcPatternGetInteger(got, FC_INDEX, 0, &face);
        bool known = false;
        for (int i = 0; i < *count; i++) known |= !SDL_strcmp(seen[i], (char *)path);
        if (!known) {
            SDL_PropertiesID p = SDL_CreateProperties();
            SDL_SetStringProperty(p, TTF_PROP_FONT_CREATE_FILENAME_STRING, (char *)path);
            SDL_SetFloatProperty(p, TTF_PROP_FONT_CREATE_SIZE_FLOAT, size);
            SDL_SetNumberProperty(p, TTF_PROP_FONT_CREATE_FACE_NUMBER, face & 0xffff);
            font = TTF_OpenFontWithProperties(p);
            SDL_DestroyProperties(p);
            seen[(*count)++] = SDL_strdup((char *)path);
        }
    }
    if (got) FcPatternDestroy(got);
    if (want) FcPatternDestroy(want);
    if (chars) FcCharSetDestroy(chars);
    return font;
}

// Fallbacks are only worth opening for text that varies, such as window titles.
// family ends in NUL.
TTF_Font *font_open(const char *family, size_t len, float size, bool fallbacks) {
    if (!len || family[len - 1]) return NULL;
    // Power symbol, maths, then one character from each widely used script.
    static const FcChar32 samples[] = {0x23FB, 0x221A, 0x0416, 0x03A9, 0x05D0, 0x0627, 0x0905,
        0x0995, 0x0BA4, 0x0C24, 0x0E01, 0x10D0, 0x0531, 0x4E2D, 0x3042, 0xAC00};
    char *seen[SDL_arraysize(samples) + 1];
    int count = 0;
    TTF_Font *font = open_match(family, 0, size, seen, &count), *last = font;
    if (!font) SDL_SetError("no usable font. Install one, for example noto-fonts");
    for (size_t i = 0; font && fallbacks && i < SDL_arraysize(samples); i++) {
        if (TTF_FontHasGlyph(font, samples[i])) continue;
        TTF_Font *extra = open_match(family, samples[i], size, seen, &count);
        if (!extra) continue;
        TTF_AddFallbackFont(font, extra);
        SDL_SetPointerProperty(TTF_GetFontProperties(last), NEXT, extra);
        last = extra;
    }
    while (count) SDL_free(seen[--count]);
    return font;
}

// The font and the fallbacks opened with it.
void font_close(TTF_Font *font) {
    while (font) {
        TTF_Font *next = SDL_GetPointerProperty(TTF_GetFontProperties(font), NEXT, NULL);
        scene_font_closing(font);
        TTF_CloseFont(font);
        font = next;
    }
}

// PNG or BMP. path ends in NUL.
SDL_Surface *picture_open(const char *path, size_t len) {
    return len && !path[len - 1] ? SDL_LoadSurface(path) : NULL;
}

// The same picture with neither side longer than `side`.
SDL_Surface *picture_preview(const char *path, size_t len, int side) {
    SDL_Surface *full = picture_open(path, len);
    int longest = full ? SDL_max(full->w, full->h) : 0;
    if (longest <= side) return full;
    SDL_Surface *small = SDL_ScaleSurface(full, SDL_max(full->w * (Sint64)side / longest, 1),
                                          SDL_max(full->h * (Sint64)side / longest, 1), SDL_SCALEMODE_LINEAR);
    SDL_DestroySurface(full);
    return small;
}

static char *family_list;

// Scalable font family names, one per line. Queried once from fontconfig.
const char *font_families(void) {
    if (family_list) return family_list;
    FcPattern *pat = FcPatternCreate();
    FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, (char *)0);
    FcFontSet *fs = NULL;
    if (pat && os) {
        FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
        FcPatternAddBool(pat, FC_COLOR, FcFalse);
        fs = FcFontList(NULL, pat, os);
    }
    size_t cap = 4096, len = 0;
    char *buf = SDL_malloc(cap);
    if (buf && fs) {
        for (int i = 0; i < fs->nfont; i++) {
            FcChar8 *name = NULL;
            if (FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &name) != FcResultMatch || !name) continue;
            size_t n = SDL_strlen((char *)name);
            if (len + n + 2 > cap) {
                while (len + n + 2 > cap) cap *= 2;
                char *grown = SDL_realloc(buf, cap);
                if (!grown) break;
                buf = grown;
            }
            SDL_memcpy(buf + len, name, n);
            len += n;
            buf[len++] = '\n';
        }
    }
    if (buf) buf[len] = 0;
    if (fs) FcFontSetDestroy(fs);
    if (os) FcObjectSetDestroy(os);
    if (pat) FcPatternDestroy(pat);
    family_list = buf;
    return family_list ? family_list : "";
}

void font_families_free(void) {
    SDL_free(family_list);
    family_list = NULL;
}
