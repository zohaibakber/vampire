// The displays that are plugged in, and getting each one's painted frame onto it.
// SDL renders, into one texture per display. On a VT Vampire drives KMS itself: SDL's
// kmsdrm backend never notices a display coming or going and can only scan out one.
// In a window the window is the one display; tests can ask for several.
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "dmabuf.h"
#include "output.h"
#include "scene.h"
#include "session.h"

#define MODES 64
#define IDS 32
#define EDID 128

typedef struct {
    struct gbm_bo *bo;
    uint32_t fb;
    SDL_Texture *texture;
    Area stale;      // where the frame has changed since this was shown
    SDL_Rect cursor; // where the pointer is drawn in it
} Buffer;

typedef struct {
    bool connected, on;
    bool modeset, flipping, stale, painted;
    char name[32];
    int mm_w, mm_h, count, w, h;
    uint64_t landed; // when its last frame did
    // KMS
    uint32_t connector, crtc, current, usable; // usable is a mask of CRTC indexes
    struct drm_mode_modeinfo modes[MODES], mode;
    uint8_t edid[EDID];
    size_t edid_size;
    Buffer buffers[2];
    int back;
    // Rendering
    SDL_Texture *frame;
    SDL_Window *window; // tests only
} Screen;

static struct {
    enum { WINDOW, TEST, KMS } kind;
    SDL_Window *window;
    SDL_Renderer *renderer;
    Screen screens[SCREENS];
    int painting, cursor_slot, cursor_x, cursor_y;
    CursorLook cursor;
    bool cursor_dirty[SCREENS];
    // KMS
    int fd;
    struct gbm_device *gbm;
    uint32_t crtcs[IDS], ncrtcs;
    // Tests
    const char *file;
    struct timespec changed;
    bool lid;
} out = {.fd = -1, .cursor_slot = -1};

static int drm(unsigned long request, void *arg) {
    int r;
    do r = ioctl(out.fd, request, arg);
    while (r < 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

bool out_start(SDL_Window *window, SDL_Renderer *renderer) {
    out.window = window;
    out.renderer = renderer;
    const char *driver = SDL_GetCurrentVideoDriver();
    if (driver && !strcmp(driver, "kmsdrm")) {
        SDL_PropertiesID props = SDL_GetWindowProperties(window);
        out.fd = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_KMSDRM_DRM_FD_NUMBER, -1);
        out.gbm = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_KMSDRM_GBM_DEVICE_POINTER, NULL);
        out.kind = KMS;
        if (out.fd < 0 || !out.gbm) return SDL_SetError("no DRM device");
        session_drm(out.fd);
    } else if ((out.file = SDL_getenv("VAMPIRE_TEST_DISPLAYS"))) {
        out.kind = TEST;
        // A window's software framebuffer must not bring a second renderer with it.
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    }
    return true;
}

// ---- What is plugged in ----

static const char *const connector_names[] = {
    "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS", "Component", "DIN",
    "DP", "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI", "Writeback", "SPI", "USB",
};

static void release(Screen *s);

static void forget(Screen *s) {
    release(s);
    if (s->window == out.window) SDL_HideWindow(s->window);
    else if (s->window) SDL_DestroyWindow(s->window);
    *s = (Screen){0};
}

// The connector's EDID block, which names the monitor.
static void read_edid(Screen *s, const uint32_t *props, const uint64_t *values, uint32_t count) {
    s->edid_size = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct drm_mode_get_property p = {.prop_id = props[i]};
        if (drm(DRM_IOCTL_MODE_GETPROPERTY, &p) || strcmp(p.name, "EDID") || !values[i]) continue;
        uint8_t data[512];
        struct drm_mode_get_blob blob = {.blob_id = values[i], .length = sizeof data, .data = (uintptr_t)data};
        if (drm(DRM_IOCTL_MODE_GETPROPBLOB, &blob) || blob.length < EDID || blob.length > sizeof data) return;
        memcpy(s->edid, data, EDID);
        s->edid_size = EDID;
    }
}

// Reads one connector into its slot, or into a free one. Asking for the counts alone probes it.
static void read_connector(uint32_t id, bool *seen) {
    struct drm_mode_get_connector c = {.connector_id = id};
    if (drm(DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1 || !c.count_modes) return;
    struct drm_mode_modeinfo *modes = calloc(c.count_modes, sizeof *modes);
    uint32_t *encoders = calloc(c.count_encoders + 1, sizeof *encoders);
    uint32_t *props = calloc(c.count_props + 1, sizeof *props);
    uint64_t *values = calloc(c.count_props + 1, sizeof *values);
    uint32_t nmodes = c.count_modes;
    c.modes_ptr = (uintptr_t)modes;
    c.encoders_ptr = (uintptr_t)encoders;
    c.props_ptr = (uintptr_t)props;
    c.prop_values_ptr = (uintptr_t)values;
    Screen *s = NULL;
    for (int i = 0; i < SCREENS && !s; i++)
        if (out.screens[i].connected && out.screens[i].connector == id) s = &out.screens[i];
    for (int i = 0; i < SCREENS && !s; i++)
        if (!out.screens[i].connected) s = &out.screens[i];
    // The kernel fills nothing if the counts grew in between; the next hotplug event reads again.
    if (s && modes && encoders && props && values && !drm(DRM_IOCTL_MODE_GETCONNECTOR, &c) &&
        c.count_modes <= nmodes) {
        seen[s - out.screens] = s->connected = true;
        s->connector = id;
        s->count = SDL_min(c.count_modes, MODES);
        memcpy(s->modes, modes, s->count * sizeof *modes);
        s->mm_w = c.mm_width;
        s->mm_h = c.mm_height;
        snprintf(s->name, sizeof s->name, "%s-%u",
                 connector_names[c.connector_type < SDL_arraysize(connector_names) ? c.connector_type : 0],
                 c.connector_type_id);
        s->usable = s->current = 0;
        for (uint32_t i = 0; i < c.count_encoders; i++) {
            struct drm_mode_get_encoder e = {.encoder_id = encoders[i]};
            if (drm(DRM_IOCTL_MODE_GETENCODER, &e)) continue;
            s->usable |= e.possible_crtcs;
            if (e.encoder_id == c.encoder_id) s->current = e.crtc_id;
        }
        read_edid(s, props, values, c.count_props);
    }
    free(modes);
    free(encoders);
    free(props);
    free(values);
}

static void scan_kms(bool *seen) {
    uint32_t connectors[IDS], crtcs[IDS];
    struct drm_mode_card_res res = {.connector_id_ptr = (uintptr_t)connectors, .count_connectors = IDS,
                                    .crtc_id_ptr = (uintptr_t)crtcs, .count_crtcs = IDS};
    if (drm(DRM_IOCTL_MODE_GETRESOURCES, &res) || res.count_connectors > IDS || res.count_crtcs > IDS) return;
    memcpy(out.crtcs, crtcs, sizeof crtcs);
    out.ncrtcs = res.count_crtcs;
    for (uint32_t i = 0; i < res.count_connectors; i++) read_connector(connectors[i], seen);
}

static Screen *named(const char *name, bool *seen) {
    Screen *s = NULL;
    for (int i = 0; i < SCREENS && !s; i++)
        if (out.screens[i].connected && !strcmp(out.screens[i].name, name)) s = &out.screens[i];
    for (int i = 0; i < SCREENS && !s; i++)
        if (!out.screens[i].connected) s = &out.screens[i];
    if (!s) return NULL;
    seen[s - out.screens] = s->connected = true;
    snprintf(s->name, sizeof s->name, "%s", name);
    return s;
}

static void sized(Screen *s, int w, int h, int mm_w, int mm_h) {
    s->count = 1;
    s->modes[0] = (struct drm_mode_modeinfo){.hdisplay = w, .vdisplay = h, .htotal = w, .vtotal = h,
                                             .clock = w * h * 60 / 1000, .type = DRM_MODE_TYPE_PREFERRED};
    s->mm_w = mm_w ? mm_w : w * 254 / 960;
    s->mm_h = mm_h ? mm_h : h * 254 / 960;
}

// Each line of the test file is "NAME WxH [MMxMM]", or "lid closed". A display wider than this
// is one that cannot be driven.
#define TEST_LIMIT 8192
static void scan_test(bool *seen) {
    FILE *f = fopen(out.file, "r");
    char line[128], name[32];
    out.lid = false;
    while (f && fgets(line, sizeof line, f)) {
        int w, h, mm_w = 0, mm_h = 0;
        if (!strncmp(line, "lid closed", 10)) out.lid = true;
        else if (sscanf(line, "%31s %dx%d %dx%d", name, &w, &h, &mm_w, &mm_h) >= 3 && w > 0 && h > 0) {
            Screen *s = named(name, seen);
            if (s) sized(s, SDL_min(w, TEST_LIMIT + 1), SDL_min(h, TEST_LIMIT), mm_w, mm_h);
        }
    }
    if (f) fclose(f);
}

void out_scan(void) {
    bool seen[SCREENS] = {false};
    if (out.kind == KMS) scan_kms(seen);
    else if (out.kind == TEST) scan_test(seen);
    else {
        int w = 0, h = 0;
        Screen *s = SDL_GetRenderOutputSize(out.renderer, &w, &h) ? named("Vampire-1", seen) : NULL;
        if (s) sized(s, w, h, 0, 0);
    }
    for (int i = 0; i < SCREENS; i++)
        if (!seen[i] && out.screens[i].connected) forget(&out.screens[i]);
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

const char *out_name(int slot) { return at(slot) ? out.screens[slot].name : ""; }

size_t out_edid(int slot, uint8_t *to, size_t len) {
    Screen *s = at(slot);
    size_t n = s ? SDL_min(s->edid_size, len) : 0;
    if (n) memcpy(to, s->edid, n);
    return n;
}

void out_physical(int slot, int *mm_w, int *mm_h) {
    Screen *s = at(slot);
    *mm_w = s ? s->mm_w : 0;
    *mm_h = s ? s->mm_h : 0;
}

// In thousandths of a hertz.
static int refresh(const struct drm_mode_modeinfo *m) {
    uint64_t total = (uint64_t)m->htotal * m->vtotal * (m->flags & DRM_MODE_FLAG_DBLSCAN ? 2 : 1);
    return total ? (int)(m->clock * 1000000ull * (m->flags & DRM_MODE_FLAG_INTERLACE ? 2 : 1) / total) : 60000;
}
static uint64_t period(const Screen *s) { return 1000000000000ull / SDL_max(refresh(&s->mode), 1000); }

bool out_mode(int slot, int i, int *w, int *h, int *mhz, bool *preferred) {
    Screen *s = at(slot);
    if (!s || i < 0 || i >= s->count) return false;
    const struct drm_mode_modeinfo *m = &s->modes[i];
    *w = m->hdisplay;
    *h = m->vdisplay;
    *mhz = refresh(m);
    *preferred = m->type & DRM_MODE_TYPE_PREFERRED;
    return true;
}

// ---- Turning one on and off ----

static void drop_buffer(Buffer *b) {
    SDL_DestroyTexture(b->texture);
    if (b->fb) drm(DRM_IOCTL_MODE_RMFB, &b->fb);
    if (b->bo) gbm_bo_destroy(b->bo);
    *b = (Buffer){0};
}

static void turn_off(uint32_t crtc) {
    struct drm_mode_crtc off = {.crtc_id = crtc};
    drm(DRM_IOCTL_MODE_SETCRTC, &off);
}

// Stop showing it, so that no old picture stays or comes back with the cable.
static void release(Screen *s) {
    if (s->on && s->crtc) turn_off(s->crtc);
    for (int i = 0; i < 2; i++) drop_buffer(&s->buffers[i]);
    SDL_DestroyTexture(s->frame);
    s->frame = NULL;
    s->on = s->flipping = s->painted = false;
    s->crtc = 0;
}

// A buffer the display can scan out, and a texture to draw into it with.
static bool make_buffer(Buffer *b, int w, int h) {
    b->bo = gbm_bo_create(out.gbm, w, h, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    if (!b->bo) b->bo = gbm_bo_create(out.gbm, w, h, GBM_FORMAT_XRGB8888, 0); // NVIDIA refuses the flags
    if (!b->bo) return false;
    DmaPlanes p = {.fd = {-1, -1, -1, -1}};
    struct drm_mode_fb_cmd2 fb = {.width = w, .height = h, .pixel_format = DRM_FORMAT_XRGB8888};
    int planes = SDL_clamp(gbm_bo_get_plane_count(b->bo), 1, DMABUF_PLANES);
    uint64_t modifier = gbm_bo_get_modifier(b->bo);
    for (int i = 0; i < planes; i++) {
        p.fd[i] = gbm_bo_get_fd_for_plane(b->bo, i);
        p.offset[i] = fb.offsets[i] = gbm_bo_get_offset(b->bo, i);
        p.stride[i] = fb.pitches[i] = gbm_bo_get_stride_for_plane(b->bo, i);
        p.modifier[i] = fb.modifier[i] = modifier;
        fb.handles[i] = gbm_bo_get_handle_for_plane(b->bo, i).u32;
    }
    fb.flags = modifier == DRM_FORMAT_MOD_INVALID ? 0 : DRM_MODE_FB_MODIFIERS;
    bool added = !drm(DRM_IOCTL_MODE_ADDFB2, &fb);
    if (!added && fb.flags) {
        fb.flags = 0;
        memset(fb.modifier, 0, sizeof fb.modifier);
        added = !drm(DRM_IOCTL_MODE_ADDFB2, &fb);
    }
    if (added) b->fb = fb.fb_id;
    // Drawn texels are RGBA to GL, so XBGR8888 keeps SDL from swapping them.
    b->texture = added ? dmabuf_import(out.renderer, &p, planes, w, h, DRM_FORMAT_XRGB8888,
                                       SDL_PIXELFORMAT_XBGR8888, SDL_TEXTUREACCESS_TARGET) : NULL;
    for (int i = 0; i < planes; i++) close(p.fd[i]);
    return b->texture;
}

// The CRTC it has, else one it can use that no other display holds.
static uint32_t free_crtc(const Screen *s) {
    uint32_t pick = 0;
    for (uint32_t i = 0; i < out.ncrtcs; i++) {
        uint32_t id = out.crtcs[i];
        bool taken = !(s->usable & (1u << i));
        for (int k = 0; k < SCREENS; k++)
            taken |= &out.screens[k] != s && out.screens[k].on && out.screens[k].crtc == id;
        if (!taken && (!pick || id == s->current)) pick = id;
    }
    return pick;
}

// mode is an index of out_mode. x, y is where a test's window goes.
bool out_enable(int slot, int mode, int x, int y) {
    Screen *s = at(slot);
    if (!s || mode < 0 || mode >= s->count) return false;
    int w = s->modes[mode].hdisplay, h = s->modes[mode].vdisplay;
    bool same = s->on && s->w == w && s->h == h && !memcmp(&s->mode, &s->modes[mode], sizeof s->mode);
    int px = 0, py = 0;
    if (same && s->window) SDL_GetWindowPosition(s->window, &px, &py);
    if (out.kind == TEST && !(same && px == x && py == y)) { // showing it again would take X's focus
        if (!s->window) {
            // The first test display is Vampire's own window.
            bool mine = true;
            for (int k = 0; k < SCREENS; k++) mine &= out.screens[k].window != out.window;
            s->window = mine ? out.window : SDL_CreateWindow(s->name, w, h, 0);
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
    s->mode = s->modes[mode];
    s->frame = SDL_CreateTexture(out.renderer, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_TARGET, w, h);
    bool ok = s->frame && (out.kind != TEST || w <= TEST_LIMIT);
    if (out.kind == KMS) {
        s->crtc = free_crtc(s);
        ok &= s->crtc && make_buffer(&s->buffers[0], w, h) && make_buffer(&s->buffers[1], w, h);
        s->modeset = true;
    }
    if (!ok) {
        fprintf(stderr, "Vampire: cannot drive %s at %dx%d\n", s->name, w, h);
        release(s);
        return false;
    }
    for (int i = 0; i < 2; i++) area_add(&s->buffers[i].stale, (SDL_Rect){0, 0, w, h});
    scene_forget(slot);
    return s->on = true;
}

void out_disable(int slot) {
    Screen *s = at(slot);
    if (!s) return;
    // The console or the firmware may have left it showing something.
    if (out.kind == KMS && !s->on && s->current) turn_off(s->current);
    release(s);
    if (s->window) SDL_HideWindow(s->window);
}

// ---- Painting and showing ----

static SDL_Rect draw_cursor(SDL_Renderer *r, int height) {
    static const SDL_FPoint shape[] = {{0, 0}, {0, 17}, {4, 13}, {7, 20}, {10, 19}, {7, 12}, {12, 12}};
    static const int fill[] = {0, 1, 2, 0, 2, 5, 0, 5, 6, 2, 3, 4, 2, 4, 5};
    float scale = height > 1200 ? height / 1080.f : 1.f;
    float x = out.cursor_x, y = out.cursor_y;
    SDL_Vertex vertices[SDL_arraysize(shape)];
    SDL_FPoint outline[SDL_arraysize(shape) + 1];
    for (size_t i = 0; i < SDL_arraysize(shape); i++) {
        outline[i] = (SDL_FPoint){x + shape[i].x * scale, y + shape[i].y * scale};
        vertices[i] = (SDL_Vertex){outline[i], {1, 1, 1, 1}, {0, 0}};
    }
    outline[SDL_arraysize(shape)] = outline[0];
    SDL_RenderGeometry(r, NULL, vertices, SDL_arraysize(vertices), fill, SDL_arraysize(fill));
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderLines(r, outline, SDL_arraysize(outline));
    return (SDL_Rect){x - 1, y - 1, 12 * scale + 4, 20 * scale + 4};
}

// The frame and the cursor onto the next buffer, and that buffer onto the display. The
// frame is kept apart so the pointer can move without the host repainting.
static void compose(Screen *s) {
    int slot = s - out.screens;
    out.cursor_dirty[slot] = false;
    if (!session_active()) return;
    static void (*finish)(void);
    if (!finish) finish = (void (*)(void))SDL_GL_GetProcAddress("glFinish");
    Buffer *b = &s->buffers[s->back];
    SDL_Renderer *r = out.renderer;
    SDL_SetRenderTarget(r, b->texture);
    area_add(&b->stale, b->cursor);
    for (int i = 0; i < b->stale.count; i++) {
        SDL_FRect part;
        SDL_RectToFRect(&b->stale.rects[i], &part);
        SDL_RenderTexture(r, s->frame, &part, &part);
    }
    b->stale.count = 0;
    b->cursor = (SDL_Rect){0};
    if (slot == out.cursor_slot && out.cursor == CURSOR_CLIENT) b->cursor = vp_draw_cursor(slot, out.cursor_x, out.cursor_y);
    if (slot == out.cursor_slot && out.cursor == CURSOR_ARROW) b->cursor = draw_cursor(r, s->h);
    SDL_GetRectIntersection(&b->cursor, &(SDL_Rect){0, 0, s->w, s->h}, &b->cursor);
    SDL_FlushRenderer(r);
    // Not every driver makes the display wait for the drawing.
    if (finish) finish();
    SDL_SetRenderTarget(r, NULL);
    if (s->modeset) {
        struct drm_mode_crtc set = {.crtc_id = s->crtc, .fb_id = b->fb, .set_connectors_ptr = (uintptr_t)&s->connector,
                                    .count_connectors = 1, .mode = s->mode, .mode_valid = 1};
        if (drm(DRM_IOCTL_MODE_SETCRTC, &set)) {
            fprintf(stderr, "Vampire: cannot set the mode of %s: %s\n", s->name, strerror(errno));
            return;
        }
        s->modeset = false;
        s->landed = out_now();
    } else {
        struct drm_mode_crtc_page_flip flip = {.crtc_id = s->crtc, .fb_id = b->fb,
                                               .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = slot};
        if (drm(DRM_IOCTL_MODE_PAGE_FLIP, &flip)) {
            s->modeset = true; // the next paint sets the mode instead
            return;
        }
        s->flipping = true;
    }
    s->back ^= 1;
}

// Drawing goes to this display until out_end.
bool out_begin(int slot) {
    Screen *s = at(slot);
    if (!s || !s->on) return false;
    out.painting = slot;
    if (out.kind != KMS) s->landed = out_now();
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
    const Area *changed = scene_end();
    for (int i = 0; i < changed->count; i++)
        for (int k = 0; k < 2; k++) area_add(&s->buffers[k].stale, changed->rects[i]);
    // Showing the same again is only for whoever waits for the next refresh.
    bool news = changed->count || !s->painted;
    s->stale = false;
    s->painted = true;
    if (out.kind == KMS) {
        if (news || s->modeset || out.cursor_dirty[slot] || present_waiting(slot)) compose(s);
        else SDL_SetRenderTarget(out.renderer, NULL);
    } else if (!news) SDL_SetRenderTarget(out.renderer, NULL);
    else if (!show_window(s) && out.kind == WINDOW) return s->painted = false;
    if (!s->flipping) vp_landed(slot, (Landing){.at = out_now()});
    return true; // a failed flip must not end the session
}

uint64_t out_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

bool out_flipping(int slot) { return at(slot) && at(slot)->flipping; }
uint64_t out_landed(int slot) { return at(slot) ? at(slot)->landed : 0; }
// Whether displays say when a frame landed. Otherwise that is when it was painted.
bool out_synced(void) { return out.kind == KMS; }

// Whether it can take another frame now.
bool out_ready(int slot) {
    Screen *s = at(slot);
    return s && s->on && !(s->flipping && session_active());
}

// Every display shows the last frame painted for it.
bool out_shown(void) {
    for (int i = 0; i < SCREENS; i++) {
        const Screen *s = &out.screens[i];
        if (!s->on || (out.kind == KMS && !session_active())) continue;
        if (!s->painted || s->stale || s->flipping || (out.kind == KMS && s->modeset)) return false;
    }
    return true;
}

void out_cursor_look(CursorLook look) {
    if (look == out.cursor && look != CURSOR_CLIENT) return;
    out.cursor = look;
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
            out.screens[i].modeset = true;
            out.screens[i].flipping = false;
        }
    unsigned slots = session_take_flips();
    for (int i = 0; i < SCREENS; i++) {
        Screen *s = &out.screens[i];
        if (!(slots & (1u << i)) || !s->flipping) continue;
        s->flipping = false;
        Landing l = {.vsync = true, .period = period(s)};
        s->landed = l.at = session_flip(i, &l.sequence);
        vp_landed(i, l);
    }
}

// Whether the pointer moved on a display since its last frame, and showing that frame with it.
bool out_moved(int slot) {
    Screen *s = at(slot);
    return out.kind == KMS && s && out.cursor_dirty[slot] && s->on && s->painted && !s->stale && !s->modeset;
}
void out_point(int slot) { compose(at(slot)); }

// Before the renderer goes.
void out_stop(void) {
    for (int i = 0; i < SCREENS; i++) forget(&out.screens[i]);
}
