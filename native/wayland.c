// C ABI boundary for libwayland resources and SDL texture uploads.
// No layout, focus or workspace policy here. All callbacks run on the host thread.
#include <SDL3/SDL.h>
#include <wayland-server.h>
#include <unistd.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "seat.h"
#include "xwayland.h"
#include "clipboard.h"
#include "decoration.h"
#include "dmabuf.h"
#include "layer.h"
#include "generated/xdg-shell.h"
#include "generated/xdg-shell.c"
#include "generated/viewporter.h"
#include "generated/viewporter.c"
#include "generated/idle-inhibit.h"
#include "generated/idle-inhibit.c"

#define LIMIT 65536      // client offsets and sizes are clamped so box arithmetic cannot overflow
#define NESTING 16       // subsurfaces deeper than this are not drawn
#define UNREAD (1 << 20) // bytes a busy client may leave unread before it is disconnected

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
    struct wl_list frames;
    SDL_FRect source; // viewport crop of the buffer; empty means all of it
    int w, h;         // viewport destination; 0 means unset
    SDL_Rect damage;  // buffer pixels that changed since the last upload
    bool attached;
} State;

typedef struct {
    struct wl_list link, frames;
    State pending, ready; // requested; committed and, for a synchronized subsurface, awaiting its parent
    Resource *surface, *xdg, *top, *popup, *sub, *viewport;
    Layer *layer;
    DmaBuf *dma; // what texture belongs to; NULL when the surface owns it (shm)
    int w, h; // surface size, set with source when there is a texture
    SDL_FRect source; // of the buffer
    uint64_t parent; // of a subsurface or a popup
    int offset_x, offset_y; // from the parent surface (sub) or parent window geometry (popup)
    int next_x, next_y; // offset of a subsurface once its parent commits
    int host_x, host_y; // where the window geometry was last drawn
    SDL_Rect geometry, next_geometry;
    Positioner rule;
    SDL_Texture *texture;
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
    bool scaled; // buffer pixels are not surface pixels
} Surface;

static struct wl_display *display;
static SDL_Rect usable; // what layer exclusive zones leave of the output
static uint64_t on_demand, window_focus; // layer surface holding on-demand keys; Blood's last choice
static bool layer_keys, gpu_buffers;
static struct wl_list surfaces, outputs;
static SDL_Renderer *renderer;
static uint64_t serial;
static bool dirty;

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

// Give back a committed buffer that will never be shown.
static void discard(State *c) {
    if (c->buffer) wl_buffer_send_release(c->buffer);
    drop_buffer(c);
    c->attached = false;
}

static void drop_frame(Resource *r) { wl_list_remove(wl_resource_get_link(r)); }

static void finish_frames(struct wl_list *frames, bool send) {
    Resource *cb, *next;
    wl_resource_for_each_safe(cb, next, frames) {
        if (send) wl_callback_send_done(cb, (uint32_t)SDL_GetTicks());
        wl_resource_destroy(cb);
    }
}

static void drop_texture(Surface *s) {
    if (s->dma) dmabuf_drop(s->dma);
    else if (s->texture) SDL_DestroyTexture(s->texture);
    s->dma = NULL;
    s->texture = NULL;
}

static void unmap(Surface *s) {
    drop_texture(s);
    if (s->layer) layer_reset(s->layer);
    if (on_demand == s->id) on_demand = 0;
    s->visible = s->configured = s->acked = s->drawn = s->shown = false;
    dirty = true;
}

static Surface *by_id(uint64_t id) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link)
        if (s->id == id) return s;
    return NULL;
}

// The toplevel a popup chain hangs from. get_popup keeps the chain acyclic.
static Surface *root_of(Surface *s) {
    while (s && s->popup) s = by_id(s->parent);
    return s;
}

// Draw region, in surface coordinates, to dst.
static void render(const Surface *s, SDL_FRect region, SDL_FRect dst) {
    float x = s->source.w / s->w, y = s->source.h / s->h;
    SDL_FRect src = {s->source.x + region.x * x, s->source.y + region.y * y, region.w * x, region.h * y};
    SDL_RenderTexture(renderer, s->texture, &src, &dst);
}

// The part of the surface that is the window, without client-side shadows.
static SDL_Rect geometry(const Surface *s) {
    SDL_Rect full = {0, 0, s->texture ? s->w : 0, s->texture ? s->h : 0}, out;
    if (s->geometry.w > 0 && SDL_GetRectIntersection(&s->geometry, &full, &out)) return out;
    return full;
}

uint64_t vp_x_role(Resource *surface) {
    Surface *s = wl_resource_get_user_data(surface);
    s->xrole = true;
    return s->id;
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
                 int x, int y, bool menu, bool full) {
    Surface *s = by_id(id);
    if (!s || !s->surface) return;
    s->xid = xid;
    s->full = full;
    s->menu = menu;
    s->parent = menu ? parent : 0;
    s->offset_x = x;
    s->offset_y = y;
    free(s->title);
    s->title = title ? strdup(title) : NULL;
    if (!xid) unmap(s);
    else s->visible = !menu && s->texture;
    dirty = true;
}

static uint64_t activation;

void vp_x_activate(uint64_t id) {
    activation = id;
    dirty = true;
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
        if (s->xrole) {
            x_forget(s->id);
            free(s->title);
            s->title = NULL;
        }
        s->surface = NULL;
        drop_buffer(&s->pending);
        discard(&s->ready);
        finish_frames(&s->pending.frames, false);
        finish_frames(&s->ready.frames, false);
        finish_frames(&s->frames, false);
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
        free(s->title);
        s->title = NULL;
    }
    unmap(s);
}

static Resource *create(struct wl_client *client, const struct wl_interface *type,
                        int version, uint32_t id, Surface *s);

static void enter_outputs(Surface *s) {
    Resource *out;
    wl_resource_for_each(out, &outputs)
        if (wl_resource_get_client(out) == wl_resource_get_client(s->surface))
            wl_surface_send_enter(s->surface, out);
}

// Place every layer surface, exclusive ones first so the rest avoid them.
static void arrange(void) {
    SDL_Rect out = {0};
    SDL_GetRenderOutputSize(renderer, &out.w, &out.h);
    usable = out;
    for (int exclusive = 1; exclusive >= 0; exclusive--)
        for (int level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; level >= 0; level--) {
            Surface *s;
            wl_list_for_each(s, &surfaces, link) {
                Layer *l = s->layer;
                if (!l || !l->committed || l->closed || (int)l->rule.layer != level || (l->rule.zone > 0) != exclusive)
                    continue;
                SDL_Rect box = layer_box(&l->rule, out, usable);
                s->host_x = box.x;
                s->host_y = box.y;
                layer_configure(l, display, box.w, box.h);
                if (s->texture && !l->closed) layer_exclude(&l->rule, &usable);
            }
        }
}

static void *claim_layer(Resource *manager, Resource *surface, Layer *layer) {
    Surface *s = wl_resource_get_user_data(surface);
    if (s->xdg || s->top || s->popup || s->sub || s->layer) {
        wl_resource_post_error(manager, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "surface already has a role");
        return NULL;
    }
    if (s->pending.buffer || s->ready.buffer || s->texture) {
        wl_resource_post_error(manager, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED, "surface has a buffer");
        return NULL;
    }
    s->layer = layer;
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
    int w = 0, h = 0;
    SDL_GetRenderOutputSize(renderer, &w, &h);
    bool placed = parent && parent->shown; // otherwise there is nothing to constrain against
    int left = placed ? -parent->host_x : INT_MIN / 2, top = placed ? -parent->host_y : INT_MIN / 2;
    s->offset_x = place(p->anchor_rect.x, p->anchor_rect.w, side_x(p->anchor), side_x(p->gravity),
                        p->w, p->dx, p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X,
                        p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
                        left, placed ? left + w : INT_MAX / 2);
    s->offset_y = place(p->anchor_rect.y, p->anchor_rect.h, side_y(p->anchor), side_y(p->gravity),
                        p->h, p->dy, p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
                        p->adjust & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
                        top, placed ? top + h : INT_MAX / 2);
    xdg_popup_send_configure(s->popup, s->offset_x, s->offset_y, p->w, p->h);
    s->configure_serial = wl_display_next_serial(display);
    xdg_surface_send_configure(s->xdg, s->configure_serial);
    s->configured = true;
}

// The viewport's crop and scale, applied to whatever buffer is current.
static void apply_size(Surface *s) {
    SDL_FRect all = {0, 0, s->texture->w, s->texture->h}, from = s->ready.source;
    Resource *viewport = s->viewport ? s->viewport : s->surface;
    if (from.w <= 0) from = all;
    else if (from.x + from.w > all.w || from.y + from.h > all.h) {
        wl_resource_post_error(viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER, "source outside the buffer");
        from = all;
    } else if (!s->ready.w && (from.w != (int)from.w || from.h != (int)from.h))
        wl_resource_post_error(viewport, WP_VIEWPORT_ERROR_BAD_SIZE, "fractional size without a destination");
    s->source = from;
    s->w = s->ready.w ? s->ready.w : SDL_max((int)from.w, 1);
    s->h = s->ready.h ? s->ready.h : SDL_max((int)from.h, 1);
}

static bool upload(Surface *s);
static void arrange(void);
static void enter_outputs(Surface *s);

// Put the ready state on screen.
static void show(Surface *s) {
    State *c = &s->ready;
    wl_list_insert_list(s->frames.prev, &c->frames);
    wl_list_init(&c->frames);
    dirty = true;
    // Discard what will never be shown: cursor surfaces, and popups whose client has not
    // seen popup_done yet. A reused surface must not inherit a stale attach.
    bool role = s->xrole || s->sub || s->layer || (s->xdg && (s->top || s->popup));
    if (!role || s->dismissed || (s->layer && s->layer->closed)) {
        discard(c);
        return;
    }
    if (!c->buffer && !s->texture) c->attached = false; // nothing to take down
    s->geometry = s->next_geometry;
    if (s->layer && !layer_commit(s->layer)) return;
    if (!c->attached) {
        if (s->texture) apply_size(s);
        if (s->layer) {
            if (!s->configured) enter_outputs(s);
            s->configured = true;
            arrange();
        }
        // The initial empty commit requests a configure.
        else if (s->popup && !s->configured) {
            popup_configure(s);
            enter_outputs(s);
        }
        else if (s->top && !s->configured) s->visible = true;
        return;
    }
    c->attached = false;
    if (!c->buffer) {
        unmap(s);
        arrange();
        return;
    }
    if (s->layer && !s->layer->acked) {
        wl_resource_post_error(s->layer->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "buffer before ack_configure");
        return;
    }
    if (!s->xrole && !s->sub && !s->layer && !s->acked) {
        wl_resource_post_error(s->xdg, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER, "missing initial ack");
        return;
    }
    bool fresh = !s->texture;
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

static void apply(Surface *s, int depth) {
    s->waiting = false;
    show(s);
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
        enter_outputs(s);
    }
    State *from = &s->pending, *to = &s->ready;
    if (from->attached) {
        if (to->buffer != from->buffer) discard(to);
        set_buffer(to, from->buffer);
        drop_buffer(from);
        from->attached = false;
    }
    add_damage(to, from->damage.x, from->damage.y, from->damage.w, from->damage.h);
    from->damage = (SDL_Rect){0};
    to->source = from->source;
    to->w = from->w;
    to->h = from->h;
    wl_list_insert_list(to->frames.prev, &from->frames);
    wl_list_init(&from->frames);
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
    dirty = true;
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
            wl_list_insert(surfaces.prev, &s->link);
            s->id = ++serial;
            s->surface = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(r), a[0].n);
            if (s->surface) wl_resource_set_dispatcher(s->surface, request, &wl_surface_interface, s, destroyed);
            else wl_client_post_no_memory(client);
        } else create(client, &wl_region_interface, 1, a[0].n, NULL);
    } else if (op == 0) { // destroy, on every other advertised interface
        wl_resource_destroy(r);
    } else if (type == &wl_subcompositor_interface) {
        Surface *child = wl_resource_get_user_data((Resource *)a[1].o);
        Surface *parent = wl_resource_get_user_data((Resource *)a[2].o);
        if (child == parent || child->sub || child->xdg || child->top || child->popup || child->layer) {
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
            break;
        case 2: // damage, in surface coordinates, which a viewport or scale takes away from the buffer's
            if (s->scaled || s->pending.w || s->pending.source.w > 0) add_damage(&s->pending, 0, 0, LIMIT, LIMIT);
            else add_damage(&s->pending, clamped(a[0].i), clamped(a[1].i), clamped(a[2].i), clamped(a[3].i));
            break;
        case 8: s->scaled = a[0].i != 1; break; // set_buffer_scale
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
        case 6: commit(s); break;
        }
    } else if (type == &xdg_wm_base_interface) {
        if (op == 1) create_positioner(client, wl_resource_get_version(r), a[0].n);
        if (op == 2) {
            s = wl_resource_get_user_data((Resource *)a[1].o);
            if (!s || s->xdg || s->top || s->popup || s->sub || s->layer) {
                wl_resource_post_error(r, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
            } else s->xdg = create(client, &xdg_surface_interface, wl_resource_get_version(r), a[0].n, s);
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
        if (op == 4 && s->configured && a[0].u == s->configure_serial) s->acked = true;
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
        dirty = true;
    } else if (type == &xdg_toplevel_interface && op >= 9 && op <= 12) {
        // Maximize and fullscreen. The tiler decides sizes, but the client may wait for an answer.
        s->answer = dirty = true;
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

static void release_output(struct wl_client *c, Resource *r) { wl_resource_destroy(r); }
static const struct wl_output_interface output_impl = {release_output};

static void send_output(Resource *r, int w, int h) {
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, w, h, 60000);
    if (wl_resource_get_version(r) >= 2) wl_output_send_done(r);
}

static void bind_output(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &wl_output_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &output_impl, NULL, drop_frame);
    wl_list_insert(&outputs, wl_resource_get_link(r));
    int w, h;
    SDL_GetRenderOutputSize(renderer, &w, &h);
    wl_output_send_geometry(r, 0, 0, w * 254 / 960, h * 254 / 960,
        WL_OUTPUT_SUBPIXEL_UNKNOWN, "Vampire", "Nested", WL_OUTPUT_TRANSFORM_NORMAL);
    if (version >= 2) wl_output_send_scale(r, 1);
    if (version >= 4) wl_output_send_name(r, "Vampire-1");
    send_output(r, w, h);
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
        if (!root || !root->layer || root->layer->closed || !root->drawn || !root->texture) continue;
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

// A layer surface that was not drawn this frame gets no input, whatever it last showed.
void vp_focus(uint64_t id) {
    if (id != window_focus) on_demand = 0; // the user moved to another window
    window_focus = id;
    Surface *s, *popup;
    wl_list_for_each(s, &surfaces, link) {
        Surface *root = root_of(s);
        if (root && root->layer) s->shown = s->drawn;
    }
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

void vp_pointer(uint64_t id, int x, int y) {
    Surface *s = mapped(id);
    if (s) {
        SDL_Rect g = geometry(s);
        if (s->width > 0 && s->height > 0) {
            x = (int64_t)x * g.w / s->width;
            y = (int64_t)y * g.h / s->height;
        }
        x += g.x;
        y += g.y;
    }
    seat_pointer(s ? s->surface : NULL, x, y);
}

bool vp_layer_focused(void) { return layer_keys; }

// A click decides which on-demand layer surface, if any, wants the keyboard.
static void pressed(Resource *surface) {
    Surface *root = surface ? root_of(wl_resource_get_user_data(surface)) : NULL;
    on_demand = root && root->layer && root->layer->rule.keyboard ? root->id : 0;
}

bool vp_dmabuf(void) { return gpu_buffers; }

// SDL uses GLX on X11 unless told otherwise, and only EGL can import dmabufs.
void vp_prepare(void) { SDL_SetHint(SDL_HINT_VIDEO_FORCE_EGL, "1"); }

void vp_stop(void) {
    if (!display) return;
    x_stop();
    wl_display_destroy_clients(display);
    dmabuf_finish();
    gpu_buffers = false;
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

const char *vp_start(SDL_Renderer *r) {
    static char socket[64];
    snprintf(socket, sizeof socket, "vampire-%ld", (long)getpid());
    renderer = r;
    wl_list_init(&surfaces);
    wl_list_init(&inhibitors);
    wl_list_init(&outputs);
    display = wl_display_create();
    if (display) wl_display_set_default_max_buffer_size(display, UNREAD);
    if (!display || wl_display_init_shm(display) < 0 ||
        !seat_init(display) || !clipboard_init(display) || !decoration_init(display) ||
        !wl_global_create(display, &wl_output_interface, 4, NULL, bind_output) ||
        !wl_global_create(display, &zwp_idle_inhibit_manager_v1_interface, 1, NULL, bind_inhibit) ||
        !wl_global_create(display, &wl_compositor_interface, 4, (void *)&wl_compositor_interface, bind_global) ||
        !wl_global_create(display, &wl_subcompositor_interface, 1, (void *)&wl_subcompositor_interface, bind_global) ||
        !wl_global_create(display, &xdg_wm_base_interface, 3, (void *)&xdg_wm_base_interface, bind_global) ||
        !wl_global_create(display, &wp_viewporter_interface, 1, NULL, bind_viewporter) ||
        !layer_init(display, &layer_host) ||
        wl_display_add_socket(display, socket) < 0) {
        vp_stop();
        return NULL;
    }
    seat_on_press(pressed);
    gpu_buffers = dmabuf_init(display, renderer);
    x_start(display);
    return socket;
}

struct wl_event_loop *vp_event_loop(void) { return wl_display_get_event_loop(display); }
int vp_fd(void) { return wl_event_loop_get_fd(wl_display_get_event_loop(display)); }

int vp_dispatch(void) {
    if (wl_event_loop_dispatch(wl_display_get_event_loop(display), 0) < 0) return -1;
    wl_display_flush_clients(display);
    return dirty;
}

// Drain one map/unmap notification. Only Blood holds workspace membership.
uint64_t vp_change(bool *opened) {
    Surface *s, *next;
    wl_list_for_each_safe(s, next, &surfaces, link) {
        if (s->known != s->visible) {
            *opened = s->known = s->visible;
            return s->id;
        }
        if (!s->surface && !s->xdg && !s->top && !s->popup && !s->sub && !s->viewport && !s->layer) {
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
    struct wl_array states = {0};
    uint32_t flag = XDG_TOPLEVEL_STATE_ACTIVATED;
    if (active) states = (struct wl_array){sizeof flag, 0, &flag};
    xdg_toplevel_send_configure(s->top, w, h, &states);
    uint32_t serial = wl_display_next_serial(display);
    xdg_surface_send_configure(s->xdg, serial);
    if (!s->configured) s->configure_serial = serial;
    if (!s->configured) enter_outputs(s);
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
        draw_subsurfaces(s, x + s->offset_x, y + s->offset_y, true, depth + 1);
        render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){x + s->offset_x, y + s->offset_y, s->w, s->h});
        s->drawn = true;
        draw_subsurfaces(s, x + s->offset_x, y + s->offset_y, false, depth + 1);
    }
}

const char *vp_draw(uint64_t id, int x, int y, int w, int h, bool active) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if (s->id != id || !s->visible) continue;
        if (s->xid) {
            x_configure(s->xid, x, y, w, h);
            s->width = w;
            s->height = h;
        } else configure(s, w, h, active);
        s->drawn = s->shown = true;
        s->host_x = x;
        s->host_y = y;
        SDL_Rect g = geometry(s);
        SDL_SetRenderClipRect(renderer, &(SDL_Rect){x, y, w, h});
        draw_subsurfaces(s, x - g.x, y - g.y, true, 0);
        if (s->texture) render(s, (SDL_FRect){g.x, g.y, g.w, g.h}, (SDL_FRect){x, y, w, h});
        draw_subsurfaces(s, x - g.x, y - g.y, false, 0);
        SDL_SetRenderClipRect(renderer, NULL);
        return s->title;
    }
    return NULL;
}

// A layer surface's popups go with the top layers, whenever Blood draws the other popups.
static void draw_popups(bool of_layers) {
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        if ((!s->popup && !s->menu) || !s->texture || (root_of(s) && root_of(s)->layer) != of_layers) continue;
        Surface *parent = by_id(s->parent); // earlier in the list, so already drawn
        if (parent ? !parent->drawn : !s->menu || s->parent) continue;
        SDL_Rect g = geometry(s);
        s->host_x = (parent ? parent->host_x : 0) + s->offset_x;
        s->host_y = (parent ? parent->host_y : 0) + s->offset_y;
        draw_subsurfaces(s, s->host_x - g.x, s->host_y - g.y, true, 0);
        render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){s->host_x - g.x, s->host_y - g.y, s->w, s->h});
        s->drawn = s->shown = true;
        draw_subsurfaces(s, s->host_x - g.x, s->host_y - g.y, false, 0);
    }
}

// Popups are drawn after every window.
void vp_draw_popups(void) { draw_popups(false); }

static bool in_band(const Surface *s, int level, bool above) {
    return s->layer && !s->layer->closed && s->texture && (int)s->layer->rule.layer == level &&
           above == (level >= ZWLR_LAYER_SHELL_V1_LAYER_TOP);
}

// Background and bottom layers go below the windows (above = false), top and overlay above.
void vp_draw_layers(bool above) {
    for (int level = 0; level <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; level++) {
        Surface *s;
        wl_list_for_each(s, &surfaces, link) {
            if (!in_band(s, level, above)) continue;
            draw_subsurfaces(s, s->host_x, s->host_y, true, 0);
            render(s, (SDL_FRect){0, 0, s->w, s->h}, (SDL_FRect){s->host_x, s->host_y, s->w, s->h});
            s->drawn = s->shown = true;
            draw_subsurfaces(s, s->host_x, s->host_y, false, 0);
        }
    }
    if (above) draw_popups(true);
}

static bool popup_at(Surface *s, int x, int y) {
    if ((!s->popup && !s->menu) || !s->shown || !s->texture) return false;
    SDL_Rect g = geometry(s);
    if (!SDL_PointInRect(&(SDL_Point){x, y}, &(SDL_Rect){s->host_x, s->host_y, g.w, g.h})) return false;
    seat_pointer(s->surface, x - s->host_x + g.x, y - s->host_y + g.y);
    return true;
}

// Like vp_popup_pointer, for the layer surfaces of one band.
bool vp_layer_pointer(int x, int y, bool above) {
    Surface *popup;
    if (above) wl_list_for_each_reverse(popup, &surfaces, link)
        if (root_of(popup) && root_of(popup)->layer && popup_at(popup, x, y)) return true;
    for (int level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; level >= 0; level--) {
        Surface *s;
        wl_list_for_each_reverse(s, &surfaces, link) {
            if (!in_band(s, level, above) || !s->shown ||
                !SDL_PointInRect(&(SDL_Point){x, y}, &(SDL_Rect){s->host_x, s->host_y, s->w, s->h}))
                continue;
            seat_pointer(s->surface, x - s->host_x, y - s->host_y);
            return true;
        }
    }
    return false;
}

// How far exclusive zones reach in from each edge. Vampire does not reflow around them yet.
void vp_exclusive(int *top, int *right, int *bottom, int *left) {
    int w = 0, h = 0;
    SDL_GetRenderOutputSize(renderer, &w, &h);
    arrange();
    *top = usable.y;
    *left = usable.x;
    *right = w - usable.x - usable.w;
    *bottom = h - usable.y - usable.h;
}

// If a drawn popup contains the host point, move pointer focus there and return true.
bool vp_popup_pointer(int x, int y) {
    Surface *s;
    wl_list_for_each_reverse(s, &surfaces, link)
        if (popup_at(s, x, y)) return true;
    return false;
}

// Send popup_done to every grabbing popup. True if there were any.
bool vp_dismiss_popups(void) { return dismiss(0); }

void vp_presented(void) {
    static int last_w, last_h;
    int w, h;
    if (SDL_GetRenderOutputSize(renderer, &w, &h) && (w != last_w || h != last_h)) {
        Resource *out;
        wl_resource_for_each(out, &outputs) send_output(out, w, h);
        arrange();
        last_w = w;
        last_h = h;
    }
    Surface *s;
    wl_list_for_each(s, &surfaces, link) {
        // Withhold frame callbacks while a workspace is hidden.
        if (s->drawn) finish_frames(&s->frames, true);
        else if (s->visible && s->active) configure(s, s->width, s->height, false);
        s->shown = s->drawn;
        s->drawn = false;
    }
    wl_display_flush_clients(display);
    dirty = false;
}
