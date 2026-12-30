// Test-only probes for tests/ime.sh:
//   app <name> [color_hex] : xdg_toplevel + zwp_text_input_v3, stdin-driven
//   im <name>              : zwp_input_method_v2 + zwp_virtual_keyboard_v1 + popup, stdin-driven
//   misuse <case>          : protocol error verification clients
//   xtest ...              : XTest pointer/keyboard injector (click, move, key, keydown, keyup, chord)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#include "xdg-shell-client.h"
#include "text-input-v3-client.h"
#include "input-method-v2-client.h"
#include "virtual-keyboard-v1-client.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ime_probe:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t fnv1a(const void *data, size_t n) {
    const uint8_t *p = data;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static char *read_fd_all(int fd, size_t size, size_t *out_len) {
    char *buf = malloc(size + 1);
    CHECK(buf);
    size_t got = 0;
    while (got < size) {
        ssize_t n = pread(fd, buf + got, size - got, (off_t)got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got] = 0;
    if (out_len) *out_len = got;
    return buf;
}

static void buf_release(void *d, struct wl_buffer *b) { wl_buffer_destroy(b); }
static const struct wl_buffer_listener buf_listener = {buf_release};

static struct wl_buffer *make_buffer(struct wl_shm *shm, int w, int h, uint32_t color) {
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("ime-probe-buf", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(px != MAP_FAILED);
    for (int i = 0; i < w * h; i++) px[i] = color;
    munmap(px, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(b, &buf_listener, NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

// ---------------- App Probe ----------------

typedef struct {
    const char *name;
    uint32_t color;
    struct wl_display *display;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *wm;
    struct zwp_text_input_manager_v3 *ti_mgr;
    struct zwp_text_input_v3 *ti;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *top;
    int w, h;
    bool drawn;
    // Optional xdg_popup for z-order tests.
    struct wl_surface *pop_surface;
    struct xdg_surface *pop_xdg;
    struct xdg_popup *pop;
    int pop_w, pop_h;
    bool pop_drawn;
    // Pending text_input events before done.
    char *preedit_text;
    int32_t preedit_begin, preedit_end;
    bool has_preedit;
    char *commit_text;
    bool has_commit;
    uint32_t del_before, del_after;
    bool has_del;
} App;

static void app_frame(void *d, struct wl_callback *cb, uint32_t t) {
    App *a = d;
    printf("ready %s %d %d\n", a->name, a->w, a->h);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener app_frame_l = {app_frame};

static void app_pop_frame(void *d, struct wl_callback *cb, uint32_t t) {
    App *a = d;
    printf("popup_ready %d %d\n", a->pop_w, a->pop_h);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener app_pop_frame_l = {app_pop_frame};

static void app_xdg_cfg(void *d, struct xdg_surface *x, uint32_t serial) {
    App *a = d;
    xdg_surface_ack_configure(x, serial);
    if (a->w > 0 && !a->drawn) {
        struct wl_buffer *b = make_buffer(a->shm, a->w, a->h, a->color);
        wl_callback_add_listener(wl_surface_frame(a->surface), &app_frame_l, a);
        wl_surface_attach(a->surface, b, 0, 0);
        wl_surface_damage(a->surface, 0, 0, a->w, a->h);
        wl_surface_commit(a->surface);
        a->drawn = true;
    }
}
static const struct xdg_surface_listener app_xdg_l = {app_xdg_cfg};

static void app_top_cfg(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st) {
    App *a = d;
    if (w > 0 && h > 0 && (w != a->w || h != a->h)) {
        a->w = w;
        a->h = h;
        a->drawn = false;
    }
}
static void app_top_close(void *d, struct xdg_toplevel *t) { printf("closed\n"); exit(0); }
static const struct xdg_toplevel_listener app_top_l = { .configure = app_top_cfg, .close = app_top_close };

static void app_pop_xdg_cfg(void *d, struct xdg_surface *x, uint32_t serial) {
    App *a = d;
    xdg_surface_ack_configure(x, serial);
    if (a->pop_w > 0 && !a->pop_drawn) {
        struct wl_buffer *b = make_buffer(a->shm, a->pop_w, a->pop_h, 0xff0000ff);
        wl_callback_add_listener(wl_surface_frame(a->pop_surface), &app_pop_frame_l, a);
        wl_surface_attach(a->pop_surface, b, 0, 0);
        wl_surface_damage(a->pop_surface, 0, 0, a->pop_w, a->pop_h);
        wl_surface_commit(a->pop_surface);
        a->pop_drawn = true;
    }
}
static const struct xdg_surface_listener app_pop_xdg_l = {app_pop_xdg_cfg};

static void app_pop_cfg(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h) {}
static void app_pop_done(void *d, struct xdg_popup *p) { printf("xdg_popup_done\n"); }
static const struct xdg_popup_listener app_pop_l = { .configure = app_pop_cfg, .popup_done = app_pop_done };

static void app_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int fd, uint32_t size) {
    size_t got = 0;
    char *buf = fmt == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size ? read_fd_all(fd, size, &got) : NULL;
    close(fd);
    uint32_t hash = buf ? fnv1a(buf, strnlen(buf, got)) : 0;
    free(buf);
    printf("keymap %u %08x %u\n", fmt, hash, size);
}
static void app_kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *surf, struct wl_array *keys) {
    printf("kbd enter %zu\n", keys->size / sizeof(uint32_t));
}
static void app_kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *surf) { printf("kbd leave\n"); }
static void app_kbd_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t code, uint32_t state) {
    printf("key %u %u\n", code, state);
}
static void app_kbd_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    printf("mods %u %u %u %u\n", dep, lat, lock, grp);
}
static void app_kbd_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) {}
static const struct wl_keyboard_listener app_kbd_l = {
    app_keymap, app_kbd_enter, app_kbd_leave, app_kbd_key, app_kbd_mods, app_kbd_repeat,
};

static void app_ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) { printf("ti enter\n"); }
static void app_ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) { printf("ti leave\n"); }
static void app_ti_preedit(void *d, struct zwp_text_input_v3 *ti, const char *text, int32_t b, int32_t e) {
    App *a = d;
    free(a->preedit_text);
    a->preedit_text = text ? strdup(text) : NULL;
    a->preedit_begin = b;
    a->preedit_end = e;
    a->has_preedit = true;
}
static void app_ti_commit(void *d, struct zwp_text_input_v3 *ti, const char *text) {
    App *a = d;
    free(a->commit_text);
    a->commit_text = text ? strdup(text) : NULL;
    a->has_commit = true;
}
static void app_ti_delete(void *d, struct zwp_text_input_v3 *ti, uint32_t before, uint32_t after) {
    App *a = d;
    a->del_before = before;
    a->del_after = after;
    a->has_del = true;
}
static void app_ti_done(void *d, struct zwp_text_input_v3 *ti, uint32_t serial) {
    App *a = d;
    if (a->has_preedit)
        printf("ti preedit %d %d %s\n", a->preedit_begin, a->preedit_end, a->preedit_text ? a->preedit_text : "");
    if (a->has_commit)
        printf("ti commit %s\n", a->commit_text ? a->commit_text : "");
    if (a->has_del)
        printf("ti delete %u %u\n", a->del_before, a->del_after);
    printf("ti done %u\n", serial);
    free(a->preedit_text); a->preedit_text = NULL; a->has_preedit = false;
    free(a->commit_text); a->commit_text = NULL; a->has_commit = false;
    a->del_before = a->del_after = 0; a->has_del = false;
}
static const struct zwp_text_input_v3_listener app_ti_l = {
    .enter = app_ti_enter, .leave = app_ti_leave,
    .preedit_string = app_ti_preedit, .commit_string = app_ti_commit,
    .delete_surrounding_text = app_ti_delete, .done = app_ti_done,
};

static void app_wm_ping(void *d, struct xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
static const struct xdg_wm_base_listener app_wm_l = {app_wm_ping};

static void app_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
    App *a = d;
    if (!strcmp(iface, wl_compositor_interface.name))
        a->comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(iface, wl_shm_interface.name))
        a->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        a->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 3);
        xdg_wm_base_add_listener(a->wm, &app_wm_l, a);
    } else if (!strcmp(iface, wl_seat_interface.name))
        a->seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (!strcmp(iface, zwp_text_input_manager_v3_interface.name))
        a->ti_mgr = wl_registry_bind(r, name, &zwp_text_input_manager_v3_interface, 1);
}
static void noop_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener app_reg_l = {app_global, noop_remove};

static void app_cmd(App *a, char *line) {
    line[strcspn(line, "\r\n")] = 0;
    if (!strcmp(line, "enable")) zwp_text_input_v3_enable(a->ti);
    else if (!strcmp(line, "disable")) zwp_text_input_v3_disable(a->ti);
    else if (!strcmp(line, "commit")) zwp_text_input_v3_commit(a->ti);
    else if (!strncmp(line, "surrounding ", 12)) {
        int cur = 0, anc = 0, off = 0;
        if (sscanf(line + 12, "%d %d %n", &cur, &anc, &off) >= 2)
            zwp_text_input_v3_set_surrounding_text(a->ti, line + 12 + off, cur, anc);
    } else if (!strncmp(line, "cause ", 6)) {
        zwp_text_input_v3_set_text_change_cause(a->ti, (uint32_t)atoi(line + 6));
    } else if (!strncmp(line, "content ", 8)) {
        uint32_t h = 0, p = 0;
        if (sscanf(line + 8, "%u %u", &h, &p) == 2)
            zwp_text_input_v3_set_content_type(a->ti, h, p);
    } else if (!strncmp(line, "cursor ", 7)) {
        int x = 0, y = 0, w = 0, h = 0;
        if (sscanf(line + 7, "%d %d %d %d", &x, &y, &w, &h) == 4)
            zwp_text_input_v3_set_cursor_rectangle(a->ti, x, y, w, h);
    } else if (!strncmp(line, "open_popup ", 11)) {
        int x = 0, y = 0, w = 0, h = 0;
        if (sscanf(line + 11, "%d %d %d %d", &x, &y, &w, &h) == 4 && !a->pop) {
            a->pop_w = w; a->pop_h = h; a->pop_drawn = false;
            a->pop_surface = wl_compositor_create_surface(a->comp);
            a->pop_xdg = xdg_wm_base_get_xdg_surface(a->wm, a->pop_surface);
            xdg_surface_add_listener(a->pop_xdg, &app_pop_xdg_l, a);
            struct xdg_positioner *pos = xdg_wm_base_create_positioner(a->wm);
            xdg_positioner_set_size(pos, w, h);
            xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
            xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
            xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            a->pop = xdg_surface_get_popup(a->pop_xdg, a->xdg, pos);
            xdg_positioner_destroy(pos);
            xdg_popup_add_listener(a->pop, &app_pop_l, a);
            wl_surface_commit(a->pop_surface);
        }
    } else if (!strcmp(line, "close_popup")) {
        if (a->pop) {
            xdg_popup_destroy(a->pop);
            xdg_surface_destroy(a->pop_xdg);
            wl_surface_destroy(a->pop_surface);
            a->pop = NULL; a->pop_xdg = NULL; a->pop_surface = NULL;
        }
    } else if (!strcmp(line, "bad_surrounding")) {
        zwp_text_input_v3_set_surrounding_text(a->ti, "abc", -1, 0);
        zwp_text_input_v3_set_surrounding_text(a->ti, "abc", 0, 99);
        char big[4021];
        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = 0;
        zwp_text_input_v3_set_surrounding_text(a->ti, big, 0, 0);
    } else if (!strcmp(line, "quit")) {
        exit(0);
    }
    wl_display_flush(a->display);
}

typedef struct {
    char buf[8192];
    size_t len;
} LineBuf;

static bool read_lines(LineBuf *lb, void (*handle)(void *, char *), void *ctx) {
    ssize_t n = read(STDIN_FILENO, lb->buf + lb->len, sizeof lb->buf - 1 - lb->len);
    if (n <= 0) return false;
    lb->len += (size_t)n;
    lb->buf[lb->len] = 0;
    char *start = lb->buf, *nl;
    while ((nl = strchr(start, '\n'))) {
        *nl = 0;
        handle(ctx, start);
        start = nl + 1;
    }
    size_t rem = lb->buf + lb->len - start;
    if (rem) memmove(lb->buf, start, rem);
    lb->len = rem;
    return true;
}

static void app_cmd_cb(void *ctx, char *line) { app_cmd(ctx, line); }

static int run_app(const char *name, uint32_t color) {
    App a = { .name = name, .color = color };
    a.display = wl_display_connect(NULL);
    CHECK(a.display);
    struct wl_registry *reg = wl_display_get_registry(a.display);
    wl_registry_add_listener(reg, &app_reg_l, &a);
    CHECK(wl_display_roundtrip(a.display) >= 0);
    CHECK(a.comp && a.shm && a.wm && a.seat && a.ti_mgr);
    wl_keyboard_add_listener(wl_seat_get_keyboard(a.seat), &app_kbd_l, &a);
    a.ti = zwp_text_input_manager_v3_get_text_input(a.ti_mgr, a.seat);
    zwp_text_input_v3_add_listener(a.ti, &app_ti_l, &a);
    a.surface = wl_compositor_create_surface(a.comp);
    a.xdg = xdg_wm_base_get_xdg_surface(a.wm, a.surface);
    xdg_surface_add_listener(a.xdg, &app_xdg_l, &a);
    a.top = xdg_surface_get_toplevel(a.xdg);
    xdg_toplevel_add_listener(a.top, &app_top_l, &a);
    xdg_toplevel_set_title(a.top, name);
    wl_surface_commit(a.surface);
    wl_display_flush(a.display);

    struct pollfd pfds[2] = {
        { .fd = wl_display_get_fd(a.display), .events = POLLIN },
        { .fd = STDIN_FILENO, .events = POLLIN },
    };
    LineBuf lb = {0};
    for (;;) {
        while (wl_display_prepare_read(a.display) != 0)
            CHECK(wl_display_dispatch_pending(a.display) >= 0);
        wl_display_flush(a.display);
        if (poll(pfds, 2, -1) < 0) { wl_display_cancel_read(a.display); continue; }
        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(a.display) < 0) break;
            if (wl_display_dispatch_pending(a.display) < 0) break;
        } else {
            wl_display_cancel_read(a.display);
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & POLLIN) {
            if (!read_lines(&lb, app_cmd_cb, &a)) pfds[1].fd = -1;
        } else if (pfds[1].revents & POLLHUP) {
            pfds[1].fd = -1;
        }
    }
    return 0;
}

// ---------------- IM Probe ----------------

typedef struct {
    const char *name;
    struct wl_display *display;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct zwp_input_method_manager_v2 *im_mgr;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
    struct zwp_input_method_v2 *im;
    struct zwp_input_method_keyboard_grab_v2 *grab;
    struct zwp_virtual_keyboard_v1 *vk;
    struct wl_surface *pop_surface;
    struct zwp_input_popup_surface_v2 *pop;
    uint32_t done_count;
    char *seat_keymap;
    size_t seat_keymap_size;
    int px, py;
    int pop_w, pop_h;
} Im;

static void im_activate_cb(void *d, struct zwp_input_method_v2 *im) { printf("im activate\n"); }
static void im_deactivate_cb(void *d, struct zwp_input_method_v2 *im) { printf("im deactivate\n"); }
static void im_surrounding_cb(void *d, struct zwp_input_method_v2 *im, const char *text, uint32_t cur, uint32_t anc) {
    printf("im surrounding %u %u %s\n", cur, anc, text);
}
static void im_cause_cb(void *d, struct zwp_input_method_v2 *im, uint32_t cause) { printf("im cause %u\n", cause); }
static void im_content_cb(void *d, struct zwp_input_method_v2 *im, uint32_t hint, uint32_t purpose) {
    printf("im content %u %u\n", hint, purpose);
}
static void im_done_cb(void *d, struct zwp_input_method_v2 *im) {
    Im *m = d;
    m->done_count++;
    printf("im done %u\n", m->done_count);
}
static void im_unavail_cb(void *d, struct zwp_input_method_v2 *im) { printf("im unavailable\n"); }
static const struct zwp_input_method_v2_listener im_l = {
    im_activate_cb, im_deactivate_cb, im_surrounding_cb, im_cause_cb, im_content_cb, im_done_cb, im_unavail_cb,
};

static void grab_keymap_cb(void *d, struct zwp_input_method_keyboard_grab_v2 *g, uint32_t fmt, int fd, uint32_t size) {
    Im *m = d;
    free(m->seat_keymap);
    m->seat_keymap = read_fd_all(fd, size, &m->seat_keymap_size);
    close(fd);
    printf("grab keymap %u %08x %u\n", fmt, fnv1a(m->seat_keymap, strnlen(m->seat_keymap, m->seat_keymap_size)), size);
}
static void grab_key_cb(void *d, struct zwp_input_method_keyboard_grab_v2 *g, uint32_t s, uint32_t t, uint32_t key, uint32_t st) {
    printf("grab key %u %u\n", key, st);
}
static void grab_mods_cb(void *d, struct zwp_input_method_keyboard_grab_v2 *g, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    printf("grab mods %u %u %u %u\n", dep, lat, lock, grp);
}
static void grab_repeat_cb(void *d, struct zwp_input_method_keyboard_grab_v2 *g, int32_t rate, int32_t delay) {
    printf("grab repeat %d %d\n", rate, delay);
}
static const struct zwp_input_method_keyboard_grab_v2_listener grab_l = {
    grab_keymap_cb, grab_key_cb, grab_mods_cb, grab_repeat_cb,
};

static void pop_rect_cb(void *d, struct zwp_input_popup_surface_v2 *p, int32_t x, int32_t y, int32_t w, int32_t h) {
    printf("popup rect %d %d %d %d\n", x, y, w, h);
}
static const struct zwp_input_popup_surface_v2_listener pop_l = { pop_rect_cb };

static void pop_frame_cb(void *d, struct wl_callback *cb, uint32_t t) {
    Im *m = d;
    printf("popup frame %d %d\n", m->pop_w, m->pop_h);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener pop_frame_l = { pop_frame_cb };

static void im_ptr_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *surf, wl_fixed_t x, wl_fixed_t y) {
    Im *m = d;
    m->px = wl_fixed_to_int(x);
    m->py = wl_fixed_to_int(y);
    printf("popup enter %d %d\n", m->px, m->py);
}
static void im_ptr_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *surf) { printf("popup leave\n"); }
static void im_ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    Im *m = d;
    m->px = wl_fixed_to_int(x);
    m->py = wl_fixed_to_int(y);
}
static void im_ptr_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t btn, uint32_t st) {
    Im *m = d;
    printf("popup button %u %u %d %d\n", btn, st, m->px, m->py);
}
static void im_ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static const struct wl_pointer_listener im_ptr_l = {
    .enter = im_ptr_enter, .leave = im_ptr_leave, .motion = im_ptr_motion, .button = im_ptr_button, .axis = im_ptr_axis,
};

static void im_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
    Im *m = d;
    if (!strcmp(iface, wl_compositor_interface.name))
        m->comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(iface, wl_shm_interface.name))
        m->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name))
        m->seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (!strcmp(iface, zwp_input_method_manager_v2_interface.name))
        m->im_mgr = wl_registry_bind(r, name, &zwp_input_method_manager_v2_interface, 1);
    else if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name))
        m->vk_mgr = wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
}
static const struct wl_registry_listener im_reg_l = {im_global, noop_remove};

static void upload_keymap_str(struct zwp_virtual_keyboard_v1 *vk, const char *text) {
    size_t size = strlen(text) + 1;
    int fd = memfd_create("vk-keymap", MFD_CLOEXEC);
    CHECK(fd >= 0 && write(fd, text, size) == (ssize_t)size);
    zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    close(fd);
    printf("vk keymap %08x %zu\n", fnv1a(text, size - 1), size);
}

static void im_cmd(Im *m, char *line) {
    line[strcspn(line, "\r\n")] = 0;
    if (!strcmp(line, "grab")) {
        if (!m->grab) {
            m->grab = zwp_input_method_v2_grab_keyboard(m->im);
            zwp_input_method_keyboard_grab_v2_add_listener(m->grab, &grab_l, m);
        }
    } else if (!strcmp(line, "double_grab")) {
        struct zwp_input_method_keyboard_grab_v2 *g2 = zwp_input_method_v2_grab_keyboard(m->im);
        zwp_input_method_keyboard_grab_v2_release(g2);
        printf("double_grab ok\n");
    } else if (!strcmp(line, "ungrab")) {
        if (m->grab) {
            zwp_input_method_keyboard_grab_v2_release(m->grab);
            m->grab = NULL;
        }
    } else if (!strncmp(line, "preedit ", 8)) {
        int b = 0, e = 0, off = 0;
        if (sscanf(line + 8, "%d %d %n", &b, &e, &off) >= 2)
            zwp_input_method_v2_set_preedit_string(m->im, line + 8 + off, b, e);
    } else if (!strncmp(line, "commit_str ", 11)) {
        zwp_input_method_v2_commit_string(m->im, line + 11);
    } else if (!strncmp(line, "delete ", 7)) {
        uint32_t b = 0, a = 0;
        if (sscanf(line + 7, "%u %u", &b, &a) == 2)
            zwp_input_method_v2_delete_surrounding_text(m->im, b, a);
    } else if (!strncmp(line, "commit", 6)) {
        uint32_t serial = m->done_count;
        if (line[6] == ' ') serial = (uint32_t)strtoul(line + 7, NULL, 10);
        zwp_input_method_v2_commit(m->im, serial);
    } else if (!strncmp(line, "popup ", 6)) {
        int w = 0, h = 0;
        uint32_t col = 0xffff00ff;
        if (sscanf(line + 6, "%d %d %x", &w, &h, &col) >= 2) {
            if (!m->pop) {
                m->pop_surface = wl_compositor_create_surface(m->comp);
                m->pop = zwp_input_method_v2_get_input_popup_surface(m->im, m->pop_surface);
                zwp_input_popup_surface_v2_add_listener(m->pop, &pop_l, m);
            }
            m->pop_w = w; m->pop_h = h;
            struct wl_buffer *b = make_buffer(m->shm, w, h, col);
            wl_callback_add_listener(wl_surface_frame(m->pop_surface), &pop_frame_l, m);
            wl_surface_attach(m->pop_surface, b, 0, 0);
            wl_surface_damage(m->pop_surface, 0, 0, w, h);
            wl_surface_commit(m->pop_surface);
        }
    } else if (!strcmp(line, "popup_hide")) {
        if (m->pop_surface) {
            wl_surface_attach(m->pop_surface, NULL, 0, 0);
            wl_surface_commit(m->pop_surface);
        }
    } else if (!strcmp(line, "popup_destroy")) {
        if (m->pop) { zwp_input_popup_surface_v2_destroy(m->pop); m->pop = NULL; }
        if (m->pop_surface) { wl_surface_destroy(m->pop_surface); m->pop_surface = NULL; }
    } else if (!strcmp(line, "popup_surface_first")) {
        if (m->pop_surface) { wl_surface_destroy(m->pop_surface); m->pop_surface = NULL; }
        if (m->pop) { zwp_input_popup_surface_v2_destroy(m->pop); m->pop = NULL; }
        printf("popup_surface_first ok\n");
    } else if (!strcmp(line, "vk_create")) {
        if (!m->vk) m->vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m->vk_mgr, m->seat);
    } else if (!strcmp(line, "vk_keymap_seat")) {
        CHECK(m->vk && m->seat_keymap);
        upload_keymap_str(m->vk, m->seat_keymap);
    } else if (!strcmp(line, "vk_keymap_alt")) {
        CHECK(m->vk);
        struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        struct xkb_rule_names names = { .layout = "de" };
        struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
        CHECK(km);
        char *text = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
        upload_keymap_str(m->vk, text);
        free(text);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
    } else if (!strncmp(line, "vk_key ", 7)) {
        uint32_t code = 0, st = 0;
        if (m->vk && sscanf(line + 7, "%u %u", &code, &st) == 2)
            zwp_virtual_keyboard_v1_key(m->vk, 100, code, st);
    } else if (!strncmp(line, "vk_mods ", 8)) {
        uint32_t a = 0, b = 0, c = 0, d = 0;
        if (m->vk && sscanf(line + 8, "%u %u %u %u", &a, &b, &c, &d) == 4)
            zwp_virtual_keyboard_v1_modifiers(m->vk, a, b, c, d);
    } else if (!strcmp(line, "vk_destroy")) {
        if (m->vk) { zwp_virtual_keyboard_v1_destroy(m->vk); m->vk = NULL; }
    } else if (!strcmp(line, "quit")) {
        exit(0);
    }
    wl_display_flush(m->display);
}

static void im_cmd_cb(void *ctx, char *line) { im_cmd(ctx, line); }

static int run_im(const char *name) {
    Im m = { .name = name };
    m.display = wl_display_connect(NULL);
    CHECK(m.display);
    struct wl_registry *reg = wl_display_get_registry(m.display);
    wl_registry_add_listener(reg, &im_reg_l, &m);
    CHECK(wl_display_roundtrip(m.display) >= 0);
    CHECK(m.comp && m.shm && m.seat && m.im_mgr && m.vk_mgr);
    wl_pointer_add_listener(wl_seat_get_pointer(m.seat), &im_ptr_l, &m);
    m.im = zwp_input_method_manager_v2_get_input_method(m.im_mgr, m.seat);
    zwp_input_method_v2_add_listener(m.im, &im_l, &m);
    CHECK(wl_display_roundtrip(m.display) >= 0);
    printf("im ready %s\n", name);

    struct pollfd pfds[2] = {
        { .fd = wl_display_get_fd(m.display), .events = POLLIN },
        { .fd = STDIN_FILENO, .events = POLLIN },
    };
    LineBuf lb = {0};
    for (;;) {
        while (wl_display_prepare_read(m.display) != 0)
            CHECK(wl_display_dispatch_pending(m.display) >= 0);
        wl_display_flush(m.display);
        if (poll(pfds, 2, -1) < 0) { wl_display_cancel_read(m.display); continue; }
        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(m.display) < 0) break;
            if (wl_display_dispatch_pending(m.display) < 0) break;
        } else {
            wl_display_cancel_read(m.display);
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & POLLIN) {
            if (!read_lines(&lb, im_cmd_cb, &m)) pfds[1].fd = -1;
        } else if (pfds[1].revents & POLLHUP) {
            pfds[1].fd = -1;
        }
    }
    return 0;
}

// ---------------- Protocol Misuse Probe ----------------

typedef struct {
    struct wl_compositor *comp;
    struct xdg_wm_base *wm;
    struct wl_seat *seat;
    struct zwp_input_method_manager_v2 *im_mgr;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
} Misuse;

static void mis_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
    Misuse *m = d;
    if (!strcmp(iface, wl_compositor_interface.name)) m->comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) m->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 3);
    else if (!strcmp(iface, wl_seat_interface.name)) m->seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (!strcmp(iface, zwp_input_method_manager_v2_interface.name))
        m->im_mgr = wl_registry_bind(r, name, &zwp_input_method_manager_v2_interface, 1);
    else if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name))
        m->vk_mgr = wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
}
static const struct wl_registry_listener mis_reg_l = {mis_global, noop_remove};

static int run_misuse(const char *which) {
    struct wl_display *d = wl_display_connect(NULL);
    CHECK(d);
    Misuse m = {0};
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &mis_reg_l, &m);
    CHECK(wl_display_roundtrip(d) >= 0);
    CHECK(m.comp && m.wm && m.seat && m.im_mgr && m.vk_mgr);

    uint32_t expected_code = 0;
    const struct wl_interface *expected_iface = &zwp_virtual_keyboard_v1_interface;

    if (!strcmp(which, "vk_no_keymap_key")) {
        struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m.vk_mgr, m.seat);
        zwp_virtual_keyboard_v1_key(vk, 1, KEY_A, 1);
        expected_code = ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP;
    } else if (!strcmp(which, "vk_no_keymap_mods")) {
        struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m.vk_mgr, m.seat);
        zwp_virtual_keyboard_v1_modifiers(vk, 1, 0, 0, 0);
        expected_code = ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP;
    } else if (!strcmp(which, "vk_bad_format")) {
        struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m.vk_mgr, m.seat);
        int fd = memfd_create("bad", MFD_CLOEXEC);
        CHECK(fd >= 0);
        zwp_virtual_keyboard_v1_keymap(vk, 99, fd, 10);
        close(fd);
        expected_code = ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT;
    } else if (!strcmp(which, "vk_bad_xkb")) {
        struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m.vk_mgr, m.seat);
        int fd = memfd_create("bad", MFD_CLOEXEC);
        CHECK(fd >= 0 && write(fd, "not xkb!", 9) == 9);
        zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, 9);
        close(fd);
        expected_code = ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT;
    } else if (!strcmp(which, "vk_short_fd")) {
        struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m.vk_mgr, m.seat);
        int fd = memfd_create("short", MFD_CLOEXEC);
        CHECK(fd >= 0 && write(fd, "xkb", 3) == 3);
        zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, 65536);
        close(fd);
        expected_code = ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT;
    } else if (!strcmp(which, "popup_role_conflict")) {
        struct zwp_input_method_v2 *im = zwp_input_method_manager_v2_get_input_method(m.im_mgr, m.seat);
        struct wl_surface *s = wl_compositor_create_surface(m.comp);
        (void)xdg_wm_base_get_xdg_surface(m.wm, s);
        (void)zwp_input_method_v2_get_input_popup_surface(im, s);
        expected_iface = &zwp_input_method_v2_interface;
        expected_code = ZWP_INPUT_METHOD_V2_ERROR_ROLE;
    } else {
        fprintf(stderr, "unknown misuse case: %s\n", which);
        return 2;
    }

    int ret = wl_display_roundtrip(d);
    if (ret >= 0) {
        fprintf(stderr, "misuse %s: expected protocol error but succeeded\n", which);
        return 1;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(d, &got_iface, &got_id);
    if (wl_display_get_error(d) != EPROTO || got_code != expected_code ||
        !got_iface || strcmp(got_iface->name, expected_iface->name) != 0) {
        fprintf(stderr, "misuse %s: err=%d code=%u (want %u) iface=%s (want %s)\n",
                which, wl_display_get_error(d), got_code, expected_code,
                got_iface ? got_iface->name : "none", expected_iface->name);
        return 1;
    }
    printf("misuse %s ok\n", which);
    return 0;
}

// ---------------- XTest Injector ----------------

static int run_xtest(int argc, char **argv) {
    Display *d = XOpenDisplay(NULL);
    CHECK(d);
    if (!strcmp(argv[0], "move") && argc == 3) {
        XTestFakeMotionEvent(d, -1, atoi(argv[1]), atoi(argv[2]), 0);
    } else if (!strcmp(argv[0], "click") && argc == 3) {
        XTestFakeMotionEvent(d, -1, atoi(argv[1]), atoi(argv[2]), 0);
        XTestFakeButtonEvent(d, 1, True, 0);
        XTestFakeButtonEvent(d, 1, False, 10);
    } else if ((!strcmp(argv[0], "key") || !strcmp(argv[0], "keydown") || !strcmp(argv[0], "keyup")) && argc == 2) {
        KeySym sym = XStringToKeysym(argv[1]);
        CHECK(sym != NoSymbol);
        KeyCode kc = XKeysymToKeycode(d, sym);
        CHECK(kc);
        if (!strcmp(argv[0], "key")) {
            XTestFakeKeyEvent(d, kc, True, 0);
            XTestFakeKeyEvent(d, kc, False, 10);
        } else {
            XTestFakeKeyEvent(d, kc, !strcmp(argv[0], "keydown"), 0);
        }
    } else if (!strcmp(argv[0], "chord") && argc == 3) {
        KeySym m = XStringToKeysym(argv[1]), k = XStringToKeysym(argv[2]);
        CHECK(m != NoSymbol && k != NoSymbol);
        KeyCode mk = XKeysymToKeycode(d, m), kk = XKeysymToKeycode(d, k);
        CHECK(mk && kk);
        XTestFakeKeyEvent(d, mk, True, 0);
        XTestFakeKeyEvent(d, kk, True, 10);
        XTestFakeKeyEvent(d, kk, False, 10);
        XTestFakeKeyEvent(d, mk, False, 10);
    } else {
        fprintf(stderr, "bad xtest args\n");
        return 2;
    }
    XFlush(d);
    XSync(d, False);
    XCloseDisplay(d);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "app"))
        return run_app(argv[2], argc >= 4 ? (uint32_t)strtoul(argv[3], NULL, 16) : 0xff00a000);
    if (argc >= 3 && !strcmp(argv[1], "im"))
        return run_im(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "misuse"))
        return run_misuse(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "xtest"))
        return run_xtest(argc - 2, argv + 2);
    fprintf(stderr, "usage: ime_probe app|im|misuse|xtest ...\n");
    return 2;
}
