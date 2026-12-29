#define _GNU_SOURCE
#include "seat.h"
#include "clipboard.h"

#include <SDL3/SDL.h>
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

static struct {
    struct wl_display *display;
    struct wl_global *global;
    struct wl_list keyboards, pointers;
    struct xkb_context *context;
    struct xkb_keymap *keymap;
    struct xkb_state *state;
    char *keymap_text;
    Focus keyboard, pointer;
    int x, y;
    bool down[KEY_LIMIT];
    void (*press)(Resource *surface);
} seat;

static uint32_t now(void) { return (uint32_t)SDL_GetTicks(); }
static uint32_t next_serial(void) { return wl_display_next_serial(seat.display); }

static bool owns(Resource *r, Resource *surface) {
    return surface && wl_resource_get_client(r) == wl_resource_get_client(surface);
}

// A destroyed surface gets no leave event: the client no longer knows the object.
static void focus_gone(struct wl_listener *listener, void *data) {
    Focus *f = wl_container_of(listener, f, destroy);
    wl_list_remove(&f->destroy.link);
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
    wl_pointer_send_enter(p, serial, seat.pointer.surface,
                          wl_fixed_from_int(seat.x), wl_fixed_from_int(seat.y));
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

void seat_pointer(Resource *surface, int x, int y) {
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
            wl_pointer_send_motion(p, time, wl_fixed_from_int(x), wl_fixed_from_int(y));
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
    if (!seat.global || !seat.pointer.surface) return;
    uint32_t serial = next_serial(), time = now();
    Resource *p;
    wl_resource_for_each(p, &seat.pointers) {
        if (!owns(p, seat.pointer.surface)) continue;
        wl_pointer_send_button(p, serial, time, evdev,
            down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        pointer_frame(p);
    }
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

// The host draws the cursor, so client cursor surfaces are ignored.
static void set_cursor(struct wl_client *client, Resource *r, uint32_t serial,
                       Resource *surface, int32_t x, int32_t y) {}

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

// Touch is not advertised; the object stays silent.
static void get_touch(struct wl_client *client, Resource *r, uint32_t id) {
    child(client, r, &wl_touch_interface, &touch_impl, id, NULL);
}

static const struct wl_seat_interface seat_impl = {get_pointer, get_keyboard, get_touch, release};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(r, "seat0");
}

bool seat_init(struct wl_display *display) {
    seat.display = display;
    wl_list_init(&seat.keyboards);
    wl_list_init(&seat.pointers);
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
    if (seat.global) wl_global_destroy(seat.global);
    free(seat.keymap_text);
    xkb_state_unref(seat.state);
    xkb_keymap_unref(seat.keymap);
    xkb_context_unref(seat.context);
    memset(&seat, 0, sizeof seat);
}
