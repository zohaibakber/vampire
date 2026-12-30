// C ABI boundary for libwayland resources and SDL texture uploads.
// No layout, focus or workspace policy here. All callbacks run on the host thread.
#include <SDL3/SDL.h>
#include <wayland-server.h>
#include <unistd.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "seat.h"
#include "ime.h"
#include "xwayland.h"
#include "region.h"
#include "clipboard.h"
#include "decoration.h"
#include "dmabuf.h"
#include "layer.h"
#include "output.h"
#include "present.h"
#include "scene.h"
#include "screen.h"
#include "scale.h"
#include "generated/input-method-v2.h"
#include "generated/xdg-shell.h"
#include "generated/xdg-shell.c"
#include "generated/viewporter.h"
#include "generated/viewporter.c"
#include "generated/idle-inhibit.h"
#include "generated/idle-inhibit.c"

#define LIMIT 65536      // client offsets and sizes are clamped so box arithmetic cannot overflow
#define NESTING 16       // subsurfaces deeper than this are not drawn
#define UNREAD (1 << 20) // bytes a busy client may leave unread before it is disconnected
#define ALL ((1u << SCREENS) - 1)

typedef struct wl_resource Resource;
typedef struct {
    int w, h, dx, dy;
    SDL_Rect anchor_rect;
    uint32_t anchor, gravity, adjust;
} Positioner;

// What one wl_surface.commit carries.
typedef struct {
    Resource *buffer;
    struct wl_listener gone;
    struct wl_list frames, feedback;
    SDL_FRect source; // viewport crop of the buffer; empty means all of it
    int w, h;         // viewport destination; 0 means unset
    int scale;        // buffer pixels per surface unit, before viewport
    int dx, dy;       // wl_surface offset
    SDL_Rect damage;  // buffer pixels that changed since the last upload
    Region *input;    // where it takes pointer and touch; NULL is everywhere
    SDL_Rect opaque;  // where nothing shows through it, in surface coordinates
    bool attached, input_set, surface_damage;
} State;

typedef struct {
    struct wl_list link, frames, feedback;
    State pending, ready; // requested; committed and, for a synchronized subsurface, awaiting its parent
    Resource *surface, *xdg, *top, *popup, *sub, *viewport, *fractional;
    Layer *layer;
    ImePopup *ime_popup;
    Region *input;
    SDL_Rect opaque;
    DmaBuf *dma; // what texture belongs to; NULL when the surface owns it (shm)
    int logical_w, logical_h;
    int w, h; // physical extent, set with source when there is a texture
    SDL_FRect source; // of the buffer
    uint64_t parent; // of a subsurface or a popup
    int offset_x, offset_y; // from the parent surface (sub) or parent window geometry (popup)
    int next_x, next_y; // offset of a subsurface once its parent commits
    int host_x, host_y; // where the window geometry was last drawn, on its display
    int screen; // the display it is on, which the client has been told; -1 for none
    SDL_Rect geometry, next_geometry;
    Positioner rule;
    SDL_Texture *texture;
    uint64_t version, since; // of its content: now, and when it was last drawn
    SDL_Rect changed;        // between those two, in pixels of the buffer
    uint64_t id;
    char *title;
    uint64_t xserial;
    uint32_t xid;
    bool xrole, menu, full;
    uint32_t configure_serial;
    int width, height;
    bool configured, acked, visible, known, active;
    bool answer; // the client asked for a state and waits for any configure
    bool sync, waiting, below; // subsurface: tied to its parent's commits, has one ready, under its parent
    bool drawn, shown; // this frame; on screen for hit testing
    bool grab, dismissed;
    bool cursor, drag_icon, drag_active;
    bool xicon; // the picture an X client drags, which takes no input
} Surface;

static Surface *cursor;
static bool cursor_hidden; // by the client under the pointer
static struct wl_display *display;
static SDL_Rect usable[SCREENS]; // what layer exclusive zones leave of each display
static int focused_screen;
static uint64_t on_demand, window_focus; // layer surface holding on-demand keys; Blood's last choice
static bool layer_keys, gpu_buffers;
static struct wl_list surfaces;
static SDL_Renderer *renderer;
static uint64_t serial;
static unsigned dirty; // a bit for each display that has to repaint

static void add_damage(State *c, int x, int y, int w, int h) {
    SDL_Rect r = {x, y, w, h};
    if (SDL_RectEmpty(&r)) return;
    if (SDL_RectEmpty(&c->damage)) c->damage = r;
    else SDL_GetRectUnion(&c->damage, &r, &c->damage);
}

static int clamped(int v) { return SDL_clamp(v, -LIMIT, LIMIT); }

static void drop_buffer(State *c) {
    if (c->buffer) wl_list_remove(&c->gone.link);
    c->buffer = NULL;
}

static void buffer_gone(struct wl_listener *listener, void *data) {
    State *c = wl_container_of(listener, c, gone);
    drop_buffer(c);
    c->attached = false;
}

static void set_buffer(State *c, Resource *buffer) {
    drop_buffer(c);
    c->attached = true;
    c->buffer = buffer;
    if (!buffer) return;
    c->gone.notify = buffer_gone;
    wl_resource_add_destroy_listener(buffer, &c->gone);
}

// Hand a changed input region on to the next stage.
static void move_input(State *from, Region **to) {
    if (!from->input_set) return;
    free(*to);
    *to = from->input;
    from->input = NULL;
    from->input_set = false;
}

// Give back a committed buffer that will never be shown.
static void discard(State *c) {
    if (c->buffer) wl_buffer_send_release(c->buffer);
    drop_buffer(c);
    c->attached = false;
}

static void drop_frame(Resource *r) { wl_list_remove(wl_resource_get_link(r)); }

static void drop_frames(struct wl_list *frames) {
    Resource *cb, *next;
    wl_resource_for_each_safe(cb, next, frames) wl_resource_destroy(cb);
}

static struct wl_list *pending_feedback(Resource *surface) {
    return &((Surface *)wl_resource_get_user_data(surface))->pending.feedback;
}

static void drop_texture(Surface *s) {
    if (s->dma) dmabuf_drop(s->dma);
    else if (s->texture) SDL_DestroyTexture(s->texture);
    s->dma = NULL;
    s->texture = NULL;
}

static Surface *by_id(uint64_t id);
static void update_cursor(void);

// Repaint the displays that show s.
static void damage(const Surface *s) {
    for (int i = 0; i < NESTING && s && s->parent; i++) s = by_id(s->parent);
    if (!s) return;
    if (s == cursor) { update_cursor(); return; }
    if (s->menu || s->drag_active || s->ime_popup) dirty = ALL; // an X menu without a parent may lie across several
    else if ((s->layer || s->shown) && s->screen >= 0) dirty |= 1u << s->screen;
}

// Tell the client which display its surface is on.
static void put(Surface *s, int screen) {
    if (s->screen == screen || !s->surface) return;
    screen_enter(s->surface, s->screen, false);
    screen_enter(s->surface, screen, true);
    s->screen = screen;
}

static void unmap(Surface *s) {
    damage(s);
    drop_texture(s);
    if (s->layer) layer_reset(s->layer);
    if (on_demand == s->id) on_demand = 0;
    s->visible = s->configured = s->acked = s->drawn = s->shown = false;
}

static Surface *by_id(uint64_t id) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link)
        if (s->id == id) return s;
    return NULL;
}

// The toplevel or layer surface a popup or subsurface chain hangs from.
static Surface *root_of(Surface *s) {
    for (int i = 0; i < NESTING && s && (s->popup || s->sub); i++) s = by_id(s->parent);
    return s;
}

static Resource **fraction_for(Resource *surface) {
    Surface *s = wl_resource_get_user_data(surface);
    return &s->fractional;
}

static int pixels(const Surface *s, int n) {
    return s->xrole ? n : physical(n, output_scale);
}

static void resize_surface(Surface *s) {
    s->w = pixels(s, s->logical_w);
    s->h = pixels(s, s->logical_h);
}

// Where drawing region to dst hides what is below, going by what the client says.
static SDL_FRect solid(const Surface *s, SDL_FRect region, SDL_FRect dst) {
    SDL_Rect o = s->opaque;
    if (SDL_RectEmpty(&o)) return (SDL_FRect){0};
    float x = (float)s->w / s->logical_w, y = (float)s->h / s->logical_h;
    float left = SDL_max(o.x * x, region.x), top = SDL_max(o.y * y, region.y);
    float right = o.x + o.w >= s->logical_w ? s->w : (o.x + o.w) * x;
    float bottom = o.y + o.h >= s->logical_h ? s->h : (o.y + o.h) * y;
    right = SDL_min(right, region.x + region.w);
    bottom = SDL_min(bottom, region.y + region.h);
    if (right <= left || bottom <= top) return (SDL_FRect){0};
    x = dst.w / region.w;
    y = dst.h / region.h;
    return (SDL_FRect){dst.x + (left - region.x) * x, dst.y + (top - region.y) * y, (right - left) * x, (bottom - top) * y};
}

// Draw region, in physical pixels, to dst.
static void render(const Surface *s, SDL_FRect region, SDL_FRect dst) {
    float x = s->source.w / s->w, y = s->source.h / s->h;
    SDL_FRect src = {s->source.x + region.x * x, s->source.y + region.y * y, region.w * x, region.h * y};
    Image image = {s->texture, src, dst, s->id, s->version, s->since, .solid = solid(s, region, dst), .buffer = s->dma};
    SDL_RectToFRect(&s->changed, &image.changed);
    scene_image(renderer, &image);
}

// The part of the surface that is the window, without client-side shadows.
static SDL_Rect geometry(const Surface *s) {
    SDL_Rect full = {0, 0, s->texture ? s->w : 0, s->texture ? s->h : 0}, out;
    if (s->geometry.w > 0) {
        SDL_Rect g = s->geometry;
        if (output_scale != ONE) {
            g.x = pixels(s, g.x);
            g.y = pixels(s, g.y);
            g.w = pixels(s, g.w);
            g.h = pixels(s, g.h);
        }
        if (SDL_GetRectIntersection(&g, &full, &out)) return out;
    }
    return full;
}

uint64_t vp_x_role(Resource *surface) {
    Surface *s = wl_resource_get_user_data(surface);
    s->xrole = true;
    return s->id;
}

uint32_t vp_x_xid(Resource *surface) {
    Surface *s = wl_resource_get_user_data(surface);
    return s->xid;
}

void vp_x_serial(uint64_t id, uint64_t value) {
    Surface *s = by_id(id);
    if (s) s->xserial = value;
}

bool vp_fullscreen(uint64_t id) {
    Surface *s = by_id(id);
    return s && s->full;
}

void vp_x_window(uint64_t id, uint32_t xid, const char *title, uint64_t parent,
                 int x, int y, bool menu, bool full, bool icon) {
    Surface *s = by_id(id);
    if (!s || !s->surface) return;
    if (menu || s->menu) dirty = ALL;
    else damage(s);
    s->xid = xid;
    s->full = full;
    s->menu = menu;
    s->xicon = icon;
    s->parent = menu ? parent : 0;
    s->offset_x = x;
    s->offset_y = y;
    free(s->title);
    s->title = title ? strdup(title) : NULL;
    if (!xid) unmap(s);
    else s->visible = !menu && s->texture;
}

static uint64_t activation;

void vp_x_activate(uint64_t id) {
    activation = id;
    dirty = ALL;
}

uint64_t vp_activation(void) {
    uint64_t id = activation;
    activation = 0;
    return id;
}

// The surface and its role resources can disappear in any order on disconnect.
static void destroyed(Resource *r) {
    Surface *s = wl_resource_get_user_data(r);
    if (r == s->surface) {
        if (s == cursor) vp_cursor(NULL, NULL, 0, 0);
        if (s->ime_popup) {
            ime_popup_surface_gone(s->ime_popup);
            s->ime_popup = NULL;
        }
        if (s->xrole) {
            x_forget(s->id);
            free(s->title);
            s->title = NULL;
        }
        s->surface = NULL;
        drop_buffer(&s->pending);
        discard(&s->ready);
        drop_frames(&s->pending.frames);
        drop_frames(&s->ready.frames);
        drop_frames(&s->frames);
        present_discard(&s->pending.feedback);
        present_discard(&s->ready.feedback);
        present_discard(&s->feedback);
        free(s->pending.input);
        free(s->ready.input);
        free(s->input);
        s->pending.input = s->ready.input = s->input = NULL;
    }
    if (r == s->sub) {
        s->sub = NULL;
        s->parent = 0;
        s->waiting = false;
        discard(&s->ready);
    }
    if (r == s->xdg) {
        s->xdg = NULL;
        s->geometry = s->next_geometry = (SDL_Rect){0};
    }
    if (r == s->popup) {
        s->popup = NULL;
        s->parent = 0;
        s->grab = s->dismissed = false;
    }
    if (r == s->top) {
        s->top = NULL;
        s->full = false;
        free(s->title);
        s->title = NULL;
    }
    unmap(s);
}

static Resource *create(struct wl_client *client, const struct wl_interface *type,
                        int version, uint32_t id, Surface *s);

// Place every layer surface, exclusive ones first so the rest avoid them.
static void arrange_screen(int screen) {
    SDL_Rect box = screen_box(screen), out = {0, 0, box.w, box.h};
    usable[screen] = out;
    for (int exclusive = 1; exclusive >= 0; exclusive--)
        for (int level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; level >= 0; level--) {
            Surface *s;
            wl_list_for_each(s, &surfaces, link) {
                Layer *l = s->layer;
                if (s->screen != screen || !l || !l->committed || l->closed || (int)l->rule.layer != level ||
                    (l->rule.zone > 0) != exclusive)
                    continue;
                LayerRule r = l->rule;
                if (output_scale != ONE) {
                    r.width = pixels(s, r.width);
                    r.height = pixels(s, r.height);
                    r.top = pixels(s, r.top);
                    r.bottom = pixels(s, r.bottom);
                    r.left = pixels(s, r.left);
                    r.right = pixels(s, r.right);
                    if (r.zone > 0) r.zone = pixels(s, r.zone);
                }
                SDL_Rect place = layer_box(&r, out, usable[screen]);
                s->host_x = place.x;
                s->host_y = place.y;
                layer_configure(l, display, logical(place.w, output_scale), logical(place.h, output_scale));
                if (s->texture && !l->closed) layer_exclude(&r, &usable[screen]);
            }
        }
}

static void arrange(void) {
    for (int i = 0; i < SCREENS; i++) arrange_screen(i);
}

// A surface keeps its first role for good, but may be a cursor or a drag icon again.
static bool is_window(const Surface *s) {
    return s->xdg || s->top || s->popup || s->sub || s->layer || s->ime_popup || s->xrole;
}
static bool has_role(const Surface *s) { return is_window(s) || s->cursor || s->drag_icon; }

static void *claim_layer(Resource *manager, Resource *surface, Resource *output, Layer *layer) {
    Surface *s = wl_resource_get_user_data(surface);
    if (has_role(s)) {
        wl_resource_post_error(manager, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "surface already has a role");
        return NULL;
    }
    if (s->pending.buffer || s->ready.buffer || s->texture) {
        wl_resource_post_error(manager, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED, "surface has a buffer");
        return NULL;
    }
    s->layer = layer;
    // On the display asked for, else the focused one. With that gone there is nowhere to go.
    int screen = output ? screen_of(output) : focused_screen;
    put(s, screen);
    if (screen < 0 || SDL_RectEmpty(&(SDL_Rect){0, 0, screen_box(screen).w, screen_box(screen).h})) layer_close(layer);
    return s;
}

static void layer_gone(void *owner) {
    Surface *s = owner;
    unmap(s);
    s->layer = NULL;
    arrange();
}

// A popup created without an xdg parent is adopted by a layer surface.
static void adopt_popup(void *owner, Resource *xdg_popup) {
    Surface *parent = owner, *s = wl_resource_get_user_data(xdg_popup);
    if (s->popup != xdg_popup || s->parent) return;
    s->parent = parent->id;
    wl_list_remove(&s->link);
    wl_list_insert(surfaces.prev, &s->link);
}

static const LayerHost layer_host = {claim_layer, adopt_popup, layer_gone};

static void *claim_ime_popup(Resource *im, Resource *surface, ImePopup *popup) {
    Surface *s = wl_resource_get_user_data(surface);
    if (!s || has_role(s)) {
        wl_resource_post_error(im, ZWP_INPUT_METHOD_V2_ERROR_ROLE, "surface already has a role");
        return NULL;
    }
    s->ime_popup = popup;
    dirty = ALL;
    return s;
}

static void ime_popup_gone(void *owner) {
    Surface *s = owner;
    unmap(s);
    s->ime_popup = NULL;
    dirty = ALL;
}

static void ime_dirty(void) { dirty = ALL; }

static const ImeHost ime_host = {claim_ime_popup, ime_popup_gone, ime_dirty};

static void viewport_gone(Resource *r) {
    Surface *s = wl_resource_get_user_data(r);
    s->viewport = NULL;
    s->pending.source = (SDL_FRect){0}; // takes effect on the next commit
    s->pending.w = s->pending.h = 0;
}

static void destroy_request(struct wl_client *c, Resource *r) { wl_resource_destroy(r); }

static void set_source(struct wl_client *c, Resource *r, wl_fixed_t x, wl_fixed_t y,
                       wl_fixed_t w, wl_fixed_t h) {
    Surface *s = wl_resource_get_user_data(r);
    wl_fixed_t unset = wl_fixed_from_int(-1);
    if (!s->surface)
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "surface is gone");
    else if (x == unset && y == unset && w == unset && h == unset)
        s->pending.source = (SDL_FRect){0};
    else if (x < 0 || y < 0 || w <= 0 || h <= 0)
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "bad source");
    else
        s->pending.source = (SDL_FRect){wl_fixed_to_double(x), wl_fixed_to_double(y),
                                        wl_fixed_to_double(w), wl_fixed_to_double(h)};
}

static void set_destination(struct wl_client *c, Resource *r, int32_t w, int32_t h) {
    Surface *s = wl_resource_get_user_data(r);
    if (!s->surface)
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "surface is gone");
    else if (w == -1 && h == -1)
        s->pending.w = s->pending.h = 0;
    else if (w <= 0 || h <= 0 || w > 65536 || h > 65536)
        wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "bad destination");
    else {
        s->pending.w = w;
        s->pending.h = h;
    }
}

static const struct wp_viewport_interface viewport_impl = {destroy_request, set_source, set_destination};

static void get_viewport(struct wl_client *client, Resource *manager, uint32_t id, Resource *surface) {
    Surface *s = wl_resource_get_user_data(surface);
    if (s->viewport) {
        wl_resource_post_error(manager, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS, "viewport exists");
        return;
    }
    Resource *r = wl_resource_create(client, &wp_viewport_interface, 1, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &viewport_impl, s, viewport_gone);
    s->viewport = r;
}

// A video or a presentation keeps the screen from locking while its surface shows.
static struct wl_list inhibitors; // of zwp_idle_inhibitor_v1; the user data is the surface's id

static void inhibitor_gone(Resource *r) {
    wl_list_remove(wl_resource_get_link(r));
    free(wl_resource_get_user_data(r));
}

static const struct zwp_idle_inhibitor_v1_interface inhibitor_impl = {destroy_request};

static void inhibit(struct wl_client *client, Resource *manager, uint32_t id, Resource *surface) {
    uint64_t *on = malloc(sizeof *on);
    Resource *r = on ? wl_resource_create(client, &zwp_idle_inhibitor_v1_interface, 1, id) : NULL;
    if (!r) { free(on); wl_client_post_no_memory(client); return; }
    *on = ((Surface *)wl_resource_get_user_data(surface))->id;
    wl_resource_set_implementation(r, &inhibitor_impl, on, inhibitor_gone);
    wl_list_insert(&inhibitors, wl_resource_get_link(r));
}

static const struct zwp_idle_inhibit_manager_v1_interface inhibit_impl = {destroy_request, inhibit};

static void bind_inhibit(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(client, &zwp_idle_inhibit_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &inhibit_impl, NULL, NULL);
}

bool vp_inhibited(void) {
    Resource *r;
    wl_resource_for_each(r, &inhibitors) {
        const Surface *s = by_id(*(uint64_t *)wl_resource_get_user_data(r));
        if (s && s->shown) return true;
    }
    return false;
}

static const struct wp_viewporter_interface viewporter_impl = {destroy_request, get_viewport};

static void bind_viewporter(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(client, &wp_viewporter_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &viewporter_impl, NULL, NULL);
}

// -1, 0 or 1: which side of an axis an xdg_positioner anchor or gravity names.
static int side_x(uint32_t e) { return e == 3 || e == 5 || e == 6 ? -1 : e == 4 || e == 7 || e == 8; }
static int side_y(uint32_t e) { return e == 1 || e == 5 || e == 7 ? -1 : e == 2 || e == 6 || e == 8; }

// One axis of the positioner: flip if that alone fits, else slide inside [lo, hi), as the client allows.
static int place(int start, int length, int anchor, int gravity, int size, int offset,
                 bool flip, bool slide, int lo, int hi) {
    int at = start + (anchor + 1) * length / 2 + (gravity - 1) * size / 2 + offset;
    if (at >= lo && at + size <= hi) return at;
    int other = start + (1 - anchor) * length / 2 - (gravity + 1) * size / 2 + offset;
    if (flip && other >= lo && other + size <= hi) return other;
    return slide ? SDL_max(SDL_min(at, hi - size), lo) : at;
}

static void popup_configure(Surface *s) {
    const Positioner *p = &s->rule;
    Surface *parent = by_id(s->parent);
    bool placed = parent && parent->shown; // otherwise there is nothing to constrain against
    SDL_Rect screen = screen_box(placed ? parent->screen : -1);
    int left = placed ? -logical(parent->host_x, output_scale) : INT_MIN / 2;
    int top = placed ? -logical(parent->host_y, output_scale) : INT_MIN / 2;
    s->offset_x = place(p->anchor_rect.x, p->anchor_rect.w, side_x(p->anchor), side_x(p->gravity),
                        p->w, p->dx, p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X,
                        p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
                        left, placed ? logical(screen.w - parent->host_x, output_scale) : INT_MAX / 2);
    s->offset_y = place(p->anchor_rect.y, p->anchor_rect.h, side_y(p->anchor), side_y(p->gravity),
                        p->h, p->dy, p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
                        p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
                        top, placed ? logical(screen.h - parent->host_y, output_scale) : INT_MAX / 2);
    xdg_popup_send_configure(s->popup, s->offset_x, s->offset_y, p->w, p->h);
    uint32_t serial = wl_display_next_serial(display);
    xdg_surface_send_configure(s->xdg, serial);
    if (!s->configured) s->configure_serial = serial;
    s->configured = true;
}

// The viewport's crop and scale, applied to whatever buffer is current.
static void apply_size(Surface *s) {
    SDL_FRect all = {0, 0, s->texture->w, s->texture->h}, from = s->ready.source;
    Resource *viewport = s->viewport ? s->viewport : s->surface;
    int scale = s->ready.scale;
    if (scale != 1) {
        if (s->texture->w % scale || s->texture->h % scale) {
            wl_resource_post_error(s->surface, WL_SURFACE_ERROR_INVALID_SIZE, "buffer not divisible by scale");
            drop_texture(s);
            return;
        }
        all.w /= scale;
        all.h /= scale;
    }
    if (from.w <= 0) from = all;
    else if (from.x + from.w > all.w || from.y + from.h > all.h) {
        wl_resource_post_error(viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER, "source outside the buffer");
        from = all;
    } else if (!s->ready.w && (from.w != (int)from.w || from.h != (int)from.h))
        wl_resource_post_error(viewport, WP_VIEWPORT_ERROR_BAD_SIZE, "fractional size without a destination");
    s->logical_w = s->ready.w ? s->ready.w : SDL_max((int)from.w, 1);
    s->logical_h = s->ready.h ? s->ready.h : SDL_max((int)from.h, 1);
    s->source = scale == 1 ? from : (SDL_FRect){from.x * scale, from.y * scale, from.w * scale, from.h * scale};
    resize_surface(s);
}

static bool upload(Surface *s);

// Put the ready state on screen.
static void show(Surface *s) {
    State *c = &s->ready;
    wl_list_insert_list(s->frames.prev, &c->frames);
    wl_list_init(&c->frames);
    present_discard(&s->feedback); // it was for the content before
    wl_list_insert_list(&s->feedback, &c->feedback);
    wl_list_init(&c->feedback);
    move_input(c, &s->input);
    damage(s);
    // Discard what will never be shown, such as popups whose client has not seen popup_done yet.
    if (s->dismissed || (s->layer && s->layer->closed)) {
        discard(c);
        return;
    }
    // Many clients draw a cursor before they set it, so without a role the content waits for one.
    if (!s->cursor && !s->xrole && !s->sub && !s->layer && !s->drag_icon && !s->ime_popup &&
        !(s->xdg && (s->top || s->popup))) return;
    if (!c->buffer && !s->texture) c->attached = false; // nothing to take down
    s->geometry = s->next_geometry;
    s->opaque = c->opaque;
    if (s->layer && !layer_commit(s->layer)) return;
    if (!c->attached) {
        if (s->texture) apply_size(s);
        if (s->layer) {
            s->configured = true;
            arrange();
        }
        // The initial empty commit requests a configure.
        else if (s->popup && !s->configured) popup_configure(s);
        else if (s->top && !s->configured) s->visible = true;
        return;
    }
    c->attached = false;
    if (!c->buffer) {
        if (s->drag_icon) s->offset_x = s->offset_y = 0;
        unmap(s);
        arrange();
        return;
    }
    if (s->layer && !s->layer->acked) {
        wl_resource_post_error(s->layer->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "buffer before ack_configure");
        return;
    }
    if (s->xdg && !s->acked) {
        wl_resource_post_error(s->xdg, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER, "missing initial ack");
        return;
    }
    bool fresh = !s->texture;
    SDL_Rect news = c->damage;
    DmaBuf *dma = dmabuf_from(c->buffer);
    if (dma) {
        if (!dmabuf_texture(dma)) { // a failed import: keep what is on screen
            drop_buffer(c);
            return;
        }
        if (dma != s->dma) {
            dmabuf_hold(dma); // released when another buffer replaces it
            drop_texture(s);
            s->dma = dma;
            s->texture = dmabuf_texture(dma);
        }
    } else {
        if (s->dma) drop_texture(s);
        if (!upload(s)) return;
    }
    drop_buffer(c);
    // Without a word on what is new, everything is.
    c->damage = (SDL_Rect){0};
    if (SDL_RectEmpty(&news)) news = (SDL_Rect){0, 0, s->texture->w, s->texture->h};
    if (SDL_RectEmpty(&s->changed)) s->changed = news;
    else SDL_GetRectUnion(&s->changed, &news, &s->changed);
    s->version++;
    apply_size(s);
    if (s->xrole && s->xid && !s->menu) s->visible = true;
    if (s->layer) {
        if (fresh && s->layer->rule.keyboard) on_demand = s->id;
        arrange();
    }
}

// A synchronized subsurface, or any below one, changes only together with its parent.
static bool synchronized(const Surface *s) {
    for (int i = 0; i < NESTING && s && s->sub; i++, s = by_id(s->parent))
        if (s->sync) return true;
    return false;
}

static void update_cursor(void) {
    if (!cursor) out_cursor_look(cursor_hidden ? CURSOR_HIDDEN : CURSOR_ARROW);
    else if (!cursor->texture) out_cursor_look(CURSOR_HIDDEN);
    else out_cursor_look(cursor->w <= 512 && cursor->h <= 512 ? CURSOR_CLIENT : CURSOR_ARROW);
}

static void apply(Surface *s, int depth) {
    s->waiting = false;
    show(s);
    if (s == cursor) update_cursor();
    Surface *child;
    wl_list_for_each(child, &surfaces, link) {
        if (!child->sub || child->parent != s->id) continue;
        child->offset_x = child->next_x;
        child->offset_y = child->next_y;
        if (child->waiting && depth < NESTING) apply(child, depth + 1);
    }
}

static void commit(Surface *s) {
    if (s->xserial) {
        x_commit(s->id, s->xserial);
        s->xserial = 0;
    }
    State *from = &s->pending, *to = &s->ready;
    if (from->attached) {
        if (to->buffer != from->buffer) discard(to);
        set_buffer(to, from->buffer);
        drop_buffer(from);
        from->attached = false;
    }
    if (s->cursor || s->drag_icon) {
        s->offset_x = clamped(s->offset_x + from->dx);
        s->offset_y = clamped(s->offset_y + from->dy);
    }
    from->dx = from->dy = 0;
    // Scale and viewport can be set after damage in the same commit.
    if (from->surface_damage && (from->scale != 1 || from->w || from->source.w > 0))
        add_damage(to, 0, 0, LIMIT, LIMIT);
    else add_damage(to, from->damage.x, from->damage.y, from->damage.w, from->damage.h);
    from->surface_damage = false;
    from->damage = (SDL_Rect){0};
    to->scale = from->scale;
    to->opaque = from->opaque;
    to->source = from->source;
    to->w = from->w;
    to->h = from->h;
    wl_list_insert_list(to->frames.prev, &from->frames);
    wl_list_init(&from->frames);
    present_discard(&to->feedback);
    wl_list_insert_list(&to->feedback, &from->feedback);
    wl_list_init(&from->feedback);
    if (from->input_set) {
        move_input(from, &to->input);
        to->input_set = true;
    }
    if (synchronized(s)) s->waiting = true;
    else apply(s, 0);
}

// Next to a sibling, or directly above or below the parent.
static void restack(Surface *s, Surface *other, bool above) {
    bool parent = other->id == s->parent;
    if (other == s || (!parent && (!other->sub || other->parent != s->parent))) {
        wl_resource_post_error(s->sub, WL_SUBSURFACE_ERROR_BAD_SURFACE, "not a sibling or the parent");
        return;
    }
    // Only the order among siblings matters: they are drawn in list order, those below their parent first.
    s->below = parent ? !above : other->below;
    wl_list_remove(&s->link);
    if (parent) wl_list_insert(above ? &surfaces : surfaces.prev, &s->link);
    else wl_list_insert(above ? &other->link : other->link.prev, &s->link);
    damage(s);
}

// Copy a wl_shm buffer into the surface's own texture and give the buffer back.
static bool upload(Surface *s) {
    struct wl_shm_buffer *buf = wl_shm_buffer_get(s->ready.buffer);
    if (!buf) {
        wl_resource_post_error(s->surface, WL_SURFACE_ERROR_INVALID_SIZE, "unsupported buffer");
        return false;
    }
    int w = wl_shm_buffer_get_width(buf), h = wl_shm_buffer_get_height(buf);
    if (wl_shm_buffer_get_stride(buf) / 4 < w) { // libwayland only checks it against the width
        wl_resource_post_error(s->surface, WL_SURFACE_ERROR_INVALID_SIZE, "stride shorter than a row");
        return false;
    }
    SDL_PixelFormat fmt = wl_shm_buffer_get_format(buf) == WL_SHM_FORMAT_ARGB8888
                        ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_XRGB8888;
    if (s->texture && (s->texture->w != w || s->texture->h != h || s->texture->format != fmt)) {
        SDL_DestroyTexture(s->texture);
        s->texture = NULL;
    }
    bool fresh = !s->texture;
    if (fresh) s->texture = SDL_CreateTexture(renderer, fmt, SDL_TEXTUREACCESS_STREAMING, w, h);
    if (!s->texture) { wl_client_post_no_memory(wl_resource_get_client(s->surface)); return false; }
    if (fmt == SDL_PIXELFORMAT_ARGB8888) // wl_shm alpha is premultiplied
        SDL_SetTextureBlendMode(s->texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    // Only what changed. Everything for a new texture, or a client that did not say.
    SDL_Rect all = {0, 0, w, h}, part = all;
    if (!fresh && !SDL_RectEmpty(&s->ready.damage) && !SDL_GetRectIntersection(&all, &s->ready.damage, &part))
        part = (SDL_Rect){0};
    bool ok = true;
    if (part.w) {
        int stride = wl_shm_buffer_get_stride(buf);
        wl_shm_buffer_begin_access(buf);
        ok = SDL_UpdateTexture(s->texture, &part, (char *)wl_shm_buffer_get_data(buf) + part.y * stride + part.x * 4, stride);
        wl_shm_buffer_end_access(buf);
    }
    s->ready.damage = (SDL_Rect){0};
    if (!ok) { wl_client_post_no_memory(wl_resource_get_client(s->surface)); return false; }
    wl_buffer_send_release(s->ready.buffer);
    return true;
}

static void create_positioner(struct wl_client *client, int version, uint32_t id);
static void get_popup(Surface *s, Resource *xdg, uint32_t id, Resource *parent, Resource *positioner);
static void configure(Surface *s, int w, int h, bool active);

// libwayland validates request types and decodes the argument union before dispatch.
static int request(const void *type, void *target, uint32_t op,
                   const struct wl_message *msg, union wl_argument *a) {
    Resource *r = target;
    struct wl_client *client = wl_resource_get_client(r);
    Surface *s = wl_resource_get_user_data(r);
    if (type == &wl_compositor_interface) {
        if (op == 0) {
            s = calloc(1, sizeof *s);
            if (!s) { wl_client_post_no_memory(client); return 0; }
            wl_list_init(&s->frames);
            wl_list_init(&s->pending.frames);
            wl_list_init(&s->ready.frames);
            wl_list_init(&s->feedback);
            wl_list_init(&s->pending.feedback);
            wl_list_init(&s->ready.feedback);
            wl_list_insert(surfaces.prev, &s->link);
            s->pending.scale = 1;
            s->id = ++serial;
            s->screen = -1;
            s->surface = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(r), a[0].n);
            if (s->surface) {
                wl_resource_set_dispatcher(s->surface, request, &wl_surface_interface, s, destroyed);
                scale_prefer(s->surface, NULL);
            } else wl_client_post_no_memory(client);
        } else region_create(client, a[0].n);
    } else if (op == 0) { // destroy, on every other advertised interface
        wl_resource_destroy(r);
    } else if (type == &wl_subcompositor_interface) {
        Surface *child = wl_resource_get_user_data((Resource *)a[1].o);
        Surface *parent = wl_resource_get_user_data((Resource *)a[2].o);
        if (child == parent || has_role(child)) {
            wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "invalid subsurface");
        } else {
            child->sub = create(client, &wl_subsurface_interface, 1, a[0].n, child);
            child->parent = parent->id;
            child->sync = true;
            child->below = false;
            child->offset_x = child->offset_y = child->next_x = child->next_y = 0;
        }
    } else if (type == &wl_subsurface_interface && op == 1) {
        s->next_x = clamped(a[0].i);
        s->next_y = clamped(a[1].i);
    } else if (type == &wl_subsurface_interface && (op == 2 || op == 3)) { // place_above, place_below
        restack(s, wl_resource_get_user_data((Resource *)a[0].o), op == 2);
    } else if (type == &wl_subsurface_interface) { // set_sync, set_desync
        s->sync = op == 4;
        if (s->waiting && !synchronized(s)) apply(s, 0);
    } else if (type == &wl_surface_interface) {
        switch (op) {
        case 1: // attach
            set_buffer(&s->pending, (Resource *)a[0].o);
            if (wl_resource_get_version(r) < 5) {
                s->pending.dx = clamped(a[1].i);
                s->pending.dy = clamped(a[2].i);
            } else if (a[1].i || a[2].i)
                wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_OFFSET, "use wl_surface.offset");
            break;
        case 2: // damage, in surface coordinates, which a viewport or scale takes away from the buffer's
            s->pending.surface_damage = true;
            add_damage(&s->pending, clamped(a[0].i), clamped(a[1].i), clamped(a[2].i), clamped(a[3].i));
            break;
        case 7: // set_buffer_transform
            if (a[0].i != WL_OUTPUT_TRANSFORM_NORMAL)
                wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_TRANSFORM, "only normal transform supported");
            break;
        case 8: // set_buffer_scale
            if (a[0].i <= 0) wl_resource_post_error(r, WL_SURFACE_ERROR_INVALID_SCALE, "nonpositive scale");
            else s->pending.scale = a[0].i;
            break;
        case 10: // offset
            s->pending.dx = clamped(a[0].i);
            s->pending.dy = clamped(a[1].i);
            break;
        case 9: // damage_buffer
            add_damage(&s->pending, clamped(a[0].i), clamped(a[1].i), clamped(a[2].i), clamped(a[3].i));
            break;
        case 3: { // frame
            Resource *cb = wl_resource_create(client, &wl_callback_interface, 1, a[0].n);
            if (!cb) { wl_client_post_no_memory(client); break; }
            wl_resource_set_destructor(cb, drop_frame);
            wl_list_insert(s->pending.frames.prev, wl_resource_get_link(cb));
            break;
        }
        case 4: // set_opaque_region
            s->pending.opaque = region_solid((Resource *)a[0].o);
            break;
        case 5: // set_input_region
            free(s->pending.input);
            s->pending.input = a[0].o ? region_copy((Resource *)a[0].o) : NULL;
            s->pending.input_set = true;
            if (a[0].o && !s->pending.input) wl_client_post_no_memory(client);
            break;
        case 6: commit(s); break;
        }
    } else if (type == &xdg_wm_base_interface) {
        if (op == 1) create_positioner(client, wl_resource_get_version(r), a[0].n);
        if (op == 2) {
            s = wl_resource_get_user_data((Resource *)a[1].o);
            if (!s || has_role(s)) {
                wl_resource_post_error(r, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
            } else {
                discard(&s->ready); // left from its last use
                s->xdg = create(client, &xdg_surface_interface, wl_resource_get_version(r), a[0].n, s);
            }
        }
    } else if (type == &xdg_surface_interface) {
        if (op == 1) {
            if (!s->surface || s->top || s->popup) {
                wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "invalid toplevel");
            } else s->top = create(client, &xdg_toplevel_interface, wl_resource_get_version(r), a[0].n, s);
        }
        if (op == 2) get_popup(s, r, a[0].n, (Resource *)a[1].o, (Resource *)a[2].o);
        if (op == 3 && a[2].i > 0 && a[3].i > 0)
            s->next_geometry = (SDL_Rect){clamped(a[0].i), clamped(a[1].i), clamped(a[2].i), clamped(a[3].i)};
        // A popup that is repositioned early has several on their way. Any of them will do.
        if (op == 4 && s->configured && (int32_t)(a[0].u - s->configure_serial) >= 0) s->acked = true;
    } else if (type == &xdg_positioner_interface) {
        Positioner *p = wl_resource_get_user_data(r);
        if ((op == 1 && (a[0].i <= 0 || a[1].i <= 0)) || (op == 2 && (a[2].i < 0 || a[3].i < 0)))
            wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "negative size");
        else if (op == 1) { p->w = clamped(a[0].i); p->h = clamped(a[1].i); }
        else if (op == 2)
            p->anchor_rect = (SDL_Rect){clamped(a[0].i), clamped(a[1].i), clamped(a[2].i), clamped(a[3].i)};
        else if (op == 3) p->anchor = a[0].u;
        else if (op == 4) p->gravity = a[0].u;
        else if (op == 5) p->adjust = a[0].u;
        else if (op == 6) { p->dx = clamped(a[0].i); p->dy = clamped(a[1].i); }
    } else if (type == &xdg_popup_interface && op == 2) { // reposition
        s->rule = *(Positioner *)wl_resource_get_user_data((Resource *)a[0].o);
        if (s->configured && !s->dismissed) {
            xdg_popup_send_repositioned(r, a[1].u);
            popup_configure(s);
        }
    } else if (type == &xdg_popup_interface && op == 1) { // grab
        if (s->texture) wl_resource_post_error(r, XDG_POPUP_ERROR_INVALID_GRAB, "already mapped");
        else s->grab = true;
    } else if (type == &xdg_toplevel_interface && op == 2) { // set_title
        free(s->title);
        s->title = strdup(a[0].s);
        damage(s);
    } else if (type == &xdg_toplevel_interface && op >= 9 && op <= 12) {
        // The tiler decides sizes, so maximize changes nothing, but the client may wait for an answer.
        if (op >= 11) s->full = op == 11; // on the display it is on, whichever it asks for
        s->answer = true;
        damage(s);
        if (s->acked) configure(s, s->width, s->height, s->active);
    }
    return 0;
}

static Resource *create(struct wl_client *client, const struct wl_interface *type,
                        int version, uint32_t id, Surface *s) {
    Resource *r = wl_resource_create(client, type, version, id);
    if (!r) { wl_client_post_no_memory(client); return NULL; }
    wl_resource_set_dispatcher(r, request, type, s, s ? destroyed : NULL);
    return r;
}

static void free_positioner(Resource *r) { free(wl_resource_get_user_data(r)); }

static void create_positioner(struct wl_client *client, int version, uint32_t id) {
    Positioner *p = calloc(1, sizeof *p);
    Resource *r = p ? wl_resource_create(client, &xdg_positioner_interface, version, id) : NULL;
    if (!r) { free(p); wl_client_post_no_memory(client); return; }
    wl_resource_set_dispatcher(r, request, &xdg_positioner_interface, p, free_positioner);
}

static void get_popup(Surface *s, Resource *xdg, uint32_t id, Resource *parent_xdg, Resource *positioner) {
    Surface *parent = parent_xdg ? wl_resource_get_user_data(parent_xdg) : NULL;
    // Without an xdg parent, zwlr_layer_surface_v1.get_popup names one before the first commit.
    const Positioner *p = wl_resource_get_user_data(positioner);
    if (!s->surface || s->top || s->popup) {
        wl_resource_post_error(xdg, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "invalid popup");
        return;
    }
    if (!p->w || !p->anchor_rect.w || !p->anchor_rect.h) {
        wl_resource_post_error(xdg, XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete positioner");
        return;
    }
    bool valid = !parent_xdg || (parent && (parent->top || parent->popup));
    for (Surface *up = parent; valid && up; up = up->popup ? by_id(up->parent) : NULL)
        valid = up != s;
    if (!valid) {
        wl_resource_post_error(xdg, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "invalid popup parent");
        return;
    }
    s->popup = create(wl_resource_get_client(xdg), &xdg_popup_interface, wl_resource_get_version(xdg), id, s);
    s->parent = parent ? parent->id : 0;
    s->rule = *p;
    // List order is stacking order: a newer popup is above its parent and older popups.
    wl_list_remove(&s->link);
    wl_list_insert(surfaces.prev, &s->link);
}

static void bind_global(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    if (data == &wl_compositor_interface) {
        Resource *r = wl_resource_create(client, data, version, id);
        if (!r) { wl_client_post_no_memory(client); return; }
        wl_resource_set_dispatcher(r, request, data, NULL, NULL);
    } else create(client, data, version, id, NULL);
}

// A client that binds a display late still hears which of its surfaces are on it.
static void output_bound(int screen, Resource *output) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link)
        if (s->surface && s->screen == screen && wl_resource_get_client(s->surface) == wl_resource_get_client(output))
            wl_surface_send_enter(s->surface, output);
}

static Surface *mapped(uint64_t id) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link)
        if (s->id == id && (s->visible || s->layer) && s->texture) return s;
    return NULL;
}

// popup_done to grabbing popups not rooted at keep (0: all of them), topmost first.
static bool dismiss(uint64_t keep) {
    bool any = false;
    Surface *s;
    wl_list_for_each_reverse(s, &surfaces, link) {
        if (!s->popup || !s->grab || s->dismissed) continue;
        Surface *root = root_of(s);
        if (keep && root && root->id == keep) continue;
        xdg_popup_send_popup_done(s->popup);
        unmap(s);
        s->dismissed = any = true;
    }
    return any;
}

// The layer surface that takes the keyboard from the windows, if one is on screen.
static Surface *layer_keyboard(void) {
    Surface *s, *best = NULL;
    int best_rank = 0;
    wl_list_for_each(s, &surfaces, link) {
        Surface *root = root_of(s);
        if (!root || !root->layer || root->layer->closed || !root->shown || !root->texture) continue;
        const LayerRule *rule = &root->layer->rule;
        int rank = 0;
        if (s != root) rank = s->grab && !s->dismissed && s->texture ? 4 : 0;
        else if (rule->keyboard == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
                 rule->layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP) rank = rule->layer; // 2 or 3
        else if (rule->keyboard && root->id == on_demand) rank = 1;
        if (rank && rank >= best_rank) {
            best = root;
            best_rank = rank;
        }
    }
    return best;
}

void vp_focus(int screen, uint64_t id) {
    focused_screen = screen;
    if (id != window_focus) on_demand = 0; // the user moved to another window
    window_focus = id;
    Surface *s, *popup;
    Surface *layer = layer_keyboard();
    layer_keys = layer;
    if (layer) id = layer->id;
    if (id) dismiss(id); // a grab does not outlive its window's focus
    s = mapped(id);
    if (s) wl_list_for_each_reverse(popup, &surfaces, link) {
        if (popup->grab && popup->texture && root_of(popup) == s) {
            s = popup;
            break;
        }
    }
    x_focus(s ? s->xid : 0);
    seat_focus(s ? s->surface : NULL);
}

// Keep the client's pixel grid intact when it followed the configure. Preserve
// the old fit-to-tile behaviour while waiting for a resize or for a fixed-size app.
static int tile_extent(const Surface *s, int size, int tile) {
    if (output_scale == ONE || s->xrole) return tile;
    return size == pixels(s, logical(tile, output_scale)) ? size : tile;
}

// All hit tests use physical pixels. Only the final surface-local point crosses
// the protocol boundary, retaining fractional positions for high-density clients.
static wl_fixed_t local(const Surface *s, int n) {
    if (output_scale == ONE || s->xrole) return wl_fixed_from_int(n);
    return wl_fixed_from_double((double)n * ONE / output_scale);
}

// A shadow's inset was rounded for rendering. Add the exact logical inset
// back after converting the point, so input at the window origin stays exact.
static bool surface_point(const Surface *s, int x, int y, SDL_Rect g, int *lx, int *ly) {
    *lx = local(s, x) + wl_fixed_from_int(logical(g.x, output_scale));
    *ly = local(s, y) + wl_fixed_from_int(logical(g.y, output_scale));
    return !s->input || region_has(s->input, *lx >> 8, *ly >> 8);
}

static Resource *hit_subsurfaces(const Surface *parent, int sx, int sy, bool below,
                                 int depth, int *lx, int *ly) {
    if (depth == NESTING) return NULL;
    Surface *s;
    wl_list_for_each_reverse(s, &surfaces, link) {
        if (!s->sub || s->parent != parent->id || s->below != below || !s->shown || !s->texture)
            continue;
        Resource *hit = hit_subsurfaces(s, sx, sy, false, depth + 1, lx, ly);
        if (hit) return hit;
        if (SDL_PointInRect(&(SDL_Point){sx, sy}, &(SDL_Rect){s->host_x, s->host_y, s->w, s->h}) &&
            surface_point(s, sx - s->host_x, sy - s->host_y, (SDL_Rect){0}, lx, ly))
            return s->surface;
        hit = hit_subsurfaces(s, sx, sy, true, depth + 1, lx, ly);
        if (hit) return hit;
    }
    return NULL;
}

static Resource *hit_tile(Surface *s, int x, int y, int *lx, int *ly) {
    if (!s) return NULL;
    int sx = s->host_x + x, sy = s->host_y + y;
    // A grabbed pointer goes on past the edges of the tile, where only the window itself follows it.
    bool inside = SDL_PointInRect(&(SDL_Point){sx, sy}, &(SDL_Rect){s->host_x, s->host_y, s->width, s->height});
    Resource *sub = inside ? hit_subsurfaces(s, sx, sy, false, 0, lx, ly) : NULL;
    if (sub) return sub;
    SDL_Rect g = geometry(s);
    if (s->width > 0 && s->height > 0) {
        x = (int64_t)x * g.w / tile_extent(s, g.w, s->width);
        y = (int64_t)y * g.h / tile_extent(s, g.h, s->height);
    }
    if (surface_point(s, x, y, g, lx, ly) || !inside) return s->surface;
    return hit_subsurfaces(s, sx, sy, true, 0, lx, ly);
}

void vp_pointer(uint64_t id, int x, int y) {
    int lx = x, ly = y;
    Resource *target = hit_tile(mapped(id), x, y, &lx, &ly);
    seat_pointer(target, lx, ly);
}

bool vp_layer_focused(void) { return layer_keys; }

// A click decides which on-demand layer surface, if any, wants the keyboard.
static void pressed(Resource *surface) {
    Surface *root = surface ? root_of(wl_resource_get_user_data(surface)) : NULL;
    if (root && root->ime_popup) return;
    on_demand = root && root->layer && root->layer->rule.keyboard ? root->id : 0;
}

// The client under the pointer sets its image, or hides it without a surface. Without a client
// it is the arrow again.
void vp_cursor(Resource *pointer, Resource *surface, int x, int y) {
    Surface *s = surface ? wl_resource_get_user_data(surface) : NULL;
    if (s && (is_window(s) || s->drag_icon)) {
        wl_resource_post_error(pointer, WL_POINTER_ERROR_ROLE, "surface already has a role");
        return;
    }
    cursor = s;
    cursor_hidden = pointer && !s;
    if (s) {
        s->cursor = true;
        s->offset_x = -clamped(x);
        s->offset_y = -clamped(y);
        if (s->ready.attached) show(s);
    }
    update_cursor();
}

void vp_cursor_moved(int old, int slot) {
    if (old >= 0) dirty |= 1u << old;
    dirty |= 1u << slot;
}

SDL_Rect vp_cursor_box(void) {
    return (SDL_Rect){pixels(cursor, cursor->offset_x), pixels(cursor, cursor->offset_y), cursor->w, cursor->h};
}

SDL_Rect vp_draw_cursor(int slot, int x, int y) {
    Surface *s = cursor;
    SDL_Rect at = vp_cursor_box();
    at.x += x;
    at.y += y;
    put(s, slot);
    render(s, (SDL_FRect){0, 0, s->w, s->h},
           (SDL_FRect){at.x, at.y, at.w, at.h});
    present_drawn(slot, &s->frames, &s->feedback);
    return at;
}

void vp_prefer(uint64_t surface, int slot) {
    Surface *s = by_id(surface);
    if (s && s->surface) dmabuf_prefer(s->surface, slot);
}

static bool claim_drag_icon(Resource *icon, bool commit) {
    Surface *s = wl_resource_get_user_data(icon);
    if (!s || is_window(s) || s->cursor || s->drag_active)
        return false;
    if (commit) {
        s->drag_icon = true;
        s->drag_active = true;
        if (!s->texture) s->offset_x = s->offset_y = 0;
        dirty = ALL;
    }
    return true;
}

static void release_drag_icon(Resource *icon) {
    Surface *s = wl_resource_get_user_data(icon);
    if (s) s->drag_active = false;
    dirty = ALL;
}

static void drag_dirty(void) { dirty = ALL; }

static const DragHost drag_host = {claim_drag_icon, release_drag_icon, drag_dirty};

bool vp_dmabuf(void) { return gpu_buffers; }

// SDL uses GLX on X11 unless told otherwise, and only EGL can import dmabufs.
// Disable SDL's touch-to-mouse emulation so touch reaches wl_touch without duplicating pointer events.
void vp_prepare(void) {
    SDL_SetHint(SDL_HINT_VIDEO_FORCE_EGL, "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
}

void vp_stop(void) {
    if (!display) return;
    x_stop();
    wl_display_destroy_clients(display);
    screen_finish();
    dmabuf_finish();
    gpu_buffers = false;
    ime_finish();
    seat_finish();
    clipboard_finish();
    wl_display_destroy(display);
    display = NULL;
    Surface *s, *next;
    wl_list_for_each_safe(s, next, &surfaces, link) {
        wl_list_remove(&s->link);
        free(s);
    }
}

const char *vp_start(SDL_Renderer *r, bool greeter) {
    static char socket[64];
    snprintf(socket, sizeof socket, "vampire-%ld", (long)getpid());
    renderer = r;
    wl_list_init(&surfaces);
    wl_list_init(&inhibitors);
    display = wl_display_create();
    if (display) wl_display_set_default_max_buffer_size(display, UNREAD);
    if (!display || wl_display_init_shm(display) < 0 ||
        !seat_init(display) || (!greeter && !ime_init(display, &ime_host)) ||
        !clipboard_init(display) || !decoration_init(display) ||
        !present_init(display, pending_feedback) || !screen_init(display) || !scale_init(display, fraction_for) ||
        !wl_global_create(display, &zwp_idle_inhibit_manager_v1_interface, 1, NULL, bind_inhibit) ||
        !wl_global_create(display, &wl_compositor_interface, 6, (void *)&wl_compositor_interface, bind_global) ||
        !wl_global_create(display, &wl_subcompositor_interface, 1, (void *)&wl_subcompositor_interface, bind_global) ||
        !wl_global_create(display, &xdg_wm_base_interface, 3, (void *)&xdg_wm_base_interface, bind_global) ||
        !wl_global_create(display, &wp_viewporter_interface, 1, NULL, bind_viewporter) ||
        !layer_init(display, &layer_host) ||
        wl_display_add_socket(display, socket) < 0) {
        vp_stop();
        return NULL;
    }
    seat_on_press(pressed);
    clipboard_drag_host(&drag_host);
    screen_on_bound(output_bound);
    gpu_buffers = dmabuf_init(display, renderer);
    x_start(display);
    return socket;
}

struct wl_event_loop *vp_event_loop(void) { return wl_display_get_event_loop(display); }
int vp_fd(void) { return wl_event_loop_get_fd(wl_display_get_event_loop(display)); }

int vp_dispatch(void) {
    if (wl_event_loop_dispatch(wl_display_get_event_loop(display), 0) < 0) return -1;
    wl_display_flush_clients(display);
    int changed = dirty;
    dirty = 0;
    return changed;
}

// Drain one map/unmap notification. Only Blood holds workspace membership.
uint64_t vp_change(bool *opened) {
    Surface *s, *next;
    wl_list_for_each_safe(s, next, &surfaces, link) {
        if (s->known != s->visible) {
            *opened = s->known = s->visible;
            return s->id;
        }
        if (!s->surface && !s->xdg && !s->top && !s->popup && !s->sub && !s->viewport && !s->fractional && !s->layer &&
            !s->ime_popup) {
            wl_list_remove(&s->link);
            free(s);
        }
    }
    return 0;
}

void vp_close(uint64_t id) {
    Surface *target = by_id(id);
    if (target && target->xid) { x_close(target->xid); return; }
    Surface *s;
    wl_list_for_each(s, &surfaces, link)
        if (s->id == id && s->top) xdg_toplevel_send_close(s->top);
}

static void configure(Surface *s, int w, int h, bool active) {
    if (s->configured && !s->acked) return;
    if (s->configured && s->width == w && s->height == h && s->active == active && !s->answer) return;
    uint32_t flags[2];
    size_t n = 0;
    if (active) flags[n++] = XDG_TOPLEVEL_STATE_ACTIVATED;
    if (s->full) flags[n++] = XDG_TOPLEVEL_STATE_FULLSCREEN;
    struct wl_array states = {n * sizeof *flags, sizeof flags, flags};
    xdg_toplevel_send_configure(s->top, logical(w, output_scale), logical(h, output_scale), &states);
    uint32_t serial = wl_display_next_serial(display);
    xdg_surface_send_configure(s->xdg, serial);
    if (!s->configured) s->configure_serial = serial;
    s->configured = true;
    s->width = w;
    s->height = h;
    s->active = active;
    s->answer = false;
}

// x, y is where the parent's surface origin is on screen.
static void draw_subsurfaces(const Surface *parent, int x, int y, bool below, int depth) {
    if (depth == NESTING) return;
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (!s->sub || s->parent != parent->id || s->below != below || !s->texture) continue;
        int dx = pixels(s, s->offset_x), dy = pixels(s, s->offset_y);
        s->host_x = x + dx;
        s->host_y = y + dy;
        // Adjacent subsurfaces must use the same rounded edge.
        if (output_scale != ONE) {
            s->w = pixels(s, s->offset_x + s->logical_w) - dx;
            s->h = pixels(s, s->offset_y + s->logical_h) - dy;
        }
        draw_subsurfaces(s, s->host_x, s->host_y, true, depth + 1);
        render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){s->host_x, s->host_y, s->w, s->h});
        put(s, parent->screen);
        s->drawn = s->shown = true;
        draw_subsurfaces(s, s->host_x, s->host_y, false, depth + 1);
    }
}

const char *vp_draw(uint64_t id, int x, int y, int w, int h, bool active) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (s->id != id || !s->visible) continue;
        put(s, out_painting());
        if (s->xid) {
            SDL_Rect screen = screen_box(s->screen); // X11 has one space for every display
            x_configure(s->xid, screen.x + x, screen.y + y, w, h);
            s->width = w;
            s->height = h;
        } else configure(s, w, h, active);
        s->drawn = s->shown = true;
        s->host_x = x;
        s->host_y = y;
        SDL_Rect g = geometry(s);
        scene_clip(&(SDL_Rect){x, y, w, h});
        draw_subsurfaces(s, x - g.x, y - g.y, true, 0);
        if (s->texture) render(s, (SDL_FRect){g.x, g.y, g.w, g.h},
                               (SDL_FRect){x, y, tile_extent(s, g.w, w), tile_extent(s, g.h, h)});
        draw_subsurfaces(s, x - g.x, y - g.y, false, 0);
        scene_clip(NULL);
        return s->title;
    }
    return NULL;
}

// An X menu without a parent is placed on the desktop, not on a display.
static bool floating(const Surface *s) { return s->menu && !s->parent; }

// Where a popup is on a display. False if it is not on it.
static bool popup_box(const Surface *s, int screen, SDL_Rect *box) {
    if ((!s->popup && !s->menu) || !s->texture) return false;
    SDL_Rect g = geometry(s), out = screen_box(screen);
    if (!floating(s)) {
        *box = (SDL_Rect){s->host_x, s->host_y, g.w, g.h};
        return s->screen == screen;
    }
    *box = (SDL_Rect){s->offset_x - out.x, s->offset_y - out.y, g.w, g.h};
    return SDL_HasRectIntersection(box, &(SDL_Rect){0, 0, out.w, out.h});
}

// A layer surface's popups go with the top layers, whenever Blood draws the other popups.
static void draw_popups(bool of_layers) {
    int screen = out_painting();
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if ((!s->popup && !s->menu) || !s->texture || (root_of(s) && root_of(s)->layer) != of_layers) continue;
        SDL_Rect box;
        if (!floating(s)) {
            Surface *parent = by_id(s->parent); // earlier in the list, so already drawn
            if (!parent || parent->screen != screen || !parent->drawn) continue;
            s->host_x = parent->host_x + pixels(s, s->offset_x);
            s->host_y = parent->host_y + pixels(s, s->offset_y);
            put(s, screen);
        }
        if (!popup_box(s, screen, &box)) continue;
        if (floating(s) && (s->screen < 0 || (box.x >= 0 && box.y >= 0))) put(s, screen);
        SDL_Rect g = geometry(s);
        draw_subsurfaces(s, box.x - g.x, box.y - g.y, true, 0);
        render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){box.x - g.x, box.y - g.y, s->w, s->h});
        s->drawn = s->shown = true;
        draw_subsurfaces(s, box.x - g.x, box.y - g.y, false, 0);
    }
}

// Popups are drawn after every window.
void vp_draw_popups(void) { draw_popups(false); }

static bool in_band(const Surface *s, int screen, int level, bool above) {
    return s->screen == screen && s->layer && !s->layer->closed && s->texture && (int)s->layer->rule.layer == level &&
           above == (level >= ZWLR_LAYER_SHELL_V1_LAYER_TOP);
}

// Background and bottom layers go below the windows (above = false), top and overlay above.
void vp_draw_layers(bool above) {
    for (int level = 0; level <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; level++) {
        Surface *s;
        wl_list_for_each(s, &surfaces, link) {
            if (!in_band(s, out_painting(), level, above)) continue;
            draw_subsurfaces(s, s->host_x, s->host_y, true, 0);
            render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){s->host_x, s->host_y, s->w, s->h});
            s->drawn = s->shown = true;
            draw_subsurfaces(s, s->host_x, s->host_y, false, 0);
        }
    }
    if (above) draw_popups(true);
}

static Resource *hit_popup_surface(Surface *s, int screen, int x, int y, int *lx, int *ly) {
    SDL_Rect box;
    if (!s->shown || s->xicon || !popup_box(s, screen, &box)) return NULL;
    Resource *sub = hit_subsurfaces(s, x, y, false, 0, lx, ly);
    if (sub) return sub;
    SDL_Rect g = geometry(s);
    if (SDL_PointInRect(&(SDL_Point){x, y}, &box) && surface_point(s, x - box.x, y - box.y, g, lx, ly))
        return s->surface;
    return hit_subsurfaces(s, x, y, true, 0, lx, ly);
}

static Resource *find_popup(int screen, int x, int y, bool of_layers, bool any_root, int *lx, int *ly) {
    Surface *s;
    wl_list_for_each_reverse(s, &surfaces, link) {
        if (!any_root && ((root_of(s) && root_of(s)->layer) != of_layers)) continue;
        Resource *hit = hit_popup_surface(s, screen, x, y, lx, ly);
        if (hit) return hit;
    }
    return NULL;
}

static Resource *find_layer(int screen, int x, int y, bool above, int *lx, int *ly) {
    if (above) {
        Resource *popup = find_popup(screen, x, y, true, false, lx, ly);
        if (popup) return popup;
    }
    for (int level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; level >= 0; level--) {
        Surface *s;
        wl_list_for_each_reverse(s, &surfaces, link) {
            if (!in_band(s, screen, level, above) || !s->shown) continue;
            Resource *sub = hit_subsurfaces(s, x, y, false, 0, lx, ly);
            if (sub) return sub;
            if (SDL_PointInRect(&(SDL_Point){x, y}, &(SDL_Rect){s->host_x, s->host_y, s->w, s->h}) &&
                surface_point(s, x - s->host_x, y - s->host_y, (SDL_Rect){0}, lx, ly))
                return s->surface;
            sub = hit_subsurfaces(s, x, y, true, 0, lx, ly);
            if (sub) return sub;
        }
    }
    return NULL;
}

// Like vp_popup_pointer, for the layer surfaces of one band.
bool vp_layer_pointer(int screen, int x, int y, bool above) {
    int lx = 0, ly = 0;
    Resource *hit = find_layer(screen, x, y, above, &lx, &ly);
    if (!hit) return false;
    seat_pointer(hit, lx, ly);
    return true;
}

// How far exclusive zones reach in from each edge, in physical pixels.
void vp_exclusive(int *top, int *right, int *bottom, int *left) {
    int screen = out_painting();
    SDL_Rect out = screen_box(screen), u;
    arrange_screen(screen);
    u = usable[screen];
    *top = u.y;
    *left = u.x;
    *right = out.w - u.x - u.w;
    *bottom = out.h - u.y - u.h;
}

static void flush_clients(void) {
    if (display) wl_display_flush_clients(display);
}

static Surface *nth_ime_popup(int index) {
    int n = 0;
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (!s->ime_popup || !ime_popup_active(s->ime_popup) || !s->texture) continue;
        if (n == index) return s;
        n++;
    }
    return NULL;
}

// Where the text cursor is on its display, in pixels. An app that never told gets its corner.
static bool ime_cursor(int *screen, SDL_Rect *out) {
    SDL_Rect cur = {0};
    bool known = false;
    Resource *focused = ime_focused_surface(&cur, &known);
    Surface *s = focused ? wl_resource_get_user_data(focused) : NULL;
    if (!s || s->screen < 0) return false;
    *screen = s->screen;
    *out = (SDL_Rect){s->host_x, s->host_y, 0, 0};
    if (!known) return true;
    int right = pixels(s, cur.x + cur.w), bottom = pixels(s, cur.y + cur.h);
    cur.x = pixels(s, cur.x);
    cur.y = pixels(s, cur.y);
    cur.w = right - cur.x;
    cur.h = bottom - cur.y;
    SDL_Rect g = geometry(s), box;
    if (popup_box(s, s->screen, &box)) {
        out->x = box.x - g.x;
        out->y = box.y - g.y;
    } else if (s->top) {
        cur.x -= g.x;
        cur.y -= g.y;
        // An app that has not followed a new size yet is drawn stretched.
        if (g.w > 0 && g.h > 0 && s->width > 0 && s->height > 0) {
            int w = tile_extent(s, g.w, s->width), h = tile_extent(s, g.h, s->height);
            cur = (SDL_Rect){(int64_t)cur.x * w / g.w, (int64_t)cur.y * h / g.h,
                             (int64_t)cur.w * w / g.w, (int64_t)cur.h * h / g.h};
        }
    }
    *out = (SDL_Rect){out->x + cur.x, out->y + cur.y, cur.w, cur.h};
    return true;
}

typedef struct {
    SDL_Rect cursor;
    int w, h, screen_w, screen_h;
} ImeSpot;

bool vp_ime_popup(int index, ImeSpot *spot) {
    Surface *s = nth_ime_popup(index);
    int screen;
    if (!s || !ime_cursor(&screen, &spot->cursor)) return false;
    SDL_Rect all = screen_box(screen);
    spot->w = s->w;
    spot->h = s->h;
    spot->screen_w = all.w;
    spot->screen_h = all.h;
    return true;
}

bool vp_place_ime_popup(int index, int x, int y) {
    Surface *s = nth_ime_popup(index);
    int screen;
    SDL_Rect cur;
    if (!s || !ime_cursor(&screen, &cur)) return false;
    bool moved = s->host_x != x || s->host_y != y || s->screen != screen;
    s->host_x = x;
    s->host_y = y;
    put(s, screen);
    ime_popup_rect(s->ime_popup, (SDL_Rect){logical(cur.x - x, output_scale), logical(cur.y - y, output_scale),
                                            logical(cur.w, output_scale), logical(cur.h, output_scale)});
    flush_clients();
    return moved;
}

void vp_draw_ime_popups(void) {
    int screen = out_painting();
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (!s->ime_popup || !ime_popup_active(s->ime_popup) || !s->texture || s->screen != screen) continue;
        draw_subsurfaces(s, s->host_x, s->host_y, true, 0);
        render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){s->host_x, s->host_y, s->w, s->h});
        s->drawn = s->shown = true;
        draw_subsurfaces(s, s->host_x, s->host_y, false, 0);
    }
}

static Resource *find_ime_popup(int screen, int x, int y, int *lx, int *ly) {
    Surface *s;
    wl_list_for_each_reverse(s, &surfaces, link) {
        if (!s->ime_popup || !ime_popup_active(s->ime_popup) || !s->shown || !s->texture || s->screen != screen)
            continue;
        Resource *sub = hit_subsurfaces(s, x, y, false, 0, lx, ly);
        if (sub) return sub;
        if (SDL_PointInRect(&(SDL_Point){x, y}, &(SDL_Rect){s->host_x, s->host_y, s->w, s->h}) &&
            surface_point(s, x - s->host_x, y - s->host_y, (SDL_Rect){0}, lx, ly))
            return s->surface;
        sub = hit_subsurfaces(s, x, y, true, 0, lx, ly);
        if (sub) return sub;
    }
    return NULL;
}

bool vp_ime_pointer(int screen, int x, int y) {
    int lx = 0, ly = 0;
    Resource *hit = find_ime_popup(screen, x, y, &lx, &ly);
    if (!hit) return false;
    seat_pointer(hit, lx, ly);
    return true;
}

bool vp_touch_ime_down(int32_t id, int screen, int x, int y) {
    int lx = 0, ly = 0;
    Resource *hit = find_ime_popup(screen, x, y, &lx, &ly);
    if (!hit) return false;
    seat_touch_down(id, hit, lx, ly);
    flush_clients();
    return true;
}

// If a drawn popup contains the host point, move pointer focus there and return true.
bool vp_popup_pointer(int screen, int x, int y) {
    int lx = 0, ly = 0;
    Resource *hit = find_popup(screen, x, y, false, true, &lx, &ly);
    if (!hit) return false;
    seat_pointer(hit, lx, ly);
    return true;
}

static Surface *held_menu(void) {
    Resource *r = seat_pointer_surface();
    Surface *s = r ? wl_resource_get_user_data(r) : NULL;
    return s && s->xrole && s->menu && !s->xicon && s->shown ? s : NULL;
}

bool vp_popup_held(void) { return held_menu() != NULL; }

// An X menu keeps the pointer while a button is held on it, wherever that goes. Xwayland has no other
// way to follow a drag out of one.
bool vp_popup_motion(int screen, int x, int y) {
    Surface *s = held_menu();
    if (!s) return false;
    SDL_Rect box = {0};
    popup_box(s, screen, &box);
    int lx = 0, ly = 0;
    surface_point(s, x - box.x, y - box.y, geometry(s), &lx, &ly);
    seat_pointer(s->surface, lx, ly);
    return true;
}

// Send popup_done to every grabbing popup. True if there were any.
bool vp_dismiss_popups(void) { return dismiss(0); }

static int drag_screen; // the display the drag was last over

void vp_draw_drag_icon(void) {
    int x = 0, y = 0;
    Resource *r = clipboard_drag_icon(&x, &y);
    if (!r || out_painting() != drag_screen) return;
    Surface *s = wl_resource_get_user_data(r);
    if (!s || !s->texture) return;
    put(s, drag_screen);
    int ix = x + pixels(s, s->offset_x), iy = y + pixels(s, s->offset_y);
    draw_subsurfaces(s, ix, iy, true, 0);
    render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){ix, iy, s->w, s->h});
    s->drawn = true;
    draw_subsurfaces(s, ix, iy, false, 0);
}

void vp_drag_set_action(uint32_t action) {
    clipboard_drag_set_action(action);
    flush_clients();
}

bool vp_drag_layer(int screen, int x, int y, bool above) {
    drag_screen = screen;
    int lx = 0, ly = 0;
    Resource *hit = find_layer(screen, x, y, above, &lx, &ly);
    if (!hit) return false;
    clipboard_drag_motion(hit, x, y, lx, ly);
    flush_clients();
    return true;
}

bool vp_drag_popup(int screen, int x, int y) {
    int lx = 0, ly = 0;
    Resource *hit = find_popup(screen, x, y, false, true, &lx, &ly);
    if (!hit) return false;
    clipboard_drag_motion(hit, x, y, lx, ly);
    flush_clients();
    return true;
}

bool vp_drag_tile(uint64_t id, int x, int y) {
    Surface *s = mapped(id);
    if (!s) return false;
    int lx = 0, ly = 0;
    Resource *hit = hit_tile(s, x - s->host_x, y - s->host_y, &lx, &ly);
    if (!hit) return false;
    clipboard_drag_motion(hit, x, y, lx, ly);
    flush_clients();
    return true;
}

void vp_drag_none(int screen, int x, int y) {
    drag_screen = screen;
    clipboard_drag_motion(NULL, x, y, 0, 0);
    flush_clients();
}

void vp_drag_drop(void) {
    clipboard_drag_drop();
    flush_clients();
}

void vp_drag_cancel(void) {
    clipboard_drag_cancel();
    flush_clients();
}

void vp_drag_button_up(uint32_t code) { seat_button_up_silent(code); }

void vp_touch_present(bool on) {
    if (seat_has_touch(on)) flush_clients();
}

bool vp_touch_layer_down(int32_t id, int screen, int x, int y, bool above) {
    int lx = 0, ly = 0;
    Resource *hit = find_layer(screen, x, y, above, &lx, &ly);
    if (!hit) return false;
    seat_touch_down(id, hit, lx, ly);
    flush_clients();
    return true;
}

bool vp_touch_popup_down(int32_t id, int screen, int x, int y) {
    int lx = 0, ly = 0;
    Resource *hit = find_popup(screen, x, y, false, true, &lx, &ly);
    if (!hit) return false;
    seat_touch_down(id, hit, lx, ly);
    flush_clients();
    return true;
}

bool vp_touch_tile_down(int32_t id, uint64_t tile_id, int x, int y) {
    Surface *s = mapped(tile_id);
    if (!s) return false;
    int lx = 0, ly = 0;
    Resource *hit = hit_tile(s, x - s->host_x, y - s->host_y, &lx, &ly);
    if (!hit) return false;
    seat_touch_down(id, hit, lx, ly);
    flush_clients();
    return true;
}

void vp_touch_motion(int32_t id, int screen, int x, int y) {
    Resource *r = seat_touch_surface(id);
    if (!r) return;
    Surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    int lx = x - s->host_x, ly = y - s->host_y;
    SDL_Rect box, g = {0};
    if (popup_box(s, screen, &box)) {
        g = geometry(s);
        lx = x - box.x;
        ly = y - box.y;
    } else if (!s->sub && !s->layer && !s->ime_popup) {
        g = geometry(s);
        if (s->width > 0 && s->height > 0) {
            lx = (int64_t)lx * g.w / tile_extent(s, g.w, s->width);
            ly = (int64_t)ly * g.h / tile_extent(s, g.h, s->height);
        }
    }
    surface_point(s, lx, ly, g, &lx, &ly);
    seat_touch_motion(id, lx, ly);
    flush_clients();
}

void vp_touch_up(int32_t id) {
    seat_touch_up(id);
    flush_clients();
}

void vp_touch_cancel(void) {
    seat_touch_cancel();
    flush_clients();
}

void vp_presented(int screen) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (s->screen != screen) continue;
        // Withhold frame callbacks while a workspace is hidden.
        if (s->drawn) present_drawn(screen, &s->frames, &s->feedback);
        else if (s->visible && s->active) configure(s, s->width, s->height, false);
        if (s->drawn) {
            s->since = s->version;
            s->changed = (SDL_Rect){0};
        }
        s->shown = s->drawn;
        s->drawn = false;
    }
}

void vp_landed(int slot, Landing landing) {
    if (!display) return;
    present_landed(slot, landing);
    wl_display_flush_clients(display);
}

// Nothing may take input any more: the screen is locking.
void vp_hide(void) {
    seat_pointer(NULL, 0, 0);
    Surface *s;
    wl_list_for_each(s, &surfaces, link) s->shown = s->drawn = false;
    x_focus(0);
    seat_focus(NULL);
    flush_clients();
}

void vp_scale(int scale) {
    if (output_scale == scale) return;
    output_scale = scale;
    screen_rescale();
    x_density();
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (!s->surface || s->xrole) continue;
        scale_prefer(s->surface, s->fractional);
        if (s->texture) resize_surface(s);
        if (s->top) s->answer = true;
    }
    if (cursor) update_cursor();
    arrange();
    dirty = ALL;
    wl_display_flush_clients(display);
}

// A display arrived, moved or changed size.
void vp_screen(int screen, int x, int y, int w, int h, int mhz, int mm_w, int mm_h,
               const char *name, size_t name_len, const char *about, size_t about_len) {
    screen_set(screen, (SDL_Rect){x, y, w, h}, mhz, mm_w, mm_h, name, name_len, about, about_len);
    arrange();
    wl_display_flush_clients(display);
}

void vp_screen_gone(int screen) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (s->screen != screen) continue;
        if (s->layer) layer_close(s->layer);
        put(s, -1);
        s->shown = s->drawn = false;
    }
    vp_landed(screen, (Landing){.at = out_now()});
    screen_remove(screen);
    wl_display_flush_clients(display);
}
