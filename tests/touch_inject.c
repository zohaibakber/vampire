// Test-only LD_PRELOAD helper that injects SDL finger and session pointer events and simulates a direct touch device.
// Activated only when VAMPIRE_TOUCH_FIFO is set in the environment.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FAKE_TOUCH_ID ((SDL_TouchID)0x544F5543ULL)

static atomic_int attached;
static SDL_TouchID *(*real_get_devices)(int *);
static SDL_TouchDeviceType (*real_get_type)(SDL_TouchID);
static bool (*real_push_event)(SDL_Event *);
static void *(*real_malloc)(size_t);

static void resolve(void) {
    if (!real_get_devices) real_get_devices = dlsym(RTLD_NEXT, "SDL_GetTouchDevices");
    if (!real_get_type) real_get_type = dlsym(RTLD_NEXT, "SDL_GetTouchDeviceType");
    if (!real_push_event) real_push_event = dlsym(RTLD_NEXT, "SDL_PushEvent");
    if (!real_malloc) real_malloc = dlsym(RTLD_NEXT, "SDL_malloc");
}

SDL_TouchID *SDL_GetTouchDevices(int *count) {
    resolve();
    if (!atomic_load(&attached)) return real_get_devices ? real_get_devices(count) : NULL;
    if (count) *count = 1;
    SDL_TouchID *arr = real_malloc ? real_malloc(2 * sizeof *arr) : malloc(2 * sizeof *arr);
    if (!arr) return NULL;
    arr[0] = FAKE_TOUCH_ID;
    arr[1] = 0;
    return arr;
}

SDL_TouchDeviceType SDL_GetTouchDeviceType(SDL_TouchID touchID) {
    resolve();
    if (touchID == FAKE_TOUCH_ID && atomic_load(&attached)) return SDL_TOUCH_DEVICE_DIRECT;
    return real_get_type ? real_get_type(touchID) : SDL_TOUCH_DEVICE_INVALID;
}

static void push_user(int code) {
    resolve();
    if (!real_push_event) return;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_USER;
    e.user.code = code;
    real_push_event(&e);
}

static void push_finger(SDL_EventType type, uint64_t fid, float x, float y) {
    resolve();
    if (!real_push_event) return;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.tfinger.touchID = FAKE_TOUCH_ID;
    e.tfinger.fingerID = (SDL_FingerID)fid;
    e.tfinger.x = x;
    e.tfinger.y = y;
    real_push_event(&e);
}

// As session.c reports a pointer: a place on the desktop that all displays share, and buttons.
#define SESSION_ID 0x76616d70u
static void push_pointer(SDL_EventType type, float x, float y) {
    resolve();
    if (!real_push_event) return;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    if (type == SDL_EVENT_MOUSE_MOTION) {
        e.motion.which = SESSION_ID;
        e.motion.windowID = 1;
        e.motion.x = x;
        e.motion.y = y;
    } else {
        e.button.which = SESSION_ID;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
    }
    real_push_event(&e);
}

static void handle_line(const char *line) {
    char cmd[32] = "";
    unsigned long long fid = 0;
    float x = 0.f, y = 0.f;
    if (sscanf(line, "%31s", cmd) != 1) return;
    if (!strcmp(cmd, "attach")) {
        atomic_store(&attached, 1);
        push_user(25);
    } else if (!strcmp(cmd, "detach")) {
        atomic_store(&attached, 0);
        push_user(25);
    } else if (!strcmp(cmd, "down") && sscanf(line, "%*s %llu %f %f", &fid, &x, &y) == 3) {
        push_finger(SDL_EVENT_FINGER_DOWN, fid, x, y);
    } else if (!strcmp(cmd, "motion") && sscanf(line, "%*s %llu %f %f", &fid, &x, &y) == 3) {
        push_finger(SDL_EVENT_FINGER_MOTION, fid, x, y);
    } else if (!strcmp(cmd, "up") && sscanf(line, "%*s %llu %f %f", &fid, &x, &y) == 3) {
        push_finger(SDL_EVENT_FINGER_UP, fid, x, y);
    } else if (!strcmp(cmd, "point") && sscanf(line, "%*s %f %f", &x, &y) == 2) {
        push_pointer(SDL_EVENT_MOUSE_MOTION, x, y);
    } else if (!strcmp(cmd, "press")) {
        push_pointer(SDL_EVENT_MOUSE_BUTTON_DOWN, 0, 0);
    } else if (!strcmp(cmd, "release")) {
        push_pointer(SDL_EVENT_MOUSE_BUTTON_UP, 0, 0);
    } else if (!strcmp(cmd, "cancel")) {
        push_finger(SDL_EVENT_FINGER_CANCELED, 0, 0.f, 0.f);
    }
}

// Raw read() avoids holding a glibc FILE* lock across exit().
static void *reader(void *arg) {
    const char *path = arg;
    char buf[1024];
    for (;;) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { usleep(20000); continue; }
        size_t len = 0;
        for (;;) {
            ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
            if (n <= 0) break;
            len += (size_t)n;
            buf[len] = 0;
            char *start = buf, *nl;
            while ((nl = strchr(start, '\n'))) {
                *nl = 0;
                handle_line(start);
                start = nl + 1;
            }
            size_t rem = (size_t)(buf + len - start);
            memmove(buf, start, rem);
            len = rem;
        }
        close(fd);
    }
    return NULL;
}

static char fifo_path[512];

__attribute__((constructor)) static void init_inject(void) {
    const char *path = getenv("VAMPIRE_TOUCH_FIFO");
    if (!path || !*path) return;
    snprintf(fifo_path, sizeof fifo_path, "%s", path);
    if (getenv("VAMPIRE_TOUCH_INIT_ATTACHED")) atomic_store(&attached, 1);
    unsetenv("VAMPIRE_TOUCH_FIFO");
    unsetenv("LD_PRELOAD");
    pthread_t t;
    if (pthread_create(&t, NULL, reader, fifo_path) == 0) pthread_detach(t);
}
