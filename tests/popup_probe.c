// Test-only native client for tests/popup.sh. The toplevel and its popups have client-side
// "shadows" (red margins outside the window geometry) and log what they receive.
//   click the toplevel: grabbing menu at the pointer
//   f on the toplevel:  menu that has to flip to stay on screen
//   n on the menu:      grabbing submenu
//   r on the menu:      reposition it
//   x on the submenu:   destroy the menu under it, surface first (deliberately out of order)
#define _GNU_SOURCE
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"

#define MARGIN 10
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "popup_probe:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct {
    const char *name;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_popup *popup;
    int width, height;
    uint32_t color;
    bool drawn, open;
} Window;

static Window top = {"top", .color = 0xff00a000}, menu = {"menu", .color = 0xff0000ff},
              sub = {"sub", .color = 0xffffff00};
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm;
static Window *pointed, *typing;
static int px, py;

static Window *window_of(struct wl_surface *s) {
    return s == menu.surface ? &menu : s == sub.surface ? &sub : &top;
}

static void release(void *d, struct wl_buffer *b) { wl_buffer_destroy(b); }
static const struct wl_buffer_listener buffer_listener = {release};

static void done(void *d, struct wl_callback *cb, uint32_t time) {
    Window *w = d;
    printf("ready %s %d %d\n", w->name, w->width, w->height);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {done};

static void draw(Window *w) {
    int width = w->width + 2 * MARGIN, height = w->height + 2 * MARGIN;
    int stride = width * 4, size = stride * height;
    int fd = memfd_create("popup-probe", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++)
            pixels[y * width + x] = x >= MARGIN && x < width - MARGIN && y >= MARGIN &&
                                    y < height - MARGIN ? w->color : 0xffff0000;
    munmap(pixels, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buffer, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    xdg_surface_set_window_geometry(w->xdg, MARGIN, MARGIN, w->width, w->height);
    wl_callback_add_listener(wl_surface_frame(w->surface), &frame_listener, w);
    wl_surface_attach(w->surface, buffer, 0, 0);
    wl_surface_damage(w->surface, 0, 0, width, height);
    wl_surface_commit(w->surface);
    w->drawn = true;
}

static void surface_configure(void *d, struct xdg_surface *xdg, uint32_t serial) {
    Window *w = d;
    xdg_surface_ack_configure(xdg, serial);
    if (w->width > 0 && !w->drawn) draw(w);
}
static const struct xdg_surface_listener surface_listener = {surface_configure};

static void destroy_popup(Window *w) {
    if (!w->open) return;
    xdg_popup_destroy(w->popup);
    xdg_surface_destroy(w->xdg);
    // Unmap but keep the wl_surface for the next popup, as GTK does.
    wl_surface_attach(w->surface, NULL, 0, 0);
    wl_surface_commit(w->surface);
    w->open = false;
}

static void popup_configure(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t width,
                            int32_t height) {
    Window *w = d;
    printf("configure %s %d %d %d %d\n", w->name, x, y, width, height);
}
static void popup_done(void *d, struct xdg_popup *p) {
    Window *w = d;
    printf("done %s\n", w->name);
    destroy_popup(w);
}
static void repositioned(void *d, struct xdg_popup *p, uint32_t token) {
    printf("repositioned %s %u\n", ((Window *)d)->name, token);
}
static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure, .popup_done = popup_done, .repositioned = repositioned,
};

static struct xdg_positioner *positioner(int x, int y, int width, int height) {
    struct xdg_positioner *p = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(p, width, height);
    xdg_positioner_set_anchor_rect(p, x, y, 1, 1);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
    xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(p, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X);
    return p;
}

static void open_popup(Window *w, Window *parent, int x, int y, int width, int height,
                       uint32_t serial) {
    if (w->open) return;
    w->open = true;
    w->width = width;
    w->height = height;
    w->drawn = false;
    if (!w->surface) w->surface = wl_compositor_create_surface(compositor);
    w->xdg = xdg_wm_base_get_xdg_surface(wm, w->surface);
    xdg_surface_add_listener(w->xdg, &surface_listener, w);
    struct xdg_positioner *p = positioner(x, y, width, height);
    w->popup = xdg_surface_get_popup(w->xdg, parent->xdg, p);
    xdg_popup_add_listener(w->popup, &popup_listener, w);
    xdg_popup_grab(w->popup, seat, serial);
    wl_surface_commit(w->surface);
    // Two configures are on their way now, and the first is drawn for before the second is seen.
    if (w == &sub) xdg_popup_reposition(w->popup, p, 9);
    xdg_positioner_destroy(p);
}

static void keymap(void *d, struct wl_keyboard *k, uint32_t format, int fd, uint32_t size) { close(fd); }
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                      struct wl_array *keys) {
    typing = window_of(s);
    printf("kbd %s\n", typing->name);
}
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {}
static void key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code,
                uint32_t state) {
    printf("key %s %u %u\n", typing->name, code, state);
    if (!state) return;
    if (code == KEY_F && typing == &top) open_popup(&menu, &top, 1000, 50, 200, 100, serial);
    if (code == KEY_N && typing == &menu) open_popup(&sub, &menu, 100, 10, 120, 60, serial);
    if (code == KEY_R && typing == &menu) {
        struct xdg_positioner *p = positioner(300, 200, menu.width, menu.height);
        xdg_popup_reposition(menu.popup, p, 7);
        xdg_positioner_destroy(p);
        wl_surface_commit(menu.surface);
    }
    if (code == KEY_X && typing == &sub) {
        wl_surface_destroy(menu.surface);
        xdg_surface_destroy(menu.xdg);
        xdg_popup_destroy(menu.popup);
        menu.surface = NULL;
        menu.open = false;
        destroy_popup(&sub);
        puts("destroyed");
    }
}
static void modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t a, uint32_t b,
                      uint32_t c, uint32_t group) {}
static void repeat_info(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keymap, .enter = kbd_enter, .leave = kbd_leave, .key = key,
    .modifiers = modifiers, .repeat_info = repeat_info,
};

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                      wl_fixed_t x, wl_fixed_t y) {
    pointed = window_of(s);
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {}
static void motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
}
static void button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t code,
                   uint32_t state) {
    printf("button %s %u %d %d\n", pointed->name, state, px, py);
    if (state && pointed == &top) open_popup(&menu, &top, px - MARGIN, py - MARGIN, 200, 100, serial);
}
static void axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t a, wl_fixed_t v) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = motion, .button = button, .axis = axis,
};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *type, uint32_t v) {
    if (!strcmp(type, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(type, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(type, xdg_wm_base_interface.name))
        wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 3);
    else if (!strcmp(type, wl_seat_interface.name))
        seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void toplevel_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                               struct wl_array *states) {
    if (w != top.width || h != top.height) top.drawn = false;
    top.width = w;
    top.height = h;
}
static void toplevel_close(void *d, struct xdg_toplevel *t) { exit(0); }
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close,
};

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct wl_display *display = wl_display_connect(NULL);
    CHECK(display);
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    CHECK(wl_display_roundtrip(display) >= 0);
    CHECK(compositor && shm && wm && seat);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &keyboard_listener, NULL);
    wl_pointer_add_listener(wl_seat_get_pointer(seat), &pointer_listener, NULL);
    top.surface = wl_compositor_create_surface(compositor);
    top.xdg = xdg_wm_base_get_xdg_surface(wm, top.surface);
    xdg_surface_add_listener(top.xdg, &surface_listener, &top);
    struct xdg_toplevel *t = xdg_surface_get_toplevel(top.xdg);
    xdg_toplevel_add_listener(t, &toplevel_listener, NULL);
    // Requests with no effect here must still be accepted.
    xdg_toplevel_set_parent(t, NULL);
    xdg_toplevel_set_min_size(t, 1, 1);
    xdg_toplevel_set_app_id(t, "popup-probe");
    xdg_wm_base_pong(wm, 0);
    wl_surface_commit(top.surface);
    while (wl_display_dispatch(display) >= 0) {}
    fprintf(stderr, "popup_probe: connection lost, error %d\n", wl_display_get_error(display));
    return 1;
}
