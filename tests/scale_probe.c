// A checkerboard, an integer-only subsurface, a popup and a stretched panel.
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "fractional-client.h"
#include "viewporter-client.h"
#include "xdg-shell-client.h"
#include "xdg-output-client.h"
#include "layer-client.h"

static struct wl_compositor *compositor;
static struct wl_subcompositor *subs;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_output *output;
static struct zxdg_output_manager_v1 *outputs;
static struct xdg_wm_base *wm;
static struct zwlr_layer_shell_v1 *layers;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *fractions;
static struct wl_surface *top, *sub, *menu, *panel;
static struct wp_viewport *viewport;
static int width, height, scale, preferred, integer;
static int legacy;

static void global(void *d, struct wl_registry *r, uint32_t name, const char *type, uint32_t version) {
#define BIND(var, iface, v) if (!strcmp(type, iface##_interface.name)) { \
    assert(version >= (v)); var = wl_registry_bind(r, name, &iface##_interface, v); }
    BIND(compositor, wl_compositor, (legacy ? 4u : 6u))
    BIND(subs, wl_subcompositor, 1)
    BIND(shm, wl_shm, 1)
    BIND(seat, wl_seat, 1)
    BIND(output, wl_output, 2)
    BIND(outputs, zxdg_output_manager_v1, 3)
    BIND(wm, xdg_wm_base, 1)
    BIND(layers, zwlr_layer_shell_v1, 1)
    if (!legacy) {
        BIND(viewporter, wp_viewporter, 1)
        BIND(fractions, wp_fractional_scale_manager_v1, 1)
    }
#undef BIND
}
static void removed(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, removed};

static void geometry(void *d, struct wl_output *o, int x, int y, int w, int h, int subpixel,
                     const char *make, const char *model, int transform) {}
static void mode(void *d, struct wl_output *o, uint32_t flags, int w, int h, int rate) {
    assert(w == 1040 && h == 660);
}
static void done(void *d, struct wl_output *o) {}
static void factor(void *d, struct wl_output *o, int n) { integer = n; }
static const struct wl_output_listener output_listener = {
    .geometry = geometry, .mode = mode, .done = done, .scale = factor
};
static void position(void *d, struct zxdg_output_v1 *o, int x, int y) { assert(!x && !y); }
static void size(void *d, struct zxdg_output_v1 *o, int w, int h) { printf("output %d %d\n", w, h); }
static void name(void *d, struct zxdg_output_v1 *o, const char *s) {}
static const struct zxdg_output_v1_listener output_info = {
    .logical_position = position, .logical_size = size, .name = name, .description = name
};
static void fraction(void *d, struct wp_fractional_scale_v1 *f, uint32_t n) { scale = n; }
static const struct wp_fractional_scale_v1_listener fractional_listener = {fraction};
static void enter(void *d, struct wl_surface *s, struct wl_output *o) {}
static void prefer(void *d, struct wl_surface *s, int n) { preferred = n; }
static const struct wl_surface_listener surface_listener = {
    .enter = enter, .leave = enter, .preferred_buffer_scale = prefer
};

static void release(void *d, struct wl_buffer *b) { wl_buffer_destroy(b); }
static const struct wl_buffer_listener buffer_listener = {release};
static void paint(struct wl_surface *s, int w, int h, uint32_t rgb) {
    int n = s == top && !legacy ? scale : integer * 120;
    if (s == top && !legacy) wp_viewport_set_destination(viewport, w, h);
    else wl_surface_set_buffer_scale(s, integer);
    w = (w * n + 60) / 120;
    h = (h * n + 60) / 120;
    int bytes = w * h * 4;
    int fd = memfd_create("scale", MFD_CLOEXEC);
    assert(fd >= 0 && !ftruncate(fd, bytes));
    uint32_t *p = mmap(NULL, bytes, PROT_WRITE, MAP_SHARED, fd, 0);
    assert(p != MAP_FAILED);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            p[y*w+x] = rgb ? rgb : ((x ^ y) & 1 ? 0xffffff : 0);
    munmap(p, bytes);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, bytes);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w*4, WL_SHM_FORMAT_XRGB8888);
    wl_buffer_add_listener(buffer, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_surface_attach(s, buffer, 0, 0);
    wl_surface_damage_buffer(s, 0, 0, w, h);
    wl_surface_commit(s);
}

static void configure(void *d, struct xdg_surface *xdg, uint32_t serial) {
    xdg_surface_ack_configure(xdg, serial);
    if (d == menu) { paint(menu, 40, 24, 0xff0000); return; }
    printf("tile %d %d %d %d %d\n", scale, preferred, integer, width, height);
    paint(sub, 32, 16, 0x00ff00);
    paint(top, width, height, legacy ? 0xff00ff : 0);
}
static const struct xdg_surface_listener xdg_listener = {configure};
static void tile(void *d, struct xdg_toplevel *t, int w, int h, struct wl_array *states) {
    width = w;
    height = h;
}
static const struct xdg_toplevel_listener top_listener = {.configure = tile};
static void popup(void *d, struct xdg_popup *p, int x, int y, int w, int h) {
    assert(x == 120 && y == 80 && w == 40 && h == 24);
}
static const struct xdg_popup_listener menu_listener = {.configure = popup};
static void layer(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    printf("panel %u %u\n", w, h);
    zwlr_layer_surface_v1_ack_configure(l, serial);
    paint(panel, w, h, 0x0000ff);
}
static const struct zwlr_layer_surface_v1_listener panel_listener = {.configure = layer};
static const char *target;
static void motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    printf("pointer %d %s %d %d\n", scale, target, x, y);
}
static void point(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    target = s == top ? "tile" : s == sub ? "sub" : s == menu ? "menu" : "panel";
    motion(d, p, serial, x, y);
    if (s == menu) wl_pointer_set_cursor(p, serial, NULL, 0, 0);
    if (s != panel) return;
    struct wl_surface *cursor = wl_compositor_create_surface(compositor);
    if (scale == 180) {
        wl_pointer_set_cursor(p, serial, cursor, 6, 6);
        wl_surface_offset(cursor, 2, 2);
        paint(cursor, 8, 8, 0xffff00);
    } else { // many clients draw it before they set it
        paint(cursor, 8, 8, 0xffff00);
        wl_pointer_set_cursor(p, serial, cursor, 6, 6);
    }
}
static void leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {}
static const struct wl_pointer_listener pointer_listener = {.enter = point, .leave = leave, .motion = motion};

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    legacy = argc > 1;
    struct wl_display *display = wl_display_connect(NULL);
    assert(display);
    wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
    assert(wl_display_roundtrip(display) >= 0);
    wl_output_add_listener(output, &output_listener, NULL);
    zxdg_output_v1_add_listener(zxdg_output_manager_v1_get_xdg_output(outputs, output), &output_info, NULL);
    wl_pointer_add_listener(wl_seat_get_pointer(seat), &pointer_listener, NULL);
    top = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(top, &surface_listener, NULL);
    if (!legacy) {
        viewport = wp_viewporter_get_viewport(viewporter, top);
        wp_fractional_scale_v1_add_listener(wp_fractional_scale_manager_v1_get_fractional_scale(fractions, top),
                                            &fractional_listener, NULL);
    }
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm, top);
    xdg_surface_add_listener(xdg, &xdg_listener, top);
    xdg_toplevel_add_listener(xdg_surface_get_toplevel(xdg), &top_listener, NULL);
    sub = wl_compositor_create_surface(compositor);
    wl_subsurface_set_position(wl_subcompositor_get_subsurface(subs, sub, top), 40, 32);
    struct wl_region *input = wl_compositor_create_region(compositor);
    wl_region_add(input, 8, 0, 24, 16);
    wl_surface_set_input_region(sub, input);
    wl_region_destroy(input);
    wl_surface_commit(top);

    menu = wl_compositor_create_surface(compositor);
    struct xdg_surface *m = xdg_wm_base_get_xdg_surface(wm, menu);
    xdg_surface_add_listener(m, &xdg_listener, menu);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(pos, 40, 24);
    xdg_positioner_set_anchor_rect(pos, 120, 80, 1, 1);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_popup_add_listener(xdg_surface_get_popup(m, xdg, pos), &menu_listener, NULL);
    wl_surface_commit(menu);

    panel = wl_compositor_create_surface(compositor);
    struct zwlr_layer_surface_v1 *l = zwlr_layer_shell_v1_get_layer_surface(layers, panel, output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "test");
    zwlr_layer_surface_v1_add_listener(l, &panel_listener, NULL);
    zwlr_layer_surface_v1_set_size(l, 0, 12);
    zwlr_layer_surface_v1_set_anchor(l, 1 | 4 | 8);
    zwlr_layer_surface_v1_set_margin(l, 4, 0, 0, 0);
    wl_surface_commit(panel);
    while (wl_display_dispatch(display) >= 0) {}
    return 1;
}
