#include "layer.h"

#include <stdlib.h>
#include "generated/wlr-layer-shell.c"

typedef struct wl_resource Resource;
typedef struct wl_client Client;

#define LIMIT 65536 // client sizes and margins are clamped so box arithmetic cannot overflow
#define ANCHOR(edge) ZWLR_LAYER_SURFACE_V1_ANCHOR_##edge

static const LayerHost *compositor;

static int32_t clamped(int32_t v) { return SDL_clamp(v, -LIMIT, LIMIT); }

static void destroy_request(Client *c, Resource *r) { wl_resource_destroy(r); }

static void set_size(Client *c, Resource *r, uint32_t w, uint32_t h) {
    Layer *l = wl_resource_get_user_data(r);
    l->pending.width = SDL_min(w, LIMIT);
    l->pending.height = SDL_min(h, LIMIT);
}

static void set_anchor(Client *c, Resource *r, uint32_t anchor) {
    Layer *l = wl_resource_get_user_data(r);
    if (anchor > (ANCHOR(TOP) | ANCHOR(BOTTOM) | ANCHOR(LEFT) | ANCHOR(RIGHT)))
        wl_resource_post_error(r, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "invalid anchor");
    else l->pending.anchor = anchor;
}

static void set_zone(Client *c, Resource *r, int32_t zone) {
    ((Layer *)wl_resource_get_user_data(r))->pending.zone = clamped(zone);
}

static void set_margin(Client *c, Resource *r, int32_t top, int32_t right, int32_t bottom, int32_t left) {
    Layer *l = wl_resource_get_user_data(r);
    l->pending.top = clamped(top);
    l->pending.right = clamped(right);
    l->pending.bottom = clamped(bottom);
    l->pending.left = clamped(left);
}

static void set_keyboard(Client *c, Resource *r, uint32_t keyboard) {
    Layer *l = wl_resource_get_user_data(r);
    // on_demand arrived in version 4.
    uint32_t max = wl_resource_get_version(r) >= 4 ? 2 : 1;
    if (keyboard > max)
        wl_resource_post_error(r, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY, "invalid mode");
    else l->pending.keyboard = keyboard;
}

static void get_popup(Client *c, Resource *r, Resource *popup) {
    Layer *l = wl_resource_get_user_data(r);
    compositor->popup(l->owner, popup);
}

static void ack_configure(Client *c, Resource *r, uint32_t serial) {
    Layer *l = wl_resource_get_user_data(r);
    if (l->configured) l->acked = true; // an ack of an earlier configure counts too
}

static void set_layer(Client *c, Resource *r, uint32_t layer) {
    Layer *l = wl_resource_get_user_data(r);
    if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
        wl_resource_post_error(r, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "invalid layer");
    else l->pending.layer = layer;
}

// Version 4 is advertised, so set_exclusive_edge is never dispatched.
static const struct zwlr_layer_surface_v1_interface surface_impl = {
    set_size, set_anchor, set_zone, set_margin, set_keyboard, get_popup,
    ack_configure, destroy_request, set_layer, NULL,
};

static void surface_destroyed(Resource *r) {
    Layer *l = wl_resource_get_user_data(r);
    compositor->gone(l->owner);
    free(l);
}

static void get_layer_surface(Client *c, Resource *manager, uint32_t id, Resource *surface,
                              Resource *output, uint32_t layer, const char *namespace) {
    if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(manager, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "invalid layer");
        return;
    }
    Layer *l = calloc(1, sizeof *l);
    Resource *r = l ? wl_resource_create(c, &zwlr_layer_surface_v1_interface,
                                         wl_resource_get_version(manager), id) : NULL;
    if (!r) { free(l); wl_client_post_no_memory(c); return; }
    l->resource = r;
    l->rule.layer = l->pending.layer = layer;
    l->owner = compositor->claim(manager, surface, output, l);
    if (!l->owner) { wl_resource_destroy(r); free(l); return; }
    wl_resource_set_implementation(r, &surface_impl, l, surface_destroyed);
}

static const struct zwlr_layer_shell_v1_interface shell_impl = {get_layer_surface, destroy_request};

static void bind_shell(Client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zwlr_layer_shell_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &shell_impl, NULL, NULL);
}

bool layer_init(struct wl_display *display, const LayerHost *host) {
    compositor = host;
    return wl_global_create(display, &zwlr_layer_shell_v1_interface, 4, NULL, bind_shell);
}

bool layer_commit(Layer *l) {
    const LayerRule *p = &l->pending;
    bool wide = (p->anchor & (ANCHOR(LEFT) | ANCHOR(RIGHT))) == (ANCHOR(LEFT) | ANCHOR(RIGHT));
    bool tall = (p->anchor & (ANCHOR(TOP) | ANCHOR(BOTTOM))) == (ANCHOR(TOP) | ANCHOR(BOTTOM));
    if ((!p->width && !wide) || (!p->height && !tall)) {
        wl_resource_post_error(l->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                               "zero size needs both anchors");
        return false;
    }
    l->rule = *p;
    l->committed = true;
    return true;
}

// One axis: stretch or centre between both anchors, else hug the one, else centre.
static void place(int lo, int length, bool start, bool end, int before, int after, int size,
                  int *at, int *out) {
    if (!size) {
        *at = lo + before;
        *out = length - before - after;
        return;
    }
    *out = size;
    if (start && !end) *at = lo + before;
    else if (end && !start) *at = lo + length - size - after;
    else *at = lo + (length - size) / 2;
}

SDL_Rect layer_box(const LayerRule *r, SDL_Rect output, SDL_Rect usable) {
    SDL_Rect area = r->zone == -1 ? output : usable, box;
    place(area.x, area.w, r->anchor & ANCHOR(LEFT), r->anchor & ANCHOR(RIGHT),
          r->left, r->right, r->width, &box.x, &box.w);
    place(area.y, area.h, r->anchor & ANCHOR(TOP), r->anchor & ANCHOR(BOTTOM),
          r->top, r->bottom, r->height, &box.y, &box.h);
    return box;
}

// A zone counts when the surface is anchored to one edge, alone or with both neighbours.
void layer_exclude(const LayerRule *r, SDL_Rect *u) {
    if (r->zone <= 0) return;
    uint32_t across = ANCHOR(LEFT) | ANCHOR(RIGHT), down = ANCHOR(TOP) | ANCHOR(BOTTOM);
    if (r->anchor == ANCHOR(TOP) || r->anchor == (ANCHOR(TOP) | across)) {
        int n = SDL_clamp(r->zone + r->top, 0, u->h);
        u->y += n;
        u->h -= n;
    } else if (r->anchor == ANCHOR(BOTTOM) || r->anchor == (ANCHOR(BOTTOM) | across)) {
        u->h -= SDL_clamp(r->zone + r->bottom, 0, u->h);
    } else if (r->anchor == ANCHOR(LEFT) || r->anchor == (ANCHOR(LEFT) | down)) {
        int n = SDL_clamp(r->zone + r->left, 0, u->w);
        u->x += n;
        u->w -= n;
    } else if (r->anchor == ANCHOR(RIGHT) || r->anchor == (ANCHOR(RIGHT) | down)) {
        u->w -= SDL_clamp(r->zone + r->right, 0, u->w);
    }
}

void layer_close(Layer *l) {
    if (l->closed) return;
    l->closed = true;
    zwlr_layer_surface_v1_send_closed(l->resource);
}

void layer_configure(Layer *l, struct wl_display *display, int width, int height) {
    if (!l->committed || l->closed) return;
    if (width <= 0 || height <= 0) {
        layer_close(l);
        return;
    }
    if (l->configured && l->width == width && l->height == height) return;
    l->width = width;
    l->height = height;
    l->serial = wl_display_next_serial(display);
    l->configured = true;
    zwlr_layer_surface_v1_send_configure(l->resource, l->serial, width, height);
}

void layer_reset(Layer *l) { l->committed = l->configured = l->acked = false; }
