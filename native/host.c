#include <SDL3/SDL.h>
#include <linux/input-event-codes.h>
#include <time.h>
#include <unistd.h>
#include <spawn.h>
#include <poll.h>
#include <sys/wait.h>
#include "dnd.h"
#include "events.h"
#include "output.h"
#include "scene.h"
#include "seat.h"
#include "session.h"
#include "xwayland.h"
extern char **environ;

// SDL cannot wait on a foreign fd, so a thread turns readiness into an SDL event.
// It then parks until the host has dispatched the socket and is about to sleep again.
static SDL_Semaphore *parked;
static bool woken;

static bool repeats;
void vp_repeats(bool on) { repeats = on; }

static char text_buf[4096];
const char *vp_text(void) { return text_buf; }

void vp_text_input(SDL_Window *win, bool on, int x, int y, int w, int h, int cursor) {
    if (!win) return;
    if (on) {
        // Ours are pixels, SDL's are units of the window.
        float unit = SDL_GetWindowPixelDensity(win);
        if (unit <= 0) unit = 1;
        SDL_SetTextInputArea(win, &(SDL_Rect){x / unit, y / unit, w / unit, h / unit}, cursor / unit);
        if (!SDL_TextInputActive(win)) SDL_StartTextInput(win);
    } else if (SDL_TextInputActive(win)) {
        SDL_StopTextInput(win);
    }
}

// title and value end in NUL.
SDL_Window *vp_app_window(const char *title, size_t len, int w, int h) {
    return len && !title[len - 1] ? SDL_CreateWindow(title, w, h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY) : NULL;
}

bool vp_hint(const char *name, const char *value, size_t len) {
    return len && !value[len - 1] && SDL_SetHint(name, value);
}

// Media keys by their hardware code: neither SDL nor every layout names them all.
// SDL has no key for the last three, so they keep their XKB keysym. config.blood agrees.
static SDL_Keycode media_key(uint32_t code, SDL_Keycode key) {
    switch (code) {
    case KEY_MUTE: return SDLK_MUTE;
    case KEY_VOLUMEUP: return SDLK_VOLUMEUP;
    case KEY_VOLUMEDOWN: return SDLK_VOLUMEDOWN;
    case KEY_PLAYPAUSE: return SDLK_MEDIA_PLAY_PAUSE;
    case KEY_NEXTSONG: return SDLK_MEDIA_NEXT_TRACK;
    case KEY_PREVIOUSSONG: return SDLK_MEDIA_PREVIOUS_TRACK;
    case KEY_SYSRQ: return SDLK_PRINTSCREEN;
    case KEY_MICMUTE: return 0x1008FFB2;
    case KEY_BRIGHTNESSUP: return 0x1008FF02;
    case KEY_BRIGHTNESSDOWN: return 0x1008FF03;
    default: return key;
    }
}

static int watch(void *fd) {
    struct pollfd p = {(int)(intptr_t)fd, POLLIN, 0};
    for (;;) {
        if (poll(&p, 1, -1) <= 0) continue;
        SDL_PushEvent(&(SDL_Event){.type = SDL_EVENT_USER});
        SDL_WaitSemaphore(parked);
    }
}

// The thread lives as long as the process.
bool vp_watch(int fd) {
    parked = SDL_CreateSemaphore(0);
    SDL_Thread *thread = parked ? SDL_CreateThread(watch, "wayland", (void *)(intptr_t)fd) : NULL;
    if (thread) SDL_DetachThread(thread);
    return thread;
}

// KMSDRM's SDL wait polls every millisecond. Our input comes from the session
// thread, so on KMS we can sleep until a producer pushes an event.
static bool wake_host(void *data, SDL_Event *event) {
    if (event->type != SDL_EVENT_POLL_SENTINEL) SDL_SignalSemaphore(data);
    return true;
}

static bool wait_event(SDL_Event *event, int timeout) {
    static SDL_Semaphore *ready;
    static bool started;
    if (!started) {
        started = true;
        if (!SDL_strcmp(SDL_GetCurrentVideoDriver(), "kmsdrm")) {
            ready = SDL_CreateSemaphore(0);
            if (ready && !SDL_AddEventWatch(wake_host, ready)) {
                SDL_DestroySemaphore(ready);
                ready = NULL;
            }
        }
    }
    if (!ready) return SDL_WaitEventTimeout(event, timeout);

    SDL_PumpEvents();
    if (SDL_PeepEvents(event, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) > 0) {
        SDL_TryWaitSemaphore(ready);
        return true;
    }
    if (!SDL_WaitSemaphoreTimeout(ready, timeout)) return false;
    // Watches run just before the event is queued. If it takes longer, the next call finds it.
    return SDL_WaitEventTimeout(event, 1);
}

// Bounded table mapping SDL (touchID, fingerID) pairs to small Wayland touch ids.
#define TOUCH_LIMIT 16
static struct { bool active; SDL_TouchID tid; SDL_FingerID fid; } touch_slots[TOUCH_LIMIT];

static int touch_find(SDL_TouchID tid, SDL_FingerID fid) {
    for (int i = 0; i < TOUCH_LIMIT; i++)
        if (touch_slots[i].active && touch_slots[i].tid == tid && touch_slots[i].fid == fid) return i;
    return -1;
}

static int touch_claim(SDL_TouchID tid, SDL_FingerID fid) {
    if (touch_find(tid, fid) >= 0) return -1;
    for (int i = 0; i < TOUCH_LIMIT; i++) {
        if (touch_slots[i].active) continue;
        touch_slots[i].active = true;
        touch_slots[i].tid = tid;
        touch_slots[i].fid = fid;
        return i;
    }
    return -1;
}

bool vp_has_touch(void) {
    if (vp_standalone()) return vp_session_has_touch();
    int n = 0;
    SDL_TouchID *ids = SDL_GetTouchDevices(&n);
    bool found = false;
    for (int i = 0; i < n; i++)
        if (SDL_GetTouchDeviceType(ids[i]) == SDL_TOUCH_DEVICE_DIRECT) { found = true; break; }
    SDL_free(ids);
    return found;
}

// SDL exposes evdev codes on Wayland and XKB codes on X11.
void job_take(void *data);
void shot_take(void *data);
// mods: 1 shift, 2 ctrl, 4 left alt, 8 super. on says what x and y of the pointer are:
// a place on the display in that slot, a place among all displays (-1) or a movement (-2).
// A finger's are millionths of the display's size; on is -2 for a touchscreen that names no display.
// ms: when a button moved, which can be a while ago if the window was busy.
typedef struct { int key, code, x, y, mods, on; Uint32 ms; } Event;
#define INPUT_ID 0x76616d70u // session.c's events

static int on(Uint32 which, SDL_WindowID window) {
    if (which != INPUT_ID) return out_window_slot(window);
    return window ? -1 : -2;
}
int vp_wait(int timeout, Event *out) {
    SDL_Event e;
    out_tick();
    if (woken) {
        woken = false;
        SDL_SignalSemaphore(parked);
    }
    bool any = wait_event(&e, timeout);
    seat_clock(any ? e.common.timestamp : SDL_GetTicksNS());
    out_tick(); // before anything is done about what came
    if (!any) return 0;
    static bool dense;
    // High-density SDL windows receive logical positions but draw in renderer pixels.
    if (dense && (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                  e.type == SDL_EVENT_MOUSE_BUTTON_UP)) {
        SDL_Window *window = SDL_GetWindowFromEvent(&e);
        if (window) SDL_ConvertEventToRenderCoordinates(SDL_GetRenderer(window), &e);
    }
    switch (e.type) {
    case SDL_EVENT_USER:
        switch (e.user.code) {
        case EVENT_NONE: woken = true; return 0;
        case EVENT_REPLY: return 0;
        case EVENT_FLIP: return 0; // its display can take the next frame
        case EVENT_JOB_DONE: job_take(e.user.data1); break;
        case EVENT_SHOT_SAVED: shot_take(e.user.data1); break;
        case EVENT_EXPOSED: scene_forget(-1); break;
        }
        return e.user.code;
    case SDL_EVENT_DROP_BEGIN:
    case SDL_EVENT_DROP_POSITION:
    case SDL_EVENT_DROP_FILE:
    case SDL_EVENT_DROP_COMPLETE:
        drag_sdl(&e);
        return 0;
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED: return EVENT_QUIT;
    case SDL_EVENT_WINDOW_EXPOSED:
        scene_forget(-1);
        return EVENT_EXPOSED;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
        SDL_Window *window = SDL_GetWindowFromEvent(&e);
        bool was = dense;
        dense = window && SDL_GetWindowPixelDensity(window) != 1.f;
        return was || dense ? EVENT_DISPLAYS : 0;
    }
    case SDL_EVENT_WINDOW_RESIZED: return EVENT_DISPLAYS; // a window is a display, so its mode changed
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (e.key.repeat && !repeats) return 0;
        out->key = e.key.key;
        out->code = e.key.raw;
        if (!SDL_strcmp(SDL_GetCurrentVideoDriver(), "x11")) out->code -= 8;
        out->key = media_key(out->code, out->key);
        out->mods = (e.key.mod & SDL_KMOD_SHIFT ? 1 : 0) | (e.key.mod & SDL_KMOD_CTRL ? 2 : 0) |
            (e.key.mod & SDL_KMOD_LALT ? 4 : 0) |
                    (e.key.mod & SDL_KMOD_GUI ? 8 : 0);
        // When SDL text input is active, SDL queues TEXT_INPUT right after KEY_DOWN for typed text.
        SDL_Event next;
        out->on = e.key.down && SDL_PeepEvents(&next, 1, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) > 0 &&
                  next.type == SDL_EVENT_TEXT_INPUT;
        return e.key.down ? EVENT_KEY_DOWN : EVENT_KEY_UP;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        switch (e.button.button) {
        case SDL_BUTTON_LEFT: out->code = BTN_LEFT; break;
        case SDL_BUTTON_RIGHT: out->code = BTN_RIGHT; break;
        case SDL_BUTTON_MIDDLE: out->code = BTN_MIDDLE; break;
        default: return 0;
        }
        out->ms = (Uint32)SDL_NS_TO_MS(e.button.timestamp);
        out->x = (int)e.button.x;
        out->y = (int)e.button.y;
        out->on = on(e.button.which, e.button.windowID);
        return e.button.down ? EVENT_BUTTON_DOWN : EVENT_BUTTON_UP;
    case SDL_EVENT_MOUSE_MOTION:
        out->x = (int)e.motion.x;
        out->y = (int)e.motion.y;
        out->on = on(e.motion.which, e.motion.windowID);
        return EVENT_MOTION;
    case SDL_EVENT_MOUSE_WHEEL:
        out->x = e.wheel.integer_x;
        out->y = -e.wheel.integer_y;
        return EVENT_WHEEL;
    case SDL_EVENT_WINDOW_FOCUS_LOST: return SDL_GetKeyboardFocus() ? 0 : EVENT_BLURRED;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: return EVENT_FOCUSED;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE: return SDL_GetMouseFocus() ? 0 : EVENT_LEFT;
    case SDL_EVENT_FINGER_DOWN: {
        int slot = touch_claim(e.tfinger.touchID, e.tfinger.fingerID);
        if (slot < 0) return 0;
        out->code = slot;
        out->on = on(e.tfinger.touchID == INPUT_ID ? INPUT_ID : 0, e.tfinger.windowID);
        out->x = (int)SDL_lroundf(SDL_clamp(e.tfinger.x, 0.f, 1.f) * 1000000.f);
        out->y = (int)SDL_lroundf(SDL_clamp(e.tfinger.y, 0.f, 1.f) * 1000000.f);
        return EVENT_TOUCH_DOWN;
    }
    case SDL_EVENT_FINGER_UP: {
        int slot = touch_find(e.tfinger.touchID, e.tfinger.fingerID);
        if (slot < 0) return 0;
        touch_slots[slot].active = false;
        out->code = slot;
        out->on = on(e.tfinger.touchID == INPUT_ID ? INPUT_ID : 0, e.tfinger.windowID);
        out->x = (int)SDL_lroundf(SDL_clamp(e.tfinger.x, 0.f, 1.f) * 1000000.f);
        out->y = (int)SDL_lroundf(SDL_clamp(e.tfinger.y, 0.f, 1.f) * 1000000.f);
        return EVENT_TOUCH_UP;
    }
    case SDL_EVENT_FINGER_MOTION: {
        int slot = touch_find(e.tfinger.touchID, e.tfinger.fingerID);
        if (slot < 0) return 0;
        out->code = slot;
        out->on = on(e.tfinger.touchID == INPUT_ID ? INPUT_ID : 0, e.tfinger.windowID);
        out->x = (int)SDL_lroundf(SDL_clamp(e.tfinger.x, 0.f, 1.f) * 1000000.f);
        out->y = (int)SDL_lroundf(SDL_clamp(e.tfinger.y, 0.f, 1.f) * 1000000.f);
        return EVENT_TOUCH_MOTION;
    }
    case SDL_EVENT_FINGER_CANCELED:
        for (int i = 0; i < TOUCH_LIMIT; i++) touch_slots[i].active = false;
        out->code = -1;
        return EVENT_TOUCH_CANCEL;
    case SDL_EVENT_TEXT_INPUT:
        SDL_strlcpy(text_buf, e.text.text ? e.text.text : "", sizeof text_buf);
        return EVENT_TEXT_INPUT;
    case SDL_EVENT_TEXT_EDITING:
        SDL_strlcpy(text_buf, e.edit.text ? e.edit.text : "", sizeof text_buf);
        out->x = e.edit.start;
        out->y = e.edit.length;
        return EVENT_TEXT_EDIT;
    default: return 0;
    }
}

int vp_minutes(void) {
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    return tm.tm_hour * 60 + tm.tm_min;
}

// Jobs reap their own helpers, so apps are waited for one by one.
#define APP_LIMIT 512
static pid_t apps[APP_LIMIT];
static int app_count;

bool vp_dmabuf(void);

// Leave SDL on the host display. Only launched apps see the nested display.
bool vp_launch(const char *cmd, size_t len) {
    (void)len; // the command line is complete and NUL terminated
    char nested[64] = "", assignment[64], script[8192];
    SDL_snprintf(assignment, sizeof assignment, "WAYLAND_DISPLAY=vampire-%ld", (long)getpid());
    // Without linux-dmabuf clients can only hand over shared memory, so steer toolkits there.
    const char *software = vp_dmabuf() ? "" : "export QT_QUICK_BACKEND=software GSK_RENDERER=cairo LIBGL_ALWAYS_SOFTWARE=1; ";
    if (x_display()) SDL_snprintf(nested, sizeof nested, "export DISPLAY=%s; ", x_display());
    if (SDL_snprintf(script, sizeof script, "%s%sexec %s", nested, software, cmd) >= (int)sizeof script) return false;
    char *argv[] = {"env", "-u", "DISPLAY", "-u", "WAYLAND_SOCKET", "-u", "SDL_VIDEODRIVER", assignment,
        "XDG_SESSION_TYPE=wayland", "QT_QPA_PLATFORM=wayland;xcb", "GDK_BACKEND=wayland,x11",
        "SDL_VIDEO_DRIVER=wayland,x11",
        "sh", "-c", script, NULL};
    if (app_count == APP_LIMIT) return false;
    if (posix_spawn(&apps[app_count], "/usr/bin/env", NULL, NULL, argv, environ)) return false;
    app_count++;
    return true;
}

bool vp_child_failed(void) {
    int status;
    bool failed = false;
    for (int i = 0; i < app_count;) {
        if (waitpid(apps[i], &status, WNOHANG) == 0) { i++; continue; }
        if (WIFEXITED(status) && WEXITSTATUS(status) != 0) failed = true;
        apps[i] = apps[--app_count];
    }
    return failed;
}
