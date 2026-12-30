#pragma once
#include <stdbool.h>
#include <wayland-server.h>

enum { ONE = 120 };
extern int output_scale;
int client_scale(struct wl_resource *r);
bool scale_init(struct wl_display *display, struct wl_resource **(*slot)(struct wl_resource *surface));
void scale_prefer(struct wl_resource *surface, struct wl_resource *fractional);

static inline int integer_scale(int scale) { return (scale + ONE - 1) / ONE; }

// fractional-scale-v1 specifies ties away from zero.
static inline int physical(int n, int scale) {
    if (scale == ONE) return n;
    return ((int64_t)n * scale + (n < 0 ? -60 : 60)) / ONE;
}

// Smallest logical size whose rounded buffer covers every pixel. The tile clip
// takes the remainder at the far edge (some physical sizes have no exact inverse).
static inline int logical(int pixels, int scale) {
    if (scale == ONE) return pixels;
    int64_t n = pixels;
    if (n < 0) return -((-n * ONE + scale - 61) / scale);
    return (n * ONE + scale - 61) / scale;
}
