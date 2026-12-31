#include <SDL3_ttf/SDL_ttf.h>
#include <fontconfig/fontconfig.h>
#include "scene.h"

#define NEXT "vampire.fallback"

// Inter ships inside the program, so every Vampire surface has it with nothing to install.
static const unsigned char regular[] = {
#embed "../assets/fonts/Inter-Regular.otf"
};
static const unsigned char medium[] = {
#embed "../assets/fonts/Inter-Medium.otf"
};
static const unsigned char semibold[] = {
#embed "../assets/fonts/Inter-SemiBold.otf"
};
static const unsigned char clock_face[] = {
#embed "../assets/fonts/InterDisplay-Medium.otf"
};
static const unsigned char figures[] = {
#embed "../assets/fonts/InterDisplay-Light.otf"
};

typedef enum { REGULAR, MEDIUM, SEMIBOLD, CLOCK, FIGURES } Weight;
static const struct { const unsigned char *data; size_t size; int weight; } faces[] = {
    [REGULAR] = {regular, sizeof regular, FC_WEIGHT_REGULAR},
    [MEDIUM] = {medium, sizeof medium, FC_WEIGHT_MEDIUM},
    [SEMIBOLD] = {semibold, sizeof semibold, FC_WEIGHT_DEMIBOLD},
    [CLOCK] = {clock_face, sizeof clock_face, FC_WEIGHT_MEDIUM},
    [FIGURES] = {figures, sizeof figures, FC_WEIGHT_LIGHT},
};

typedef struct {
    char *path;
    int face;
} Seen;

// Letters sit where Inter spaces them and not on whole pixels, which is what keeps small text even.
static void polish(TTF_Font *font) { if (font) TTF_SetFontHinting(font, TTF_HINTING_LIGHT_SUBPIXEL); }

static TTF_Font *open_own(Weight w, float size) {
    TTF_Font *font = TTF_OpenFontIO(SDL_IOFromConstMem(faces[w].data, faces[w].size), true, size);
    polish(font);
    return font;
}

static TTF_Font *open_match(const char *family, FcChar32 sample, float size, Seen seen[], int *count, int cap, int weight) {
    FcPattern *want = FcPatternCreate(), *got = NULL;
    FcCharSet *chars = FcCharSetCreate();
    TTF_Font *font = NULL;
    FcResult result;
    if (want && chars) {
        FcPatternAddString(want, FC_FAMILY, (const FcChar8 *)family);
        FcPatternAddInteger(want, FC_WEIGHT, weight);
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
    int raw_face = 0;
    if (got && FcPatternGetString(got, FC_FILE, 0, &path) == FcResultMatch) {
        FcPatternGetInteger(got, FC_INDEX, 0, &raw_face);
        int face = raw_face & 0xffff;
        bool known = false;
        for (int i = 0; i < *count; i++)
            known |= seen[i].face == face && !SDL_strcmp(seen[i].path, (char *)path);
        if (!known && *count < cap) {
            SDL_PropertiesID p = SDL_CreateProperties();
            SDL_SetStringProperty(p, TTF_PROP_FONT_CREATE_FILENAME_STRING, (char *)path);
            SDL_SetFloatProperty(p, TTF_PROP_FONT_CREATE_SIZE_FLOAT, size);
            SDL_SetNumberProperty(p, TTF_PROP_FONT_CREATE_FACE_NUMBER, face);
            font = TTF_OpenFontWithProperties(p);
            SDL_DestroyProperties(p);
            polish(font);
            char *copy = SDL_strdup((char *)path);
            if (copy) seen[(*count)++] = (Seen){copy, face};
        }
    }
    if (got) FcPatternDestroy(got);
    if (want) FcPatternDestroy(want);
    if (chars) FcCharSetDestroy(chars);
    return font;
}

static TTF_Font *open_weight(const char *family, size_t len, float size, bool fallbacks, Weight which) {
    if (!family || !len || family[len - 1] || size <= 0.f) return NULL;
    static const FcChar32 samples[] = {0x2022, 0x2026, 0x23FB, 0x221A, 0x0416, 0x03A9, 0x05D0, 0x0627, 0x0905,
        0x0995, 0x0BA4, 0x0C24, 0x0E01, 0x10D0, 0x0531, 0x4E2D, 0x3042, 0xAC00};
    int weight = faces[which].weight;
    int cap = (int)SDL_arraysize(samples) + 1;
    Seen seen[SDL_arraysize(samples) + 1];
    int count = 0;
    TTF_Font *font = SDL_strcasecmp(family, "Inter") ? NULL : open_own(which, size);
    if (!font) font = open_match(family, 0, size, seen, &count, cap, weight);
    TTF_Font *last = font;
    if (!font) SDL_SetError("no usable font. Install one, for example noto-fonts");
    for (size_t i = 0; font && fallbacks && i < SDL_arraysize(samples); i++) {
        if (TTF_FontHasGlyph(font, samples[i])) continue;
        TTF_Font *extra = open_match(family, samples[i], size, seen, &count, cap, weight);
        if (!extra) continue;
        if (!TTF_AddFallbackFont(font, extra)) {
            TTF_CloseFont(extra);
            continue;
        }
        SDL_SetPointerProperty(TTF_GetFontProperties(last), NEXT, extra);
        last = extra;
    }
    while (count) SDL_free(seen[--count].path);
    return font;
}

TTF_Font *font_open(const char *family, size_t len, float size, bool fallbacks) {
    return open_weight(family, len, size, fallbacks, REGULAR);
}

TTF_Font *font_medium(const char *family, size_t len, float size) {
    return open_weight(family, len, size, true, MEDIUM);
}

TTF_Font *font_heading(const char *family, size_t len, float size) {
    return open_weight(family, len, size, true, SEMIBOLD);
}

TTF_Font *font_display(const char *family, size_t len, float size) {
    return open_weight(family, len, size, false, CLOCK);
}

TTF_Font *font_figures(const char *family, size_t len, float size) {
    return open_weight(family, len, size, false, FIGURES);
}

// The names of keys: one size, a few plain letters, so no other fonts are opened behind it.
TTF_Font *font_keys(const char *family, size_t len, float size) {
    return open_weight(family, len, size, false, MEDIUM);
}

void font_close(TTF_Font *font) {
    while (font) {
        TTF_Font *next = SDL_GetPointerProperty(TTF_GetFontProperties(font), NEXT, NULL);
        scene_font_closing(font);
        TTF_CloseFont(font);
        font = next;
    }
}

static char *family_list;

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
    if (buf && len + 7 <= cap) {
        SDL_memcpy(buf + len, "Inter\n", 6);
        len += 6;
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
