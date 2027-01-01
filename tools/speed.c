// Sits between Vampire and SDL and writes down every frame: how long after the input it was shown and what it cost.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static double woke, woke_cpu, input;

bool SDL_WaitEventTimeout(SDL_Event *e, Sint32 ms) {
    static bool (*real)(SDL_Event *, Sint32);
    if (!real) real = dlsym(RTLD_NEXT, "SDL_WaitEventTimeout");
    bool any = real(e, ms);
    woke = now(CLOCK_MONOTONIC);
    woke_cpu = now(CLOCK_PROCESS_CPUTIME_ID);
    // A key such as Alt may never produce a frame. Measure from the latest input
    // delivered before presentation, including the key that completes a chord.
    if (any && e && (e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_MOUSE_MOTION || e->type == SDL_EVENT_MOUSE_BUTTON_DOWN))
        input = woke - ((double)SDL_GetTicksNS() - (double)e->common.timestamp) / 1e6;
    return any;
}

bool SDL_RenderPresent(SDL_Renderer *r) {
    static bool (*real)(SDL_Renderer *);
    static FILE *log;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    const char *path = getenv("VAMPIRE_FRAMES");
    if (!log && path && (log = fopen(path, "a"))) setvbuf(log, NULL, _IOLBF, 0);
    double drawn = now(CLOCK_MONOTONIC);
    bool ok = real(r);
    double shown = now(CLOCK_MONOTONIC);
    if (log) fprintf(log, "%.2f %.2f %.2f\n", drawn - woke, now(CLOCK_PROCESS_CPUTIME_ID) - woke_cpu, input ? shown - input : -1.0);
    input = 0;
    return ok;
}
