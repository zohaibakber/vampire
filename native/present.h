// When clients learn that a frame of theirs reached a display: wl_surface.frame and wp_presentation.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

// pending: where a surface keeps the feedback asked for with its next commit.
bool present_init(struct wl_display *display, struct wl_list *(*pending)(struct wl_resource *surface));
// This content will never be shown.
void present_discard(struct wl_list *feedback);
// Drawn for this display. Both lists are emptied and kept until the frame lands.
void present_drawn(int slot, struct wl_list *frames, struct wl_list *feedback);

// Someone waits to hear that this display showed a frame.
bool present_waiting(int slot);

typedef struct {
    uint64_t at, period; // nanoseconds, CLOCK_MONOTONIC
    uint32_t sequence;
    bool vsync;  // the display itself reported it
    bool direct; // it shows the client's own buffer
} Landing;
void present_landed(int slot, Landing landing);
