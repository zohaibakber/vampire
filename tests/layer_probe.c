// Test-only native client for tests/layer.sh.
//   layer_probe show:  a window, a background wall and a top bar. Keys on the window:
//     l  exclusive overlay launcher (drawn at half size and scaled up with wp_viewporter)
//     d  on-demand dock at the bottom
//   click the launcher: grabbing popup. Keys on the launcher: u unmap and remap, x destroy
//   layer_probe bad:   hostile clients. The server must reject each and keep running.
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
#include "layer-client.h"
#include "viewporter-client.h"
#include "linux-dmabuf-client.h"

#define NESTED 4096
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "layer_probe:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct {
    const char *name;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct wp_viewport *viewport;
    struct xdg_surface *xdg;
    int width, height;
    uint32_t color;
    bool drawn;
} Window;

static Window top = {"app", .color = 0xff00a000}, wall = {"wall", .color = 0xff203040},
              bar = {"bar", .color = 0xffff00ff}, launcher = {"launcher", .color = 0xffffff00},
              dock = {"dock", .color = 0xff00ffff}, menu = {"menu", .color = 0xff0000ff};
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm;
static struct zwlr_layer_shell_v1 *shell;
static struct wp_viewporter *viewporter;
static struct zwp_linux_dmabuf_v1 *dmabuf;
static Window *pointed, *typing;
static int px, py;
static uint32_t subs_name; // wl_subcompositor's global

static Window *window_of(struct wl_surface *s) {
    Window *all[] = {&top, &wall, &bar, &launcher, &dock, &menu};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++)
        if (all[i]->surface == s) return all[i];
    return NULL;
}

static bool freed[3];
static void release(void *d, struct wl_buffer *b) {
    if (d) *(bool *)d = true;
    wl_buffer_destroy(b);
}
static const struct wl_buffer_listener buffer_listener = {release};

static struct wl_buffer *solid(int width, int height, uint32_t color) {
    int stride = width * 4, size = stride * height;
    int fd = memfd_create("layer-probe", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (int i = 0; i < width * height; i++) pixels[i] = color;
    munmap(pixels, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buffer, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buffer;
}

static void done(void *d, struct wl_callback *cb, uint32_t time) {
    Window *w = d;
    printf("ready %s %d %d\n", w->name, w->width, w->height);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {done};

static void draw(Window *w) {
    int width = w->width, height = w->height;
    if (w->viewport) {
        wp_viewport_set_destination(w->viewport, width, height);
        width /= 2;
        height /= 2;
    }
    wl_callback_add_listener(wl_surface_frame(w->surface), &frame_listener, w);
    wl_surface_attach(w->surface, solid(width, height, w->color), 0, 0);
    wl_surface_commit(w->surface);
    w->drawn = true;
}

static void layer_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial,
                            uint32_t width, uint32_t height) {
    Window *w = d;
    printf("configure %s %u %u\n", w->name, width, height);
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    w->width = width;
    w->height = height;
    draw(w);
}
static void layer_closed(void *d, struct zwlr_layer_surface_v1 *ls) {
    printf("closed %s\n", ((Window *)d)->name);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void show_layer(Window *w, uint32_t layer, uint32_t anchor, int width, int height,
                       int zone, uint32_t keyboard) {
    if (w->surface) return;
    w->surface = wl_compositor_create_surface(compositor);
    w->layer = zwlr_layer_shell_v1_get_layer_surface(shell, w->surface, NULL, layer, w->name);
    zwlr_layer_surface_v1_add_listener(w->layer, &layer_listener, w);
    zwlr_layer_surface_v1_set_anchor(w->layer, anchor);
    zwlr_layer_surface_v1_set_size(w->layer, width, height);
    zwlr_layer_surface_v1_set_exclusive_zone(w->layer, zone);
    zwlr_layer_surface_v1_set_keyboard_interactivity(w->layer, keyboard);
    if (w == &launcher) w->viewport = wp_viewporter_get_viewport(viewporter, w->surface);
    wl_surface_commit(w->surface);
}

static void surface_configure(void *d, struct xdg_surface *xdg, uint32_t serial) {
    Window *w = d;
    xdg_surface_ack_configure(xdg, serial);
    if (w->width > 0 && (w == &menu ? !w->drawn : 1)) draw(w);
}
static const struct xdg_surface_listener surface_listener = {surface_configure};

static void popup_configure(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h) {
    printf("configure menu %d %d %d %d\n", x, y, w, h);
    menu.width = w;
    menu.height = h;
}
static void popup_done(void *d, struct xdg_popup *p) {
    printf("done menu\n");
    xdg_popup_destroy(p);
    xdg_surface_destroy(menu.xdg);
    wl_surface_destroy(menu.surface);
    menu.surface = NULL;
    menu.drawn = false;
}
static void repositioned(void *d, struct xdg_popup *p, uint32_t token) {}
static const struct xdg_popup_listener popup_listener = {popup_configure, popup_done, repositioned};

static void open_menu(struct wl_seat *s, uint32_t serial) {
    if (menu.surface) return;
    menu.surface = wl_compositor_create_surface(compositor);
    menu.xdg = xdg_wm_base_get_xdg_surface(wm, menu.surface);
    xdg_surface_add_listener(menu.xdg, &surface_listener, &menu);
    struct xdg_positioner *p = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(p, 80, 60);
    xdg_positioner_set_anchor_rect(p, px, py, 1, 1);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
    xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    struct xdg_popup *popup = xdg_surface_get_popup(menu.xdg, NULL, p);
    xdg_popup_add_listener(popup, &popup_listener, NULL);
    zwlr_layer_surface_v1_get_popup(launcher.layer, popup);
    xdg_popup_grab(popup, s, serial);
    xdg_positioner_destroy(p);
    wl_surface_commit(menu.surface);
}

static void pointer_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                          wl_fixed_t x, wl_fixed_t y) {
    pointed = window_of(s);
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
}
static void pointer_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
    pointed = NULL;
}
static void motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
}
static void button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t code,
                   uint32_t state) {
    if (!pointed || !state) return;
    printf("button %s %d %d\n", pointed->name, px, py);
    if (pointed == &launcher) open_menu(seat, serial);
}
static void axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t a, wl_fixed_t v) {}
static void frame(void *d, struct wl_pointer *p) {}
static void axis_source(void *d, struct wl_pointer *p, uint32_t s) {}
static void axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = motion, .button = button, .axis = axis,
    .frame = frame, .axis_source = axis_source, .axis_stop = axis_stop, .axis_discrete = axis_discrete,
};

static void keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
    close(fd);
}
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                      struct wl_array *keys) {
    typing = window_of(s);
    printf("kbd %s\n", typing ? typing->name : "?");
}
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    typing = NULL;
    printf("kbd none\n");
}
static void destroy_launcher(void) {
    // Out of order on purpose: the wl_surface before its roles.
    wl_surface_destroy(launcher.surface);
    wp_viewport_destroy(launcher.viewport);
    zwlr_layer_surface_v1_destroy(launcher.layer);
    launcher.surface = NULL;
    launcher.viewport = NULL;
    printf("destroyed launcher\n");
}
static void key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code,
                uint32_t state) {
    if (!typing) return;
    printf("key %s %u %u\n", typing->name, code, state);
    if (!state) return;
    if (typing == &top && code == KEY_L)
        show_layer(&launcher, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, 0, 200, 100, 0,
                   ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    if (typing == &top && code == KEY_D)
        show_layer(&dock, ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, 300, 40, 0,
                   ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND);
    if (typing == &launcher && code == KEY_X) destroy_launcher();
    if (typing == &launcher && code == KEY_U) {
        wl_surface_attach(launcher.surface, NULL, 0, 0);
        wl_surface_commit(launcher.surface);
        printf("unmapped launcher\n");
        wl_surface_commit(launcher.surface); // a new initial commit
    }
}
static void modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t a, uint32_t b,
                      uint32_t c, uint32_t group) {}
static void repeat_info(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}
static const struct wl_keyboard_listener keyboard_listener = {
    keymap, kbd_enter, kbd_leave, key, modifiers, repeat_info,
};

static void ping(void *d, struct xdg_wm_base *b, uint32_t serial) { xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener wm_listener = {ping};

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) {
    top.width = w;
    top.height = h;
}
static void top_close(void *d, struct xdg_toplevel *t) { exit(0); }
static const struct xdg_toplevel_listener toplevel_listener = {.configure = top_configure, .close = top_close};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
    if (!strcmp(iface, "wl_compositor")) compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, "wl_subcompositor")) subs_name = name;
    else if (!strcmp(iface, "wl_seat")) seat = wl_registry_bind(r, name, &wl_seat_interface, 5);
    else if (!strcmp(iface, "xdg_wm_base")) wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 3);
    else if (!strcmp(iface, "zwlr_layer_shell_v1"))
        shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 4);
    else if (!strcmp(iface, "wp_viewporter"))
        viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (!strcmp(iface, "zwp_linux_dmabuf_v1"))
        dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 3);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void start(void) {
    display = wl_display_connect(NULL);
    CHECK(display);
    wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
    CHECK(wl_display_roundtrip(display) >= 0);
    CHECK(compositor && shm && seat && wm && shell && viewporter);
}

static int show(void) {
    start();
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    wl_pointer_add_listener(wl_seat_get_pointer(seat), &pointer_listener, NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &keyboard_listener, NULL);
    top.surface = wl_compositor_create_surface(compositor);
    top.xdg = xdg_wm_base_get_xdg_surface(wm, top.surface);
    xdg_surface_add_listener(top.xdg, &surface_listener, &top);
    struct xdg_toplevel *t = xdg_surface_get_toplevel(top.xdg);
    xdg_toplevel_add_listener(t, &toplevel_listener, NULL);
    xdg_toplevel_set_title(t, "layer probe");
    wl_surface_commit(top.surface);
    uint32_t edges = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    show_layer(&wall, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
               edges | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, 0, 0, -1, 0);
    show_layer(&bar, ZWLR_LAYER_SHELL_V1_LAYER_TOP, edges, 0, 4, 4, 0);
    while (wl_display_dispatch(display) >= 0) {}
    fprintf(stderr, "layer_probe: connection lost, error %d\n", wl_display_get_error(display));
    return 1;
}

// Each case runs on its own connection. error: the server must end it with a protocol error.
static void expect(const char *what, bool error) {
    bool failed = wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0;
    printf("%s %s\n", failed == error ? "ok" : "FAIL", what);
    if (failed != error) exit(1);
    wl_display_disconnect(display);
    dmabuf = NULL;
}

static struct zwlr_layer_surface_v1 *bare(struct wl_surface **s) {
    start();
    *s = wl_compositor_create_surface(compositor);
    return zwlr_layer_shell_v1_get_layer_surface(shell, *s, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "bad");
}

static int configures;
static struct xdg_toplevel *toplevel;
static void ack(void *d, struct xdg_surface *xdg, uint32_t serial) {
    configures++;
    xdg_surface_ack_configure(xdg, serial);
}
static const struct xdg_surface_listener ack_listener = {ack};

// A window that has been configured and may attach its first buffer.
static struct wl_surface *window(struct xdg_surface **xdg) {
    start();
    struct wl_surface *s = wl_compositor_create_surface(compositor);
    *xdg = xdg_wm_base_get_xdg_surface(wm, s);
    xdg_surface_add_listener(*xdg, &ack_listener, NULL);
    toplevel = xdg_surface_get_toplevel(*xdg);
    wl_surface_commit(s);
    wl_callback_destroy(wl_surface_frame(s));
    configures = 0;
    while (!configures) CHECK(wl_display_dispatch(display) >= 0);
    CHECK(wl_display_roundtrip(display) >= 0);
    return s;
}

static int bad(void) {
    struct wl_surface *s;
    struct xdg_surface *xs;
    s = window(&xs);
    wl_surface_set_buffer_scale(s, 0);
    expect("zero buffer scale", true);

    s = window(&xs);
    wl_surface_set_buffer_scale(s, 2);
    wl_surface_attach(s, solid(7, 8, 0), 0, 0);
    wl_surface_commit(s);
    expect("buffer not divisible by scale", true);

    s = window(&xs);
    wl_surface_set_buffer_transform(s, WL_OUTPUT_TRANSFORM_90);
    expect("unsupported transform", true);

    // Rows shorter than four bytes a pixel: the last ones would be read past the pool.
    s = window(&xs);
    int pool_fd = memfd_create("short", MFD_CLOEXEC);
    CHECK(pool_fd >= 0 && ftruncate(pool_fd, 4096) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, pool_fd, 4096);
    wl_surface_attach(s, wl_shm_pool_create_buffer(pool, 0, 4096, 1, 4096, WL_SHM_FORMAT_ARGB8888), 0, 0);
    wl_surface_commit(s);
    expect("shm stride shorter than a row", true);

    // Every surface nested in the one before.
    s = window(&xs);
    struct wl_subcompositor *subs = wl_registry_bind(wl_display_get_registry(display), subs_name,
                                                     &wl_subcompositor_interface, 1);
    pool = wl_shm_create_pool(shm, pool_fd, 4096); // solid() buffers go away once released
    struct wl_buffer *dot = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    for (int i = 0; i < NESTED; i++) {
        struct wl_surface *child = wl_compositor_create_surface(compositor);
        wl_subcompositor_get_subsurface(subs, child, s);
        if (!i) wl_surface_attach(s, solid(8, 8, 0xffffffff), 0, 0), wl_surface_commit(s);
        wl_surface_attach(child, dot, 0, 0);
        wl_surface_commit(child);
        s = child;
        if (i % 256 == 0) CHECK(wl_display_roundtrip(display) >= 0);
    }
    wl_display_roundtrip(display);
    usleep(500000);
    expect("deeply nested subsurfaces", false);

    struct zwlr_layer_surface_v1 *l = bare(&s);
    wl_surface_commit(s);
    expect("zero size without anchors", true);

    l = bare(&s);
    zwlr_layer_surface_v1_set_anchor(l, 16);
    expect("unknown anchor", true);

    l = bare(&s);
    zwlr_layer_surface_v1_set_keyboard_interactivity(l, 7);
    expect("unknown keyboard mode", true);

    l = bare(&s);
    xdg_wm_base_get_xdg_surface(wm, s);
    expect("second role", true);

    l = bare(&s);
    zwlr_layer_surface_v1_set_size(l, 10, 10);
    wl_surface_attach(s, solid(10, 10, 0), 0, 0);
    wl_surface_commit(s);
    expect("buffer before ack", true);

    l = bare(&s);
    zwlr_layer_surface_v1_set_size(l, UINT32_MAX, UINT32_MAX);
    zwlr_layer_surface_v1_set_margin(l, INT32_MAX, INT32_MIN, INT32_MAX, INT32_MIN);
    zwlr_layer_surface_v1_set_exclusive_zone(l, INT32_MAX);
    zwlr_layer_surface_v1_set_anchor(l, 15);
    wl_surface_commit(s);
    zwlr_layer_surface_v1_ack_configure(l, 12345);
    expect("extreme geometry", false);

    start();
    s = wl_compositor_create_surface(compositor);
    struct wp_viewport *v = wp_viewporter_get_viewport(viewporter, s);
    wl_surface_destroy(s);
    wp_viewport_set_destination(v, 1, 1);
    expect("viewport of a destroyed surface", true);

    start();
    s = wl_compositor_create_surface(compositor);
    wp_viewporter_get_viewport(viewporter, s);
    wp_viewporter_get_viewport(viewporter, s);
    expect("two viewports", true);

    s = window(&xs);
    v = wp_viewporter_get_viewport(viewporter, s);
    wp_viewport_set_source(v, 0, 0, wl_fixed_from_double(4.5), wl_fixed_from_int(4));
    wl_surface_attach(s, solid(8, 8, 0), 0, 0);
    wl_surface_commit(s);
    expect("fractional viewport size", true);

    // Maximize and fullscreen are declined, but always answered.
    s = window(&xs);
    configures = 0;
    xdg_toplevel_set_maximized(toplevel);
    CHECK(wl_display_roundtrip(display) >= 0 && configures == 1);
    xdg_toplevel_set_fullscreen(toplevel, NULL);
    CHECK(wl_display_roundtrip(display) >= 0 && configures == 2);
    expect("maximize and fullscreen", false);

    // A synchronized child waits for its parent: a replaced buffer comes back unseen, the last one is used.
    s = window(&xs);
    subs = wl_registry_bind(wl_display_get_registry(display), subs_name, &wl_subcompositor_interface, 1);
    struct wl_surface *kid = wl_compositor_create_surface(compositor);
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(subs, kid, s);
    struct wl_buffer *held[3];
    for (int i = 0; i < 3; i++) {
        held[i] = solid(4, 4, 0xffffffff);
        wl_buffer_set_user_data(held[i], &freed[i]);
    }
    wl_surface_attach(kid, held[0], 0, 0);
    wl_surface_commit(kid);
    CHECK(wl_display_roundtrip(display) >= 0 && !freed[0]);
    wl_surface_attach(kid, held[1], 0, 0);
    wl_surface_commit(kid);
    CHECK(wl_display_roundtrip(display) >= 0 && freed[0] && !freed[1]);
    wl_surface_commit(s);
    CHECK(wl_display_roundtrip(display) >= 0 && freed[1]);
    wl_subsurface_place_below(sub, s);
    wl_subsurface_set_desync(sub);
    wl_surface_attach(kid, held[2], 0, 0);
    wl_surface_commit(kid);
    CHECK(wl_display_roundtrip(display) >= 0 && freed[2]);
    expect("synchronized subsurface", false);

    s = window(&xs);
    subs = wl_registry_bind(wl_display_get_registry(display), subs_name, &wl_subcompositor_interface, 1);
    kid = wl_compositor_create_surface(compositor);
    sub = wl_subcompositor_get_subsurface(subs, kid, s);
    wl_subsurface_place_above(sub, wl_compositor_create_surface(compositor));
    expect("stacking against a stranger", true);

    l = bare(&s);
    wl_surface_destroy(s);
    zwlr_layer_surface_v1_set_size(l, 10, 10);
    zwlr_layer_surface_v1_destroy(l);
    expect("layer surface outliving its surface", false);

    start();
    s = wl_compositor_create_surface(compositor);
    xs = xdg_wm_base_get_xdg_surface(wm, s);
    struct xdg_positioner *p = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(p, 10, 10);
    xdg_positioner_set_anchor_rect(p, 0, 0, 1, 1);
    xdg_surface_get_popup(xs, NULL, p);
    wl_surface_commit(s);
    expect("popup that never gets a parent", false);

    start();
    if (!dmabuf) {
        printf("skip dmabuf: not advertised\n");
        return 0;
    }
    struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_create(params, 16, 16, 0x34325241, 0);
    expect("dmabuf without planes", true);

    int fd = memfd_create("not-a-dmabuf", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, 4096) == 0);
    start();
    params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 9, 0, 64, 0, 0);
    expect("dmabuf plane index", true);

    start();
    params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, 64, 0, 0);
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, 64, 0, 0);
    expect("dmabuf plane twice", true);

    // Imports that must fail without costing the client its connection or the server its life.
    struct { int w, h; uint32_t format, offset, stride, flags; } junk[] = {
        {16, 16, 0x34325241, 0, 64, 0},           // not a dmabuf
        {-1, 16, 0x34325241, 0, 64, 0},           // negative size
        {1 << 30, 1 << 30, 0x34325241, 0, 64, 0}, // absurd size
        {16, 16, 0x12345678, 0, 64, 0},           // unknown format
        {16, 16, 0x34325241, 1u << 31, 64, 0},    // offset past the end
        {16, 16, 0x34325241, 0, UINT32_MAX, 0},   // stride past the end
        {16, 16, 0x34325241, 0, 64, 7},           // unsupported flags
    };
    start();
    for (size_t i = 0; i < sizeof junk / sizeof *junk; i++) {
        for (int immed = 0; immed < 2; immed++) {
            params = zwp_linux_dmabuf_v1_create_params(dmabuf);
            zwp_linux_buffer_params_v1_add(params, fd, 0, junk[i].offset, junk[i].stride, 0, 0);
            if (!immed) {
                zwp_linux_buffer_params_v1_create(params, junk[i].w, junk[i].h, junk[i].format, junk[i].flags);
                continue;
            }
            struct wl_buffer *b = zwp_linux_buffer_params_v1_create_immed(
                params, junk[i].w, junk[i].h, junk[i].format, junk[i].flags);
            s = wl_compositor_create_surface(compositor);
            xs = xdg_wm_base_get_xdg_surface(wm, s);
            xdg_surface_get_toplevel(xs);
            xdg_surface_ack_configure(xs, 0);
            wl_surface_attach(s, b, 0, 0);
            wl_surface_destroy(s);
            wl_buffer_destroy(b);
        }
    }
    expect("failed dmabuf imports", false);
    return 0;
}

// Red, then green of which only the left half counts as changed.
static int damage(void) {
    struct xdg_surface *xs;
    struct wl_surface *s = window(&xs);
    wl_surface_attach(s, solid(1000, 500, 0xffff0000), 0, 0);
    wl_surface_damage(s, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(s);
    CHECK(wl_display_roundtrip(display) >= 0);
    wl_surface_attach(s, solid(1000, 500, 0xff00ff00), 0, 0);
    wl_surface_damage(s, -10, -10, 210, 600);
    wl_surface_damage_buffer(s, 200, 0, 300, 500);
    wl_surface_commit(s);
    while (wl_display_dispatch(display) >= 0) {}
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(argc == 2);
    if (!strcmp(argv[1], "damage")) return damage();
    return strcmp(argv[1], "bad") ? show() : bad();
}
