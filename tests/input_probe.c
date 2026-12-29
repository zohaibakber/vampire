// Test-only helper for tests/input.sh.
//   input_probe client NAME   native Wayland client that logs the input it receives
//   input_probe click X Y     XTest left click, relative to the Vampire X11 window
//   input_probe key KEYSYM    XTest press and release
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm;
static struct wl_surface *surface;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static int width, height, drawn_width, drawn_height, px, py;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "input_probe:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void keymap(void *d, struct wl_keyboard *k, uint32_t format, int fd, uint32_t size) {
    printf("keymap %u %u\n", format, size > 0);
    close(fd);
}
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                      struct wl_array *keys) { puts("kbd enter"); }
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    puts("kbd leave");
}
static void key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code,
                uint32_t state) { printf("key %u %u\n", code, state); }
static void modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t a, uint32_t b,
                      uint32_t c, uint32_t group) {}
static void repeat_info(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keymap, .enter = kbd_enter, .leave = kbd_leave, .key = key,
    .modifiers = modifiers, .repeat_info = repeat_info,
};

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                      wl_fixed_t x, wl_fixed_t y) {
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
    puts("ptr enter");
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
    puts("ptr leave");
}
static void motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
}
static void button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t code,
                   uint32_t state) { printf("button %u %u %d %d\n", code, state, px, py); }
static void axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t a, wl_fixed_t v) {}
static void frame(void *d, struct wl_pointer *p) {}
static void axis_source(void *d, struct wl_pointer *p, uint32_t source) {}
static void axis_stop(void *d, struct wl_pointer *p, uint32_t time, uint32_t a) {}
static void axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t steps) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = motion, .button = button, .axis = axis,
    .frame = frame, .axis_source = axis_source, .axis_stop = axis_stop,
    .axis_discrete = axis_discrete,
};

static void capabilities(void *d, struct wl_seat *s, uint32_t caps) {
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *name) {}
static const struct wl_seat_listener seat_listener = {capabilities, seat_name};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *type, uint32_t v) {
    if (!strcmp(type, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(type, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(type, xdg_wm_base_interface.name))
        wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(type, wl_seat_interface.name)) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, v < 5 ? v : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    }
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void release(void *d, struct wl_buffer *b) { wl_buffer_destroy(b); }
static const struct wl_buffer_listener buffer_listener = {release};

static void done(void *d, struct wl_callback *cb, uint32_t time) {
    printf("ready %d %d\n", drawn_width, drawn_height);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {done};

static void draw(void) {
    int stride = width * 4, size = stride * height;
    int fd = memfd_create("input-probe", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    void *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    memset(pixels, 0x40, size);
    munmap(pixels, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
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

static void configure(void *d, struct xdg_surface *xdg, uint32_t serial) {
    xdg_surface_ack_configure(xdg, serial);
    if (width > 0 && height > 0 && (width != drawn_width || height != drawn_height)) draw();
}
static const struct xdg_surface_listener surface_listener = {configure};

static void toplevel_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                               struct wl_array *states) {
    width = w;
    height = h;
}
static void toplevel_close(void *d, struct xdg_toplevel *t) { exit(0); }
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close,
};

static void ping(void *d, struct xdg_wm_base *base, uint32_t serial) {
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_listener = {ping};

static int client(const char *name) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct wl_display *display = wl_display_connect(NULL);
    CHECK(display);
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    CHECK(wl_display_roundtrip(display) >= 0);
    CHECK(compositor && shm && wm);
    CHECK(seat && "server advertises no wl_seat");
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm, surface);
    xdg_surface_add_listener(xdg, &surface_listener, NULL);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
    xdg_toplevel_add_listener(top, &toplevel_listener, NULL);
    xdg_toplevel_set_title(top, name);
    wl_surface_commit(surface);
    while (wl_display_dispatch(display) >= 0) {}
    fprintf(stderr, "input_probe: connection lost, error %d\n", wl_display_get_error(display));
    return 1;
}

// There is no window manager on the private server, so search the root's children.
static Window find_window(Display *x) {
    Window root, parent, *children = NULL, found = None;
    unsigned count = 0;
    CHECK(XQueryTree(x, DefaultRootWindow(x), &root, &parent, &children, &count));
    for (unsigned i = 0; i < count && !found; i++) {
        char *name = NULL;
        if (XFetchName(x, children[i], &name) && name) {
            if (!strcmp(name, "Vampire")) found = children[i];
            XFree(name);
        }
    }
    if (children) XFree(children);
    return found;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "client")) return client(argv[2]);
    bool click = argc == 4 && !strcmp(argv[1], "click");
    CHECK(click || (argc == 3 && !strcmp(argv[1], "key")));
    Display *x = XOpenDisplay(NULL);
    CHECK(x);
    int a, b, c, d;
    CHECK(XTestQueryExtension(x, &a, &b, &c, &d));
    Window win = find_window(x), child;
    CHECK(win);
    XSetInputFocus(x, win, RevertToPointerRoot, CurrentTime);
    XSync(x, False);
    if (click) {
        int root_x, root_y;
        CHECK(XTranslateCoordinates(x, win, DefaultRootWindow(x), atoi(argv[2]), atoi(argv[3]),
                                    &root_x, &root_y, &child));
        XTestFakeMotionEvent(x, -1, root_x, root_y, 0);
        XSync(x, False);
        usleep(100000);
        XTestFakeButtonEvent(x, 1, True, 0);
        XSync(x, False);
        usleep(50000);
        XTestFakeButtonEvent(x, 1, False, 0);
    } else {
        KeyCode code = XKeysymToKeycode(x, XStringToKeysym(argv[2]));
        CHECK(code);
        XTestFakeKeyEvent(x, code, True, 0);
        XSync(x, False);
        usleep(50000);
        XTestFakeKeyEvent(x, code, False, 0);
    }
    XSync(x, False);
    XCloseDisplay(x);
    return 0;
}
