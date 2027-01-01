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
    void *owner;
    LayerRule rule, pending;
    int width, height;
    uint32_t serial;
    bool committed, configured, acked, closed;
} Layer;

typedef struct {
    void *(*claim)(struct wl_resource *manager, struct wl_resource *surface,
                   struct wl_resource *output, Layer *layer, const char *namespace);
    void (*popup)(void *owner, struct wl_resource *xdg_popup);
    void (*gone)(void *owner);
} LayerHost;

bool layer_init(struct wl_display *display, const LayerHost *host);
bool layer_commit(Layer *l);
SDL_Rect layer_box(const LayerRule *r, SDL_Rect output, SDL_Rect usable);
void layer_exclude(const LayerRule *r, SDL_Rect *usable);
void layer_configure(Layer *l, struct wl_display *display, int width, int height);
void layer_close(Layer *l);
void layer_reset(Layer *l);
