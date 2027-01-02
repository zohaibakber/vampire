#include "output.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "dmabuf.h"
#include "kms.h"
#include "scene.h"
#include "session.h"

typedef struct {
    bool connected, on, stale, painted, fresh;
    Connector plug;
    int w, h;
    struct drm_mode_modeinfo mode;
    uint64_t landed, drawn;
    SDL_Texture *frame;
    SDL_Window *window;
    Head *head;
    int fence;
    bool pointed, trouble;
    bool direct, changing;
    DmaBuf *shown, *next;
    uint64_t version, prefers;
} Screen;

static struct {
    enum { WINDOW, TEST, KMS } kind;
    SDL_Window *window;
    SDL_Renderer *renderer;
    Screen screens[SCREENS];
    int painting, cursor_slot, cursor_x, cursor_y;
    CursorLook cursor;
    uint64_t cursor_picture;
    bool cursor_dirty[SCREENS];
    const char *file;
    struct timespec changed;
    bool lid;
} out = {.cursor_slot = -1, .cursor_picture = 1};

bool out_start(SDL_Window *window, SDL_Renderer *renderer) {
    out.window = window;
    out.renderer = renderer;
    const char *driver = SDL_GetCurrentVideoDriver();
    if (driver && !strcmp(driver, "kmsdrm")) {
        SDL_PropertiesID props = SDL_GetWindowProperties(window);
        int fd = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_KMSDRM_DRM_FD_NUMBER, -1);
        struct gbm_device *gbm = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_KMSDRM_GBM_DEVICE_POINTER, NULL);
        out.kind = KMS;
        if (fd < 0 || !gbm) return SDL_SetError("no DRM device");
        kms_start(fd, gbm, renderer);
    } else if ((out.file = SDL_getenv("VAMPIRE_TEST_DISPLAYS"))) {
        out.kind = TEST;
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    }
    return true;
}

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
static void area_add(Area *a, SDL_Rect r) {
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

static void release(Screen *s);

static void forget(Screen *s) {
    release(s);
    if (s->window == out.window) SDL_HideWindow(s->window);
    else if (s->window) SDL_DestroyWindow(s->window);
    *s = (Screen){0};
}

static Screen *slot_for(int card, uint32_t id, const char *name, bool *seen) {
    Screen *s = NULL;
    for (int i = 0; i < SCREENS && !s; i++) {
        Screen *k = &out.screens[i];
        if (k->connected && k->plug.card == card && k->plug.id == id && !strcmp(k->plug.name, name)) s = k;
    }
    for (int i = 0; i < SCREENS && !s; i++)
        if (!out.screens[i].connected) s = &out.screens[i];
    if (s) seen[s - out.screens] = s->connected = true;
    return s;
}

static void found(const Connector *c, void *seen) {
    Screen *s = slot_for(c->card, c->id, c->name, seen);
    if (s) s->plug = *c;
}

static Screen *named(const char *name, bool *seen) {
    Screen *s = slot_for(0, 0, name, seen);
    if (s) snprintf(s->plug.name, sizeof s->plug.name, "%s", name);
    return s;
}

static void sized(Screen *s, bool also, int w, int h, int hz, int mm_w, int mm_h) {
    if (!also) s->plug.count = 0;
    if (s->plug.count == MODES) return;
    if (hz <= 0) hz = 60;
    s->plug.modes[s->plug.count++] = (struct drm_mode_modeinfo){
        .hdisplay = w, .vdisplay = h, .htotal = w, .vtotal = h,
        .clock = (uint32_t)(((uint64_t)w * (uint64_t)h * (uint64_t)hz + 500) / 1000),
        .type = also ? 0 : DRM_MODE_TYPE_PREFERRED,
    };
    if (!also || mm_w) s->plug.mm_w = mm_w ? mm_w : w * 254 / 960;
    if (!also || mm_h) s->plug.mm_h = mm_h ? mm_h : h * 254 / 960;
}

#define TEST_LIMIT 8192
static void scan_test(bool *seen) {
    FILE *f = fopen(out.file, "r");
    char line[128], name[32], spec[48];
    out.lid = false;
    while (f && fgets(line, sizeof line, f)) {
        int w = 0, h = 0, hz = 60, mm_w = 0, mm_h = 0;
        if (!strncmp(line, "lid closed", 10)) out.lid = true;
        else if (sscanf(line, "%31s %47s %dx%d", name, spec, &mm_w, &mm_h) >= 2 &&
                 sscanf(spec, "%dx%d@%d", &w, &h, &hz) >= 2 && w > 0 && h > 0) {
            bool before[SCREENS];
            memcpy(before, seen, sizeof before);
            Screen *s = named(name, seen);
            if (s) sized(s, before[s - out.screens], SDL_min(w, TEST_LIMIT + 1), SDL_min(h, TEST_LIMIT), hz, mm_w, mm_h);
        }
    }
    if (f) fclose(f);
}

void out_scan(void) {
    bool seen[SCREENS] = {false};
    if (out.kind == KMS) kms_scan(found, seen);
    else if (out.kind == TEST) scan_test(seen);
    else {
        int w = 0, h = 0;
        Screen *s = SDL_GetRenderOutputSize(out.renderer, &w, &h) ? named("Vampire-1", seen) : NULL;
        if (s) sized(s, false, w, h, 60, 0, 0);
    }
    for (int i = 0; i < SCREENS; i++)
        if (!seen[i] && out.screens[i].connected) forget(&out.screens[i]);
    if (out.kind == KMS) kms_close_gone();
}

bool out_changed(void) {
    struct stat st;
    if (out.kind != TEST || stat(out.file, &st)) return false;
    bool changed = st.st_mtim.tv_sec != out.changed.tv_sec || st.st_mtim.tv_nsec != out.changed.tv_nsec;
    out.changed = st.st_mtim;
    return changed;
}

bool out_lid_closed(void) { return out.kind == TEST ? out.lid : session_lid_closed(); }

static Screen *at(int slot) {
    return slot >= 0 && slot < SCREENS && out.screens[slot].connected ? &out.screens[slot] : NULL;
}

const char *out_name(int slot) { return at(slot) ? out.screens[slot].plug.name : ""; }

size_t out_edid(int slot, uint8_t *to, size_t len) {
    Screen *s = at(slot);
    size_t n = s ? SDL_min(s->plug.edid_size, len) : 0;
    if (n) memcpy(to, s->plug.edid, n);
    return n;
}

void out_physical(int slot, int *mm_w, int *mm_h) {
    Screen *s = at(slot);
    *mm_w = s ? s->plug.mm_w : 0;
    *mm_h = s ? s->plug.mm_h : 0;
}

static int refresh(const struct drm_mode_modeinfo *m) {
    uint64_t total = (uint64_t)m->htotal * m->vtotal * (m->flags & DRM_MODE_FLAG_DBLSCAN ? 2 : 1);
    return total ? (int)(m->clock * 1000000ull * (m->flags & DRM_MODE_FLAG_INTERLACE ? 2 : 1) / total) : 60000;
}
static uint64_t period(const Screen *s) { return 1000000000000ull / SDL_max(refresh(&s->mode), 1000); }

bool out_mode(int slot, int i, int *w, int *h, int *mhz, bool *preferred) {
    Screen *s = at(slot);
    if (!s || i < 0 || i >= s->plug.count) return false;
    const struct drm_mode_modeinfo *m = &s->plug.modes[i];
    *w = m->hdisplay;
    *h = m->vdisplay;
    *mhz = refresh(m);
    *preferred = m->type & DRM_MODE_TYPE_PREFERRED;
    return true;
}

static void settle(Screen *s) {
    if (s->fence >= 0) {
        s->drawn = dmabuf_fence_time(s->fence);
        close(s->fence);
    }
    s->fence = -1;
    if (!s->changing) return;
    if (s->shown) dmabuf_drop(s->shown);
    s->shown = s->next;
    s->next = NULL;
    s->changing = false;
}

static void release(Screen *s) {
    if (s->head) {
        kms_dark(s->head);
        settle(s);
        s->changing = true;
        settle(s);
    }
    if (s->prefers) vp_prefer(s->prefers, -1);
    s->prefers = 0;
    SDL_DestroyTexture(s->frame);
    s->frame = NULL;
    s->head = NULL;
    s->on = s->painted = s->direct = false;
}

bool out_enable(int slot, int mode, int x, int y) {
    Screen *s = at(slot);
    if (!s || mode < 0 || mode >= s->plug.count) return false;
    int w = s->plug.modes[mode].hdisplay, h = s->plug.modes[mode].vdisplay;
    bool same = s->on && !s->plug.failed && s->w == w && s->h == h && !memcmp(&s->mode, &s->plug.modes[mode], sizeof s->mode);
    int px = 0, py = 0;
    if (same && s->window) SDL_GetWindowPosition(s->window, &px, &py);
    if (out.kind == TEST && !(same && px == x && py == y)) {
        if (!s->window) {
            bool mine = true;
            for (int k = 0; k < SCREENS; k++) mine &= out.screens[k].window != out.window;
            s->window = mine ? out.window : SDL_CreateWindow(s->plug.name, w, h, 0);
            if (!s->window) return false;
            SDL_SetWindowResizable(s->window, false);
        }
        SDL_SetWindowMinimumSize(s->window, 1, 1);
        SDL_SetWindowSize(s->window, w, h);
        SDL_SetWindowPosition(s->window, x, y);
        SDL_ShowWindow(s->window);
        SDL_SyncWindow(s->window);
    }
    if (same) return true;
    release(s);
    s->w = w;
    s->h = h;
    s->mode = s->plug.modes[mode];
    s->fence = -1;
    s->frame = SDL_CreateTexture(out.renderer, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_TARGET, w, h);
    bool ok = s->frame && (out.kind != TEST || w <= TEST_LIMIT);
    if (out.kind == KMS) ok = ok && (s->head = kms_light(slot, &s->plug, &s->mode));
    if (!ok) {
        fprintf(stderr, "Vampire: cannot drive %s at %dx%d\n", s->plug.name, w, h);
        release(s);
        return false;
    }
    for (int i = 0; s->head && i < 2; i++) area_add(&s->head->buffers[i].stale, (SDL_Rect){0, 0, w, h});
    s->fresh = true;
    s->plug.failed = false;
    return s->on = true;
}

void out_disable(int slot) {
    Screen *s = at(slot);
    if (!s) return;
    if (out.kind == KMS && !s->on) kms_blank(&s->plug);
    release(s);
    if (s->window) SDL_HideWindow(s->window);
}

static float arrow_scale(const Screen *s) { return s->h > 1200 ? s->h / 1080.f : 1.f; }

static SDL_Rect arrow_box(float scale) { return (SDL_Rect){-1, -1, 12 * scale + 4, 20 * scale + 4}; }

static SDL_Rect draw_arrow(float scale, float x, float y) {
    static const SDL_FPoint shape[] = {{0, 0}, {0, 17}, {4, 13}, {7, 20}, {10, 19}, {7, 12}, {12, 12}};
    static const int fill[] = {0, 1, 2, 0, 2, 5, 0, 5, 6, 2, 3, 4, 2, 4, 5};
    SDL_Vertex vertices[SDL_arraysize(shape)];
    SDL_FPoint outline[SDL_arraysize(shape) + 1];
    for (size_t i = 0; i < SDL_arraysize(shape); i++) {
        outline[i] = (SDL_FPoint){x + shape[i].x * scale, y + shape[i].y * scale};
        vertices[i] = (SDL_Vertex){outline[i], {1, 1, 1, 1}, {0, 0}};
    }
    outline[SDL_arraysize(shape)] = outline[0];
    SDL_RenderGeometry(out.renderer, NULL, vertices, SDL_arraysize(vertices), fill, SDL_arraysize(fill));
    SDL_SetRenderDrawColor(out.renderer, 0, 0, 0, 255);
    SDL_RenderLines(out.renderer, outline, SDL_arraysize(outline));
    SDL_Rect box = arrow_box(scale);
    return (SDL_Rect){x + box.x, y + box.y, box.w, box.h};
}

static bool draw_picture(Screen *s, int w, int h) {
    static SDL_Texture *sheet;
    bool arrow = out.cursor == CURSOR_ARROW;
    SDL_Rect box = arrow ? arrow_box(arrow_scale(s)) : vp_cursor_box();
    if (box.w > w || box.h > h) return false;
    if (!sheet || sheet->w != w || sheet->h != h) {
        SDL_DestroyTexture(sheet);
        sheet = SDL_CreateTexture(out.renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, w, h);
    }
    SDL_Texture *before = SDL_GetRenderTarget(out.renderer);
    if (!sheet || !SDL_SetRenderTarget(out.renderer, sheet)) return false;
    SDL_SetRenderDrawColor(out.renderer, 0, 0, 0, 0);
    SDL_RenderClear(out.renderer);
    if (arrow) draw_arrow(arrow_scale(s), -box.x, -box.y);
    else vp_draw_cursor(s - out.screens, -box.x, -box.y);
    SDL_Surface *picture = SDL_RenderReadPixels(out.renderer, NULL);
    bool ok = picture && kms_pointer_picture(s->head, picture, -box.x, -box.y);
    SDL_DestroySurface(picture);
    SDL_SetRenderTarget(out.renderer, before);
    return ok;
}

static bool point(Screen *s) {
    Head *h = s->head;
    int width, height;
    bool here = s - out.screens == out.cursor_slot && out.cursor != CURSOR_HIDDEN;
    bool plane = here && kms_pointer(h, &width, &height);
    if (plane && h->picture != out.cursor_picture) {
        plane = draw_picture(s, width, height);
        if (plane) h->picture = out.cursor_picture;
    }
    kms_point(h, plane, out.cursor_x, out.cursor_y);
    return plane || !here;
}

static void put_on(Screen *s, DmaBuf *b) {
    if (b) dmabuf_hold(b);
    s->next = b;
    s->direct = b;
    s->changing = true;
    if (!s->head->flipping) settle(s);
}

static bool attempt(Screen *s, bool fence) {
    Head *h = s->head;
    Buffer *b = &h->buffers[h->back], *front = &h->buffers[h->back ^ 1];
    SDL_Renderer *r = out.renderer;
    Commit c = {.fence = -1};
    bool plane = point(s);
    Area changed = front->stale;
    area_add(&changed, front->cursor);
    bool draw = changed.count || !plane || h->modeset || !h->atomic;
    if (draw) {
        Area parts = b->stale;
        area_add(&parts, b->cursor);
        SDL_SetRenderTarget(r, b->texture);
        for (int i = 0; i < parts.count; i++) {
            SDL_FRect part;
            SDL_RectToFRect(&parts.rects[i], &part);
            SDL_RenderTexture(r, s->frame, &part, &part);
        }
        b->stale.count = 0;
        b->cursor = plane ? (SDL_Rect){0}
                  : out.cursor == CURSOR_CLIENT ? vp_draw_cursor(s - out.screens, out.cursor_x, out.cursor_y)
                  : draw_arrow(arrow_scale(s), out.cursor_x, out.cursor_y);
        SDL_GetRectIntersection(&b->cursor, &(SDL_Rect){0, 0, s->w, s->h}, &b->cursor);
        area_add(&parts, b->cursor);
        area_add(&changed, b->cursor);
        if (b->pixels) kms_copy(h, b, &parts);
        else if (fence) c.fence = dmabuf_fence(r);
        if (!b->pixels && c.fence < 0) dmabuf_wait(r);
        c.fb = b->fb;
        c.changed = &changed;
    }
    SDL_SetRenderTarget(r, NULL);
    if (!kms_show(h, &c)) {
        int error = errno;
        if (c.fence >= 0) close(c.fence);
        errno = error;
        return false;
    }
    s->fence = c.fence;
    s->drawn = 0;
    if (draw) {
        h->back ^= 1;
        put_on(s, NULL);
    }
    return true;
}

static void compose(Screen *s) {
    Head *h = s->head;
    if (!session_active()) return;
    bool fence = kms_waits(h), cleared = s->trouble;
    int tries = 0;
    for (; !attempt(s, fence); tries++) {
        if (errno == EACCES || errno == EPERM) { h->modeset = true; return; }
        if (fence && errno != EBUSY) fence = false;
        else if (!h->modeset) h->modeset = true;
        else if (!cleared) {
            cleared = true;
            kms_clear(h);
            for (int i = 0; i < SCREENS; i++)
                if (out.screens[i].head && out.screens[i].head->modeset) vp_cursor_moved(i, i);
        } else if (h->cursor.id) kms_no_pointer(h);
        else {
            if (!s->trouble) fprintf(stderr, "Vampire: cannot show anything on %s: %s\n", s->plug.name, strerror(errno));
            s->trouble = true;
            return;
        }
    }
    if (tries == 1 && !fence) kms_no_fences(h);
    s->trouble = false;
    out.cursor_dirty[s - out.screens] = false;
    if (!h->flipping) s->landed = out_now();
}

uint64_t out_prefers(int slot) { return at(slot) ? at(slot)->prefers : 0; }

// `only` is the picture that fills the screen, if it has a buffer of its own, and `covered` says whether the one it last preferred
// still does.
bool out_direct(int slot, const Image *only, bool covered) {
    Screen *s = at(slot);
    if (!s || !s->on || out.kind != KMS) return false;
    const Image *i = only->buffer ? only : NULL;
    if (s->prefers && (i ? i->id != s->prefers : !covered)) {
        vp_prefer(s->prefers, -1);
        s->prefers = 0;
    }
    if (!i) return false;
    if (!s->prefers) vp_prefer(s->prefers = i->id, slot);
    int w, h;
    dmabuf_size(i->buffer, &w, &h);
    if (w != s->w || h != s->h || i->from.x || i->from.y || i->from.w != w || i->from.h != h ||
        !s->pointed || s->head->modeset || !session_active()) return false;
    Commit c = {.fence = -1};
    Area changed = {0};
    bool news = !s->direct || i->buffer != s->shown || i->version != s->version;
    if (news) {
        c.fb = dmabuf_framebuffer(i->buffer, slot);
        c.test = !s->direct;
        if (!c.fb || (c.test && !kms_show(s->head, &c))) return false;
        c.test = false;
        if (s->direct && i->since == s->version) {
            area_add(&changed, (SDL_Rect){i->changed.x, i->changed.y, i->changed.w, i->changed.h});
            c.changed = &changed;
        }
    }
    if ((news || out.cursor_dirty[slot] || present_waiting(slot)) && !kms_show(s->head, &c)) return false;
    if (news) put_on(s, i->buffer);
    s->version = i->version;
    s->drawn = 0;
    out.cursor_dirty[slot] = false;
    return true;
}

// `fresh` says that the screen's picture holds nothing of the frame before.
bool out_begin(int slot, bool *fresh) {
    Screen *s = at(slot);
    if (!s || !s->on) return false;
    out.painting = slot;
    if (out.kind != KMS) s->landed = out_now();
    s->pointed = s->head && point(s);
    if (!SDL_SetRenderTarget(out.renderer, s->frame)) return false;
    *fresh = s->fresh;
    s->fresh = false;
    return true;
}

int out_painting(void) { return out.painting; }

// A client's pointer is part of the frame where no plane of the screen shows it.
bool out_draws_cursor(int slot) {
    Screen *s = at(slot);
    if (!s || !s->on || out.kind == KMS || out.cursor != CURSOR_CLIENT || slot != out.cursor_slot) return false;
    vp_show_cursor(slot, out.cursor_x, out.cursor_y);
    return true;
}

static bool show_window(Screen *s) {
    SDL_Renderer *r = out.renderer;
    if (out.kind == WINDOW || s->window == out.window) {
        SDL_SetRenderTarget(r, NULL);
        SDL_RenderTexture(r, s->frame, NULL, NULL);
        return SDL_RenderPresent(r);
    }
    SDL_Surface *picture = SDL_RenderReadPixels(r, NULL);
    SDL_Surface *to = SDL_GetWindowSurface(s->window);
    bool ok = picture && to && SDL_BlitSurface(picture, NULL, to, NULL) && SDL_UpdateWindowSurface(s->window);
    SDL_DestroySurface(picture);
    SDL_SetRenderTarget(r, NULL);
    return ok;
}

bool out_end(int slot, bool direct, const SDL_Rect *changed, int count) {
    Screen *s = at(slot);
    if (!s || !s->on) return true;
    for (int i = 0; s->head && i < count; i++)
        for (int k = 0; k < 2; k++) area_add(&s->head->buffers[k].stale, changed[i]);
    bool news = count || !s->painted;
    s->stale = false;
    s->painted = true;
    if (direct) SDL_SetRenderTarget(out.renderer, NULL);
    else if (out.kind == KMS) {
        if (news || s->head->modeset || out.cursor_dirty[slot] || present_waiting(slot)) compose(s);
        else SDL_SetRenderTarget(out.renderer, NULL);
    } else if (!news) SDL_SetRenderTarget(out.renderer, NULL);
    else if (!show_window(s) && out.kind == WINDOW) return s->painted = false;
    if (!out_flipping(slot)) vp_landed(slot, (Landing){.at = out_now()});
    return true;
}

uint64_t out_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

bool out_flipping(int slot) { return at(slot) && at(slot)->head && at(slot)->head->flipping; }
uint64_t out_landed(int slot) { return at(slot) ? at(slot)->landed : 0; }
uint64_t out_drawn(int slot) { return at(slot) ? at(slot)->drawn : 0; }
bool out_synced(void) { return out.kind == KMS; }

bool out_ready(int slot) {
    Screen *s = at(slot);
    return s && s->on && !out_flipping(slot) && (out.kind != KMS || session_active());
}

bool out_shown(void) {
    for (int i = 0; i < SCREENS; i++) {
        const Screen *s = &out.screens[i];
        if (!s->on || (out.kind == KMS && !session_active())) continue;
        if (!s->painted || s->stale || (s->head && (s->head->flipping || s->head->modeset))) return false;
    }
    return true;
}

void out_cursor_look(CursorLook look) {
    if (look == out.cursor && look != CURSOR_CLIENT) return;
    out.cursor = look;
    out.cursor_picture++;
    if (out.kind != KMS) {
        if (look == CURSOR_ARROW) SDL_ShowCursor();
        else SDL_HideCursor();
        if (out.cursor_slot >= 0) vp_cursor_moved(out.cursor_slot, out.cursor_slot);
    } else if (out.cursor_slot >= 0) out.cursor_dirty[out.cursor_slot] = true;
}

void out_cursor(int slot, int x, int y) {
    if (slot < 0 || slot >= SCREENS || (slot == out.cursor_slot && x == out.cursor_x && y == out.cursor_y)) return;
    if (out.cursor_slot >= 0) out.cursor_dirty[out.cursor_slot] = true;
    out.cursor_dirty[slot] = true;
    if (out.cursor == CURSOR_CLIENT && out.kind != KMS) vp_cursor_moved(out.cursor_slot, slot);
    out.cursor_slot = slot;
    out.cursor_x = x;
    out.cursor_y = y;
}

void out_bounds(int w, int h) { session_bounds(w, h); }

int out_window_slot(SDL_WindowID window) {
    for (int i = 0; i < SCREENS; i++)
        if (out.screens[i].window && SDL_GetWindowID(out.screens[i].window) == window) return i;
    for (int i = 0; i < SCREENS; i++)
        if (out.screens[i].connected) return i;
    return 0;
}

void out_tick(void) {
    if (out.kind != KMS) return;
    if (session_take_stale())
        for (int i = 0; i < SCREENS; i++) out.screens[i].stale = true;
    if (session_take_remodeset())
        for (int i = 0; i < SCREENS; i++) {
            Screen *s = &out.screens[i];
            if (!s->head) continue;
            s->head->modeset = true;
            s->head->flipping = false;
            settle(s);
        }
    unsigned slots = session_take_flips();
    for (int i = 0; i < SCREENS; i++) {
        Screen *s = &out.screens[i];
        if (!(slots & (1u << i)) || !out_flipping(i)) continue;
        uint32_t flip;
        Landing l = {.period = period(s)};
        l.at = session_flip(i, &flip, &l.sequence);
        if (flip != s->head->flip) continue;
        s->head->flipping = false;
        settle(s);
        l.direct = s->shown;
        l.vsync = l.at;
        if (!l.at) l.at = out_now();
        s->landed = l.at;
        vp_landed(i, l);
    }
}

bool out_moved(int slot) {
    Screen *s = at(slot);
    return s && s->head && out.cursor_dirty[slot] && s->painted && !s->stale && !s->head->modeset;
}
void out_point(int slot) {
    Screen *s = at(slot);
    if (!s->direct) { compose(s); return; }
    if (point(s) && kms_show(s->head, &(Commit){.fence = -1})) out.cursor_dirty[slot] = false;
    else vp_cursor_moved(slot, slot);
}

bool out_takes(int slot, uint32_t fourcc, uint64_t modifier) {
    Screen *s = at(slot);
    return s && s->head && kms_takes(s->head, fourcc, modifier);
}

bool out_covered(int w, int h) {
    for (int i = 0; i < SCREENS; i++)
        if (out.screens[i].head && out.screens[i].w == w && out.screens[i].h == h) return true;
    return false;
}

void out_stop(void) {
    for (int i = 0; i < SCREENS; i++) forget(&out.screens[i]);
    if (out.kind == KMS) kms_stop();
}
