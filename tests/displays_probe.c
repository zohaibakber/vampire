// Test-only native client for tests/displays.sh: a solid window, or a bar on a named display.
// It reports every display it is told about and which of them its surface is on.
//   displays_probe window NAME RRGGBB [fullscreen]
//   displays_probe bar RRGGBB DISPLAY
//   displays_probe click X Y              a click on the X screen, leaving X's focus alone.
//                                         Xvfb's XTest device reaches no further than 1280x1024.
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"
#include "xdg-output-client.h"
#include "layer-client.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "displays_probe:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct {
    struct wl_output *output;
    struct zxdg_output_v1 *logical;
    uint32_t global;
    int x, y, w, h, mhz, mm_w, mm_h, lx, ly;
    char name[64], about[128];
} Head;

static Head heads[16];
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm;
static struct zxdg_output_manager_v1 *manager;
static struct zwlr_layer_shell_v1 *shell;
static struct wl_surface *surface;
static int width, height, drawn_width, drawn_height;
static uint32_t color;
static bool full;

static void geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t mm_w, int32_t mm_h,
                     int32_t subpixel, const char *make, const char *model, int32_t transform) {
    Head *h = d;
    h->x = x;
    h->y = y;
    h->mm_w = mm_w;
    h->mm_h = mm_h;
}
static void mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t height, int32_t mhz) {
    Head *h = d;
    h->w = w;
    h->h = height;
    h->mhz = mhz;
}
static void done(void *d, struct wl_output *o) {
    Head *h = d;
    printf("output %s %d,%d %dx%d@%d %dx%d %s\n", h->name, h->x, h->y, h->w, h->h, h->mhz, h->mm_w, h->mm_h,
           h->about);
}
static void scale(void *d, struct wl_output *o, int32_t factor) {}
static void name(void *d, struct wl_output *o, const char *text) { snprintf(((Head *)d)->name, 64, "%s", text); }
static void description(void *d, struct wl_output *o, const char *text) {
    snprintf(((Head *)d)->about, 128, "%s", text);
}
static const struct wl_output_listener output_listener = {geometry, mode, done, scale, name, description};

static void logical_position(void *d, struct zxdg_output_v1 *o, int32_t x, int32_t y) {
    ((Head *)d)->lx = x;
    ((Head *)d)->ly = y;
}
static void logical_size(void *d, struct zxdg_output_v1 *o, int32_t w, int32_t h) {
    Head *head = d;
    printf("logical %s %d,%d %dx%d\n", head->name, head->lx, head->ly, w, h);
}
static void logical_done(void *d, struct zxdg_output_v1 *o) {}
static void logical_name(void *d, struct zxdg_output_v1 *o, const char *text) {
    snprintf(((Head *)d)->name, 64, "%s", text);
}
static void logical_description(void *d, struct zxdg_output_v1 *o, const char *text) {}
static const struct zxdg_output_v1_listener logical_listener = {
    logical_position, logical_size, logical_done, logical_name, logical_description};

static const char *named(struct wl_output *o) { return ((Head *)wl_output_get_user_data(o))->name; }
static void enter(void *d, struct wl_surface *s, struct wl_output *o) { printf("enter %s\n", named(o)); }
static void leave(void *d, struct wl_surface *s, struct wl_output *o) { printf("leave %s\n", named(o)); }
static const struct wl_surface_listener surface_listener = {.enter = enter, .leave = leave};

static void describe(Head *h) {
    if (!manager || h->logical) return;
    h->logical = zxdg_output_manager_v1_get_xdg_output(manager, h->output);
    zxdg_output_v1_add_listener(h->logical, &logical_listener, h);
}

static void global(void *d, struct wl_registry *r, uint32_t id, const char *type, uint32_t v) {
    if (!strcmp(type, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(type, wl_shm_interface.name))
        shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(type, xdg_wm_base_interface.name))
        wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1);
    else if (!strcmp(type, wl_seat_interface.name))
        seat = wl_registry_bind(r, id, &wl_seat_interface, 4);
    else if (!strcmp(type, zwlr_layer_shell_v1_interface.name))
        shell = wl_registry_bind(r, id, &zwlr_layer_shell_v1_interface, 4);
    else if (!strcmp(type, zxdg_output_manager_v1_interface.name)) {
        manager = wl_registry_bind(r, id, &zxdg_output_manager_v1_interface, 3);
        for (Head *h = heads; h < heads + 16; h++)
            if (h->output) describe(h);
    } else if (!strcmp(type, wl_output_interface.name)) {
        Head *h = heads;
        while (h->output) CHECK(++h < heads + 16);
        h->global = id;
        h->output = wl_registry_bind(r, id, &wl_output_interface, 4);
        wl_output_add_listener(h->output, &output_listener, h);
        describe(h);
    }
}
// The entry stays, as a surface may still be told it left that display.
static void global_remove(void *d, struct wl_registry *r, uint32_t id) {
    for (Head *h = heads; h < heads + 16; h++)
        if (h->output && h->global == id) printf("gone %s\n", h->name);
}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void release(void *d, struct wl_buffer *b) { wl_buffer_destroy(b); }
static const struct wl_buffer_listener buffer_listener = {release};

static void framed(void *d, struct wl_callback *cb, uint32_t time) {
    printf("ready %dx%d\n", drawn_width, drawn_height);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {framed};

static void draw(void) {
    int stride = width * 4, size = stride * height;
    int fd = memfd_create("displays-probe", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (int i = 0; i < width * height; i++) pixels[i] = color;
    munmap(pixels, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_buffer_add_listener(buffer, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    drawn_width = width;
    drawn_height = height;
    wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, NULL);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    wl_surface_commit(surface);
}

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    width = w;
    height = h;
    full = false;
    uint32_t *state;
    wl_array_for_each(state, states) full |= *state == XDG_TOPLEVEL_STATE_FULLSCREEN;
}
static void top_close(void *d, struct xdg_toplevel *t) { exit(0); }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};

static void configured(void *d, struct xdg_surface *xdg, uint32_t serial) {
    xdg_surface_ack_configure(xdg, serial);
    printf("configure %dx%d%s\n", width, height, full ? " fullscreen" : "");
    if (width != drawn_width || height != drawn_height) draw();
}
static const struct xdg_surface_listener xdg_listener = {configured};

static void bar_configure(void *d, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h) {
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    printf("configure %ux%u\n", w, h);
    width = w;
    height = h;
    draw();
}
static void bar_closed(void *d, struct zwlr_layer_surface_v1 *layer) { printf("closed\n"); }
static const struct zwlr_layer_surface_v1_listener bar_listener = {bar_configure, bar_closed};

static void keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) { close(fd); }
static void focused(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {
    printf("kbd in\n");
}
static void unfocused(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) { printf("kbd out\n"); }
static void key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code, uint32_t state) {}
static void modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t a, uint32_t b, uint32_t c,
                      uint32_t group) {}
static void repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}
static const struct wl_keyboard_listener keyboard_listener = {keymap, focused, unfocused, key, modifiers, repeat};

static void ping(void *d, struct xdg_wm_base *base, uint32_t serial) { xdg_wm_base_pong(base, serial); }
static const struct xdg_wm_base_listener wm_listener = {ping};

static int click(int x, int y) {
    Display *display = XOpenDisplay(NULL);
    CHECK(display);
    XTestFakeMotionEvent(display, -1, x, y, 0);
    XSync(display, False);
    usleep(100000);
    XTestFakeButtonEvent(display, 1, True, 0);
    XSync(display, False);
    usleep(50000);
    XTestFakeButtonEvent(display, 1, False, 0);
    XCloseDisplay(display);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "click")) return click(atoi(argv[2]), atoi(argv[3]));
    bool bar = argc == 4 && !strcmp(argv[1], "bar");
    CHECK(bar || ((argc == 4 || argc == 5) && !strcmp(argv[1], "window")));
    color = strtoul(argv[bar ? 2 : 3], NULL, 16);
    struct wl_display *display = wl_display_connect(NULL);
    CHECK(display);
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    CHECK(wl_display_roundtrip(display) >= 0 && wl_display_roundtrip(display) >= 0);
    CHECK(compositor && shm && wm && seat && manager && shell);
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &keyboard_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(surface, &surface_listener, NULL);
    if (bar) {
        struct wl_output *output = NULL;
        for (Head *h = heads; h < heads + 16; h++)
            if (h->output && !strcmp(h->name, argv[3])) output = h->output;
        CHECK(output);
        struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            shell, surface, output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "bar");
        zwlr_layer_surface_v1_add_listener(layer, &bar_listener, NULL);
        zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_size(layer, 0, 20);
        zwlr_layer_surface_v1_set_exclusive_zone(layer, 20);
    } else {
        struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm, surface);
        xdg_surface_add_listener(xdg, &xdg_listener, NULL);
        struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
        xdg_toplevel_add_listener(top, &top_listener, NULL);
        xdg_toplevel_set_title(top, argv[2]);
        if (argc == 5) xdg_toplevel_set_fullscreen(top, NULL);
    }
    wl_surface_commit(surface);
    while (wl_display_dispatch(display) >= 0) {}
    fprintf(stderr, "displays_probe: connection lost, error %d\n", wl_display_get_error(display));
    return 1;
}
