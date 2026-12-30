// Screenshots: keeps one frame, then encodes a part of it on a thread, saves it and hands it to the clipboard.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "clipboard.h"
#include "events.h"
#include "output.h"
#include "scene.h"

typedef struct {
    SDL_Surface *frame;
    SDL_Rect part;
    char *path; // where it was saved, or what went wrong
    void *png;
    size_t size;
    bool ok;
} Shot;

static SDL_Surface *frozen;
static SDL_Texture *shown;
static Shot *result;

void shot_thaw(void) {
    SDL_DestroySurface(frozen);
    SDL_DestroyTexture(shown);
    frozen = NULL;
    shown = NULL;
}

// Call after drawing a frame and before presenting it.
bool shot_freeze(SDL_Renderer *r) {
    shot_thaw();
    scene_end();
    scene_forget(out_painting()); // the pointer of a window is drawn after this, past the list
    frozen = SDL_RenderReadPixels(r, NULL);
    shown = frozen ? SDL_CreateTextureFromSurface(r, frozen) : NULL;
    if (!shown) { shot_thaw(); return false; }
    SDL_SetTextureBlendMode(shown, SDL_BLENDMODE_NONE);
    return true;
}

void shot_draw(SDL_Renderer *r) {
    static uint64_t version;
    if (!shown) return;
    SDL_FRect all = {0, 0, shown->w, shown->h};
    scene_image(r, &(Image){.texture = shown, .from = all, .to = all, .id = 1ull << 62, .version = ++version});
}

// Writes under a hidden name first, so whatever watches the folder only ever sees whole pictures.
static bool store(const char *path, const void *data, size_t size) {
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char *part;
    if (asprintf(&part, "%.*s.%s.part", (int)(name - path), path, name) < 0) return false;
    int fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) { free(part); return false; }
    size_t at = 0;
    while (at < size) {
        ssize_t n = write(fd, (const char *)data + at, size - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        at += (size_t)n;
    }
    bool ok = close(fd) == 0 && at == size;
    if (ok) {
        ok = renameat2(AT_FDCWD, part, AT_FDCWD, path, RENAME_NOREPLACE) == 0;
        // Some network drives cannot promise that; shot_path has just picked a free name.
        if (!ok && (errno == EINVAL || errno == ENOSYS)) ok = rename(part, path) == 0;
    }
    int why = errno;
    if (!ok) unlink(part);
    free(part);
    errno = why;
    return ok;
}

static int encode(void *data) {
    Shot *s = data;
    SDL_IOStream *out = SDL_IOFromDynamicMem();
    SDL_Surface *part = NULL, *plain = NULL;
    if (SDL_GetRectIntersection(&s->part, &(SDL_Rect){0, 0, s->frame->w, s->frame->h}, &s->part))
        part = SDL_CreateSurfaceFrom(s->part.w, s->part.h, s->frame->format,
            (Uint8 *)s->frame->pixels + s->part.y * s->frame->pitch + s->part.x * SDL_BYTESPERPIXEL(s->frame->format),
            s->frame->pitch);
    if (part) plain = SDL_ConvertSurface(part, SDL_PIXELFORMAT_RGB24); // the frame's alpha means nothing
    if (plain && out && SDL_SavePNG_IO(plain, out, false)) {
        s->size = (size_t)SDL_TellIO(out);
        s->png = SDL_GetPointerProperty(SDL_GetIOProperties(out), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, NULL);
        SDL_SetPointerProperty(SDL_GetIOProperties(out), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, NULL); // ours now
    }
    if (out) SDL_CloseIO(out);
    SDL_DestroySurface(plain);
    SDL_DestroySurface(part);
    SDL_DestroySurface(s->frame);
    s->ok = s->png && store(s->path, s->png, s->size);
    if (!s->ok) {
        free(s->path);
        s->path = strdup(s->png ? strerror(errno) : "it could not be encoded");
    }
    SDL_Event e = {.user = {.type = SDL_EVENT_USER, .code = EVENT_SHOT_SAVED, .data1 = s}};
    if (!SDL_PushEvent(&e)) { SDL_free(s->png); free(s->path); free(s); }
    return 0;
}

// Saves a part of the frozen frame, which thaws. path ends in NUL. Event 20 reports the outcome.
bool shot_save(int x, int y, int w, int h, const char *path, size_t len) {
    Shot *s = frozen && len && !path[len - 1] ? calloc(1, sizeof *s) : NULL;
    if (!s) return false;
    *s = (Shot){.frame = frozen, .part = {x, y, w, h}, .path = strdup(path)};
    SDL_Thread *t = s->path ? SDL_CreateThread(encode, "screenshot", s) : NULL;
    if (t) {
        SDL_DetachThread(t);
        frozen = NULL;
    } else {
        free(s->path);
        free(s);
    }
    shot_thaw();
    return t;
}

// Called by vp_wait when the event arrives.
void shot_take(void *data) {
    if (result) { free(result->path); free(result); }
    result = data;
    if (result->png) clipboard_offer("image/png", result->png, result->size);
    result->png = NULL;
}

bool shot_ok(void) { return result && result->ok; }
const char *shot_text(void) { return result && result->path ? result->path : ""; }

// The local time, for a file name.
const char *shot_time(void) {
    static char text[32];
    time_t now = time(NULL);
    struct tm tm;
    if (!localtime_r(&now, &tm) || !strftime(text, sizeof text, "%Y-%m-%d %H-%M-%S", &tm)) text[0] = 0;
    return text;
}
