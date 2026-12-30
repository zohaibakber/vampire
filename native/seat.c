#define _GNU_SOURCE
#include "seat.h"
#include "clipboard.h"

#include <SDL3/SDL.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

typedef struct wl_resource Resource;

#define KEY_LIMIT 768 // Linux KEY_CNT
#define AXIS_STEP 10  // surface pixels per wheel notch

typedef struct {
    Resource *surface;
    struct wl_listener destroy;
} Focus;

typedef struct {
    bool active;
    int32_t id;
    uint32_t serial;
    Resource *surface;
    struct wl_listener destroy;
} TouchPoint;

static struct {
    struct wl_display *display;
    struct wl_global *global;
    struct wl_list seats, keyboards, pointers, touches;
    struct xkb_context *context;
    struct xkb_keymap *keymap;
    struct xkb_state *state;
    char *keymap_text;
    Focus keyboard, pointer, press_surface;
    uint32_t press_serial, press_button, buttons;
    TouchPoint touch_points[SEAT_TOUCH_LIMIT];
    bool has_touch;
    int x, y;
    bool down[KEY_LIMIT];
    void (*press)(Resource *surface);
} seat;

static uint32_t now(void) { return (uint32_t)SDL_GetTicks(); }
static uint32_t next_serial(void) { return wl_display_next_serial(seat.display); }

uint32_t seat_now(void) { return now(); }
uint32_t seat_next_serial(void) { return seat.display ? next_serial() : 0; }

static bool owns(Resource *r, Resource *surface) {
    return surface && wl_resource_get_client(r) == wl_resource_get_client(surface);
}

// A destroyed surface gets no leave event: the client no longer knows the object.
static void focus_gone(struct wl_listener *listener, void *data) {
    Focus *f = wl_container_of(listener, f, destroy);
    wl_list_remove(&f->destroy.link);
    if (f == &seat.pointer) vp_cursor(NULL, NULL, 0, 0);
    f->surface = NULL;
}

static void set_focus(Focus *f, Resource *surface) {
    if (f->surface) wl_list_remove(&f->destroy.link);
    f->surface = surface;
    if (surface) {
        f->destroy.notify = focus_gone;
        wl_resource_add_destroy_listener(surface, &f->destroy);
    }
}

static void send_modifiers(Resource *k, uint32_t serial) {
    wl_keyboard_send_modifiers(k, serial,
        xkb_state_serialize_mods(seat.state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(seat.state, XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(seat.state, XKB_STATE_MODS_LOCKED),
        xkb_state_serialize_layout(seat.state, XKB_STATE_LAYOUT_EFFECTIVE));
}

static void keyboard_enter(Resource *k, uint32_t serial) {
    uint32_t held[KEY_LIMIT];
    struct wl_array keys = {0, 0, held};
    for (uint32_t i = 0; i < KEY_LIMIT; i++)
        if (seat.down[i]) held[keys.size++] = i;
    keys.size *= sizeof *held;
    wl_keyboard_send_enter(k, serial, seat.keyboard.surface, &keys);
    send_modifiers(k, serial);
}

static void pointer_frame(Resource *p) {
    if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(p);
}

static void pointer_enter(Resource *p, uint32_t serial) {
    wl_resource_set_user_data(p, (void *)(uintptr_t)serial);
    wl_pointer_send_enter(p, serial, seat.pointer.surface, seat.x, seat.y);
    pointer_frame(p);
}

void seat_focus(Resource *surface) {
    if (!seat.global || surface == seat.keyboard.surface) return;
    Resource *k;
    if (seat.keyboard.surface) {
        uint32_t serial = next_serial();
        wl_resource_for_each(k, &seat.keyboards)
            if (owns(k, seat.keyboard.surface))
                wl_keyboard_send_leave(k, serial, seat.keyboard.surface);
    }
    set_focus(&seat.keyboard, surface);
    clipboard_focus(surface);
    if (surface) {
        uint32_t serial = next_serial();
        wl_resource_for_each(k, &seat.keyboards)
            if (owns(k, surface)) keyboard_enter(k, serial);
    }
}

void seat_key(uint32_t evdev, bool down) {
    if (!seat.global || evdev >= KEY_LIMIT || seat.down[evdev] == down) return;
    seat.down[evdev] = down;
    // XKB keycodes are evdev codes offset by 8.
    enum xkb_state_component changed =
        xkb_state_update_key(seat.state, evdev + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (!seat.keyboard.surface) return;
    uint32_t serial = next_serial(), time = now();
    Resource *k;
    wl_resource_for_each(k, &seat.keyboards) {
        if (!owns(k, seat.keyboard.surface)) continue;
        wl_keyboard_send_key(k, serial, time, evdev,
            down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
        if (changed) send_modifiers(k, serial);
    }
}

void seat_forget(void) {
    struct xkb_state *fresh = seat.global ? xkb_state_new(seat.keymap) : NULL;
    if (!fresh) return;
    xkb_state_update_mask(fresh, 0, 0, xkb_state_serialize_mods(seat.state, XKB_STATE_MODS_LOCKED),
                          0, 0, xkb_state_serialize_layout(seat.state, XKB_STATE_LAYOUT_LOCKED));
    xkb_state_unref(seat.state);
    seat.state = fresh;
    memset(seat.down, 0, sizeof seat.down);
}

void seat_pointer(Resource *surface, wl_fixed_t x, wl_fixed_t y) {
    if (!seat.global) return;
    bool moved = x != seat.x || y != seat.y;
    seat.x = x;
    seat.y = y;
    Resource *p;
    if (surface == seat.pointer.surface) {
        if (!surface || !moved) return;
        uint32_t time = now();
        wl_resource_for_each(p, &seat.pointers) {
            if (!owns(p, surface)) continue;
            wl_pointer_send_motion(p, time, x, y);
            pointer_frame(p);
        }
        return;
    }
    if (seat.pointer.surface) {
        uint32_t serial = next_serial();
        wl_resource_for_each(p, &seat.pointers) {
            if (!owns(p, seat.pointer.surface)) continue;
            wl_pointer_send_leave(p, serial, seat.pointer.surface);
            pointer_frame(p);
        }
    }
    vp_cursor(NULL, NULL, 0, 0);
    set_focus(&seat.pointer, surface);
    if (surface) {
        uint32_t serial = next_serial();
        wl_resource_for_each(p, &seat.pointers)
            if (owns(p, surface)) pointer_enter(p, serial);
    }
}

void seat_on_press(void (*fn)(Resource *surface)) { seat.press = fn; }

void seat_button(uint32_t evdev, bool down) {
    if (down && seat.press) seat.press(seat.pointer.surface);
    if (!seat.global) return;
    if (evdev >= BTN_LEFT && evdev < BTN_LEFT + 8) {
        uint32_t bit = 1u << (evdev - BTN_LEFT);
        if (down) seat.buttons |= bit;
        else seat.buttons &= ~bit;
    }
    if (!seat.pointer.surface) return;
    uint32_t serial = next_serial(), time = now();
    if (down) {
        seat.press_serial = serial;
        seat.press_button = evdev;
        set_focus(&seat.press_surface, seat.pointer.surface);
    }
    Resource *p;
    wl_resource_for_each(p, &seat.pointers) {
        if (!owns(p, seat.pointer.surface)) continue;
        wl_pointer_send_button(p, serial, time, evdev,
            down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        pointer_frame(p);
    }
}

void seat_button_up_silent(uint32_t evdev) {
    if (evdev >= BTN_LEFT && evdev < BTN_LEFT + 8)
        seat.buttons &= ~(1u << (evdev - BTN_LEFT));
}

void seat_clear_buttons(void) { seat.buttons = 0; }

void seat_end_pointer_grab(void) { seat_pointer(NULL, 0, 0); }

static void touch_surface_gone(struct wl_listener *listener, void *data) {
    TouchPoint *tp = wl_container_of(listener, tp, destroy);
    wl_list_remove(&tp->destroy.link);
    tp->surface = NULL;
    tp->active = false;
}

static void clear_touch_point(TouchPoint *tp) {
    if (tp->surface) wl_list_remove(&tp->destroy.link);
    tp->surface = NULL;
    tp->active = false;
    tp->serial = 0;
}

bool seat_has_touch(bool present) {
    if (!seat.global || seat.has_touch == present) return false;
    seat.has_touch = present;
    if (!present) seat_touch_cancel();
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD |
                    (present ? WL_SEAT_CAPABILITY_TOUCH : 0);
    Resource *s;
    wl_resource_for_each(s, &seat.seats) wl_seat_send_capabilities(s, caps);
    return true;
}

void seat_touch_down(int32_t id, Resource *surface, wl_fixed_t x, wl_fixed_t y) {
    if (!seat.global || !surface || id < 0 || id >= SEAT_TOUCH_LIMIT) return;
    TouchPoint *tp = &seat.touch_points[id];
    if (tp->active) return;
    if (seat.press) seat.press(surface);
    uint32_t serial = next_serial(), time = now();
    tp->active = true;
    tp->id = id;
    tp->serial = serial;
    tp->surface = surface;
    tp->destroy.notify = touch_surface_gone;
    wl_resource_add_destroy_listener(surface, &tp->destroy);
    Resource *t;
    wl_resource_for_each(t, &seat.touches) {
        if (!owns(t, surface)) continue;
        wl_touch_send_down(t, serial, time, surface, id, x, y);
        wl_touch_send_frame(t);
    }
}

void seat_touch_motion(int32_t id, wl_fixed_t x, wl_fixed_t y) {
    if (!seat.global || id < 0 || id >= SEAT_TOUCH_LIMIT) return;
    TouchPoint *tp = &seat.touch_points[id];
    if (!tp->active || !tp->surface) return;
    uint32_t time = now();
    Resource *t;
    wl_resource_for_each(t, &seat.touches) {
        if (!owns(t, tp->surface)) continue;
        wl_touch_send_motion(t, time, id, x, y);
        wl_touch_send_frame(t);
    }
}

void seat_touch_up(int32_t id) {
    if (!seat.global || id < 0 || id >= SEAT_TOUCH_LIMIT) return;
    TouchPoint *tp = &seat.touch_points[id];
    if (!tp->active) return;
    Resource *surface = tp->surface;
    clear_touch_point(tp);
    if (!surface) return;
    uint32_t serial = next_serial(), time = now();
    Resource *t;
    wl_resource_for_each(t, &seat.touches) {
        if (!owns(t, surface)) continue;
        wl_touch_send_up(t, serial, time, id);
        wl_touch_send_frame(t);
    }
}

void seat_touch_cancel(void) {
    if (!seat.global) return;
    struct wl_client *seen[SEAT_TOUCH_LIMIT];
    int n = 0;
    for (int i = 0; i < SEAT_TOUCH_LIMIT; i++) {
        TouchPoint *tp = &seat.touch_points[i];
        if (!tp->active) continue;
        struct wl_client *c = tp->surface ? wl_resource_get_client(tp->surface) : NULL;
        clear_touch_point(tp);
        if (!c) continue;
        bool dup = false;
        for (int j = 0; j < n; j++) if (seen[j] == c) dup = true;
        if (!dup && n < SEAT_TOUCH_LIMIT) seen[n++] = c;
    }
    for (int j = 0; j < n; j++) {
        Resource *t;
        wl_resource_for_each(t, &seat.touches)
            if (wl_resource_get_client(t) == seen[j]) wl_touch_send_cancel(t);
    }
}

Resource *seat_touch_surface(int32_t id) {
    if (id < 0 || id >= SEAT_TOUCH_LIMIT || !seat.touch_points[id].active) return NULL;
    return seat.touch_points[id].surface;
}

bool seat_validate_drag(struct wl_client *client, Resource *origin, uint32_t serial,
                        bool *is_touch, int32_t *touch_id, uint32_t *button) {
    if (!seat.global || !origin || wl_resource_get_client(origin) != client) return false;
    if (seat.buttons && serial == seat.press_serial && seat.press_surface.surface &&
        wl_resource_get_client(seat.press_surface.surface) == client) {
        *is_touch = false;
        *touch_id = -1;
        *button = seat.press_button;
        return true;
    }
    for (int i = 0; i < SEAT_TOUCH_LIMIT; i++) {
        TouchPoint *tp = &seat.touch_points[i];
        if (tp->active && tp->serial == serial && tp->surface &&
            wl_resource_get_client(tp->surface) == client) {
            *is_touch = true;
            *touch_id = tp->id;
            *button = 0;
            return true;
        }
    }
    return false;
}

static void send_axis(Resource *p, uint32_t time, uint32_t axis, int notches) {
    if (!notches) return;
    if (wl_resource_get_version(p) >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
        wl_pointer_send_axis_discrete(p, axis, notches);
    wl_pointer_send_axis(p, time, axis, wl_fixed_from_int(notches * AXIS_STEP));
}

void seat_axis(int dx, int dy) {
    if (!seat.global || !seat.pointer.surface || (!dx && !dy)) return;
    uint32_t time = now();
    Resource *p;
    wl_resource_for_each(p, &seat.pointers) {
        if (!owns(p, seat.pointer.surface)) continue;
        if (wl_resource_get_version(p) >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
            wl_pointer_send_axis_source(p, WL_POINTER_AXIS_SOURCE_WHEEL);
        send_axis(p, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx);
        send_axis(p, time, WL_POINTER_AXIS_VERTICAL_SCROLL, dy);
        pointer_frame(p);
    }
}

// Each keyboard gets its own copy, so one client cannot alter another's keymap.
static bool send_keymap(Resource *k) {
    size_t size = strlen(seat.keymap_text) + 1;
    int fd = memfd_create("vampire-keymap", MFD_CLOEXEC);
    if (fd < 0) return false;
    bool ok = write(fd, seat.keymap_text, size) == (ssize_t)size;
    if (ok) wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    close(fd); // libwayland duplicated it
    return ok;
}

static void release(struct wl_client *client, Resource *r) { wl_resource_destroy(r); }
static void unlink_resource(Resource *r) { wl_list_remove(wl_resource_get_link(r)); }

static void set_cursor(struct wl_client *client, Resource *r, uint32_t serial,
                       Resource *surface, int32_t x, int32_t y) {
    if (owns(r, seat.pointer.surface) && (uintptr_t)wl_resource_get_user_data(r) == serial)
        vp_cursor(r, surface, x, y);
}

static const struct wl_pointer_interface pointer_impl = {set_cursor, release};
static const struct wl_keyboard_interface keyboard_impl = {release};
static const struct wl_touch_interface touch_impl = {release};

static Resource *child(struct wl_client *client, Resource *parent,
                       const struct wl_interface *type, const void *impl,
                       uint32_t id, wl_resource_destroy_func_t destroy) {
    Resource *r = wl_resource_create(client, type, wl_resource_get_version(parent), id);
    if (!r) { wl_client_post_no_memory(client); return NULL; }
    wl_resource_set_implementation(r, impl, NULL, destroy);
    return r;
}

static void get_pointer(struct wl_client *client, Resource *r, uint32_t id) {
    Resource *p = child(client, r, &wl_pointer_interface, &pointer_impl, id, unlink_resource);
    if (!p) return;
    wl_list_insert(&seat.pointers, wl_resource_get_link(p));
    if (owns(p, seat.pointer.surface)) pointer_enter(p, next_serial());
}

static int repeat_rate = 25, repeat_delay = 600;

void seat_repeat(int rate, int delay) {
    repeat_rate = rate;
    repeat_delay = delay;
    Resource *k;
    if (seat.global) wl_resource_for_each(k, &seat.keyboards)
        if (wl_resource_get_version(k) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
            wl_keyboard_send_repeat_info(k, rate, delay);
}

static void get_keyboard(struct wl_client *client, Resource *r, uint32_t id) {
    Resource *k = child(client, r, &wl_keyboard_interface, &keyboard_impl, id, unlink_resource);
    if (!k) return;
    wl_list_insert(&seat.keyboards, wl_resource_get_link(k));
    if (!send_keymap(k)) { wl_client_post_no_memory(client); return; }
    if (wl_resource_get_version(k) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(k, repeat_rate, repeat_delay);
    if (owns(k, seat.keyboard.surface)) keyboard_enter(k, next_serial());
}

static void get_touch(struct wl_client *client, Resource *r, uint32_t id) {
    Resource *t = child(client, r, &wl_touch_interface, &touch_impl, id, unlink_resource);
    if (t) wl_list_insert(&seat.touches, wl_resource_get_link(t));
}

static const struct wl_seat_interface seat_impl = {get_pointer, get_keyboard, get_touch, release};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &seat_impl, NULL, unlink_resource);
    wl_list_insert(&seat.seats, wl_resource_get_link(r));
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD |
                              (seat.has_touch ? WL_SEAT_CAPABILITY_TOUCH : 0));
    if (version >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(r, "seat0");
}

bool seat_init(struct wl_display *display) {
    seat.display = display;
    wl_list_init(&seat.seats);
    wl_list_init(&seat.keyboards);
    wl_list_init(&seat.pointers);
    wl_list_init(&seat.touches);
    // NULL names take the layout from XKB_DEFAULT_* and the system defaults.
    seat.context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (seat.context)
        seat.keymap = xkb_keymap_new_from_names(seat.context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (seat.keymap) {
        seat.state = xkb_state_new(seat.keymap);
        seat.keymap_text = xkb_keymap_get_as_string(seat.keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    }
    if (seat.state && seat.keymap_text)
        seat.global = wl_global_create(display, &wl_seat_interface, 5, NULL, bind_seat);
    if (!seat.global) { seat_finish(); return false; }
    return true;
}

void seat_finish(void) {
    set_focus(&seat.keyboard, NULL);
    set_focus(&seat.pointer, NULL);
    set_focus(&seat.press_surface, NULL);
    for (int i = 0; i < SEAT_TOUCH_LIMIT; i++) clear_touch_point(&seat.touch_points[i]);
    if (seat.global) wl_global_destroy(seat.global);
    free(seat.keymap_text);
    xkb_state_unref(seat.state);
    xkb_keymap_unref(seat.keymap);
    xkb_context_unref(seat.context);
    memset(&seat, 0, sizeof seat);
}
