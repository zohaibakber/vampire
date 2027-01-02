#include <SDL3/SDL.h>
#include <poll.h>
#include "events.h"

static SDL_Semaphore *parked;
static bool woken;

static int watch(void *fd) {
    struct pollfd p = {(int)(intptr_t)fd, POLLIN, 0};
    for (;;) {
        if (poll(&p, 1, -1) <= 0) continue;
        SDL_PushEvent(&(SDL_Event){.type = SDL_EVENT_USER});
        SDL_WaitSemaphore(parked);
    }
}

bool vp_watch(int fd) {
    parked = SDL_CreateSemaphore(0);
    SDL_Thread *thread = parked ? SDL_CreateThread(watch, "wayland", (void *)(intptr_t)fd) : NULL;
    if (thread) SDL_DetachThread(thread);
    return thread;
}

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
    return SDL_WaitEventTimeout(event, 1);
}

bool vp_next(SDL_Event *event, int timeout) {
    if (woken) {
        woken = false;
        SDL_SignalSemaphore(parked);
    }
    if (!wait_event(event, timeout)) return false;
    if (event->type == SDL_EVENT_USER && event->user.code == EVENT_NONE) woken = true;
    return true;
}
