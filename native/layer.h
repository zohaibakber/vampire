// zwlr_layer_shell_v1 protocol state and placement. The compositor owns surfaces and drawing.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>
#include "generated/wlr-layer-shell.h"

typedef struct {
    uint32_t layer, anchor, keyboard, width, height;
    int32_t zone, top, right, bottom, left;
} LayerRule;

typedef struct {
    struct wl_resource *resource;
    void *owner; // the compositor's surface, which outlives this
    LayerRule rule, pending;
    int width, height; // last configure
    uint32_t serial;
    bool committed, configured, acked, closed;
} Layer;

typedef struct {
    // Give the surface the layer role, or post an error on manager and return NULL.
    // output is the display the client asked for, or NULL.
    void *(*claim)(struct wl_resource *manager, struct wl_resource *surface,
                   struct wl_resource *output, Layer *layer);
    void (*popup)(void *owner, struct wl_resource *xdg_popup);
    void (*gone)(void *owner); // the layer surface was destroyed
} LayerHost;

bool layer_init(struct wl_display *display, const LayerHost *host);
// Apply pending state. False after posting a protocol error.
bool layer_commit(Layer *l);
// Where the surface goes. usable is what exclusive zones have left of output.
SDL_Rect layer_box(const LayerRule *r, SDL_Rect output, SDL_Rect usable);
// Take the surface's exclusive zone out of usable.
void layer_exclude(const LayerRule *r, SDL_Rect *usable);
// Send configure if the size changed, or closed if nothing fits.
void layer_configure(Layer *l, struct wl_display *display, int width, int height);
// Tell the client it will not be shown again.
void layer_close(Layer *l);
// An unmapped layer surface starts over with an initial commit.
void layer_reset(Layer *l);
