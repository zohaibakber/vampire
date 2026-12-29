// Thin async libpulse adapter. Events cross to the host thread via SDL user event 17.
// No policy here: Blood converts volume, filters monitors, and times reconnects.
#define _POSIX_C_SOURCE 200809L
#include "sound.h"
#include <SDL3/SDL.h>
#include <pulse/pulseaudio.h>
#include <stdlib.h>
#include <string.h>

#define EVENT_KIND 17
#define QUEUE_MAX 128
#define NAME_MAX 255

typedef struct Ev {
    struct Ev *next;
    uint32_t kind, index, raw, extra;
    bool muted;
    char *name, *label;
} Ev;

static struct {
    pa_threaded_mainloop *ml;
    pa_context *ctx;
    SDL_Mutex *mu;
    Ev *first, **last, *cur;
    size_t count;
    bool running;
} snd = {.last = &snd.first};

static void drop_op(pa_operation *op) {
    if (op) pa_operation_unref(op);
}

static char *dup_bounded(const char *s) {
    return s ? strndup(s, NAME_MAX) : NULL;
}

static void copy_name(char out[NAME_MAX + 1], const char *s, size_t len) {
    size_t n = len < NAME_MAX ? len : NAME_MAX;
    size_t i = 0;
    while (i < n && s && s[i]) {
        out[i] = s[i];
        i++;
    }
    out[i] = '\0';
}

static void ev_free(Ev *e) {
    if (!e) return;
    free(e->name);
    free(e->label);
    free(e);
}

static void push_ev(uint32_t kind, uint32_t index, uint32_t raw, uint32_t extra,
                    bool muted, const char *name, const char *label) {
    if (!snd.mu) return;
    char *n = dup_bounded(name);
    char *l = dup_bounded(label);
    SDL_LockMutex(snd.mu);
    // Coalesce repeated updates for the same device so a burst stays bounded.
    if (kind == SOUND_SINK || kind == SOUND_SOURCE ||
        kind == SOUND_DEFAULT_SINK || kind == SOUND_DEFAULT_SOURCE) {
        for (Ev *p = snd.first; p; p = p->next) {
            if (p->kind == kind && p->index == index) {
                free(p->name);
                free(p->label);
                p->raw = raw;
                p->extra = extra;
                p->muted = muted;
                p->name = n;
                p->label = l;
                SDL_UnlockMutex(snd.mu); // the wakeup for what is queued is still on its way
                return;
            }
        }
    }
    if (snd.count >= QUEUE_MAX && kind != SOUND_STATE) {
        SDL_UnlockMutex(snd.mu);
        free(n);
        free(l);
        return;
    }
    Ev *e = calloc(1, sizeof *e);
    if (!e) {
        SDL_UnlockMutex(snd.mu);
        free(n);
        free(l);
        return;
    }
    *e = (Ev){.kind = kind, .index = index, .raw = raw, .extra = extra,
              .muted = muted, .name = n, .label = l};
    *snd.last = e;
    snd.last = &e->next;
    bool first = !snd.count++;
    SDL_UnlockMutex(snd.mu);
    if (first) SDL_PushEvent(&(SDL_Event){.user = {.type = SDL_EVENT_USER, .code = EVENT_KIND}});
}

static void on_server(pa_context *c, const pa_server_info *info, void *data) {
    (void)c, (void)data;
    if (!info) return;
    push_ev(SOUND_DEFAULT_SINK, 0, 0, 0, false, info->default_sink_name, NULL);
    push_ev(SOUND_DEFAULT_SOURCE, 0, 0, 0, false, info->default_source_name, NULL);
}

static void on_sink(pa_context *c, const pa_sink_info *info, int eol, void *data) {
    (void)c, (void)data;
    if (eol || !info) return;
    uint32_t ch = info->volume.channels;
    push_ev(SOUND_SINK, info->index, pa_cvolume_avg(&info->volume), ch,
            info->mute != 0, info->name, info->description);
}

static void on_source(pa_context *c, const pa_source_info *info, int eol, void *data) {
    (void)c, (void)data;
    if (eol || !info) return;
    uint32_t extra = (info->volume.channels & 0xFFu) |
                     (info->monitor_of_sink != PA_INVALID_INDEX ? 0x100u : 0u);
    push_ev(SOUND_SOURCE, info->index, pa_cvolume_avg(&info->volume), extra,
            info->mute != 0, info->name, info->description);
}

static void on_subscribe(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *data) {
    (void)data;
    pa_subscription_event_type_t fac = t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
    pa_subscription_event_type_t op = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
    if (fac == PA_SUBSCRIPTION_EVENT_SINK) {
        if (op == PA_SUBSCRIPTION_EVENT_REMOVE) push_ev(SOUND_SINK_REMOVE, idx, 0, 0, false, NULL, NULL);
        else drop_op(pa_context_get_sink_info_by_index(c, idx, on_sink, NULL));
    } else if (fac == PA_SUBSCRIPTION_EVENT_SOURCE) {
        if (op == PA_SUBSCRIPTION_EVENT_REMOVE) push_ev(SOUND_SOURCE_REMOVE, idx, 0, 0, false, NULL, NULL);
        else drop_op(pa_context_get_source_info_by_index(c, idx, on_source, NULL));
    } else if (fac == PA_SUBSCRIPTION_EVENT_SERVER) {
        drop_op(pa_context_get_server_info(c, on_server, NULL));
    }
}

static void on_state(pa_context *c, void *data) {
    (void)data;
    pa_context_state_t st = pa_context_get_state(c);
    if (st == PA_CONTEXT_READY) {
        drop_op(pa_context_subscribe(c, (pa_subscription_mask_t)(
            PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE | PA_SUBSCRIPTION_MASK_SERVER),
            NULL, NULL));
        push_ev(SOUND_STATE, 0, 0, 0, true, NULL, NULL);
    } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
        push_ev(SOUND_STATE, 0, 0, 0, false, NULL, NULL);
    }
}

static void drop_ctx_locked(void) {
    if (!snd.ctx) return;
    pa_context_set_state_callback(snd.ctx, NULL, NULL);
    pa_context_set_subscribe_callback(snd.ctx, NULL, NULL);
    pa_context_disconnect(snd.ctx);
    pa_context_unref(snd.ctx);
    snd.ctx = NULL;
}

bool sound_connect(void) {
    if (!snd.running || !snd.ml) return false;
    pa_threaded_mainloop_lock(snd.ml);
    drop_ctx_locked();
    snd.ctx = pa_context_new(pa_threaded_mainloop_get_api(snd.ml), "vampire");
    bool ok = false;
    if (snd.ctx) {
        pa_context_set_state_callback(snd.ctx, on_state, NULL);
        pa_context_set_subscribe_callback(snd.ctx, on_subscribe, NULL);
        ok = pa_context_connect(snd.ctx, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) >= 0;
        if (!ok) drop_ctx_locked();
    }
    pa_threaded_mainloop_unlock(snd.ml);
    if (!ok) push_ev(SOUND_STATE, 0, 0, 0, false, NULL, NULL);
    return ok;
}

bool sound_start(void) {
    if (snd.running) return true;
    snd.mu = SDL_CreateMutex();
    snd.ml = pa_threaded_mainloop_new();
    if (!snd.mu || !snd.ml || pa_threaded_mainloop_start(snd.ml) < 0) {
        sound_stop();
        return false;
    }
    snd.running = true;
    sound_connect();
    return true;
}

void sound_stop(void) {
    if (snd.ml) {
        if (snd.running) {
            pa_threaded_mainloop_lock(snd.ml);
            drop_ctx_locked();
            pa_threaded_mainloop_unlock(snd.ml);
            pa_threaded_mainloop_stop(snd.ml);
        }
        pa_threaded_mainloop_free(snd.ml);
        snd.ml = NULL;
    }
    snd.running = false;
    if (snd.mu) {
        SDL_LockMutex(snd.mu);
        Ev *e = snd.first;
        snd.first = NULL;
        snd.last = &snd.first;
        snd.count = 0;
        Ev *cur = snd.cur;
        snd.cur = NULL;
        SDL_UnlockMutex(snd.mu);
        ev_free(cur);
        while (e) { Ev *n = e->next; ev_free(e); e = n; }
        SDL_DestroyMutex(snd.mu);
        snd.mu = NULL;
    }
}

void sound_refresh(void) {
    if (!snd.running || !snd.ml) return;
    pa_threaded_mainloop_lock(snd.ml);
    if (snd.ctx && pa_context_get_state(snd.ctx) == PA_CONTEXT_READY) {
        drop_op(pa_context_get_server_info(snd.ctx, on_server, NULL));
        drop_op(pa_context_get_sink_info_list(snd.ctx, on_sink, NULL));
        drop_op(pa_context_get_source_info_list(snd.ctx, on_source, NULL));
    }
    pa_threaded_mainloop_unlock(snd.ml);
}

bool sound_next(uint32_t *kind, uint32_t *index, uint32_t *raw, uint32_t *extra, bool *muted) {
    if (!snd.mu) return false;
    ev_free(snd.cur);
    SDL_LockMutex(snd.mu);
    Ev *e = snd.cur = snd.first;
    if (e) {
        snd.first = e->next;
        if (!snd.first) snd.last = &snd.first;
        snd.count--;
    }
    SDL_UnlockMutex(snd.mu);
    if (!e) return false;
    *kind = e->kind;
    *index = e->index;
    *raw = e->raw;
    *extra = e->extra;
    *muted = e->muted;
    return true;
}

const char *sound_name(void) { return snd.cur && snd.cur->name ? snd.cur->name : ""; }
const char *sound_label(void) { return snd.cur && snd.cur->label ? snd.cur->label : ""; }

void sound_set_volume(bool is_input, const char *name, size_t len, uint32_t channels, uint32_t raw) {
    if (!snd.running || !snd.ml) return;
    char buf[NAME_MAX + 1];
    copy_name(buf, name, len);
    if (!buf[0]) return;
    pa_cvolume cv;
    uint8_t ch = (channels >= 1 && channels <= PA_CHANNELS_MAX) ? (uint8_t)channels : 2;
    pa_cvolume_set(&cv, ch, raw);
    pa_threaded_mainloop_lock(snd.ml);
    if (snd.ctx && pa_context_get_state(snd.ctx) == PA_CONTEXT_READY) {
        drop_op(is_input ? pa_context_set_source_volume_by_name(snd.ctx, buf, &cv, NULL, NULL)
                         : pa_context_set_sink_volume_by_name(snd.ctx, buf, &cv, NULL, NULL));
    }
    pa_threaded_mainloop_unlock(snd.ml);
}

void sound_set_mute(bool is_input, const char *name, size_t len, bool muted) {
    if (!snd.running || !snd.ml) return;
    char buf[NAME_MAX + 1];
    copy_name(buf, name, len);
    if (!buf[0]) return;
    pa_threaded_mainloop_lock(snd.ml);
    if (snd.ctx && pa_context_get_state(snd.ctx) == PA_CONTEXT_READY) {
        drop_op(is_input ? pa_context_set_source_mute_by_name(snd.ctx, buf, muted ? 1 : 0, NULL, NULL)
                         : pa_context_set_sink_mute_by_name(snd.ctx, buf, muted ? 1 : 0, NULL, NULL));
    }
    pa_threaded_mainloop_unlock(snd.ml);
}

void sound_set_default(bool is_input, const char *name, size_t len) {
    if (!snd.running || !snd.ml) return;
    char buf[NAME_MAX + 1];
    copy_name(buf, name, len);
    if (!buf[0]) return;
    pa_threaded_mainloop_lock(snd.ml);
    if (snd.ctx && pa_context_get_state(snd.ctx) == PA_CONTEXT_READY) {
        drop_op(is_input ? pa_context_set_default_source(snd.ctx, buf, NULL, NULL)
                         : pa_context_set_default_sink(snd.ctx, buf, NULL, NULL));
    }
    pa_threaded_mainloop_unlock(snd.ml);
}
