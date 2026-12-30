// An app that draws whenever it is told to, and reports when each frame was shown.
// present [FRAMES [WORK_MS [PATCH]]]: changes PATCH by PATCH pixels a frame, or all of them. Prints every frame, then the median and worst delay from commit to screen.
#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "presentation-time-client.h"
#include "xdg-shell-client.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wp_presentation *presentation;
static struct wl_surface *surface;
static struct wl_buffer *buffer;
static uint32_t *pixels;
static int wanted = 60, work, patch, width = 640, height = 480, count, thrown, outputs;
static clockid_t clock_id = -1;
static bool ended;
static struct { uint64_t committed, shown; } frames[10000];

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(clock_id, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void output_is(void *d, struct wp_presentation_feedback *f, struct wl_output *o) { outputs++; }
static void presented(void *d, struct wp_presentation_feedback *f, uint32_t hi, uint32_t lo, uint32_t nsec,
                      uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
    int i = (int)(intptr_t)d;
    frames[i].shown = (((uint64_t)hi << 32) + lo) * 1000000000ull + nsec;
    if (i < 3) printf("shown %d refresh %u flags %u\n", i, refresh, flags);
    wp_presentation_feedback_destroy(f);
    if (i == wanted - 1) ended = true;
}
static void discarded(void *d, struct wp_presentation_feedback *f) {
    thrown++;
    printf("discarded %d\n", (int)(intptr_t)d);
    wp_presentation_feedback_destroy(f);
}
static const struct wp_presentation_feedback_listener feedback_listener = {output_is, presented, discarded};

static void draw(void);
static void frame(void *d, struct wl_callback *c, uint32_t t) {
    wl_callback_destroy(c);
    if (work) usleep(work * 1000);
    draw();
}
static const struct wl_callback_listener frame_listener = {frame};

static void send(bool callback) {
    if (count >= wanted) return;
    int w = patch ? patch : width, h = patch ? patch : height;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) pixels[y * width + x] = (uint32_t)count * 0x010305;
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, w, h);
    if (callback) wl_callback_add_listener(wl_surface_frame(surface), &frame_listener, NULL);
    wp_presentation_feedback_add_listener(wp_presentation_feedback(presentation, surface), &feedback_listener,
                                          (void *)(intptr_t)count);
    frames[count++].committed = now();
    wl_surface_commit(surface);
}
static void draw(void) {
    if (count == 1) send(false); // replaced at once, so it is never shown
    send(true);
}

static void configure(void *d, struct xdg_surface *x, uint32_t serial) {
    xdg_surface_ack_configure(x, serial);
    if (count) return;
    size_t size = (size_t)width * height * 4;
    int fd = memfd_create("present", MFD_CLOEXEC);
    assert(ftruncate(fd, size) == 0);
    pixels = mmap(NULL, size, PROT_WRITE, MAP_SHARED, fd, 0);
    assert(pixels != MAP_FAILED);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
    draw();
}
static const struct xdg_surface_listener xdg_listener = {configure};
static void size(void *d, struct xdg_toplevel *t, int w, int h, struct wl_array *s) {
    if (count || w <= 0) return;
    width = w;
    height = h;
}
static void nothing(void *d, struct xdg_toplevel *t) { exit(1); }
static const struct xdg_toplevel_listener top_listener = {.configure = size, .close = nothing};
static void clock_is(void *d, struct wp_presentation *p, uint32_t id) { clock_id = id; }
static const struct wp_presentation_listener presentation_listener = {clock_is};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *type, uint32_t version) {
    if (!strcmp(type, wl_compositor_interface.name)) compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    if (!strcmp(type, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    if (!strcmp(type, xdg_wm_base_interface.name)) wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    if (!strcmp(type, wl_output_interface.name)) wl_registry_bind(r, name, &wl_output_interface, 1);
    if (!strcmp(type, wp_presentation_interface.name)) {
        presentation = wl_registry_bind(r, name, &wp_presentation_interface, 1);
        wp_presentation_add_listener(presentation, &presentation_listener, NULL);
    }
}
static void gone(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, gone};
static int order(const void *a, const void *b) { return *(int64_t *)a < *(int64_t *)b ? -1 : 1; }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) wanted = atoi(argv[1]);
    if (argc > 2) work = atoi(argv[2]);
    if (argc > 3) patch = atoi(argv[3]);
    assert(wanted > 2 && wanted <= 10000);
    struct wl_display *display = wl_display_connect(NULL);
    assert(display);
    wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    assert(presentation && clock_id == CLOCK_MONOTONIC);
    surface = wl_compositor_create_surface(compositor);
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm, surface);
    xdg_surface_add_listener(xdg, &xdg_listener, NULL);
    xdg_toplevel_add_listener(xdg_surface_get_toplevel(xdg), &top_listener, NULL);
    wl_surface_commit(surface);
    while (!ended && wl_display_dispatch(display) >= 0) {}
    int64_t delays[10000];
    int n = 0;
    uint64_t first = 0, last = 0;
    for (int i = 10 < wanted / 2 ? 10 : 2; i < wanted; i++) { // past the start
        if (!frames[i].shown) continue;
        assert(frames[i].shown > last && frames[i].shown >= frames[i].committed);
        last = frames[i].shown;
        if (!first) first = last;
        delays[n++] = frames[i].shown - frames[i].committed;
    }
    qsort(delays, n, sizeof *delays, order);
    printf("done shown %d discarded %d outputs %d\n", n, thrown, outputs > 0);
    printf("delay median %.1f ms, 95%% %.1f ms, worst %.1f ms, %.1f frames/s\n", delays[n / 2] / 1e6,
           delays[n * 95 / 100] / 1e6, delays[n - 1] / 1e6, (n - 1) * 1e9 / (last - first));
    return 0;
}
