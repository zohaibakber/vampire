#include "scene.h"
#include "output.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Areas ----

static int64_t size(SDL_Rect r) { return (int64_t)r.w * r.h; }

void area_add(Area *a, SDL_Rect r) {
    if (r.w <= 0 || r.h <= 0) return;
    for (int i = 0; i < a->count;) { // overlapping ones become one
        if (!SDL_HasRectIntersection(&a->rects[i], &r)) { i++; continue; }
        SDL_GetRectUnion(&a->rects[i], &r, &r);
        a->rects[i] = a->rects[--a->count];
        i = 0;
    }
    if (a->count < AREA_RECTS) { a->rects[a->count++] = r; return; }
    // Full: grow the one that grows least.
    int best = 0;
    int64_t least = INT64_MAX;
    for (int i = 0; i < a->count; i++) {
        SDL_Rect both;
        SDL_GetRectUnion(&a->rects[i], &r, &both);
        if (size(both) - size(a->rects[i]) >= least) continue;
        least = size(both) - size(a->rects[i]);
        best = i;
    }
    SDL_GetRectUnion(&a->rects[best], &r, &r);
    a->rects[best] = a->rects[--a->count];
    area_add(a, r);
}

// ---- Texts, kept from frame to frame ----

typedef struct Word {
    struct Word *next;
    uint64_t hash;
    TTF_Font *font;
    TTF_Text *text;
    int w, h;
    uint64_t used; // milliseconds
} Word;

#define WORDS 512
#define UNUSED_MS 10000
static Word *words[WORDS];
static uint64_t swept;

static uint64_t mix(uint64_t hash, const void *data, size_t len) {
    for (const uint8_t *p = data, *end = p + len; p < end; p++) hash = (hash ^ *p) * 0x100000001b3ull;
    return hash;
}

static void drop_words(TTF_Font *font, uint64_t before) {
    for (int i = 0; i < WORDS; i++)
        for (Word **at = &words[i]; *at;) {
            Word *w = *at;
            if ((font && w->font != font) || w->used >= before) { at = &w->next; continue; }
            *at = w->next;
            TTF_DestroyText(w->text);
            free(w);
        }
}

static void sweep(void) {
    uint64_t now = SDL_GetTicks();
    if (now - swept < UNUSED_MS) return;
    swept = now;
    drop_words(NULL, now - UNUSED_MS);
}

void scene_font_closing(TTF_Font *font) { drop_words(font, UINT64_MAX); }

void scene_destroy_engine(TTF_TextEngine *engine) {
    drop_words(NULL, UINT64_MAX);
    TTF_DestroyRendererTextEngine(engine);
}

static Word *word(TTF_TextEngine *engine, TTF_Font *font, const char *text, size_t len) {
    uint64_t hash = mix(mix(0xcbf29ce484222325ull, &font, sizeof font), text, len);
    Word **head = &words[hash % WORDS];
    for (Word *w = *head; w; w = w->next)
        if (w->hash == hash && w->font == font && !strncmp(w->text->text, text, len) && !w->text->text[len]) {
            w->used = SDL_GetTicks();
            return w;
        }
    Word *w = malloc(sizeof *w);
    if (!w) return NULL;
    *w = (Word){*head, hash, font, TTF_CreateText(engine, font, text, len), .used = SDL_GetTicks()};
    if (!w->text || !TTF_GetTextSize(w->text, &w->w, &w->h)) {
        TTF_DestroyText(w->text);
        free(w);
        return NULL;
    }
    return *head = w;
}

// ---- The list ----

typedef struct {
    enum { FILL, TEXT, IMAGE } kind;
    uint64_t key, version; // equal keys draw the same, but for an image's version
    SDL_Rect box;          // all it can touch
    SDL_Rect solid;        // what it covers completely
    uint32_t color;
    Word *word;
    int x, y;
    Image image;
    SDL_Rect clip;
    bool clipped;
} Op;

typedef struct { Op *ops; int count, room; } List;

static struct {
    SDL_Renderer *renderer;
    bool recording, clipped;
    SDL_Rect clip;
    int slot;
    SDL_Rect all;
    List now, before[SCREENS];
    bool lost[SCREENS];
    Area drawn;
} scene;

static Op *add(int kind, SDL_Rect box) {
    if (!SDL_GetRectIntersection(&box, &scene.all, &box)) return NULL;
    List *l = &scene.now;
    if (l->count == l->room) {
        int room = l->room ? l->room * 2 : 128;
        Op *more = realloc(l->ops, room * sizeof *more);
        if (!more) return NULL;
        l->ops = more;
        l->room = room;
    }
    Op *op = &l->ops[l->count++];
    memset(op, 0, sizeof *op);
    op->kind = kind;
    op->box = box;
    return op;
}

static void draw(const Op *op) {
    SDL_Renderer *r = scene.renderer;
    if (op->kind == FILL) {
        SDL_SetRenderDrawBlendMode(r, op->color >> 24 == 255 ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(r, op->color >> 16, op->color >> 8, op->color, op->color >> 24);
        SDL_RenderFillRect(r, &(SDL_FRect){op->box.x, op->box.y, op->box.w, op->box.h});
    } else if (op->kind == TEXT) {
        TTF_SetTextColor(op->word->text, op->color >> 16, op->color >> 8, op->color, 255);
        TTF_DrawRendererText(op->word->text, op->x, op->y);
    } else SDL_RenderTexture(r, op->image.texture, &op->image.from, &op->image.to);
}

void scene_fill(SDL_Renderer *renderer, int x, int y, int w, int h, uint32_t argb) {
    if (w <= 0 || h <= 0) return;
    if (!scene.recording) {
        scene.renderer = renderer;
        draw(&(Op){.kind = FILL, .color = argb, .box = {x, y, w, h}});
        return;
    }
    Op *op = add(FILL, (SDL_Rect){x, y, w, h});
    if (!op) return;
    op->color = argb;
    if (argb >> 24 == 255) op->solid = op->box;
    op->key = mix(mix(FILL + 1, &op->box, sizeof op->box), &argb, sizeof argb);
}

void scene_text(TTF_TextEngine *engine, TTF_Font *font, const char *text, size_t len, int x, int y, uint32_t rgb) {
    Word *w = len ? word(engine, font, text, len) : NULL;
    if (!w) return;
    if (!scene.recording) {
        TTF_SetTextColor(w->text, rgb >> 16, rgb >> 8, rgb, 255);
        TTF_DrawRendererText(w->text, x, y);
        sweep();
        return;
    }
    int over = w->h / 2; // accents and slanted letters reach beyond their size
    Op *op = add(TEXT, (SDL_Rect){x - over, y - over, w->w + 2 * over, w->h + 2 * over});
    if (!op) return;
    op->word = w;
    op->x = x;
    op->y = y;
    op->color = rgb;
    op->key = mix(mix(mix(TEXT + 1, &w->hash, sizeof w->hash), (int[]){x, y}, 2 * sizeof(int)), &rgb, sizeof rgb);
}

// The whole pixels a rectangle touches, or only those it covers.
static SDL_Rect whole(SDL_FRect r, bool covered) {
    float left = covered ? ceilf(r.x) : floorf(r.x), top = covered ? ceilf(r.y) : floorf(r.y);
    float right = covered ? floorf(r.x + r.w) : ceilf(r.x + r.w), bottom = covered ? floorf(r.y + r.h) : ceilf(r.y + r.h);
    return (SDL_Rect){left, top, SDL_max(right - left, 0), SDL_max(bottom - top, 0)};
}

void scene_image(SDL_Renderer *renderer, const Image *image) {
    if (!scene.recording) {
        SDL_RenderTexture(renderer, image->texture, &image->from, &image->to);
        return;
    }
    SDL_Rect box = whole(image->to, false);
    if (scene.clipped && !SDL_GetRectIntersection(&box, &scene.clip, &box)) return;
    Op *op = add(IMAGE, box);
    if (!op) return;
    op->image = *image;
    op->clipped = scene.clipped;
    op->clip = scene.clip;
    op->version = image->version;
    SDL_BlendMode mode;
    bool opaque = SDL_GetTextureBlendMode(image->texture, &mode) && mode == SDL_BLENDMODE_NONE;
    SDL_Rect solid = whole(opaque ? image->to : image->solid, true);
    SDL_GetRectIntersection(&solid, &op->box, &op->solid);
    op->key = mix(mix(IMAGE + 1, &image->id, sizeof image->id), &image->from, 2 * sizeof image->from);
    op->key = mix(mix(op->key, &op->box, sizeof op->box), &op->solid, sizeof op->solid);
}

void scene_clip(const SDL_Rect *clip) {
    scene.clipped = clip;
    if (clip) scene.clip = *clip;
}

void scene_begin(SDL_Renderer *renderer, int slot, int w, int h) {
    scene.renderer = renderer;
    scene.recording = true;
    scene.clipped = false;
    scene.slot = slot;
    scene.all = (SDL_Rect){0, 0, w, h};
    scene.now.count = 0;
    scene.drawn.count = 0;
}

void scene_forget(int slot) {
    for (int i = 0; i < SCREENS; i++) if (slot < 0 || slot == i) scene.lost[i] = true;
}

// ---- What changed ----

// Two things that match are the same but for an image's content.
static void compare(const Op *was, const Op *is, Area *to) {
    if (is->version == was->version) return;
    SDL_FRect c = is->image.changed, from = is->image.from, on = is->image.to;
    if (is->image.since != was->version) { area_add(to, is->box); return; }
    if (c.w <= 0 || c.h <= 0) return;
    float x = on.w / from.w, y = on.h / from.h;
    // Scaling blends neighbouring pixels.
    int more = x == 1 && y == 1 ? 0 : (int)ceilf(SDL_max(SDL_max(x, y), 1)) + 1;
    SDL_Rect r = whole((SDL_FRect){on.x + (c.x - from.x) * x, on.y + (c.y - from.y) * y, c.w * x, c.h * y}, false);
    r = (SDL_Rect){r.x - more, r.y - more, r.w + 2 * more, r.h + 2 * more};
    if (SDL_GetRectIntersection(&r, &is->box, &r)) area_add(to, r);
}

#define TABLE (1 << 18)

static Area difference(const List *was, const List *is) {
    Area out = {0};
    const Op *a = was->ops, *b = is->ops;
    int n = was->count, m = is->count;
    while (n && m && a->key == b->key) { compare(a++, b++, &out); n--; m--; }
    while (n && m && a[n - 1].key == b[m - 1].key) { n--; m--; compare(&a[n], &b[m], &out); }
    // Between those, the longest run of things that are in both in the same order has not changed
    // either: everything else is gone, new or somewhere else in the stack.
    static uint16_t *best; // [i][j]: how many the rest of both lists have in common
    if (n && m && (int64_t)(n + 1) * (m + 1) <= TABLE && (best || (best = malloc(TABLE * sizeof *best)))) {
        int row = m + 1;
        for (int i = n; i >= 0; i--)
            for (int j = m; j >= 0; j--)
                best[i * row + j] = i == n || j == m ? 0
                    : a[i].key == b[j].key ? best[(i + 1) * row + j + 1] + 1
                    : SDL_max(best[(i + 1) * row + j], best[i * row + j + 1]);
        int i = 0, j = 0;
        while (i < n && j < m) {
            if (a[i].key == b[j].key) compare(&a[i++], &b[j++], &out);
            else if (best[(i + 1) * row + j] >= best[i * row + j + 1]) area_add(&out, a[i++].box);
            else area_add(&out, b[j++].box);
        }
        a += i; b += j; n -= i; m -= j;
    }
    while (n--) area_add(&out, a++->box);
    while (m--) area_add(&out, b++->box);
    return out;
}

static void redraw(SDL_Rect part) {
    const List *l = &scene.now;
    // Nothing under the topmost thing that covers it all can be seen.
    int first = l->count;
    while (first > 0) {
        SDL_Rect in;
        const SDL_Rect *solid = &l->ops[first - 1].solid;
        if (SDL_GetRectIntersection(solid, &part, &in) && SDL_RectsEqual(&in, &part)) break;
        first--;
    }
    SDL_SetRenderClipRect(scene.renderer, &part);
    if (first > 0) first--;
    else draw(&(Op){.kind = FILL, .color = 0xff000000, .box = part});
    for (int i = first; i < l->count; i++) {
        const Op *op = &l->ops[i];
        if (!SDL_HasRectIntersection(&op->box, &part)) continue;
        if (op->clipped) {
            SDL_Rect in;
            if (!SDL_GetRectIntersection(&op->clip, &part, &in)) continue;
            SDL_SetRenderClipRect(scene.renderer, &in);
        }
        draw(op);
        if (op->clipped) SDL_SetRenderClipRect(scene.renderer, &part);
    }
}

// For tests: a frame drawn in part must look like one drawn whole.
static void verify(void) {
    static uint64_t frames;
    SDL_Surface *part = SDL_RenderReadPixels(scene.renderer, NULL);
    redraw(scene.all);
    SDL_SetRenderClipRect(scene.renderer, NULL);
    SDL_Surface *full = SDL_RenderReadPixels(scene.renderer, NULL);
    frames++;
    for (int y = 0; part && full && y < full->h; y++)
        for (int x = 0; x < full->w; x++) {
            uint32_t a = ((uint32_t *)((char *)part->pixels + y * part->pitch))[x] & 0xffffff;
            uint32_t b = ((uint32_t *)((char *)full->pixels + y * full->pitch))[x] & 0xffffff;
            if (a == b) continue;
            fprintf(stderr, "Vampire: frame %llu differs from a whole one at %d,%d: %06x, not %06x\n",
                    (unsigned long long)frames, x, y, a, b);
            for (int i = 0; i < scene.drawn.count; i++) {
                SDL_Rect r = scene.drawn.rects[i];
                fprintf(stderr, "  drawn %d,%d %dx%d\n", r.x, r.y, r.w, r.h);
            }
            abort();
        }
    SDL_DestroySurface(part);
    SDL_DestroySurface(full);
}

const Image *scene_only(void) {
    if (!scene.recording || !scene.now.count) return NULL;
    const Op *top = &scene.now.ops[scene.now.count - 1];
    SDL_FRect all;
    SDL_RectToFRect(&scene.all, &all);
    return top->kind == IMAGE && SDL_RectsEqual(&top->solid, &scene.all) && SDL_RectsEqualFloat(&top->image.to, &all)
         ? &top->image : NULL;
}

bool scene_covered_by(uint64_t id) {
    for (int i = 0; scene.recording && i < scene.now.count; i++) {
        const Op *op = &scene.now.ops[i];
        if (op->kind == IMAGE && op->image.id == id && SDL_RectsEqual(&op->box, &scene.all)) return true;
    }
    return false;
}

void scene_skip(void) {
    scene.recording = false;
    scene.drawn.count = 0;
    scene.lost[scene.slot] = true;
    sweep();
}

const Area *scene_end(void) {
    if (!scene.recording) return &scene.drawn;
    scene.recording = false;
    List *before = &scene.before[scene.slot];
    if (scene.lost[scene.slot]) scene.drawn = (Area){1, {scene.all}};
    else scene.drawn = difference(before, &scene.now);
    scene.lost[scene.slot] = false;
    for (int i = 0; i < scene.drawn.count; i++) redraw(scene.drawn.rects[i]);
    SDL_SetRenderClipRect(scene.renderer, NULL);
    static int checking = -1;
    if (checking < 0) checking = getenv("VAMPIRE_CHECK_FRAMES") != NULL;
    if (checking) verify();
    List now = scene.now;
    scene.now = *before;
    *before = now;
    sweep();
    return &scene.drawn;
}

// ---- For Blood, whose pictures never change ----

void scene_picture(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_FRect *from, const SDL_FRect *to) {
    scene_image(renderer, &(Image){.texture = texture, .from = *from, .to = *to, .id = (uintptr_t)texture | 1ull << 63});
}

void scene_free_texture(SDL_Texture *texture) {
    SDL_DestroyTexture(texture);
    scene_forget(-1); // the next one may have the same address
}
