#include "scene.h"
#include "output.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t size(SDL_Rect r) { return (int64_t)r.w * r.h; }

// What is left of a box around a hole, in at most four pieces.
static int around(SDL_Rect b, SDL_Rect hole, SDL_Rect out[4]) {
    SDL_Rect in;
    if (!SDL_GetRectIntersection(&b, &hole, &in)) { out[0] = b; return 1; }
    SDL_Rect rest[4] = {{b.x, b.y, b.w, in.y - b.y},
                        {b.x, in.y + in.h, b.w, b.y + b.h - in.y - in.h},
                        {b.x, in.y, in.x - b.x, in.h},
                        {in.x + in.w, in.y, b.x + b.w - in.x - in.w, in.h}};
    int n = 0;
    for (int i = 0; i < 4; i++) if (rest[i].w > 0 && rest[i].h > 0) out[n++] = rest[i];
    return n;
}

// Boxes that overlap become one, unless that box would hold much that neither of them has.
#define WASTE (64 * 64)
void area_add(Area *a, SDL_Rect r) {
    if (r.w <= 0 || r.h <= 0) return;
    for (int i = 0; i < a->count;) {
        SDL_Rect both;
        if (!SDL_HasRectIntersection(&a->rects[i], &r)) { i++; continue; }
        SDL_GetRectUnion(&a->rects[i], &r, &both);
        if (a->count + 4 <= AREA_RECTS && size(both) > size(a->rects[i]) + size(r) + WASTE) {
            SDL_Rect rest[4];
            int n = around(r, a->rects[i], rest);
            for (int k = 0; k < n; k++) area_add(a, rest[k]);
            return;
        }
        r = both;
        a->rects[i] = a->rects[--a->count];
        i = 0;
    }
    if (a->count < AREA_RECTS) { a->rects[a->count++] = r; return; }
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

typedef struct Word {
    struct Word *next;
    uint64_t hash;
    TTF_Font *font;
    TTF_Text *text;
    int w, h;
    uint64_t used;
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

typedef struct Symbol {
    struct Symbol *next;
    SDL_Renderer *renderer;
    uint64_t key;
    int side;
    size_t len;
    SDL_Texture *texture;
    uint8_t path[];
} Symbol;
static Symbol *symbols;

// One white mask per shape and size, tinted when drawn. depth 0 is a filled disc, a positive depth is a ring
// that thick, and a negative depth is a shadow that spreads that far.
typedef struct Mask {
    struct Mask *next;
    SDL_Renderer *renderer;
    int radius, depth;
    SDL_Texture *texture;
} Mask;
static Mask *masks;

void scene_destroy_engine(TTF_TextEngine *engine) {
    while (symbols) {
        Symbol *s = symbols;
        symbols = s->next;
        SDL_DestroyTexture(s->texture);
        free(s);
    }
    while (masks) {
        Mask *m = masks;
        masks = m->next;
        SDL_DestroyTexture(m->texture);
        free(m);
    }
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

typedef struct {
    enum { FILL, TEXT, IMAGE, ROUND, SYMBOL, SHADOW, SLOPE } kind;
    SDL_Rect shape;
    int radius, spread;
    uint64_t key, version;
    SDL_Rect box;
    SDL_Rect solid;
    SDL_Rect body;
    uint32_t color, low;
    uint8_t light;
    Word *word;
    int x, y;
    Image image;
    SDL_Rect clip;
    bool clipped;
} Op;

typedef struct { Op *ops; int count, room; } List;

static struct {
    SDL_Renderer *renderer;
    bool recording, clipped, blends;
    SDL_Rect clip;
    int corner;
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

static uint32_t opacity = 255;

void scene_opacity(uint32_t alpha) { opacity = SDL_min(alpha, 255); }

// How bright what is drawn next comes out, of 255. Dimming the screen this way costs nothing: every colour is made darker
// as it is noted down, where a black sheet over the whole would paint the screen a second time.
static uint32_t light = 255;

void scene_dim(uint32_t by) { light = 255 - SDL_min(by, 255); }

static uint32_t faded(uint32_t color) {
    uint32_t out = ((color >> 24) * opacity + 127) / 255 << 24;
    for (int at = 0; at < 24; at += 8) out |= ((color >> at & 255) * light + 127) / 255 << at;
    return out;
}

static SDL_Texture *keep_mask(SDL_Renderer *r, int radius, int depth, SDL_Surface *surface) {
    SDL_Texture *texture = surface ? SDL_CreateTextureFromSurface(r, surface) : NULL;
    SDL_DestroySurface(surface);
    Mask *m = texture ? malloc(sizeof *m) : NULL;
    if (!m) { SDL_DestroyTexture(texture); return NULL; }
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    *m = (Mask){masks, r, radius, depth, texture};
    masks = m;
    return texture;
}

static SDL_Texture *kept_mask(SDL_Renderer *r, int radius, int depth) {
    for (Mask *m = masks; m; m = m->next)
        if (m->renderer == r && m->radius == radius && m->depth == depth) return m->texture;
    return NULL;
}

static uint32_t *row_of(SDL_Surface *s, int y) { return (uint32_t *)((uint8_t *)s->pixels + y * s->pitch); }
static uint32_t white(float cover) { return ((uint32_t)(255.f * SDL_clamp(cover, 0.f, 1.f) + 0.5f) << 24) | 0xffffff; }

// A disc (depth 0) or a ring of that depth.
static SDL_Texture *round_mask(SDL_Renderer *r, int radius, int depth) {
    if (radius < 1 || radius > 256 || depth < 0) return NULL;
    SDL_Texture *kept = kept_mask(r, radius, depth);
    if (kept) return kept;
    int dim = radius * 2;
    SDL_Surface *mask = SDL_CreateSurface(dim, dim, SDL_PIXELFORMAT_ARGB8888);
    for (int y = 0; mask && y < dim; y++)
        for (int x = 0; x < dim; x++) {
            float dx = x + 0.5f - radius, dy = y + 0.5f - radius, d = sqrtf(dx * dx + dy * dy);
            float cover = SDL_clamp(radius + 0.5f - d, 0.f, 1.f);
            if (depth) cover -= SDL_clamp(radius - depth + 0.5f - d, 0.f, 1.f);
            row_of(mask, y)[x] = white(cover);
        }
    return keep_mask(r, radius, depth, mask);
}

// Shadows are smooth, so wide ones are worked out at a quarter of the size and stretched.
#define SOFT 4
static int soft(int spread) { return spread > 4 * SOFT ? SOFT : 1; }

static SDL_Texture *shadow_mask(SDL_Renderer *r, int radius, int spread) {
    SDL_Texture *kept = kept_mask(r, radius, -spread);
    if (kept) return kept;
    int by = soft(spread), corner = (radius + 2 * spread + by - 1) / by, dim = corner * 2;
    float reach = (float)spread / by, round = (float)radius / by, half = corner - reach;
    float *sheet = malloc(2 * dim * dim * sizeof *sheet), *pass = sheet + dim * dim;
    SDL_Surface *mask = sheet ? SDL_CreateSurface(dim, dim, SDL_PIXELFORMAT_ARGB8888) : NULL;
    int taps = SDL_max(1, (int)ceilf(reach));
    float weights[257], total = 0;
    taps = SDL_min(taps, 256);
    for (int i = 0; i <= taps; i++) {
        float x = i / (reach * 0.42f);
        weights[i] = expf(-0.5f * x * x);
        total += i ? 2 * weights[i] : weights[i];
    }
    for (int y = 0; mask && y < dim; y++)
        for (int x = 0; x < dim; x++) {
            float dx = SDL_max(fabsf(x + 0.5f - corner) - half + round, 0.f);
            float dy = SDL_max(fabsf(y + 0.5f - corner) - half + round, 0.f);
            sheet[y * dim + x] = SDL_clamp(round + 0.5f - sqrtf(dx * dx + dy * dy), 0.f, 1.f);
        }
    for (int turn = 0; mask && turn < 2; turn++) {
        const float *from = turn ? pass : sheet;
        float *to = turn ? sheet : pass;
        int step = turn ? dim : 1, line = turn ? 1 : dim;
        for (int l = 0; l < dim; l++)
            for (int i = 0; i < dim; i++) {
                float sum = weights[0] * from[l * line + i * step];
                for (int k = 1; k <= taps; k++) {
                    if (i >= k) sum += weights[k] * from[l * line + (i - k) * step];
                    if (i + k < dim) sum += weights[k] * from[l * line + (i + k) * step];
                }
                to[l * line + i * step] = sum / total;
            }
    }
    for (int y = 0; mask && y < dim; y++)
        for (int x = 0; x < dim; x++) row_of(mask, y)[x] = white(sheet[y * dim + x]);
    free(sheet);
    return keep_mask(r, radius, -spread, mask);
}

static void draw_round(SDL_Renderer *r, SDL_Rect b, int radius, uint32_t color) {
    uint8_t alpha = color >> 24;
    if (!alpha) return;
    SDL_SetRenderDrawBlendMode(r, alpha == 255 ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, color >> 16, color >> 8, color, alpha);
    int mid_h = b.h - 2 * radius, mid_w = b.w - 2 * radius;
    SDL_Texture *mask = round_mask(r, radius, 0);
    if (mask) {
        if (mid_h > 0) SDL_RenderFillRect(r, &(SDL_FRect){b.x, b.y + radius, b.w, mid_h});
        if (mid_w > 0) {
            SDL_FRect bands[2] = {{b.x + radius, b.y, mid_w, radius},
                                  {b.x + radius, b.y + b.h - radius, mid_w, radius}};
            SDL_RenderFillRects(r, bands, 2);
        }
        SDL_SetTextureColorMod(mask, color >> 16, color >> 8, color);
        SDL_SetTextureAlphaMod(mask, alpha);
        float rad = (float)radius;
        SDL_RenderTexture(r, mask, &(SDL_FRect){0, 0, rad, rad}, &(SDL_FRect){b.x, b.y, rad, rad});
        SDL_RenderTexture(r, mask, &(SDL_FRect){rad, 0, rad, rad}, &(SDL_FRect){b.x + b.w - rad, b.y, rad, rad});
        SDL_RenderTexture(r, mask, &(SDL_FRect){0, rad, rad, rad}, &(SDL_FRect){b.x, b.y + b.h - rad, rad, rad});
        SDL_RenderTexture(r, mask, &(SDL_FRect){rad, rad, rad, rad}, &(SDL_FRect){b.x + b.w - rad, b.y + b.h - rad, rad, rad});
        return;
    }
    if (mid_h > 0) SDL_RenderFillRect(r, &(SDL_FRect){b.x, b.y + radius, b.w, mid_h});
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    for (int i = 0; i < radius; i++) {
        float dy = radius - i - 0.5f;
        float pad = radius - sqrtf(radius * radius - dy * dy);
        int n = (int)ceilf(pad);
        SDL_FRect rows[2] = {{b.x + n, b.y + i, b.w - 2 * n, 1},
                             {b.x + n, b.y + b.h - 1 - i, b.w - 2 * n, 1}};
        SDL_SetRenderDrawColor(r, color >> 16, color >> 8, color, alpha);
        if (b.w > 2 * n) SDL_RenderFillRects(r, rows, 2);
        if (n == 0) continue;
        SDL_SetRenderDrawColor(r, color >> 16, color >> 8, color, (uint8_t)(alpha * (n - pad) + 0.5f));
        int lx = b.x + n - 1, rx = b.x + b.w - n;
        if (lx < rx) {
            SDL_FPoint ends[4] = {{lx, rows[0].y}, {rx, rows[0].y}, {lx, rows[1].y}, {rx, rows[1].y}};
            SDL_RenderPoints(r, ends, 4);
        } else {
            SDL_FPoint ends[2] = {{lx, rows[0].y}, {lx, rows[1].y}};
            SDL_RenderPoints(r, ends, 2);
        }
    }
}

// Eight stretched pieces of one mask. The middle is left out, because what casts the shadow covers it.
static void draw_shadow(SDL_Renderer *r, const Op *op) {
    SDL_Texture *mask = shadow_mask(r, op->radius, op->spread);
    if (!mask) return;
    SDL_SetTextureColorMod(mask, op->color >> 16, op->color >> 8, op->color);
    SDL_SetTextureAlphaMod(mask, op->color >> 24);
    float c = mask->w / 2.f, side = c * soft(op->spread);
    SDL_FRect b;
    SDL_RectToFRect(&op->shape, &b);
    b = (SDL_FRect){b.x - op->spread, b.y - op->spread, b.w + 2 * op->spread, b.h + 2 * op->spread};
    float w = SDL_min(side, b.w / 2), h = SDL_min(side, b.h / 2);
    float xs[4] = {b.x, b.x + w, b.x + b.w - w, b.x + b.w}, ys[4] = {b.y, b.y + h, b.y + b.h - h, b.y + b.h};
    float fw = w / side * c, fh = h / side * c, us[4] = {0, fw, 2 * c - fw, 2 * c}, vs[4] = {0, fh, 2 * c - fh, 2 * c};
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 3; x++) {
            if (x == 1 && y == 1) continue;
            SDL_FRect to = {xs[x], ys[y], xs[x + 1] - xs[x], ys[y + 1] - ys[y]};
            SDL_FRect from = {x == 1 ? c - 0.5f : us[x], y == 1 ? c - 0.5f : vs[y], x == 1 ? 1 : fw, y == 1 ? 1 : fh};
            if (to.w > 0 && to.h > 0) SDL_RenderTexture(r, mask, &from, &to);
        }
}

// A client's picture cut to its tile's rounded corners. The outline is walked twice, half a pixel inside and
// half a pixel outside, so straight edges stay sharp and only the arcs are softened.
#define ARC 10
#define EDGE (4 * (ARC + 1))
typedef struct { float x, y, a; } Corner;

static int cut(const Corner *in, int n, Corner *out, int axis, float at, bool keep_less) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        Corner p = in[i], q = in[(i + 1) % n];
        float dp = (axis ? p.y : p.x) - at, dq = (axis ? q.y : q.x) - at;
        if (keep_less) { dp = -dp; dq = -dq; }
        if (dp >= 0) out[m++] = p;
        if ((dp < 0) == (dq < 0)) continue;
        float t = dp / (dp - dq);
        out[m++] = (Corner){p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.a + (q.a - p.a) * t};
    }
    return m;
}

static void draw_piece(SDL_Renderer *r, const Image *image, float light, const Corner *shape, int n, bool premultiplied) {
    Corner a[EDGE + 8], b[EDGE + 8];
    SDL_FRect to = image->to;
    n = cut(shape, n, a, 0, to.x, false);
    n = cut(a, n, b, 0, to.x + to.w, true);
    n = cut(b, n, a, 1, to.y, false);
    n = cut(a, n, b, 1, to.y + to.h, true);
    if (n < 3) return;
    SDL_Vertex vertices[EDGE + 8];
    int order[3 * (EDGE + 8)], count = 0;
    float tw = image->texture->w, th = image->texture->h;
    for (int i = 0; i < n; i++) {
        float u = image->from.x + (b[i].x - to.x) / to.w * image->from.w;
        float v = image->from.y + (b[i].y - to.y) / to.h * image->from.h;
        float ink = premultiplied ? light * b[i].a : light;
        vertices[i] = (SDL_Vertex){{b[i].x, b[i].y}, {ink, ink, ink, b[i].a}, {u / tw, v / th}};
        if (i > 1) { order[count++] = 0; order[count++] = i - 1; order[count++] = i; }
    }
    SDL_RenderGeometry(r, image->texture, vertices, n, order, count);
}

static void outline(SDL_Rect tile, int radius, Corner inside[EDGE], Corner outside[EDGE]) {
    static float turn[ARC + 1];
    if (!turn[ARC]) for (int i = 0; i <= ARC; i++) turn[i] = sinf(i * SDL_PI_F / 2 / ARC);
    for (int q = 0; q < 4; q++)
        for (int i = 0; i <= ARC; i++) {
            float s = turn[i], c = turn[ARC - i];
            float dx = q == 0 ? -c : q == 1 ? s : q == 2 ? c : -s, dy = q == 0 ? -s : q == 1 ? -c : q == 2 ? s : c;
            float cx = q == 0 || q == 3 ? tile.x + radius : tile.x + tile.w - radius;
            float cy = q < 2 ? tile.y + radius : tile.y + tile.h - radius;
            inside[q * (ARC + 1) + i] = (Corner){cx + dx * (radius - 0.5f), cy + dy * (radius - 0.5f), 1};
            outside[q * (ARC + 1) + i] = (Corner){cx + dx * (radius + 0.5f), cy + dy * (radius + 0.5f), 0};
        }
}

static void draw_rounded(SDL_Renderer *r, const Image *image, float light, SDL_Rect tile, int radius) {
    Corner inside[EDGE], outside[EDGE];
    outline(tile, radius, inside, outside);
    SDL_BlendMode mode = SDL_BLENDMODE_NONE;
    SDL_GetTextureBlendMode(image->texture, &mode);
    bool premultiplied = mode != SDL_BLENDMODE_BLEND;
    draw_piece(r, image, light, inside, EDGE, premultiplied);
    if (mode == SDL_BLENDMODE_NONE) SDL_SetTextureBlendMode(image->texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    for (int i = 0; i < EDGE; i++) {
        int n = (i + 1) % EDGE;
        draw_piece(r, image, light, (Corner[]){inside[i], inside[n], outside[n], outside[i]}, 4, premultiplied);
    }
    if (mode == SDL_BLENDMODE_NONE) SDL_SetTextureBlendMode(image->texture, mode);
}

static SDL_FColor shade(const Op *op, Corner at) {
    float low = SDL_clamp((at.y - op->shape.y) / op->shape.h, 0.f, 1.f), out[4];
    for (int i = 0; i < 4; i++) {
        float a = op->color >> (24 - 8 * i) & 255, b = op->low >> (24 - 8 * i) & 255;
        out[i] = (a + (b - a) * low) / 255.f;
    }
    return (SDL_FColor){out[1], out[2], out[3], out[0] * at.a};
}

// A rounded box that runs from one colour at its top to another at its foot.
static void draw_slope(SDL_Renderer *r, const Op *op) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_Rect b = op->shape;
    SDL_Vertex v[2 * EDGE] = {0};
    if (!op->radius) {
        Corner box[4] = {{b.x, b.y, 1}, {b.x + b.w, b.y, 1}, {b.x + b.w, b.y + b.h, 1}, {b.x, b.y + b.h, 1}};
        for (int i = 0; i < 4; i++) v[i] = (SDL_Vertex){{box[i].x, box[i].y}, shade(op, box[i]), {0}};
        SDL_RenderGeometry(r, NULL, v, 4, (int[]){0, 1, 2, 0, 2, 3}, 6);
        return;
    }
    Corner inside[EDGE], outside[EDGE];
    outline(b, op->radius, inside, outside);
    int order[9 * EDGE], count = 0;
    for (int i = 0; i < EDGE; i++) {
        int n = (i + 1) % EDGE;
        v[i] = (SDL_Vertex){{inside[i].x, inside[i].y}, shade(op, inside[i]), {0}};
        v[EDGE + i] = (SDL_Vertex){{outside[i].x, outside[i].y}, shade(op, outside[i]), {0}};
        int more[9] = {0, i, n, i, n, EDGE + n, i, EDGE + n, EDGE + i};
        memcpy(order + count, more, sizeof more);
        count += 9;
    }
    SDL_RenderGeometry(r, NULL, v, 2 * EDGE, order, count);
}

static bool on_grid(SDL_FRect r) { return r.x == floorf(r.x) && r.y == floorf(r.y) && r.w == floorf(r.w) && r.h == floorf(r.h); }

static void draw_image(SDL_Renderer *r, const Op *op) {
    const Image *i = &op->image;
    // A picture shown at its own size needs one of its pixels for each of the screen's, not a mix of four.
    SDL_ScaleMode mode = SDL_SCALEMODE_LINEAR;
    SDL_GetTextureScaleMode(i->texture, &mode);
    bool exact = i->from.w == i->to.w && i->from.h == i->to.h && on_grid(i->from) && on_grid(i->to);
    if (exact) SDL_SetTextureScaleMode(i->texture, SDL_SCALEMODE_NEAREST);
    if (op->radius) draw_rounded(r, i, op->light / 255.f, op->shape, op->radius);
    else {
        SDL_SetTextureColorMod(i->texture, op->light, op->light, op->light);
        SDL_RenderTexture(r, i->texture, &i->from, &i->to);
        SDL_SetTextureColorMod(i->texture, 255, 255, 255);
    }
    if (exact) SDL_SetTextureScaleMode(i->texture, mode);
}

static void draw(const Op *op) {
    SDL_Renderer *r = scene.renderer;
    if (op->kind == FILL) {
        SDL_SetRenderDrawBlendMode(r, op->color >> 24 == 255 ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(r, op->color >> 16, op->color >> 8, op->color, op->color >> 24);
        SDL_RenderFillRect(r, &(SDL_FRect){op->box.x, op->box.y, op->box.w, op->box.h});
    } else if (op->kind == ROUND) {
        draw_round(r, op->shape, op->radius, op->color);
    } else if (op->kind == SYMBOL) {
        SDL_Texture *t = op->image.texture;
        SDL_SetTextureColorMod(t, op->color >> 16, op->color >> 8, op->color);
        SDL_SetTextureAlphaMod(t, op->color >> 24);
        SDL_RenderTexture(r, t, op->image.from.w > 0 ? &op->image.from : NULL, &op->image.to);
    } else if (op->kind == SHADOW) {
        draw_shadow(r, op);
    } else if (op->kind == SLOPE) {
        draw_slope(r, op);
    } else if (op->kind == TEXT) {
        TTF_SetTextColor(op->word->text, op->color >> 16, op->color >> 8, op->color, op->color >> 24);
        TTF_DrawRendererText(op->word->text, op->x, op->y);
    } else draw_image(r, op);
}

void scene_fill(SDL_Renderer *renderer, int x, int y, int w, int h, uint32_t argb) {
    if (w <= 0 || h <= 0) return;
    if (!scene.recording) {
        scene.renderer = renderer;
        draw(&(Op){.kind = FILL, .color = argb, .box = {x, y, w, h}});
        return;
    }
    argb = faded(argb);
    if (!(argb >> 24)) return;
    Op *op = add(FILL, (SDL_Rect){x, y, w, h});
    if (!op) return;
    op->color = argb;
    if (argb >> 24 == 255) op->solid = op->box;
    op->key = mix(mix(FILL + 1, &op->box, sizeof op->box), &argb, sizeof argb);
}

void scene_round(SDL_Renderer *r, int x, int y, int w, int h, int radius, uint32_t argb) {
    if (w <= 0 || h <= 0) return;
    radius = SDL_min(radius, SDL_min(w, h) / 2);
    if (radius <= 0) { scene_fill(r, x, y, w, h, argb); return; }
    SDL_Rect box = {x, y, w, h};
    if (!scene.recording) { draw_round(r, box, radius, argb); return; }
    uint32_t color = faded(argb);
    if (!(color >> 24)) return;
    Op *op = add(ROUND, box);
    if (!op) return;
    op->shape = box;
    op->radius = radius;
    op->color = color;
    SDL_Rect middle = {x, y + radius, w, h - 2 * radius};
    if (argb >> 24 == 255 && middle.h > 0) SDL_GetRectIntersection(&middle, &op->box, &op->body);
    if (color >> 24 == 255) op->solid = op->body;
    op->key = mix(mix(mix(ROUND + 1, &box, sizeof box), &radius, sizeof radius), &op->color, sizeof op->color);
}

// The shadow of a rounded box, spread px wide and faded to nothing.
void scene_shadow(SDL_Renderer *r, int x, int y, int w, int h, int radius, int spread, uint32_t argb) {
    if (w <= 0 || h <= 0 || spread < 1) return;
    spread = SDL_min(spread, 256);
    radius = SDL_clamp(radius, 1, SDL_min(256, SDL_max(1, SDL_min(w, h) / 2)));
    Op local = {0}, *op = &local;
    SDL_Rect shape = {x, y, w, h};
    uint32_t color = scene.recording ? faded(argb) : argb;
    if (!(color >> 24)) return;
    if (scene.recording) op = add(SHADOW, (SDL_Rect){x - spread, y - spread, w + 2 * spread, h + 2 * spread});
    if (!op) return;
    op->kind = SHADOW;
    op->shape = shape;
    op->radius = radius;
    op->spread = spread;
    op->color = color;
    op->key = mix(mix(mix(SHADOW + 1, &shape, sizeof shape), (int[]){radius, spread}, 2 * sizeof(int)), &color, sizeof color);
    if (!scene.recording) { scene.renderer = r; draw(op); }
}

static void quarter(SDL_Renderer *r, SDL_Texture *mask, int radius, int x, int y, int right, int low, uint32_t color) {
    Op local = {0}, *op = &local;
    SDL_Rect box = {x, y, radius, radius};
    if (scene.recording) op = add(SYMBOL, box);
    if (!op) return;
    op->kind = SYMBOL;
    op->image.texture = mask;
    op->image.from = (SDL_FRect){right * radius, low * radius, radius, radius};
    SDL_RectToFRect(&box, &op->image.to);
    op->color = color;
    op->key = mix(mix(mix(mix(SYMBOL + 1, &mask, sizeof mask), &op->image.from, sizeof op->image.from), &box, sizeof box), &color, sizeof color);
    if (!scene.recording) { scene.renderer = r; draw(op); }
}

void scene_slope(SDL_Renderer *r, int x, int y, int w, int h, int radius, uint32_t top, uint32_t low) {
    if (w <= 0 || h <= 0) return;
    if (top == low) { scene_round(r, x, y, w, h, radius, top); return; }
    Op local = {0}, *op = &local;
    SDL_Rect shape = {x, y, w, h};
    if (scene.recording) { top = faded(top); low = faded(low); }
    if (!(top >> 24) && !(low >> 24)) return;
    // The softened edge reaches half a pixel outside.
    if (scene.recording) op = add(SLOPE, radius ? (SDL_Rect){x - 1, y - 1, w + 2, h + 2} : shape);
    if (!op) return;
    op->kind = SLOPE;
    op->shape = shape;
    op->radius = SDL_clamp(radius, 0, SDL_min(w, h) / 2);
    op->color = top;
    op->low = low;
    op->key = mix(mix(SLOPE + 1, &shape, sizeof shape), (uint32_t[]){op->radius, top, low}, 3 * sizeof(uint32_t));
    if (!scene.recording) { scene.renderer = r; draw(op); }
}

// The outline of a rounded box, drawn inside its edge, lit from above: it runs from one colour to another over the first
// `reach` pixels. It is a few small operations and not one large one, so a rim that changes never redraws the window in it.
void scene_rim(SDL_Renderer *r, int x, int y, int w, int h, int radius, int thick, int reach, uint32_t top, uint32_t low) {
    if (w <= 0 || h <= 0 || thick < 1) return;
    radius = SDL_clamp(radius, 0, SDL_min(256, SDL_min(w, h) / 2));
    thick = SDL_min(thick, SDL_max(1, SDL_min(w, h) / 2));
    int k = SDL_max(radius, thick);
    if (w > 2 * k) {
        scene_fill(r, x + k, y, w - 2 * k, thick, top);
        scene_fill(r, x + k, y + h - thick, w - 2 * k, thick, low);
    }
    int side = h - 2 * k, slope = top == low ? 0 : SDL_clamp(reach - k, 0, side);
    for (int i = 0; i < 2 && side > 0; i++) {
        int at = i ? x + w - thick : x;
        scene_slope(r, at, y + k, thick, slope, 0, top, low);
        scene_fill(r, at, y + k + slope, thick, side - slope, low);
    }
    if (radius <= thick) {
        for (int i = 0; i < 4; i++)
            scene_fill(r, i % 2 ? x + w - k : x, i / 2 ? y + h - k : y, k, k, i / 2 ? low : top);
        return;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t color = i / 2 ? low : top;
        if (scene.recording) color = faded(color);
        SDL_Texture *mask = color >> 24 ? round_mask(r, radius, thick) : NULL;
        if (mask) quarter(r, mask, radius, i % 2 ? x + w - radius : x, i / 2 ? y + h - radius : y, i % 2, i / 2, color);
    }
}

// Icons are lines on a 48 unit grid, given as points. A byte above 250 starts something else:
// 255 a new line, 254 a circle (x, y, radius), 253 an arc (x, y, radius, from, to, clockwise from the right in steps
// of 5 degrees), 252 a rounded box (x, y, w, h, radius). The mask is kept apart from its colour and place.
static float to_line(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay;
    float t = SDL_clamp(((px - ax) * dx + (py - ay) * dy) / SDL_max(0.01f, dx * dx + dy * dy), 0.f, 1.f);
    return hypotf(px - ax - dx * t, py - ay - dy * t);
}

static float to_arc(float px, float py, const uint8_t *a) {
    float x = px - a[0], y = py - a[1], step = SDL_PI_F / 36;
    float turn = atan2f(y, x) / step - a[3];
    while (turn < 0) turn += 72;
    if (turn <= a[4] - a[3]) return fabsf(hypotf(x, y) - a[2]);
    float from = hypotf(x - a[2] * cosf(a[3] * step), y - a[2] * sinf(a[3] * step));
    return SDL_min(from, hypotf(x - a[2] * cosf(a[4] * step), y - a[2] * sinf(a[4] * step)));
}

static float to_box(float px, float py, const uint8_t *b) {
    float hw = b[2] / 2.f, hh = b[3] / 2.f, round = b[4];
    float dx = fabsf(px - b[0] - hw) - hw + round, dy = fabsf(py - b[1] - hh) - hh + round;
    return fabsf(hypotf(SDL_max(dx, 0.f), SDL_max(dy, 0.f)) + SDL_min(SDL_max(dx, dy), 0.f) - round);
}

static float to_path(float x, float y, const uint8_t *path, size_t len) {
    static const uint8_t wants[] = {[252 - 252] = 5, [253 - 252] = 5, [254 - 252] = 3, [255 - 252] = 0};
    float best = 1e6f;
    const uint8_t *last = NULL;
    for (size_t k = 0; k < len;) {
        if (path[k] >= 252) {
            uint8_t kind = path[k++], takes = wants[kind - 252];
            if (k + takes > len) break;
            const uint8_t *a = &path[k];
            if (kind == 254) best = SDL_min(best, fabsf(hypotf(x - a[0], y - a[1]) - a[2]));
            if (kind == 253) best = SDL_min(best, to_arc(x, y, a));
            if (kind == 252) best = SDL_min(best, to_box(x, y, a));
            k += takes;
            last = NULL;
            continue;
        }
        if (k + 2 > len) break;
        const uint8_t *at = &path[k];
        if (last) best = SDL_min(best, to_line(x, y, last[0], last[1], at[0], at[1]));
        last = at;
        k += 2;
    }
    return best;
}

// A path of one byte names one of the program's own pictures.
static SDL_Texture *stroke(SDL_Renderer *r, int side, const uint8_t *path, size_t len, uint64_t key) {
    for (Symbol *s = symbols; s; s = s->next)
        if (s->renderer == r && s->key == key && s->side == side && s->len == len && !memcmp(s->path, path, len))
            return s->texture;
    SDL_Surface *mask = len == 1 ? icon_surface(path[0], side) : SDL_CreateSurface(side, side, SDL_PIXELFORMAT_ARGB8888);
    if (!mask) return NULL;
    float scale = side / 48.f, pen = SDL_max(0.5f, 1.85f * scale);
    for (int y = 0; len > 1 && y < side; y++)
        for (int x = 0; x < side; x++)
            row_of(mask, y)[x] = white(0.5f + pen - scale * to_path((x + 0.5f) / scale, (y + 0.5f) / scale, path, len));
    SDL_Texture *texture = SDL_CreateTextureFromSurface(r, mask);
    SDL_DestroySurface(mask);
    if (!texture) return NULL;
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    Symbol *s = malloc(sizeof *s + len);
    if (!s) { SDL_DestroyTexture(texture); return NULL; }
    s->next = symbols;
    s->renderer = r;
    s->key = key;
    s->side = side;
    s->len = len;
    s->texture = texture;
    memcpy(s->path, path, len);
    symbols = s;
    return texture;
}

void scene_symbol(SDL_Renderer *r, int x, int y, int side, const uint8_t *path, size_t len, uint32_t rgb) {
    if (side < 1 || side > 128 || !path || !len) return;
    uint32_t color = scene.recording ? faded(rgb | 0xff000000) : (rgb | 0xff000000);
    if (!(color >> 24)) return;
    uint64_t key = mix(mix(0xcbf29ce484222325ull, &side, sizeof side), path, len);
    SDL_Texture *texture = stroke(r, side, path, len, key);
    if (!texture) return;
    SDL_Rect box = {x, y, side, side};
    Op local = {.kind = SYMBOL};
    Op *op = scene.recording ? add(SYMBOL, box) : &local;
    if (!op) return;
    op->image.texture = texture;
    SDL_RectToFRect(&box, &op->image.to);
    op->color = color;
    op->key = mix(mix(key, &box, sizeof box), &op->color, sizeof op->color);
    if (!scene.recording) { scene.renderer = r; draw(op); }
}

// A white picture tinted in one colour. It is painted again when its version is another one, and only where it lies.
void scene_tint(SDL_Renderer *r, SDL_Texture *texture, int x, int y, int w, int h, uint64_t version, uint32_t rgb) {
    uint32_t color = scene.recording ? faded(rgb | 0xff000000) : (rgb | 0xff000000);
    if (w < 1 || h < 1 || !(color >> 24)) return;
    SDL_Rect box = {x, y, w, h};
    Op local = {.kind = SYMBOL};
    Op *op = scene.recording ? add(SYMBOL, box) : &local;
    if (!op) return;
    op->image.texture = texture;
    SDL_RectToFRect(&box, &op->image.to);
    op->color = color;
    op->key = mix(mix(mix(mix(SYMBOL + 1, &texture, sizeof texture), &version, sizeof version), &box, sizeof box), &color, sizeof color);
    if (!scene.recording) { scene.renderer = r; draw(op); }
}

void scene_badge(SDL_Renderer *r, int which, int x, int y, int side) {
    scene_symbol(r, x, y, side, &(uint8_t){which}, 1, 0xffffff);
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
    rgb = faded(rgb | 0xff000000);
    if (!(rgb >> 24)) return;
    int over = w->h / 2;
    Op *op = add(TEXT, (SDL_Rect){x - over, y - over, w->w + 2 * over, w->h + 2 * over});
    if (!op) return;
    op->word = w;
    op->x = x;
    op->y = y;
    op->color = rgb;
    op->key = mix(mix(mix(TEXT + 1, &w->hash, sizeof w->hash), (int[]){x, y}, 2 * sizeof(int)), &rgb, sizeof rgb);
}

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
    op->light = light;
    op->clipped = scene.clipped;
    op->clip = scene.clip;
    op->version = image->version;
    if (scene.clipped && scene.corner) {
        op->radius = scene.corner;
        op->shape = scene.clip;
    }
    SDL_BlendMode mode;
    bool opaque = SDL_GetTextureBlendMode(image->texture, &mode) && mode == SDL_BLENDMODE_NONE;
    SDL_Rect solid = whole(opaque ? image->to : image->solid, true);
    if (op->radius) {
        SDL_Rect middle = {op->clip.x, op->clip.y + op->radius, op->clip.w, op->clip.h - 2 * op->radius};
        // SDL's own software renderer blends a cut picture even when it is opaque, so there it hides nothing.
        if (scene.blends || !SDL_GetRectIntersection(&solid, &middle, &solid)) solid = (SDL_Rect){0};
    }
    SDL_GetRectIntersection(&solid, &op->box, &op->solid);
    op->key = mix(mix(IMAGE + 1, &image->id, sizeof image->id), &image->from, 2 * sizeof image->from);
    op->key = mix(mix(op->key, &op->box, sizeof op->box), &op->solid, sizeof op->solid);
    op->key = mix(mix(op->key, &op->radius, sizeof op->radius), &op->light, 1);
}

// Pictures drawn until the next scene_clip are cut to this box with rounded corners.
void scene_clip_round(const SDL_Rect *clip, int radius) {
    scene_clip(clip);
    scene.corner = SDL_clamp(radius, 0, SDL_min(clip->w, clip->h) / 2);
}

void scene_clip(const SDL_Rect *clip) {
    scene.corner = 0;
    scene.clipped = clip;
    if (clip) scene.clip = *clip;
}

void scene_begin(SDL_Renderer *renderer, int slot, int w, int h) {
    scene.renderer = renderer;
    scene.recording = true;
    const char *name = SDL_GetRendererName(renderer);
    scene.blends = name && !strcmp(name, SDL_SOFTWARE_RENDERER);
    scene.clipped = false;
    scene.corner = 0;
    scene.slot = slot;
    scene.all = (SDL_Rect){0, 0, w, h};
    scene.now.count = 0;
    scene.drawn.count = 0;
    opacity = light = 255;
}

void scene_forget(int slot) {
    for (int i = 0; i < SCREENS; i++) if (slot < 0 || slot == i) scene.lost[i] = true;
}

static void compare(const Op *was, const Op *is, Area *to) {
    if (is->version == was->version) return;
    SDL_FRect c = is->image.changed, from = is->image.from, on = is->image.to;
    if (is->image.since != was->version) { area_add(to, is->box); return; }
    if (c.w <= 0 || c.h <= 0) return;
    float x = on.w / from.w, y = on.h / from.h;
    int more = x == 1 && y == 1 ? 0 : (int)ceilf(SDL_max(SDL_max(x, y), 1)) + 1;
    SDL_Rect r = whole((SDL_FRect){on.x + (c.x - from.x) * x, on.y + (c.y - from.y) * y, c.w * x, c.h * y}, false);
    r = (SDL_Rect){r.x - more, r.y - more, r.w + 2 * more, r.h + 2 * more};
    if (SDL_GetRectIntersection(&r, &is->box, &r)) area_add(to, r);
}

#define COVERS 32
#define PIECES 12
#define WORTH 4096

// Cuts a hole out of some boxes. Leaves them as they were when that would make too many of them.
static int without(SDL_Rect *boxes, int count, SDL_Rect hole) {
    SDL_Rect out[PIECES], rest[4];
    int n = 0;
    for (int i = 0; i < count; i++) {
        int more = around(boxes[i], hole, rest);
        if (n + more > PIECES) return count;
        memcpy(out + n, rest, more * sizeof *rest);
        n += more;
    }
    memcpy(boxes, out, n * sizeof *out);
    return n;
}

// Marks where one operation showed. What a later one covers was never seen.
static void add_seen(Area *to, const List *l, const Op *op) {
    SDL_Rect left[PIECES] = {op->box};
    int pieces = 1;
    if (size(op->box) >= WORTH)
        for (const Op *o = op + 1; o < l->ops + l->count && pieces; o++)
            if (size(o->solid) >= WORTH && SDL_HasRectIntersection(&o->solid, &op->box)) pieces = without(left, pieces, o->solid);
    for (int i = 0; i < pieces; i++) area_add(to, left[i]);
}

#define TABLE (1 << 18)

static Area difference(const List *was, const List *is) {
    Area out = {0};
    const Op *a = was->ops, *b = is->ops;
    int n = was->count, m = is->count;
    while (n && m && a->key == b->key) { compare(a++, b++, &out); n--; m--; }
    while (n && m && a[n - 1].key == b[m - 1].key) { n--; m--; compare(&a[n], &b[m], &out); }
    static uint16_t *best;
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
            else if (best[(i + 1) * row + j] >= best[i * row + j + 1]) add_seen(&out, was, &a[i++]);
            else add_seen(&out, is, &b[j++]);
        }
        a += i; b += j; n -= i; m -= j;
    }
    while (n--) add_seen(&out, was, a++);
    while (m--) add_seen(&out, is, b++);
    return out;
}

static bool plain;

static void redraw(SDL_Rect part) {
    const List *l = &scene.now;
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
    static SDL_Rect cover[COVERS];
    static int from[COVERS];
    int covers = 0;
    for (int i = l->count - 1; !plain && i > first && covers < COVERS; i--) {
        SDL_Rect in;
        if (!SDL_GetRectIntersection(&l->ops[i].solid, &part, &in) || size(in) < WORTH) continue;
        cover[covers] = in;
        from[covers++] = i;
    }
    for (int i = first; i < l->count; i++) {
        const Op *op = &l->ops[i];
        SDL_Rect left[PIECES];
        if (!SDL_GetRectIntersection(&op->box, &part, &left[0])) continue;
        if (op->clipped && !SDL_GetRectIntersection(&op->clip, &left[0], &left[0])) continue;
        // What a later operation covers is never seen, so it isn't painted either.
        int pieces = 1;
        // A shadow falls around what casts it and not under it, also while both fade.
        if (op->kind == SHADOW && i + 1 < l->count && op[1].body.w > 0) pieces = without(left, pieces, op[1].body);
        if (size(left[0]) >= WORTH) for (int k = 0; k < covers && from[k] > i && pieces; k++) pieces = without(left, pieces, cover[k]);
        for (int k = 0; k < pieces; k++) {
            SDL_SetRenderClipRect(scene.renderer, &left[k]);
            draw(op);
        }
    }
}

static void verify(void) {
    static uint64_t frames;
    SDL_Surface *part = SDL_RenderReadPixels(scene.renderer, NULL);
    plain = true;
    redraw(scene.all);
    plain = false;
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
    opacity = light = 255;
    sweep();
}

const Area *scene_end(void) {
    if (!scene.recording) return &scene.drawn;
    scene.recording = false;
    opacity = light = 255;
    List *before = &scene.before[scene.slot];
    if (scene.lost[scene.slot]) scene.drawn = (Area){1, {scene.all}};
    else scene.drawn = difference(before, &scene.now);
    scene.lost[scene.slot] = false;
    int64_t total = 0;
    for (int i = 0; i < scene.drawn.count; i++) total += size(scene.drawn.rects[i]);
    if (total > size(scene.all) / 16 * 15) scene.drawn = (Area){1, {scene.all}};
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

void scene_picture(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_FRect *from, const SDL_FRect *to) {
    scene_image(renderer, &(Image){.texture = texture, .from = *from, .to = *to, .id = (uintptr_t)texture | 1ull << 63});
}

// A photograph with rounded corners.
void scene_photo(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_FRect *from, const SDL_FRect *to, int radius) {
    SDL_Rect tile = whole(*to, false);
    radius = SDL_clamp(radius, 0, SDL_min(tile.w, tile.h) / 2);
    Image image = {.texture = texture, .from = *from, .to = *to, .id = (uintptr_t)texture | 1ull << 63};
    if (!scene.recording) {
        if (radius) draw_rounded(renderer, &image, 1, tile, radius);
        else scene_image(renderer, &image);
        return;
    }
    bool clipped = scene.clipped;
    int corner = scene.corner;
    SDL_Rect clip = scene.clip;
    scene_clip_round(&tile, radius);
    scene_image(renderer, &image);
    scene.clipped = clipped;
    scene.corner = corner;
    scene.clip = clip;
}

void scene_free_texture(SDL_Texture *texture) {
    SDL_DestroyTexture(texture);
    scene_forget(-1);
}
