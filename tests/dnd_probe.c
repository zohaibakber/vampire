// Test-only probe for tests/dnd.sh.
//   dnd_probe client NAME   stdin-driven Wayland client logging DnD, touch, pointer and errors
//   dnd_probe move X Y | down X Y | up | click X Y | key KEYSYM | keydown KEYSYM | keyup KEYSYM
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"
#include "wlr-layer-shell-client.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "dnd_probe:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_data_device_manager *ddm;
static struct wl_data_device *data_device;
static struct xdg_wm_base *wm;
static struct zwlr_layer_shell_v1 *layer_shell;

static struct wl_surface *main_surface, *sub_surface, *popup_surface, *layer_surface;
static struct wl_subsurface *sub_role;
static struct xdg_surface *main_xdg, *popup_xdg;
static struct xdg_toplevel *main_top;
static struct xdg_popup *popup_role;
static struct zwlr_layer_surface_v1 *layer_role;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct wl_touch *touch;

static int width, height, drawn_width, drawn_height, px, py;
static uint32_t last_press_serial;

// Armed drag configuration (triggered on next button press or touch down).
static bool drag_armed;
static uint32_t arm_actions;
static char arm_mime[64], arm_payload[256];
static int arm_icon_mode, arm_icon_dx, arm_icon_dy;
static char arm_flag[64];
static struct wl_data_source *active_source;
static struct wl_surface *icon_surface;

// Target offer behavior.
static char target_mode[32] = "accept";
static uint32_t target_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
static uint32_t target_preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
static char target_mime[64] = "text/plain";
static char error_mode[64];

typedef struct {
    struct wl_data_offer *offer;
    uint32_t source_actions, action;
    bool has_mime;
} OfferState;

static OfferState *pending_offer, *current_offer, *held_offer;
static struct wl_data_offer *selection_offer;

static struct wl_buffer *make_buffer(int w, int h, uint32_t argb) {
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("dnd-probe", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    uint32_t *pix = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pix != MAP_FAILED);
    for (int i = 0; i < w * h; i++) pix[i] = argb;
    munmap(pix, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void buf_release(void *d, struct wl_buffer *b) { wl_buffer_destroy(b); }
static const struct wl_buffer_listener buf_listener = {buf_release};

static void frame_done(void *d, struct wl_callback *cb, uint32_t time) {
    const char *tag = d;
    if (!strcmp(tag, "main")) printf("ready %d %d\n", drawn_width, drawn_height);
    else printf("ready_%s\n", tag);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = {frame_done};

static const char *surface_tag(struct wl_surface *s) {
    if (s == main_surface) return "main";
    if (s == sub_surface) return "sub";
    if (s == popup_surface) return "popup";
    if (s == layer_surface) return "layer";
    return "other";
}

// Data source listener
static void src_target(void *d, struct wl_data_source *s, const char *mime) {
    printf("src_target %s\n", mime ? mime : "none");
}
static void src_send(void *d, struct wl_data_source *s, const char *mime, int32_t fd) {
    // "*N" stands for N bytes of 'y'.
    bool many = arm_payload[0] == '*';
    size_t len = many ? strtoul(arm_payload + 1, NULL, 10) : strlen(arm_payload);
    char block[4096];
    memset(block, 'y', sizeof block);
    for (size_t at = 0; at < len;) {
        size_t some = !many ? len - at : len - at < sizeof block ? len - at : sizeof block;
        ssize_t n = write(fd, many ? block : arm_payload + at, some);
        if (n <= 0) break;
        at += (size_t)n;
    }
    close(fd);
    printf("src_sent %s\n", mime);
}
static void src_cancelled(void *d, struct wl_data_source *s) {
    puts("src_cancelled");
    if (s == active_source) active_source = NULL;
    wl_data_source_destroy(s);
    if (icon_surface) { wl_surface_destroy(icon_surface); icon_surface = NULL; }
}
static void src_drop_performed(void *d, struct wl_data_source *s) { puts("src_drop_performed"); }
static void src_finished(void *d, struct wl_data_source *s) {
    puts("src_finished");
    if (s == active_source) active_source = NULL;
    wl_data_source_destroy(s);
    if (icon_surface) { wl_surface_destroy(icon_surface); icon_surface = NULL; }
}
static void src_action(void *d, struct wl_data_source *s, uint32_t action) {
    printf("src_action %u\n", action);
}
static const struct wl_data_source_listener source_listener = {
    .target = src_target, .send = src_send, .cancelled = src_cancelled,
    .dnd_drop_performed = src_drop_performed, .dnd_finished = src_finished,
    .action = src_action,
};

static void trigger_drag(uint32_t serial, struct wl_surface *origin) {
    drag_armed = false;
    uint32_t use_serial = !strcmp(arm_flag, "bad_serial") ? serial + 9999 : serial;
    bool null_src = !strcmp(arm_flag, "null_source");

    struct wl_data_source *src = NULL;
    if (!null_src) {
        src = wl_data_device_manager_create_data_source(ddm);
        wl_data_source_add_listener(src, &source_listener, NULL);
        for (int i = 0; !strcmp(arm_flag, "many") && i < 40; i++) {
            char filler[32];
            snprintf(filler, sizeof filler, "application/x-filler-%d", i);
            wl_data_source_offer(src, filler);
        }
        wl_data_source_offer(src, arm_mime);
        if (arm_actions) wl_data_source_set_actions(src, arm_actions);
        active_source = src;
    }
    struct wl_surface *icon = NULL;
    if (arm_icon_mode == 1) {
        if (icon_surface) wl_surface_destroy(icon_surface);
        icon_surface = wl_compositor_create_surface(compositor);
        icon = icon_surface;
    }
    wl_data_device_start_drag(data_device, src, origin, icon, use_serial);
    if (icon) {
        struct wl_buffer *buf = make_buffer(32, 32, 0xFFFF00FF);
        wl_buffer_add_listener(buf, &buf_listener, NULL);
        wl_surface_attach(icon, buf, arm_icon_dx, arm_icon_dy);
        wl_surface_damage(icon, 0, 0, 32, 32);
        wl_surface_commit(icon);
    }
    wl_display_flush(display);
    puts("drag_started");
}

// Offer listener
static void offer_offer(void *d, struct wl_data_offer *o, const char *mime) {
    OfferState *st = d;
    if (!strcmp(mime, target_mime)) st->has_mime = true;
}
static void offer_source_actions(void *d, struct wl_data_offer *o, uint32_t actions) {
    OfferState *st = d;
    st->source_actions = actions;
}
static void offer_action(void *d, struct wl_data_offer *o, uint32_t action) {
    OfferState *st = d;
    st->action = action;
    printf("dnd_action %u\n", action);
}
static const struct wl_data_offer_listener offer_listener = {
    .offer = offer_offer, .source_actions = offer_source_actions, .action = offer_action,
};

static void dd_data_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *offer) {
    OfferState *st = calloc(1, sizeof *st);
    st->offer = offer;
    wl_data_offer_add_listener(offer, &offer_listener, st);
    pending_offer = st;
}

static void dd_enter(void *d, struct wl_data_device *dev, uint32_t serial,
                     struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                     struct wl_data_offer *offer) {
    if (current_offer && current_offer != pending_offer) {
        wl_data_offer_destroy(current_offer->offer);
        free(current_offer);
    }
    current_offer = offer ? pending_offer : NULL;
    pending_offer = NULL;
    printf("dnd_enter %s %d %u %d %d\n", surface_tag(surface), offer != NULL,
           current_offer ? current_offer->source_actions : 0u,
           wl_fixed_to_int(x), wl_fixed_to_int(y));
    if (!current_offer) return;
    if (!strcmp(error_mode, "bad_offer_mask")) {
        wl_data_offer_set_actions(offer, 0x80, 0);
        wl_display_flush(display);
        return;
    }
    if (!strcmp(error_mode, "bad_offer_pref")) {
        wl_data_offer_set_actions(offer, 3, 3);
        wl_display_flush(display);
        return;
    }
    if (!strcmp(error_mode, "bad_offer_finish_early")) {
        wl_data_offer_accept(offer, serial, target_mime);
        wl_data_offer_set_actions(offer, target_actions, target_preferred);
        wl_data_offer_finish(offer);
        wl_display_flush(display);
        return;
    }
    if (!strcmp(target_mode, "refuse")) {
        wl_data_offer_accept(offer, serial, NULL);
        wl_data_offer_set_actions(offer, target_actions, target_preferred);
    } else if (!strcmp(target_mode, "accept") || !strcmp(target_mode, "hold")) {
        wl_data_offer_accept(offer, serial, current_offer->has_mime ? target_mime : NULL);
        wl_data_offer_set_actions(offer, target_actions, target_preferred);
    }
    wl_display_flush(display);
}

static void dd_leave(void *d, struct wl_data_device *dev) {
    puts("dnd_leave");
    if (current_offer) {
        wl_data_offer_destroy(current_offer->offer);
        free(current_offer);
        current_offer = NULL;
    }
}

static void dd_motion(void *d, struct wl_data_device *dev, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    printf("dnd_motion %d %d\n", wl_fixed_to_int(x), wl_fixed_to_int(y));
}

// Reads what was dropped, and says the drag is done.
static void take_drop(OfferState *st) {    int fds[2];
    CHECK(pipe2(fds, O_CLOEXEC) == 0);
    wl_data_offer_receive(st->offer, target_mime, fds[1]);
    close(fds[1]);
    wl_display_flush(display);
    static char buf[1 << 20];
    size_t total = 0;
    for (;;) {
        struct pollfd p = {fds[0], POLLIN, 0};
        if (poll(&p, 1, 2000) <= 0) break;
        ssize_t n = read(fds[0], buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
        if (total == sizeof(buf) - 1) break;
    }
    close(fds[0]);
    buf[total] = 0;
    if (total <= 200) printf("dnd_received %s %s\n", target_mime, buf);
    else {
        size_t same = 0;
        while (same < total && buf[same] == buf[0]) same++;
        printf("dnd_received %s %zu %s %c\n", target_mime, total, same == total ? "all" : "mixed", buf[0]);
    }
    wl_data_offer_finish(st->offer);
    if (!strcmp(error_mode, "after_finish")) {
        wl_data_offer_accept(st->offer, 0, target_mime);
        wl_display_flush(display);
        return;
    }
    wl_data_offer_destroy(st->offer);
    free(st);
    wl_display_flush(display);
}

static void dd_drop(void *d, struct wl_data_device *dev) {
    puts("dnd_drop");
    if (!current_offer) return;
    OfferState *st = current_offer;
    current_offer = NULL;
    if (st->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
        wl_data_offer_set_actions(st->offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE,
                                  WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
    }
    // "hold" keeps the drop to be read, or finished, when told to.
    if (!strcmp(target_mode, "hold")) held_offer = st;
    else take_drop(st);
}

static void dd_selection(void *d, struct wl_data_device *dev, struct wl_data_offer *offer) {
    if (pending_offer && pending_offer->offer == offer) {
        if (!strcmp(error_mode, "finish_selection")) {
            wl_data_offer_finish(offer);
            wl_display_flush(display);
            return;
        }
        free(pending_offer);
        pending_offer = NULL;
    }
    if (selection_offer) wl_data_offer_destroy(selection_offer);
    selection_offer = offer;
}

static const struct wl_data_device_listener dd_listener = {
    .data_offer = dd_data_offer, .enter = dd_enter, .leave = dd_leave,
    .motion = dd_motion, .drop = dd_drop, .selection = dd_selection,
};

// Keyboard / Pointer / Touch listeners
static void keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int fd, uint32_t sz) { close(fd); }
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {
    puts("kbd enter");
}
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { puts("kbd leave"); }
static void kbd_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t c, uint32_t st) {
    printf("key %u %u\n", c, st);
}
static void kbd_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) {}
static void kbd_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) {}
static const struct wl_keyboard_listener kbd_listener = {keymap, kbd_enter, kbd_leave, kbd_key, kbd_mods, kbd_rep};

static struct wl_surface *ptr_surface;
static void ptr_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
    ptr_surface = sf;
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { ptr_surface = NULL; }
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    px = wl_fixed_to_int(x);
    py = wl_fixed_to_int(y);
    printf("ptr_motion %d %d\n", px, py);
}
static void ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t code, uint32_t state) {
    printf("ptr_btn %u %u %u %d %d\n", serial, code, state, px, py);
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        last_press_serial = serial;
        if (drag_armed && ptr_surface) trigger_drag(serial, ptr_surface);
    }
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static void ptr_frame(void *d, struct wl_pointer *p) {}
static void ptr_asrc(void *d, struct wl_pointer *p, uint32_t s) {}
static void ptr_astop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void ptr_adisc(void *d, struct wl_pointer *p, uint32_t a, int32_t st) {}
static const struct wl_pointer_listener ptr_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button,
    .axis = ptr_axis, .frame = ptr_frame, .axis_source = ptr_asrc, .axis_stop = ptr_astop,
    .axis_discrete = ptr_adisc,
};

static void t_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time,
                   struct wl_surface *sf, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    printf("touch_down %s %d %d %d\n", surface_tag(sf), id, wl_fixed_to_int(x), wl_fixed_to_int(y));
    last_press_serial = serial;
    if (drag_armed && sf) trigger_drag(serial, sf);
}
static void t_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    printf("touch_up %d\n", id);
}
static void t_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    printf("touch_motion %d %d %d\n", id, wl_fixed_to_int(x), wl_fixed_to_int(y));
}
static void t_frame(void *d, struct wl_touch *t) { puts("touch_frame"); }
static void t_cancel(void *d, struct wl_touch *t) { puts("touch_cancel"); }
static const struct wl_touch_listener touch_listener = {
    .down = t_down, .up = t_up, .motion = t_motion, .frame = t_frame, .cancel = t_cancel,
};

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    printf("caps %u\n", caps);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &ptr_listener, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &kbd_listener, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) {
        touch = wl_seat_get_touch(s);
        wl_touch_add_listener(touch, &touch_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *name) {}
static const struct wl_seat_listener seat_listener = {seat_caps, seat_name};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *type, uint32_t v) {
    if (!strcmp(type, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, v < 4 ? v : 4);
    else if (!strcmp(type, wl_subcompositor_interface.name))
        subcompositor = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
    else if (!strcmp(type, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(type, xdg_wm_base_interface.name))
        wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(type, wl_seat_interface.name)) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, v < 5 ? v : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (!strcmp(type, wl_data_device_manager_interface.name)) {
        ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, v < 3 ? v : 3);
    } else if (!strcmp(type, zwlr_layer_shell_v1_interface.name)) {
        layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static void draw_main(void) {
    struct wl_buffer *buf = make_buffer(width, height, 0xFF00A000);
    wl_buffer_add_listener(buf, &buf_listener, NULL);
    drawn_width = width;
    drawn_height = height;
    wl_callback_add_listener(wl_surface_frame(main_surface), &frame_listener, (void *)"main");
    wl_surface_attach(main_surface, buf, 0, 0);
    wl_surface_damage(main_surface, 0, 0, width, height);
    wl_surface_commit(main_surface);
}

static void xdg_cfg(void *d, struct xdg_surface *xdg, uint32_t serial) {
    xdg_surface_ack_configure(xdg, serial);
    if (xdg == main_xdg && width > 0 && height > 0 && (width != drawn_width || height != drawn_height))
        draw_main();
    if (xdg == popup_xdg && popup_surface) {
        struct wl_buffer *buf = make_buffer(120, 80, 0xFF0000FF);
        wl_buffer_add_listener(buf, &buf_listener, NULL);
        wl_callback_add_listener(wl_surface_frame(popup_surface), &frame_listener, (void *)"popup");
        wl_surface_attach(popup_surface, buf, 0, 0);
        wl_surface_damage(popup_surface, 0, 0, 120, 80);
        wl_surface_commit(popup_surface);
    }
}
static const struct xdg_surface_listener xdg_listener = {xdg_cfg};

static void top_cfg(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st) {
    width = w;
    height = h;
}
static void top_close(void *d, struct xdg_toplevel *t) {
    puts("closed");
    exit(0);
}
static const struct xdg_toplevel_listener top_listener = {.configure = top_cfg, .close = top_close};

static void popup_cfg(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h) {}
static void popup_done(void *d, struct xdg_popup *p) { puts("popup_done"); }
static const struct xdg_popup_listener popup_listener = {.configure = popup_cfg, .popup_done = popup_done};

static void layer_cfg(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    zwlr_layer_surface_v1_ack_configure(l, serial);
    int lw = w ? (int)w : 120, lh = h ? (int)h : 80;
    struct wl_buffer *buf = make_buffer(lw, lh, 0xFF008080);
    wl_buffer_add_listener(buf, &buf_listener, NULL);
    wl_callback_add_listener(wl_surface_frame(layer_surface), &frame_listener, (void *)"layer");
    wl_surface_attach(layer_surface, buf, 0, 0);
    wl_surface_damage(layer_surface, 0, 0, lw, lh);
    wl_surface_commit(layer_surface);
}
static void layer_closed(void *d, struct zwlr_layer_surface_v1 *l) {}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_cfg, layer_closed};

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t s) { xdg_wm_base_pong(b, s); }
static const struct xdg_wm_base_listener wm_listener = {wm_ping};

// Asks for the clipboard many times over and reads none of it. Refused ones end at once.
static void flood(int times) {
    int fds[64][2], refused = 0;
    if (!selection_offer || times > 64) return;
    for (int i = 0; i < times; i++) {
        CHECK(pipe2(fds[i], O_CLOEXEC) == 0);
        wl_data_offer_receive(selection_offer, "text/plain;charset=utf-8", fds[i][1]);
        close(fds[i][1]);
    }
    wl_display_roundtrip(display);
    usleep(500000);
    for (int i = 0; i < times; i++) {
        struct pollfd p = {fds[i][0], POLLIN, 0};
        if (poll(&p, 1, 0) > 0 && !(p.revents & POLLIN)) refused++;
        close(fds[i][0]);
    }
    printf("flood refused %d\n", refused);
}

static void handle_cmd(char *line) {
    char cmd[64] = "";
    if (sscanf(line, "%63s", cmd) != 1) return;
    if (!strcmp(cmd, "arm_drag")) {
        arm_flag[0] = 0;
        sscanf(line, "%*s %u %63s %255s %d %d %d %63s",
               &arm_actions, arm_mime, arm_payload, &arm_icon_mode, &arm_icon_dx, &arm_icon_dy, arm_flag);
        drag_armed = true;
    } else if (!strcmp(cmd, "target_mode")) {
        sscanf(line, "%*s %31s %u %u %63s", target_mode, &target_actions, &target_preferred, target_mime);
    } else if (!strcmp(cmd, "take") && held_offer) {
        take_drop(held_offer);
        held_offer = NULL;
    } else if (!strcmp(cmd, "ask") && held_offer) { // asks for the data and leaves it unread
        int fds[2];
        CHECK(pipe2(fds, O_CLOEXEC) == 0);
        wl_data_offer_receive(held_offer->offer, target_mime, fds[1]);
        close(fds[1]);
    } else if (!strcmp(cmd, "finish") && held_offer) {
        wl_data_offer_finish(held_offer->offer);
        wl_data_offer_destroy(held_offer->offer);
        free(held_offer);
        held_offer = NULL;
    } else if (!strcmp(cmd, "flood")) {
        int times = 0;
        sscanf(line, "%*s %d", &times);
        flood(times);
    } else if (!strcmp(cmd, "error_mode")) {
        error_mode[0] = 0;
        sscanf(line, "%*s %63s", error_mode);
    } else if (!strcmp(cmd, "add_sub")) {
        int sx, sy, sw, sh;
        if (sscanf(line, "%*s %d %d %d %d", &sx, &sy, &sw, &sh) == 4 && subcompositor && main_surface) {
            sub_surface = wl_compositor_create_surface(compositor);
            sub_role = wl_subcompositor_get_subsurface(subcompositor, sub_surface, main_surface);
            wl_subsurface_set_desync(sub_role);
            wl_subsurface_set_position(sub_role, sx, sy);
            struct wl_buffer *buf = make_buffer(sw, sh, 0xFF00FFFF);
            wl_buffer_add_listener(buf, &buf_listener, NULL);
            wl_callback_add_listener(wl_surface_frame(sub_surface), &frame_listener, (void *)"sub");
            wl_surface_attach(sub_surface, buf, 0, 0);
            wl_surface_damage(sub_surface, 0, 0, sw, sh);
            wl_surface_commit(sub_surface);
            wl_surface_commit(main_surface);
        }
    } else if (!strcmp(cmd, "sub_input")) { // takes input in the first box only, less the second
        int b[8] = {0};
        sscanf(line, "%*s %d %d %d %d %d %d %d %d", b, b + 1, b + 2, b + 3, b + 4, b + 5, b + 6, b + 7);
        struct wl_region *region = wl_compositor_create_region(compositor);
        wl_region_add(region, b[0], b[1], b[2], b[3]);
        wl_region_subtract(region, b[4], b[5], b[6], b[7]);
        wl_surface_set_input_region(sub_surface, region);
        wl_region_destroy(region);
        wl_surface_commit(sub_surface);
        wl_display_roundtrip(display);
        printf("sub_input\n");
    } else if (!strcmp(cmd, "add_popup")) {
        int x, y;
        if (sscanf(line, "%*s %d %d", &x, &y) == 2 && main_xdg) {
            struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm);
            xdg_positioner_set_size(pos, 120, 80);
            xdg_positioner_set_anchor_rect(pos, x, y, 10, 10);
            popup_surface = wl_compositor_create_surface(compositor);
            popup_xdg = xdg_wm_base_get_xdg_surface(wm, popup_surface);
            xdg_surface_add_listener(popup_xdg, &xdg_listener, NULL);
            popup_role = xdg_surface_get_popup(popup_xdg, main_xdg, pos);
            xdg_popup_add_listener(popup_role, &popup_listener, NULL);
            xdg_positioner_destroy(pos);
            wl_surface_commit(popup_surface);
        }
    } else if (!strcmp(cmd, "add_layer")) {
        if (layer_shell) {
            layer_surface = wl_compositor_create_surface(compositor);
            layer_role = zwlr_layer_shell_v1_get_layer_surface(layer_shell, layer_surface, NULL,
                                                               ZWLR_LAYER_SHELL_V1_LAYER_TOP, "dnd");
            zwlr_layer_surface_v1_set_size(layer_role, 120, 80);
            zwlr_layer_surface_v1_set_anchor(layer_role, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
            zwlr_layer_surface_v1_set_margin(layer_role, 50, 10, 0, 0);
            zwlr_layer_surface_v1_add_listener(layer_role, &layer_listener, NULL);
            wl_surface_commit(layer_surface);
        }
    } else if (!strcmp(cmd, "destroy_origin")) {
        if (main_top) { xdg_toplevel_destroy(main_top); main_top = NULL; }
        if (main_xdg) { xdg_surface_destroy(main_xdg); main_xdg = NULL; }
        if (main_surface) { wl_surface_destroy(main_surface); main_surface = NULL; }
    } else if (!strcmp(cmd, "proto")) {
        char kind[64] = "";
        sscanf(line, "%*s %63s", kind);
        if (!strcmp(kind, "used_source")) {
            struct wl_data_source *s = wl_data_device_manager_create_data_source(ddm);
            wl_data_device_set_selection(data_device, s, 0);
            wl_data_device_start_drag(data_device, s, main_surface, NULL, 0);
        } else if (!strcmp(kind, "bad_icon_role")) {
            wl_data_device_start_drag(data_device, NULL, main_surface, main_surface, 0);
        } else if (!strcmp(kind, "bad_src_actions")) {
            struct wl_data_source *s = wl_data_device_manager_create_data_source(ddm);
            wl_data_source_set_actions(s, 0x80);
        } else if (!strcmp(kind, "set_selection")) {
            struct wl_data_source *s = wl_data_device_manager_create_data_source(ddm);
            wl_data_source_offer(s, "text/plain");
            wl_data_device_set_selection(data_device, s, 0);
        }
    }
    wl_display_flush(display);
    printf("did %s\n", cmd);
}

static int run_client(const char *name) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    display = wl_display_connect(NULL);
    CHECK(display);
    struct wl_registry *reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    CHECK(wl_display_roundtrip(display) >= 0);
    CHECK(compositor && shm && wm && seat && ddm);
    data_device = wl_data_device_manager_get_data_device(ddm, seat);
    wl_data_device_add_listener(data_device, &dd_listener, NULL);
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    main_surface = wl_compositor_create_surface(compositor);
    main_xdg = xdg_wm_base_get_xdg_surface(wm, main_surface);
    xdg_surface_add_listener(main_xdg, &xdg_listener, NULL);
    main_top = xdg_surface_get_toplevel(main_xdg);
    xdg_toplevel_add_listener(main_top, &top_listener, NULL);
    xdg_toplevel_set_title(main_top, name);
    wl_surface_commit(main_surface);
    wl_display_flush(display);

    int wl_fd = wl_display_get_fd(display);
    bool stdin_open = true;
    char inbuf[1024];
    size_t inlen = 0;
    fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
    for (;;) {
        while (wl_display_prepare_read(display) != 0)
            if (wl_display_dispatch_pending(display) < 0) goto err;
        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(display);
            goto err;
        }
        struct pollfd fds[2] = {{wl_fd, POLLIN, 0}, {stdin_open ? 0 : -1, POLLIN, 0}};
        int n = poll(fds, 2, -1);
        if (n < 0) {
            wl_display_cancel_read(display);
            if (errno == EINTR) continue;
            goto err;
        }
        if (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
            if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0) goto err;
        } else {
            wl_display_cancel_read(display);
        }
        if (stdin_open && (fds[1].revents & (POLLIN | POLLHUP))) {
            ssize_t r = read(0, inbuf + inlen, sizeof(inbuf) - 1 - inlen);
            if (r <= 0) stdin_open = false;
            else {
                inlen += (size_t)r;
                inbuf[inlen] = 0;
                char *start = inbuf, *nl;
                while ((nl = strchr(start, '\n'))) {
                    *nl = 0;
                    handle_cmd(start);
                    start = nl + 1;
                }
                size_t rem = (size_t)(inbuf + inlen - start);
                memmove(inbuf, start, rem);
                inlen = rem;
            }
        }
    }
err: {
    int err = wl_display_get_error(display);
    if (err == EPROTO) {
        const struct wl_interface *iface = NULL;
        uint32_t id = 0;
        uint32_t code = wl_display_get_protocol_error(display, &iface, &id);
        printf("proto_error %s %u\n", iface ? iface->name : "?", code);
        return 0;
    }
    fprintf(stderr, "dnd_probe(%s): lost connection (%d)\n", name, err);
    return 1;
}
}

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

static void warp(Display *x, Window win, int wx, int wy) {
    int rx, ry;
    Window child;
    CHECK(XTranslateCoordinates(x, win, DefaultRootWindow(x), wx, wy, &rx, &ry, &child));
    XTestFakeMotionEvent(x, -1, rx, ry, 0);
    XSync(x, False);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "client")) return run_client(argv[2]);
    CHECK(argc >= 2);
    Display *x = XOpenDisplay(NULL);
    CHECK(x);
    int a, b, c, d;
    CHECK(XTestQueryExtension(x, &a, &b, &c, &d));
    Window win = find_window(x);
    CHECK(win);
    XSetInputFocus(x, win, RevertToPointerRoot, CurrentTime);
    XSync(x, False);
    if (!strcmp(argv[1], "move") && argc == 4) {
        warp(x, win, atoi(argv[2]), atoi(argv[3]));
    } else if (!strcmp(argv[1], "down") && argc == 4) {
        warp(x, win, atoi(argv[2]), atoi(argv[3]));
        usleep(40000);
        XTestFakeButtonEvent(x, 1, True, 0);
    } else if (!strcmp(argv[1], "up") && argc == 2) {
        XTestFakeButtonEvent(x, 1, False, 0);
    } else if (!strcmp(argv[1], "click") && argc == 4) {
        warp(x, win, atoi(argv[2]), atoi(argv[3]));
        usleep(40000);
        XTestFakeButtonEvent(x, 1, True, 0);
        XSync(x, False);
        usleep(40000);
        XTestFakeButtonEvent(x, 1, False, 0);
    } else if ((!strcmp(argv[1], "key") || !strcmp(argv[1], "keydown") || !strcmp(argv[1], "keyup")) && argc == 3) {
        KeyCode kc = XKeysymToKeycode(x, XStringToKeysym(argv[2]));
        CHECK(kc);
        if (!strcmp(argv[1], "keydown")) XTestFakeKeyEvent(x, kc, True, 0);
        else if (!strcmp(argv[1], "keyup")) XTestFakeKeyEvent(x, kc, False, 0);
        else {
            XTestFakeKeyEvent(x, kc, True, 0);
            XSync(x, False);
            usleep(40000);
            XTestFakeKeyEvent(x, kc, False, 0);
        }
    } else {
        fprintf(stderr, "unknown command\n");
        return 1;
    }
    XSync(x, False);
    XCloseDisplay(x);
    return 0;
}
