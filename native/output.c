// The displays that are plugged in, and getting each one's painted frame onto it.
// SDL renders, into one texture per display. On a VT Vampire drives KMS itself: SDL's
// kmsdrm backend never notices a display coming or going and can only scan out one.
// In a window the window is the one display; tests can ask for several.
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
    bool connected, on, stale, painted;
    Connector plug;
    int w, h;
    struct drm_mode_modeinfo mode;
    uint64_t landed, drawn; // when its last frame did, and when the GPU was done with it
    SDL_Texture *frame;
    SDL_Window *window; // tests only
    // KMS
    Head *head;
    int fence;             // of the frame on its way, or -1
    bool pointed, trouble; // the pointer needs no drawing; showing a frame failed, which was said
    // An app that fills the display can have its own buffers put there.
    bool direct, changing;
    DmaBuf *shown, *next; // held for as long as the display reads them
    uint64_t version, prefers; // of the app's content; the surface that was asked for fitting buffers
} Screen;

static struct {
    enum { WINDOW, TEST, KMS } kind;
    SDL_Window *window;
    SDL_Renderer *renderer;
    Screen screens[SCREENS];
    int painting, cursor_slot, cursor_x, cursor_y;
    CursorLook cursor;
    uint64_t cursor_picture; // counts how often it changed
    bool cursor_dirty[SCREENS];
    // Tests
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
        // A window's software framebuffer must not bring a second renderer with it.
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    }
    return true;
}

// ---- What is plugged in ----

static void release(Screen *s);

static void forget(Screen *s) {
    release(s);
    if (s->window == out.window) SDL_HideWindow(s->window);
    else if (s->window) SDL_DestroyWindow(s->window);
    *s = (Screen){0};
}

// The slot this display has, or a free one.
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

// Each line of the test file is "NAME WxH[@Hz] [MMxMM]", or "lid closed". A name that comes again
// has another mode. One wider than this does not work.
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

// True when the test's list of displays was rewritten.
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

// In thousandths of a hertz.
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

// ---- Turning one on and off ----

// What was put on the display last has landed, so what it replaced is free.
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
        settle(s); // for what was on it,
        s->changing = true;
        settle(s); // and what was on its way
    }
    if (s->prefers) vp_prefer(s->prefers, -1);
    s->prefers = 0;
    SDL_DestroyTexture(s->frame);
    s->frame = NULL;
    s->head = NULL;
    s->on = s->painted = s->direct = false;
}

// mode is an index of out_mode. x, y is where a test's window goes.
bool out_enable(int slot, int mode, int x, int y) {
    Screen *s = at(slot);
    if (!s || mode < 0 || mode >= s->plug.count) return false;
    int w = s->plug.modes[mode].hdisplay, h = s->plug.modes[mode].vdisplay;
    bool same = s->on && !s->plug.failed && s->w == w && s->h == h && !memcmp(&s->mode, &s->plug.modes[mode], sizeof s->mode);
    int px = 0, py = 0;
    if (same && s->window) SDL_GetWindowPosition(s->window, &px, &py);
    if (out.kind == TEST && !(same && px == x && py == y)) { // showing it again would take X's focus
        if (!s->window) {
            // The first test display is Vampire's own window.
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
    scene_forget(slot);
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

// ---- Painting and showing ----

static float arrow_scale(const Screen *s) { return s->h > 1200 ? s->h / 1080.f : 1.f; }

// All that the arrow touches, from the point it points at.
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

// The pointer's picture, for its plane. False if it cannot be had there.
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

// Puts the pointer on its plane, if it is on this display. False if it has to be drawn instead.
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
    if (!s->head->flipping) settle(s); // it is there already
}

// The frame onto the next buffer, and that buffer onto the display. The frame is kept apart so
// that a pointer without a plane can move without the host repainting.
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
        // Not every driver makes the display wait for the drawing.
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
        // Another session has the displays now. Coming back sets the mode anew.
        if (errno == EACCES || errno == EPERM) { h->modeset = true; return; }
        if (fence && errno != EBUSY) fence = false;
        else if (!h->modeset) h->modeset = true; // which also waits for whatever was busy
        else if (!cleared) {
            cleared = true;
            kms_clear(h);
            for (int i = 0; i < SCREENS; i++)
                if (out.screens[i].head && out.screens[i].head->modeset) vp_cursor_moved(i, i); // paint it again
        } else if (h->cursor.id) kms_no_pointer(h); // some can have it only without something else
        else {
            if (!s->trouble) fprintf(stderr, "Vampire: cannot show anything on %s: %s\n", s->plug.name, strerror(errno));
            s->trouble = true;
            return; // the next frame tries again
        }
    }
    if (tries == 1 && !fence) kms_no_fences(h); // that was all it took
    s->trouble = false;
    out.cursor_dirty[s - out.screens] = false;
    if (!h->flipping) s->landed = out_now();
}

// An app that is all there is to see needs no drawing: the display can read its buffer.
static bool show_direct(Screen *s) {
    int slot = s - out.screens, w, h;
    const Image *i = scene_only();
    if (i && !i->buffer) i = NULL;
    // Only then does the app hear which buffers suit the display.
    if (s->prefers && (i ? i->id != s->prefers : !scene_covered_by(s->prefers))) {
        vp_prefer(s->prefers, -1);
        s->prefers = 0;
    }
    if (!i) return false;
    if (!s->prefers) vp_prefer(s->prefers = i->id, slot);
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
    scene_skip();
    return true;
}

// Drawing goes to this display until out_end.
bool out_begin(int slot) {
    Screen *s = at(slot);
    if (!s || !s->on) return false;
    out.painting = slot;
    if (out.kind != KMS) s->landed = out_now();
    s->pointed = s->head && point(s);
    if (!SDL_SetRenderTarget(out.renderer, s->frame)) return false;
    scene_begin(out.renderer, slot, s->w, s->h);
    return true;
}

int out_painting(void) { return out.painting; }

// Show a display that is a window.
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

// False when the desktop's own window can no longer be drawn to.
bool out_end(int slot) {
    Screen *s = at(slot);
    if (!s || !s->on) return true;
    if (out.kind != KMS && out.cursor == CURSOR_CLIENT && slot == out.cursor_slot)
        vp_draw_cursor(slot, out.cursor_x, out.cursor_y);
    bool direct = out.kind == KMS && show_direct(s);
    const Area *changed = scene_end();
    for (int i = 0; s->head && i < changed->count; i++)
        for (int k = 0; k < 2; k++) area_add(&s->head->buffers[k].stale, changed->rects[i]);
    // Showing the same again is only for whoever waits for the next refresh.
    bool news = changed->count || !s->painted;
    s->stale = false;
    s->painted = true;
    if (direct) SDL_SetRenderTarget(out.renderer, NULL);
    else if (out.kind == KMS) {
        if (news || s->head->modeset || out.cursor_dirty[slot] || present_waiting(slot)) compose(s);
        else SDL_SetRenderTarget(out.renderer, NULL);
    } else if (!news) SDL_SetRenderTarget(out.renderer, NULL);
    else if (!show_window(s) && out.kind == WINDOW) return s->painted = false;
    if (!out_flipping(slot)) vp_landed(slot, (Landing){.at = out_now()});
    return true; // a failed flip must not end the session
}

uint64_t out_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

bool out_flipping(int slot) { return at(slot) && at(slot)->head && at(slot)->head->flipping; }
uint64_t out_landed(int slot) { return at(slot) ? at(slot)->landed : 0; }
// When the GPU was done with that frame, or 0 if that is not known.
uint64_t out_drawn(int slot) { return at(slot) ? at(slot)->drawn : 0; }
// Whether displays say when a frame landed. Otherwise that is when it was painted.
bool out_synced(void) { return out.kind == KMS; }

// Whether it can take another frame now.
bool out_ready(int slot) {
    Screen *s = at(slot);
    return s && s->on && !out_flipping(slot) && (out.kind != KMS || session_active());
}

// Every display shows the last frame painted for it.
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

// The pointer is on this display, at this place on it.
void out_cursor(int slot, int x, int y) {
    if (slot < 0 || slot >= SCREENS || (slot == out.cursor_slot && x == out.cursor_x && y == out.cursor_y)) return;
    if (out.cursor_slot >= 0) out.cursor_dirty[out.cursor_slot] = true;
    out.cursor_dirty[slot] = true;
    if (out.cursor == CURSOR_CLIENT && out.kind != KMS) vp_cursor_moved(out.cursor_slot, slot);
    out.cursor_slot = slot;
    out.cursor_x = x;
    out.cursor_y = y;
}

// The pointer's room, for devices that report a position rather than a movement.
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
    // Something changed that must be painted before an old frame is composed again.
    if (session_take_stale())
        for (int i = 0; i < SCREENS; i++) out.screens[i].stale = true;
    // Back on the VT or awake: the mode is gone, and a flip in flight may never report.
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
        if (flip != s->head->flip) continue; // of what it showed before a switch or another mode
        s->head->flipping = false;
        settle(s);
        l.direct = s->shown;
        l.vsync = l.at; // a driver without a clock says 0
        if (!l.at) l.at = out_now();
        s->landed = l.at;
        vp_landed(i, l);
    }
}

// Whether the pointer moved on a display since its last frame, and showing that frame with it.
bool out_moved(int slot) {
    Screen *s = at(slot);
    return s && s->head && out.cursor_dirty[slot] && s->painted && !s->stale && !s->head->modeset;
}
void out_point(int slot) {
    Screen *s = at(slot);
    if (!s->direct) { compose(s); return; }
    if (point(s) && kms_show(s->head, &(Commit){.fence = -1})) out.cursor_dirty[slot] = false;
    else vp_cursor_moved(slot, slot); // there is no frame to draw the pointer on, so ask for one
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

// Before the renderer goes.
void out_stop(void) {
    for (int i = 0; i < SCREENS; i++) forget(&out.screens[i]);
    if (out.kind == KMS) kms_stop();
}
