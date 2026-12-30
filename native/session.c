// One thread owns a system bus connection and, when Vampire runs straight on a VT, libinput.
// It reports to the host loop only through SDL events, so a stuck host loop still leaves
// Ctrl+Alt+F1..F12 working. logind sets the VT up and restores it if this process dies.
// Vampire itself answers the kernel's VT switch signals, to give up the display first.
#define _GNU_SOURCE
#include "session.h"
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <libinput.h>
#include <libudev.h>
#include <linux/input-event-codes.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <signal.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <termios.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#define LOGIND "org.freedesktop.login1"
#define MANAGER_PATH "/org/freedesktop/login1"
#define MANAGER LOGIND ".Manager"
#define SESSION LOGIND ".Session"
#define SEAT LOGIND ".Seat"
// Marks our input events, so SDL's own are dropped.
#define INPUT_ID 0x76616d70u
// Sleep goes ahead if the lock frame is never reported. logind waits 5 s by default.
#define SLEEP_GRACE_MS 3000
#define KEYBOARDS 32
#define TOUCH_DEVICES 16
#define CARDS 8
#define INPUT_TRIES 10
// Real-time signals clear of the ones SDL picks, which start at SIGRTMIN + 2.
#define VT_LEAVE (SIGRTMIN + 12)
#define VT_ENTER (SIGRTMIN + 13)

enum { EVENT_REDRAW = 2, EVENT_SLEEPING = 13, EVENT_WOKE = 14, EVENT_LOCK = 15, EVENT_TOUCH_CHANGED = 25 };

static struct {
    bool started, direct, fresh, shown;
    // Something changed that must be painted before an old frame is composed again.
    atomic_bool stale;
    atomic_bool controlled, active, stop, release, remodeset, cursor_dirty, pointer_seen;
    atomic_int width, height, cursor_x, cursor_y, touch_count;
    int wake, tty;
    atomic_int cards[CARDS];
    SDL_Semaphore *ready;
    SDL_Thread *thread;
    SDL_Window *window;
    SDL_Texture *frame;
    SDL_Renderer *renderer;
    // Owned by the session thread from here on.
    sd_bus *bus;
    char *path, *seat;
    int inhibitor;
    uint64_t release_at;
    bool suspended, active_changed, deaf;
    int failures;
    uint64_t retry_at;
    struct udev *udev;
    struct libinput *input;
    struct xkb_context *xkb;
    struct xkb_keymap *keymap, *us;
    struct xkb_state *state;
    struct libinput_device *keyboards[KEYBOARDS];
    struct libinput_device *touch_devs[TOUCH_DEVICES];
    double x, y, wheel_x, wheel_y;
    bool left_alt;
} s = {.wake = -1, .tty = -1, .inhibitor = -1, .cards = {-1, -1, -1, -1, -1, -1, -1, -1}};

static void push(int kind) {
    SDL_PushEvent(&(SDL_Event){.user = {.type = SDL_EVENT_USER, .code = kind}});
}

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void complain(const char *what, int err) {
    fprintf(stderr, "Vampire: %s: %s\n", what, strerror(err < 0 ? -err : err));
}

// SDL opens the DRM device itself, so find its descriptors. Since Linux 5.8 the
// process that was master may drop and retake it without privileges.
static void find_cards(void) {
    int n = 0;
    for (int fd = 3; fd < 1024 && n < CARDS; fd++) {
        char link[32], target[64];
        snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
        ssize_t len = readlink(link, target, sizeof target - 1);
        if (len <= 0) continue;
        target[len] = 0;
        if (!strncmp(target, "/dev/dri/card", 13)) atomic_store(&s.cards[n++], fd);
    }
    while (n < CARDS) atomic_store(&s.cards[n++], -1);
}

// Async-signal-safe.
static void drm_master(bool take) {
    for (int i = 0; i < CARDS; i++) {
        int fd = atomic_load(&s.cards[i]);
        if (fd >= 0) ioctl(fd, take ? DRM_IOCTL_SET_MASTER : DRM_IOCTL_DROP_MASTER, 0);
    }
}

// The kernel waits for this answer before switching, so the console that follows finds
// the display free. It runs as a signal handler, and so even if every thread is stuck.
static void vt_signal(int signal) {
    int saved = errno;
    if (signal == VT_LEAVE) {
        atomic_store(&s.active, false);
        drm_master(false);
        ioctl(s.tty, VT_RELDISP, 1);
    } else {
        ioctl(s.tty, VT_RELDISP, VT_ACKACQ);
    }
    errno = saved;
}

// Ours: the kernel asks Vampire before it switches. Not ours: it just switches.
static void vt_ask_us(bool ours) {
    if (s.tty < 0) return;
    struct vt_mode mode = {.mode = ours ? VT_PROCESS : VT_AUTO, .relsig = VT_LEAVE, .acqsig = VT_ENTER};
    if (ioctl(s.tty, VT_SETMODE, &mode)) complain("cannot handle VT switching", errno);
}

// Takes over the VT switch signals that TakeControl gave logind. Without a
// controlling terminal they stay with logind.
static void own_vt_switching(void) {
    s.tty = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NOCTTY);
    if (s.tty < 0) return;
    struct sigaction action = {.sa_handler = vt_signal, .sa_flags = SA_RESTART};
    sigaction(VT_LEAVE, &action, NULL);
    sigaction(VT_ENTER, &action, NULL);
    vt_ask_us(true);
}

// Input

// logind opens the device and revokes it when the session is switched away.
static int open_device(const char *path, int flags, void *data) {
    (void)data;
    struct stat st;
    if (stat(path, &st)) return -errno;
    sd_bus_message *reply = NULL;
    int fd = -1, inactive, r;
    r = sd_bus_call_method(s.bus, LOGIND, s.path, SESSION, "TakeDevice", NULL, &reply, "uu",
                           major(st.st_rdev), minor(st.st_rdev));
    if (r >= 0) r = sd_bus_message_read(reply, "hb", &fd, &inactive);
    if (r >= 0) {
        fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        r = fd < 0 ? -errno : 0;
    }
    sd_bus_message_unref(reply);
    if (r < 0) return r;
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

static void close_device(int fd, void *data) {
    (void)data;
    struct stat st;
    if (!fstat(fd, &st))
        sd_bus_call_method(s.bus, LOGIND, s.path, SESSION, "ReleaseDevice", NULL, NULL, "uu",
                           major(st.st_rdev), minor(st.st_rdev));
    close(fd);
}

static const struct libinput_interface input_interface = {open_device, close_device};

// SDL keycodes: the unshifted symbol of the key in the active layout.
static SDL_Keycode keycode(uint32_t evdev) {
    static const SDL_Keycode keypad[][2] = {
        {KEY_KP0, SDLK_KP_0}, {KEY_KP1, SDLK_KP_1}, {KEY_KP2, SDLK_KP_2}, {KEY_KP3, SDLK_KP_3},
        {KEY_KP4, SDLK_KP_4}, {KEY_KP5, SDLK_KP_5}, {KEY_KP6, SDLK_KP_6}, {KEY_KP7, SDLK_KP_7},
        {KEY_KP8, SDLK_KP_8}, {KEY_KP9, SDLK_KP_9}, {KEY_KPENTER, SDLK_KP_ENTER},
    };
    static const struct { xkb_keysym_t sym; SDL_Keycode key; } named[] = {
        {XKB_KEY_Return, SDLK_RETURN}, {XKB_KEY_Escape, SDLK_ESCAPE},
        {XKB_KEY_BackSpace, SDLK_BACKSPACE}, {XKB_KEY_Tab, SDLK_TAB},
        {XKB_KEY_Delete, SDLK_DELETE}, {XKB_KEY_Insert, SDLK_INSERT},
        {XKB_KEY_Home, SDLK_HOME}, {XKB_KEY_End, SDLK_END},
        {XKB_KEY_Prior, SDLK_PAGEUP}, {XKB_KEY_Next, SDLK_PAGEDOWN},
        {XKB_KEY_Up, SDLK_UP}, {XKB_KEY_Down, SDLK_DOWN},
        {XKB_KEY_Left, SDLK_LEFT}, {XKB_KEY_Right, SDLK_RIGHT},
        {XKB_KEY_Shift_L, SDLK_LSHIFT}, {XKB_KEY_Shift_R, SDLK_RSHIFT},
        {XKB_KEY_Control_L, SDLK_LCTRL}, {XKB_KEY_Control_R, SDLK_RCTRL},
        {XKB_KEY_Alt_L, SDLK_LALT}, {XKB_KEY_Alt_R, SDLK_RALT},
        {XKB_KEY_Super_L, SDLK_LGUI}, {XKB_KEY_Super_R, SDLK_RGUI},
        {XKB_KEY_Caps_Lock, SDLK_CAPSLOCK}, {XKB_KEY_Menu, SDLK_MENU},
    };
    for (size_t i = 0; i < SDL_arraysize(keypad); i++)
        if (keypad[i][0] == evdev) return keypad[i][1];
    xkb_keycode_t code = evdev + 8;
    xkb_layout_index_t layout = xkb_state_key_get_layout(s.state, code);
    if (layout == XKB_LAYOUT_INVALID) return 0;
    const xkb_keysym_t *syms;
    if (xkb_keymap_key_get_syms_by_level(s.keymap, code, layout, 0, &syms) < 1) return 0;
    xkb_keysym_t sym = syms[0];
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) return SDLK_F1 + (sym - XKB_KEY_F1);
    for (size_t i = 0; i < SDL_arraysize(named); i++)
        if (named[i].sym == sym) return named[i].key;
    uint32_t c = xkb_keysym_to_utf32(sym);
    // AZERTY keeps the digits on the shifted level.
    if (evdev >= KEY_1 && evdev <= KEY_0 && !(c >= '0' && c <= '9') &&
        xkb_keymap_key_get_syms_by_level(s.keymap, code, layout, 1, &syms) == 1) {
        uint32_t upper = xkb_keysym_to_utf32(syms[0]);
        if (upper >= '0' && upper <= '9') return upper;
    }
    // Shortcuts stay reachable on non-Latin layouts: the first Latin layout, else US.
    if (c > 127) {
        for (xkb_layout_index_t i = 0; i < xkb_keymap_num_layouts_for_key(s.keymap, code); i++)
            if (xkb_keymap_key_get_syms_by_level(s.keymap, code, i, 0, &syms) == 1 &&
                xkb_keysym_to_utf32(syms[0]) >= 'a' && xkb_keysym_to_utf32(syms[0]) <= 'z')
                return xkb_keysym_to_utf32(syms[0]);
        if (s.us && xkb_keymap_key_get_syms_by_level(s.us, code, 0, 0, &syms) == 1)
            return xkb_keysym_to_utf32(syms[0]);
    }
    return c;
}

static void leds(void) {
    enum libinput_led on = 0;
    if (xkb_state_led_name_is_active(s.state, XKB_LED_NAME_NUM) > 0) on |= LIBINPUT_LED_NUM_LOCK;
    if (xkb_state_led_name_is_active(s.state, XKB_LED_NAME_CAPS) > 0) on |= LIBINPUT_LED_CAPS_LOCK;
    if (xkb_state_led_name_is_active(s.state, XKB_LED_NAME_SCROLL) > 0) on |= LIBINPUT_LED_SCROLL_LOCK;
    for (int i = 0; i < KEYBOARDS; i++)
        if (s.keyboards[i]) libinput_device_led_update(s.keyboards[i], on);
}

static void switch_vt(unsigned vt) {
    sd_bus_error error = SD_BUS_ERROR_NULL;
    char path[128];
    snprintf(path, sizeof path, MANAGER_PATH "/seat/%s", s.seat);
    if (sd_bus_call_method(s.bus, LOGIND, path, SEAT, "SwitchTo", &error, NULL, "u", vt) < 0)
        fprintf(stderr, "Vampire: cannot switch VT: %s\n", error.message);
    sd_bus_error_free(&error);
}

static void key(uint32_t evdev, bool down) {
    xkb_keycode_t code = evdev + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(s.state, code);
    if (down && sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
        switch_vt(sym - XKB_KEY_XF86Switch_VT_1 + 1);
        return;
    }
    SDL_Keycode name = keycode(evdev);
    if (xkb_state_update_key(s.state, code, down ? XKB_KEY_DOWN : XKB_KEY_UP) & XKB_STATE_LEDS)
        leds();
    if (evdev == KEY_LEFTALT) s.left_alt = down;
    SDL_Keymod mod = 0;
    if (xkb_state_mod_name_is_active(s.state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0)
        mod |= SDL_KMOD_LSHIFT;
    if (s.left_alt) mod |= SDL_KMOD_LALT;
    if (xkb_state_mod_name_is_active(s.state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0)
        mod |= SDL_KMOD_LCTRL;
    if (xkb_state_mod_name_is_active(s.state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0)
        mod |= SDL_KMOD_LGUI;
    SDL_PushEvent(&(SDL_Event){.key = {.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP,
                                       .which = INPUT_ID, .key = name, .raw = evdev,
                                       .mod = mod, .down = down}});
}

static void moved(double x, double y) {
    int w = atomic_load(&s.width), h = atomic_load(&s.height);
    s.x = SDL_clamp(x, 0, SDL_max(w - 1, 0));
    s.y = SDL_clamp(y, 0, SDL_max(h - 1, 0));
    atomic_store(&s.cursor_x, (int)s.x);
    atomic_store(&s.cursor_y, (int)s.y);
    atomic_store(&s.pointer_seen, true);
    atomic_store(&s.cursor_dirty, true);
    SDL_PushEvent(&(SDL_Event){.motion = {.type = SDL_EVENT_MOUSE_MOTION, .which = INPUT_ID,
                                          .x = (float)s.x, .y = (float)s.y}});
}

static void button(uint32_t code, bool down) {
    Uint8 which = code == BTN_LEFT ? SDL_BUTTON_LEFT : code == BTN_RIGHT ? SDL_BUTTON_RIGHT
                  : code == BTN_MIDDLE ? SDL_BUTTON_MIDDLE : 0;
    if (!which) return;
    SDL_PushEvent(&(SDL_Event){.button = {
        .type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP,
        .which = INPUT_ID, .button = which, .down = down, .x = (float)s.x, .y = (float)s.y}});
}

// Positive is right and down, in notches. Fingers report distances; 15 units make a notch.
static void scroll(struct libinput_event_pointer *p, double unit, bool wheel) {
    double *sums[] = {&s.wheel_x, &s.wheel_y};
    enum libinput_pointer_axis axes[] = {LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL,
                                         LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL};
    int steps[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        if (!libinput_event_pointer_has_axis(p, axes[i])) continue;
        *sums[i] += (wheel ? libinput_event_pointer_get_scroll_value_v120(p, axes[i])
                           : libinput_event_pointer_get_scroll_value(p, axes[i])) / unit;
        steps[i] = (int)*sums[i];
        *sums[i] -= steps[i];
    }
    if (!steps[0] && !steps[1]) return;
    SDL_PushEvent(&(SDL_Event){.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .which = INPUT_ID,
                                         .integer_x = steps[0], .integer_y = -steps[1]}});
}

static void added(struct libinput_device *device) {
    if (libinput_device_config_tap_get_finger_count(device) > 0) {
        libinput_device_config_tap_set_enabled(device, LIBINPUT_CONFIG_TAP_ENABLED);
        if (libinput_device_config_scroll_has_natural_scroll(device))
            libinput_device_config_scroll_set_natural_scroll_enabled(device, 1);
    }
    if (libinput_device_has_capability(device, LIBINPUT_DEVICE_CAP_KEYBOARD))
        for (int i = 0; i < KEYBOARDS; i++)
            if (!s.keyboards[i]) {
                s.keyboards[i] = libinput_device_ref(device);
                leds();
                break;
            }
    if (libinput_device_has_capability(device, LIBINPUT_DEVICE_CAP_TOUCH))
        for (int i = 0; i < TOUCH_DEVICES; i++)
            if (!s.touch_devs[i]) {
                s.touch_devs[i] = libinput_device_ref(device);
                if (atomic_fetch_add(&s.touch_count, 1) == 0) push(EVENT_TOUCH_CHANGED);
                break;
            }
}

static void removed(struct libinput_device *device) {
    for (int i = 0; i < KEYBOARDS; i++)
        if (s.keyboards[i] == device) s.keyboards[i] = libinput_device_unref(device);
    for (int i = 0; i < TOUCH_DEVICES; i++)
        if (s.touch_devs[i] == device) {
            s.touch_devs[i] = libinput_device_unref(device);
            if (atomic_fetch_sub(&s.touch_count, 1) == 1) push(EVENT_TOUCH_CHANGED);
        }
}

static void touch_event(struct libinput_event *e, enum libinput_event_type type) {
    struct libinput_event_touch *t = libinput_event_get_touch_event(e);
    if (type == LIBINPUT_EVENT_TOUCH_CANCEL) {
        SDL_PushEvent(&(SDL_Event){.tfinger = {.type = SDL_EVENT_FINGER_CANCELED, .touchID = INPUT_ID}});
        return;
    }
    int32_t slot = libinput_event_touch_get_seat_slot(t);
    if (slot < 0) return;
    SDL_EventType sdl = type == LIBINPUT_EVENT_TOUCH_DOWN ? SDL_EVENT_FINGER_DOWN
                      : type == LIBINPUT_EVENT_TOUCH_UP ? SDL_EVENT_FINGER_UP
                      : SDL_EVENT_FINGER_MOTION;
    float x = type == LIBINPUT_EVENT_TOUCH_UP ? 0.f : (float)libinput_event_touch_get_x_transformed(t, 1);
    float y = type == LIBINPUT_EVENT_TOUCH_UP ? 0.f : (float)libinput_event_touch_get_y_transformed(t, 1);
    SDL_PushEvent(&(SDL_Event){.tfinger = {.type = sdl, .touchID = INPUT_ID,
                                           .fingerID = (SDL_FingerID)(slot + 1), .x = x, .y = y}});
}

static void read_input(void) {
    libinput_dispatch(s.input);
    struct libinput_event *e;
    while ((e = libinput_get_event(s.input))) {
        enum libinput_event_type type = libinput_event_get_type(e);
        struct libinput_event_pointer *p = NULL;
        if (type >= LIBINPUT_EVENT_POINTER_MOTION && type < LIBINPUT_EVENT_TOUCH_DOWN)
            p = libinput_event_get_pointer_event(e);
        switch (type) {
        case LIBINPUT_EVENT_DEVICE_ADDED: added(libinput_event_get_device(e)); break;
        case LIBINPUT_EVENT_DEVICE_REMOVED: removed(libinput_event_get_device(e)); break;
        case LIBINPUT_EVENT_KEYBOARD_KEY: {
            struct libinput_event_keyboard *k = libinput_event_get_keyboard_event(e);
            bool down = libinput_event_keyboard_get_key_state(k) == LIBINPUT_KEY_STATE_PRESSED;
            // The same key held on two keyboards is one key.
            if (libinput_event_keyboard_get_seat_key_count(k) == (down ? 1u : 0u))
                key(libinput_event_keyboard_get_key(k), down);
            break;
        }
        case LIBINPUT_EVENT_POINTER_MOTION:
            moved(s.x + libinput_event_pointer_get_dx(p), s.y + libinput_event_pointer_get_dy(p));
            break;
        case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE:
            moved(libinput_event_pointer_get_absolute_x_transformed(p, atomic_load(&s.width)),
                  libinput_event_pointer_get_absolute_y_transformed(p, atomic_load(&s.height)));
            break;
        case LIBINPUT_EVENT_POINTER_BUTTON: {
            bool down = libinput_event_pointer_get_button_state(p) == LIBINPUT_BUTTON_STATE_PRESSED;
            if (libinput_event_pointer_get_seat_button_count(p) == (down ? 1u : 0u))
                button(libinput_event_pointer_get_button(p), down);
            break;
        }
        case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL: scroll(p, 120, true); break;
        case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
        case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS: scroll(p, 15, false); break;
        case LIBINPUT_EVENT_TOUCH_DOWN:
        case LIBINPUT_EVENT_TOUCH_UP:
        case LIBINPUT_EVENT_TOUCH_MOTION:
        case LIBINPUT_EVENT_TOUCH_CANCEL: touch_event(e, type); break;
        default: break;
        }
        libinput_event_destroy(e);
        libinput_dispatch(s.input);
    }
}

// logind

static int property_bool(const char *name, bool *out) {
    int value = 0;
    int r = sd_bus_get_property_trivial(s.bus, LOGIND, s.path, SESSION, name, NULL, 'b', &value);
    if (r >= 0) *out = value;
    return r;
}

static char *session_at(const char *method, const char *signature, ...) {
    sd_bus_message *reply = NULL;
    const char *path = NULL;
    char *copy = NULL;
    va_list args;
    va_start(args, signature);
    if (sd_bus_call_methodv(s.bus, LOGIND, MANAGER_PATH, MANAGER, method, NULL, &reply,
                            signature, args) >= 0 &&
        sd_bus_message_read(reply, "o", &path) >= 0)
        copy = strdup(path);
    va_end(args);
    sd_bus_message_unref(reply);
    return copy;
}

// The session this process is in, else the one named by the environment, else the
// user's graphical session (a compositor started from a systemd user unit).
static char *find_session(void) {
    char *path = session_at("GetSessionByPID", "u", 0u);
    const char *id = getenv("XDG_SESSION_ID");
    if (!path && id) path = session_at("GetSession", "s", id);
    if (path) return path;
    sd_bus_message *reply = NULL;
    const char *name, *object;
    if (sd_bus_get_property(s.bus, LOGIND, MANAGER_PATH "/user/self", LOGIND ".User", "Display",
                            NULL, &reply, "(so)") >= 0 &&
        sd_bus_message_read(reply, "(so)", &name, &object) >= 0 && *name)
        path = strdup(object);
    sd_bus_message_unref(reply);
    return path;
}

static void inhibit(void) {
    if (s.inhibitor >= 0) return;
    sd_bus_message *reply = NULL;
    int fd;
    if (sd_bus_call_method(s.bus, LOGIND, MANAGER_PATH, MANAGER, "Inhibit", NULL, &reply, "ssss",
                           "sleep", "Vampire", "Lock the screen before sleep", "delay") >= 0 &&
        sd_bus_message_read(reply, "h", &fd) >= 0)
        s.inhibitor = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    sd_bus_message_unref(reply);
}

static void uninhibit(void) {
    if (s.inhibitor >= 0) close(s.inhibitor);
    s.inhibitor = -1;
    s.release_at = 0;
}

// Handled as it arrives, so a sleep and a wake read together are both delivered.
static int on_sleep(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)data, (void)error;
    int going;
    if (sd_bus_message_read(m, "b", &going) < 0) return 0;
    atomic_store(&s.release, false);
    // systemd freezes user sessions to sleep, and some drivers make the kernel switch
    // VTs on the way down. It must not wait for a frozen process to agree.
    vt_ask_us(!going);
    if (going) {
        atomic_store(&s.stale, true);
        s.release_at = now_ms() + SLEEP_GRACE_MS;
        push(EVENT_SLEEPING);
    } else {
        uninhibit();
        inhibit();
        atomic_store(&s.stale, true);
        atomic_store(&s.remodeset, true);
        push(EVENT_WOKE);
        push(EVENT_REDRAW);
    }
    return 0;
}

static int on_lock(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)m, (void)data, (void)error;
    atomic_store(&s.stale, true);
    push(EVENT_LOCK);
    return 0;
}

static int on_properties(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)m, (void)data, (void)error;
    s.active_changed = true;
    return 0;
}

static int on_pause(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)data, (void)error;
    uint32_t maj, min;
    const char *type;
    if (sd_bus_message_read(m, "uus", &maj, &min, &type) >= 0 && !strcmp(type, "pause"))
        sd_bus_call_method_async(s.bus, NULL, LOGIND, s.path, SESSION, "PauseDeviceComplete",
                                 NULL, NULL, "uu", maj, min);
    return 0;
}

static int keyboards(void) {
    int n = 0;
    for (int i = 0; i < KEYBOARDS; i++) n += s.keyboards[i] != NULL;
    return n;
}

// Without input Vampire cannot switch VTs, so hand the keyboard back to the kernel:
// Ctrl+Alt+F1..F12 then work, and the session and its programs stay alive.
static void deafen(bool deaf) {
    if (s.deaf == deaf) return;
    s.deaf = deaf;
    if (s.tty < 0) {
        if (deaf) SDL_PushEvent(&(SDL_Event){.type = SDL_EVENT_QUIT});
        return;
    }
    if (!deaf) tcflush(s.tty, TCIFLUSH); // nothing typed meanwhile may reach the shell
    ioctl(s.tty, KDSKBMODE, deaf ? K_UNICODE : K_OFF);
    if (deaf) fputs("Vampire: input devices will not reopen. Ctrl+Alt+F2 reaches a console.\n", stderr);
}

// Reopens the devices after a switch away. False if they did not come back.
static bool resume_input(void) {
    static int before;
    if (!s.failures) before = keyboards();
    // Modifiers released while away were never seen.
    xkb_state_unref(s.state);
    s.state = xkb_state_new(s.keymap);
    s.left_alt = false;
    if (libinput_resume(s.input)) return false;
    read_input();
    // libinput reports success even when no device could be opened.
    if (before && !keyboards()) {
        libinput_suspend(s.input);
        read_input();
        return false;
    }
    return true;
}

static void apply_active(void) {
    bool active = true;
    if (property_bool("Active", &active) < 0) return;
    if (!active) {
        atomic_store(&s.active, false);
        drm_master(false);
        s.retry_at = 0;
        if (!s.suspended) {
            libinput_suspend(s.input);
            s.suspended = true;
            read_input(); // releases for keys held during the switch
        }
        return;
    }
    if (s.suspended) {
        if (resume_input()) {
            s.suspended = false;
            s.failures = 0;
            deafen(false);
        } else {
            // Quickly at first, then slowly for as long as it takes.
            if (++s.failures == INPUT_TRIES) deafen(true);
            s.retry_at = now_ms() + (s.failures < INPUT_TRIES ? 200 : 5000);
        }
    }
    if (!atomic_exchange(&s.active, true)) {
        find_cards();
        drm_master(true);
        atomic_store(&s.stale, true);
        atomic_store(&s.remodeset, true);
        push(EVENT_REDRAW);
    }
}

static bool take_control(void) {
    sd_bus_error error = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(s.bus, LOGIND, s.path, SESSION, "TakeControl", &error, NULL, "b", 0);
    if (r < 0) fprintf(stderr, "Vampire: cannot take control of the session: %s\n", error.message);
    sd_bus_error_free(&error);
    if (r < 0) return false;
    // Tells logind and its clients what this session is.
    sd_bus_call_method(s.bus, LOGIND, s.path, SESSION, "SetType", NULL, NULL, "s", "wayland");
    sd_bus_message *reply = NULL;
    const char *seat = NULL, *object;
    if (sd_bus_get_property(s.bus, LOGIND, s.path, SESSION, "Seat", NULL, &reply, "(so)") >= 0 &&
        sd_bus_message_read(reply, "(so)", &seat, &object) >= 0 && *seat)
        s.seat = strdup(seat);
    sd_bus_message_unref(reply);
    if (!s.seat) {
        fputs("Vampire: this session has no seat. Start it from a local login.\n", stderr);
        return false;
    }
    s.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (s.xkb) s.keymap = xkb_keymap_new_from_names(s.xkb, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (s.xkb) s.us = xkb_keymap_new_from_names(s.xkb, &(struct xkb_rule_names){.layout = "us"}, 0);
    // A bad XKB_DEFAULT_* must not cost the keyboard.
    if (!s.keymap && s.us) s.keymap = xkb_keymap_ref(s.us);
    if (s.keymap) s.state = xkb_state_new(s.keymap);
    s.udev = udev_new();
    if (s.udev) s.input = libinput_udev_create_context(&input_interface, NULL, s.udev);
    if (!s.state || !s.input || libinput_udev_assign_seat(s.input, s.seat)) {
        fputs("Vampire: cannot set up input devices.\n", stderr);
        return false;
    }
    moved(atomic_load(&s.width) / 2, atomic_load(&s.height) / 2);
    atomic_store(&s.pointer_seen, false);
    read_input();
    return true;
}

static bool setup(void) {
    int r = sd_bus_open_system(&s.bus);
    if (r >= 0) sd_bus_set_method_call_timeout(s.bus, 5 * 1000 * 1000);
    if (r >= 0) s.path = find_session();
    if (!s.path) {
        // Nested previews work without logind.
        if (s.direct) fputs("Vampire: no logind session.\n", stderr);
        return false;
    }
    sd_bus_match_signal(s.bus, NULL, LOGIND, MANAGER_PATH, MANAGER, "PrepareForSleep", on_sleep, NULL);
    sd_bus_match_signal(s.bus, NULL, LOGIND, s.path, SESSION, "Lock", on_lock, NULL);
    inhibit();
    if (!s.direct) return true;
    sd_bus_match_signal(s.bus, NULL, LOGIND, s.path, "org.freedesktop.DBus.Properties",
                        "PropertiesChanged", on_properties, NULL);
    sd_bus_match_signal(s.bus, NULL, LOGIND, s.path, SESSION, "PauseDevice", on_pause, NULL);
    if (!take_control()) return false;
    own_vt_switching();
    s.active_changed = true;
    return true;
}

static void teardown(void) {
    uninhibit();
    for (int i = 0; i < KEYBOARDS; i++)
        if (s.keyboards[i]) s.keyboards[i] = libinput_device_unref(s.keyboards[i]);
    for (int i = 0; i < TOUCH_DEVICES; i++)
        if (s.touch_devs[i]) s.touch_devs[i] = libinput_device_unref(s.touch_devs[i]);
    atomic_store(&s.touch_count, 0);
    if (s.input) s.input = libinput_unref(s.input);
    if (atomic_load(&s.controlled))
        sd_bus_call_method(s.bus, LOGIND, s.path, SESSION, "ReleaseControl", NULL, NULL, "");
    s.bus = sd_bus_flush_close_unref(s.bus);
}

static int run(void *data) {
    (void)data;
    bool ok = setup();
    atomic_store(&s.controlled, ok && s.direct);
    SDL_SignalSemaphore(s.ready);
    if (!ok) {
        teardown();
        return 0;
    }
    while (!atomic_load(&s.stop)) {
        int r;
        while ((r = sd_bus_process(s.bus, NULL)) > 0) {}
        if (r < 0) {
            complain("lost the system bus", r);
            if (s.direct) SDL_PushEvent(&(SDL_Event){.type = SDL_EVENT_QUIT});
            break;
        }
        if (s.retry_at && now_ms() >= s.retry_at) {
            s.retry_at = 0;
            apply_active();
            continue;
        }
        if (s.active_changed && s.input) {
            s.active_changed = false;
            apply_active();
            continue;
        }
        if (s.release_at && (atomic_load(&s.release) || now_ms() >= s.release_at)) uninhibit();
        struct pollfd fds[] = {
            {sd_bus_get_fd(s.bus), (short)sd_bus_get_events(s.bus), 0},
            {s.wake, POLLIN, 0},
            {s.input ? libinput_get_fd(s.input) : -1, POLLIN, 0},
        };
        uint64_t until = UINT64_MAX, now = now_ms();
        int wait = -1;
        if (sd_bus_get_timeout(s.bus, &until) >= 0 && until != UINT64_MAX)
            wait = until / 1000 > now ? (int)(until / 1000 - now) : 0;
        uint64_t deadlines[] = {s.release_at, s.retry_at};
        for (int i = 0; i < 2; i++) {
            if (!deadlines[i]) continue;
            int left = deadlines[i] > now ? (int)(deadlines[i] - now) : 0;
            if (wait < 0 || left < wait) wait = left;
        }
        if (poll(fds, 3, wait) < 0 && errno != EINTR) break;
        uint64_t count;
        if (fds[1].revents && read(s.wake, &count, sizeof count) < 0) {}
        if (fds[2].revents) read_input();
    }
    teardown();
    return 0;
}

// Main thread

static void poke(void) {
    uint64_t one = 1;
    if (s.wake >= 0 && write(s.wake, &one, sizeof one) < 0) {}
}

static void finish(void) {
    if (!s.thread) return;
    atomic_store(&s.stop, true);
    poke();
    SDL_WaitThread(s.thread, NULL);
    s.thread = NULL;
}

static bool only_ours(void *data, SDL_Event *e) {
    (void)data;
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return e->key.which == INPUT_ID;
    case SDL_EVENT_MOUSE_MOTION: return e->motion.which == INPUT_ID;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: return e->button.which == INPUT_ID;
    case SDL_EVENT_MOUSE_WHEEL: return e->wheel.which == INPUT_ID;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_CANCELED: return e->tfinger.touchID == INPUT_ID;
    default: return true;
    }
}

void vp_session_start(void) {
    if (s.started) return;
    const char *driver = SDL_GetCurrentVideoDriver();
    if (!driver) return;
    s.started = true;
    s.direct = !strcmp(driver, "kmsdrm");
    atomic_store(&s.active, true);
    if (s.direct) {
        int count = 0, w = 0, h = 0;
        SDL_Window **windows = SDL_GetWindows(&count);
        s.window = count ? windows[0] : NULL;
        SDL_free(windows);
        SDL_SetEventFilter(only_ours, NULL);
        // A flip then returns only once the frame is on screen, which vp_shown relies on.
        SDL_SetHint(SDL_HINT_VIDEO_DOUBLE_BUFFER, "1");
        SDL_HideCursor(); // many drivers have no cursor plane, so Vampire draws its own
        if (s.window) {
            SDL_SetWindowFullscreen(s.window, true);
            SDL_SyncWindow(s.window);
            SDL_GetWindowSizeInPixels(s.window, &w, &h);
        }
        atomic_store(&s.width, w);
        atomic_store(&s.height, h);
        find_cards();
    }
    s.wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    s.ready = SDL_CreateSemaphore(0);
    if (s.ready) s.thread = SDL_CreateThread(run, "session", NULL);
    if (s.thread) {
        SDL_WaitSemaphore(s.ready);
        atexit(finish);
    }
    // Covering the VT without input would strand the user.
    if (s.direct && !atomic_load(&s.controlled))
        SDL_PushEvent(&(SDL_Event){.type = SDL_EVENT_QUIT});
}

bool vp_standalone(void) {
    vp_session_start();
    return s.direct && atomic_load(&s.controlled);
}

void vp_sleep_ready(void) {
    atomic_store(&s.release, true);
    poke();
}

bool vp_session_has_touch(void) {
    return atomic_load(&s.touch_count) > 0;
}

static void draw_cursor(SDL_Renderer *r, int height) {
    static const SDL_FPoint shape[] = {{0, 0}, {0, 17}, {4, 13}, {7, 20}, {10, 19}, {7, 12}, {12, 12}};
    static const int fill[] = {0, 1, 2, 0, 2, 5, 0, 5, 6, 2, 3, 4, 2, 4, 5};
    float scale = height > 1200 ? height / 1080.f : 1.f;
    float x = atomic_load(&s.cursor_x), y = atomic_load(&s.cursor_y);
    SDL_Vertex vertices[SDL_arraysize(shape)];
    SDL_FPoint outline[SDL_arraysize(shape) + 1];
    for (size_t i = 0; i < SDL_arraysize(shape); i++) {
        outline[i] = (SDL_FPoint){x + shape[i].x * scale, y + shape[i].y * scale};
        vertices[i] = (SDL_Vertex){outline[i], {1, 1, 1, 1}, {0, 0}};
    }
    outline[SDL_arraysize(shape)] = outline[0];
    SDL_RenderGeometry(r, NULL, vertices, SDL_arraysize(vertices), fill, SDL_arraysize(fill));
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderLines(r, outline, SDL_arraysize(outline));
}

// The host draws into s.frame, so the pointer can move without the host repainting.
static void compose(void) {
    atomic_store(&s.cursor_dirty, false);
    SDL_Renderer *r = s.renderer;
    SDL_SetRenderTarget(r, NULL);
    // SDL sets the mode with the first buffer before the GPU has finished it, which
    // some drivers show as black until the next flip. So follow a mode set with one.
    for (int left = s.fresh ? 2 : 1; left > 0; left--) {
        SDL_RenderTexture(r, s.frame, NULL, NULL);
        if (atomic_load(&s.pointer_seen)) draw_cursor(r, atomic_load(&s.height));
        s.shown = SDL_RenderPresent(r);
        if (!s.shown) atomic_store(&s.remodeset, true);
    }
    s.fresh = false;
    SDL_SetRenderTarget(r, s.frame);
}

bool vp_shown(void) {
    return s.shown;
}

bool vp_present(SDL_Renderer *r) {
    if (!s.direct) return s.shown = SDL_RenderPresent(r);
    s.shown = false;
    atomic_store(&s.stale, false);
    int w = 0, h = 0;
    float fw = 0, fh = 0;
    SDL_GetWindowSizeInPixels(s.window, &w, &h);
    if (s.frame) SDL_GetTextureSize(s.frame, &fw, &fh);
    if (!s.frame || (int)fw != w || (int)fh != h) {
        // What was drawn so far is not in the texture yet, so ask for another paint.
        SDL_SetRenderTarget(r, NULL);
        SDL_DestroyTexture(s.frame);
        s.renderer = r;
        s.frame = SDL_CreateTexture(r, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_TARGET, w, h);
        atomic_store(&s.width, w);
        atomic_store(&s.height, h);
        if (!s.frame) return s.shown = SDL_RenderPresent(r);
        SDL_SetRenderTarget(r, s.frame);
        s.fresh = true;
        push(EVENT_REDRAW);
        return true;
    }
    // Switched away, the frame is still kept current so nothing stale shows on return.
    if (atomic_load(&s.active)) compose();
    else s.shown = true;
    return true; // a failed flip must not end the session
}

void vp_session_tick(void) {
    if (!s.direct || !s.window || !atomic_load(&s.active)) return;
    if (atomic_exchange(&s.remodeset, false)) {
        // A round trip through windowed makes SDL set the mode again on the next flip.
        SDL_SetWindowFullscreen(s.window, false);
        SDL_SyncWindow(s.window);
        SDL_SetWindowFullscreen(s.window, true);
        SDL_SyncWindow(s.window);
        s.fresh = true;
        push(EVENT_REDRAW);
    } else if (s.frame && !atomic_load(&s.stale) && atomic_load(&s.cursor_dirty) && !SDL_HasEvent(SDL_EVENT_MOUSE_MOTION)) {
        compose();
    }
}

// Clients and Vampire read the keyboard layout from XKB_DEFAULT_*. Without a display
// server nothing has set it, so take the system's from localed before main runs.
__attribute__((constructor)) static void system_keymap(void) {
    static const char *names[][2] = {
        {"X11Layout", "XKB_DEFAULT_LAYOUT"}, {"X11Model", "XKB_DEFAULT_MODEL"},
        {"X11Variant", "XKB_DEFAULT_VARIANT"}, {"X11Options", "XKB_DEFAULT_OPTIONS"},
    };
    if (getenv("WAYLAND_DISPLAY") || getenv("DISPLAY") || getenv("XKB_DEFAULT_LAYOUT")) return;
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0) return;
    sd_bus_set_method_call_timeout(bus, 2 * 1000 * 1000);
    for (size_t i = 0; i < SDL_arraysize(names); i++) {
        char *value = NULL;
        if (sd_bus_get_property_string(bus, "org.freedesktop.locale1", "/org/freedesktop/locale1",
                                       "org.freedesktop.locale1", names[i][0], NULL, &value) >= 0 &&
            *value)
            setenv(names[i][1], value, 0);
        free(value);
    }
    sd_bus_flush_close_unref(bus);
}
