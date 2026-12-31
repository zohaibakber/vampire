#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

bool present_init(struct wl_display *display, struct wl_list *(*pending)(struct wl_resource *surface));
void present_discard(struct wl_list *feedback);
void present_drawn(int slot, struct wl_list *frames, struct wl_list *feedback);

bool present_waiting(int slot);

typedef struct {
    uint64_t at, period;
    uint32_t sequence;
    bool vsync;
    bool direct;
} Landing;
void present_landed(int slot, Landing landing);
