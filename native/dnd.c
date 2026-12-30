#define _GNU_SOURCE
#include "dnd.h"
#include "events.h"
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "generated/viewporter-client.h"

#define URI_LIST "text/uri-list"
#define PLAIN "text/plain;charset=utf-8"
#define FILES "application/x-vampire-files"
#define DATA_LIMIT (4u << 20)
#define WAIT_MS 5000 // a source that neither writes nor closes, or a reader that takes nothing

// What an offer carries.
enum { HAS_LIST = 1, HAS_FILES = 2, HAS_OWN = 4 };
typedef struct {
    struct wl_data_offer *proxy;
    uint32_t mimes, offered, action;
} Offer;

static struct {
    struct wl_display *display;
    struct wl_event_queue *queue;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    struct wl_data_device_manager *manager;
    struct wl_data_device *device;
    struct wp_viewporter *viewporter; // may be missing
    struct wl_surface *window;
    SDL_Window *sdl;
    SDL_Mutex *lock;
    SDL_Thread *thread;
    SDL_AtomicInt told; // an event is on its way to the main thread
    int stop[2];
    char own[64]; // the mime type only this process offers
    uint32_t serial; // of the last press
    // The drag out.
    struct wl_data_source *source;
    struct wl_surface *icon;
    struct wp_viewport *size;
    struct wl_buffer *picture;
    char *uris, *text;
    size_t uris_len, text_len;
    // The drag over the window.
    Offer *fresh, *offer;
    Offer *dropped; // the one a drop was last reported for
    uint32_t enter_serial, actions, preferred;
    bool answered, ready;
    int in; // where its list is read from, or -1
    char *data;
    size_t data_len;
    DragState state;
} d = {.in = -1, .stop = {-1, -1}};

static void changed(void) {
    if (SDL_CompareAndSwapAtomicInt(&d.told, 0, 1))
        SDL_PushEvent(&(SDL_Event){.user = {.type = SDL_EVENT_USER, .code = EVENT_DRAGGED}});
}

// ---- the drag over the window ----

static void stop_reading(bool complete) {
    if (d.in < 0) return;
    close(d.in);
    d.in = -1;
    if (!complete) d.data_len = 0;
    if (d.data) d.data[d.data_len] = 0;
    d.ready = true;
    changed();
}

static void read_some(void) {
    char chunk[4096];
    ssize_t n = read(d.in, chunk, sizeof chunk);
    if (n < 0) return;
    char *more = n && d.data_len + n <= DATA_LIMIT ? realloc(d.data, d.data_len + n + 1) : NULL;
    if (!more) { stop_reading(n == 0); return; }
    d.data = more;
    memcpy(d.data + d.data_len, chunk, n);
    d.data_len += n;
}

static void drop_offer(Offer **offer) {
    if (!*offer) return;
    wl_data_offer_destroy((*offer)->proxy);
    free(*offer);
    *offer = NULL;
}

static void forget_incoming(void) {
    stop_reading(false);
    drop_offer(&d.offer);
    free(d.data);
    d.data = NULL;
    d.data_len = 0;
    d.ready = false;
    d.state.flags &= DRAG_ENDED;
}

// The main thread may have let an offer go while its events were being dispatched.
static Offer *lock_offer(void *data) {
    SDL_LockMutex(d.lock);
    return data == d.offer || data == d.fresh ? data : NULL;
}
static void offer_type(void *data, struct wl_data_offer *proxy, const char *mime) {
    Offer *o = lock_offer(data);
    if (o && !strcmp(mime, URI_LIST)) o->mimes |= HAS_LIST;
    if (o && !strcmp(mime, FILES)) o->mimes |= HAS_FILES;
    if (o && !strcmp(mime, d.own)) o->mimes |= HAS_OWN;
    SDL_UnlockMutex(d.lock);
}
static void offer_sources(void *data, struct wl_data_offer *proxy, uint32_t actions) {
    Offer *o = lock_offer(data);
    if (o) o->offered = actions;
    if (o && o == d.offer) changed(); // an X source's change with the keys held during a drag
    SDL_UnlockMutex(d.lock);
}
static void offer_action(void *data, struct wl_data_offer *proxy, uint32_t action) {
    Offer *o = lock_offer(data);
    if (o) o->action = action;
    changed();
    SDL_UnlockMutex(d.lock);
}
static const struct wl_data_offer_listener offer_listener = {offer_type, offer_sources, offer_action};

static void device_offer(void *data, struct wl_data_device *device, struct wl_data_offer *proxy) {
    SDL_LockMutex(d.lock);
    drop_offer(&d.fresh);
    d.fresh = calloc(1, sizeof *d.fresh);
    if (d.fresh) {
        d.fresh->proxy = proxy;
        wl_data_offer_add_listener(proxy, &offer_listener, d.fresh);
    } else wl_data_offer_destroy(proxy);
    SDL_UnlockMutex(d.lock);
}

static void device_enter(void *data, struct wl_data_device *device, uint32_t serial, struct wl_surface *surface,
                         wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *proxy) {
    SDL_LockMutex(d.lock);
    forget_incoming();
    if (proxy && d.fresh && d.fresh->proxy == proxy) {
        d.offer = d.fresh;
        d.fresh = NULL;
    }
    if (d.offer && surface == d.window && (d.offer->mimes & HAS_LIST)) {
        d.enter_serial = serial;
        d.answered = false;
        d.state.x = wl_fixed_to_int(x);
        d.state.y = wl_fixed_to_int(y);
        d.state.offered = d.offer->offered;
        d.state.entered++;
        d.state.flags |= DRAG_OVER | (d.offer->mimes & HAS_OWN ? DRAG_OWN : 0) |
                         (d.offer->mimes & HAS_FILES ? DRAG_FILES : 0);
        // Our own list is already known, and reading it here would mean writing it here too.
        int fds[2];
        if (d.offer->mimes & HAS_OWN) d.ready = true;
        else if (!pipe2(fds, O_CLOEXEC)) {
            fcntl(fds[0], F_SETFL, O_NONBLOCK);
            wl_data_offer_receive(d.offer->proxy, URI_LIST, fds[1]);
            close(fds[1]);
            d.in = fds[0];
        }
        changed();
    }
    SDL_UnlockMutex(d.lock);
}

static void device_leave(void *data, struct wl_data_device *device) {
    SDL_LockMutex(d.lock);
    // After a drop the offer is still needed, to finish it.
    if (!(d.state.flags & DRAG_DROPPED)) {
        forget_incoming();
        changed();
    }
    SDL_UnlockMutex(d.lock);
}

static void device_motion(void *data, struct wl_data_device *device, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    SDL_LockMutex(d.lock);
    d.state.x = wl_fixed_to_int(x);
    d.state.y = wl_fixed_to_int(y);
    changed();
    SDL_UnlockMutex(d.lock);
}

static void device_drop(void *data, struct wl_data_device *device) {
    SDL_LockMutex(d.lock);
    if (d.state.flags & DRAG_OVER) d.state.flags |= DRAG_DROPPED;
    changed();
    SDL_UnlockMutex(d.lock);
}

// The clipboard is SDL's business.
static void device_selection(void *data, struct wl_data_device *device, struct wl_data_offer *proxy) {
    SDL_LockMutex(d.lock);
    if (d.fresh && d.fresh->proxy == proxy) drop_offer(&d.fresh);
    SDL_UnlockMutex(d.lock);
}

static const struct wl_data_device_listener device_listener = {
    device_offer, device_enter, device_leave, device_motion, device_drop, device_selection,
};

// ---- the drag out ----

static void end_source(void) {
    if (!d.source) return;
    wl_data_source_destroy(d.source);
    d.source = NULL;
    if (d.size) wp_viewport_destroy(d.size);
    if (d.icon) wl_surface_destroy(d.icon);
    if (d.picture) wl_buffer_destroy(d.picture);
    d.size = NULL;
    d.icon = NULL;
    d.picture = NULL;
    free(d.uris);
    free(d.text);
    d.uris = d.text = NULL;
    d.state.flags |= DRAG_ENDED;
    changed();
}

static void source_target(void *data, struct wl_data_source *s, const char *mime) {}
static char *copy(const void *from, size_t len) {
    char *out = malloc(len ? len : 1);
    if (out && len) memcpy(out, from, len);
    return out;
}
static void source_send(void *data, struct wl_data_source *s, const char *mime, int32_t fd) {
    // Written from a copy, so that a slow reader never holds the window up.
    char *all = NULL;
    size_t left = 0;
    SDL_LockMutex(d.lock);
    if (s == d.source && !strcmp(mime, URI_LIST)) all = copy(d.uris, left = d.uris_len);
    else if (s == d.source && !strcmp(mime, PLAIN)) all = copy(d.text, left = d.text_len);
    SDL_UnlockMutex(d.lock);
    const char *from = all;
    if (!all) left = 0;
    fcntl(fd, F_SETFL, O_NONBLOCK);
    while (left) {
        struct pollfd p = {fd, POLLOUT, 0};
        if (poll(&p, 1, WAIT_MS) <= 0) break;
        ssize_t n = write(fd, from, left);
        if (n <= 0) break;
        from += n;
        left -= n;
    }
    free(all);
    close(fd);
}
static void source_cancelled(void *data, struct wl_data_source *s) {
    SDL_LockMutex(d.lock);
    if (s == d.source) end_source();
    SDL_UnlockMutex(d.lock);
}
static void source_performed(void *data, struct wl_data_source *s) {}
static void source_finished(void *data, struct wl_data_source *s) {
    SDL_LockMutex(d.lock);
    if (s == d.source) end_source();
    SDL_UnlockMutex(d.lock);
}
static void source_action(void *data, struct wl_data_source *s, uint32_t action) {}
static const struct wl_data_source_listener source_listener = {
    source_target, source_send, source_cancelled, source_performed, source_finished, source_action,
};

// SDL keeps the serials of presses to itself, so this listens for its own.
static void ignore_enter(void *data, struct wl_pointer *p, uint32_t s, struct wl_surface *w, wl_fixed_t x, wl_fixed_t y) {}
static void ignore_leave(void *data, struct wl_pointer *p, uint32_t s, struct wl_surface *w) {}
static void ignore_motion(void *data, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {}
static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t code, uint32_t state) {
    if (code != BTN_LEFT || !state) return;
    SDL_LockMutex(d.lock);
    d.serial = serial;
    SDL_UnlockMutex(d.lock);
}
static void ignore_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = ignore_enter, .leave = ignore_leave, .motion = ignore_motion, .button = pointer_button, .axis = ignore_axis,
};

static void touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *w, int32_t id,
                       wl_fixed_t x, wl_fixed_t y) {
    SDL_LockMutex(d.lock);
    d.serial = serial;
    SDL_UnlockMutex(d.lock);
}
static void ignore_up(void *data, struct wl_touch *t, uint32_t s, uint32_t time, int32_t id) {}
static void ignore_slide(void *data, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {}
static void ignore_touch(void *data, struct wl_touch *t) {}
static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = ignore_up, .motion = ignore_slide, .frame = ignore_touch, .cancel = ignore_touch,
};

static void capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !d.pointer) {
        d.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(d.pointer, &pointer_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && d.pointer) {
        wl_pointer_destroy(d.pointer);
        d.pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !d.touch) {
        d.touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(d.touch, &touch_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && d.touch) {
        wl_touch_destroy(d.touch);
        d.touch = NULL;
    }
}
static const struct wl_seat_listener seat_listener = {.capabilities = capabilities};

static void global(void *data, struct wl_registry *r, uint32_t name, const char *type, uint32_t version) {
    if (!strcmp(type, wl_compositor_interface.name))
        d.compositor = wl_registry_bind(r, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (!strcmp(type, wl_shm_interface.name))
        d.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(type, wp_viewporter_interface.name))
        d.viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (!strcmp(type, wl_seat_interface.name) && !d.seat) {
        d.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
        wl_seat_add_listener(d.seat, &seat_listener, NULL);
    } else if (!strcmp(type, wl_data_device_manager_interface.name) && version >= 3)
        d.manager = wl_registry_bind(r, name, &wl_data_device_manager_interface, 3);
}
static void global_gone(void *data, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_gone};

// Reads the display alongside SDL's thread, so a drag is served while the window is busy.
static int serve(void *unused) {
    sigset_t pipes;
    sigemptyset(&pipes);
    sigaddset(&pipes, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipes, NULL);
    for (;;) {
        while (wl_display_prepare_read_queue(d.display, d.queue))
            wl_display_dispatch_queue_pending(d.display, d.queue);
        wl_display_flush(d.display);
        SDL_LockMutex(d.lock);
        int in = d.in;
        bool awaited = d.state.flags & DRAG_DROPPED;
        SDL_UnlockMutex(d.lock);
        struct pollfd p[] = {{wl_display_get_fd(d.display), POLLIN, 0}, {d.stop[0], POLLIN, 0}, {in, POLLIN, 0}};
        int got = poll(p, 3, in >= 0 && awaited ? WAIT_MS : -1);
        if (got > 0 && (p[0].revents & POLLIN)) {
            if (wl_display_read_events(d.display)) break;
        } else {
            wl_display_cancel_read(d.display);
            if (p[0].revents & (POLLERR | POLLHUP)) break;
        }
        if (p[1].revents) break;
        SDL_LockMutex(d.lock);
        // Only this thread closes `in`, or one that holds the lock and replaces it.
        if (in >= 0 && d.in == in) {
            if (got == 0) stop_reading(false);
            else if (p[2].revents) read_some();
        }
        SDL_UnlockMutex(d.lock);
        wl_display_dispatch_queue_pending(d.display, d.queue);
    }
    return 0;
}

bool drag_setup(SDL_Window *win) {
    d.sdl = win;
    SDL_PropertiesID props = SDL_GetWindowProperties(win);
    d.display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    d.window = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    if (!d.display || !d.window) return false;
    snprintf(d.own, sizeof d.own, FILES "-%ld", (long)getpid());
    d.lock = SDL_CreateMutex();
    d.queue = wl_display_create_queue(d.display);
    struct wl_display *wrapper = wl_proxy_create_wrapper(d.display);
    if (!d.lock || !d.queue || !wrapper || pipe2(d.stop, O_CLOEXEC)) return false;
    wl_proxy_set_queue((struct wl_proxy *)wrapper, d.queue);
    struct wl_registry *registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    if (wl_display_roundtrip_queue(d.display, d.queue) < 0 || !d.compositor || !d.shm || !d.seat || !d.manager)
        return false;
    // SDL has a data device too. Turned off, it declines every drag and leaves them to this one.
    SDL_SetEventEnabled(SDL_EVENT_DROP_FILE, false);
    SDL_SetEventEnabled(SDL_EVENT_DROP_TEXT, false);
    SDL_SetEventEnabled(SDL_EVENT_DROP_BEGIN, false);
    SDL_SetEventEnabled(SDL_EVENT_DROP_COMPLETE, false);
    SDL_SetEventEnabled(SDL_EVENT_DROP_POSITION, false);
    d.device = wl_data_device_manager_get_data_device(d.manager, d.seat);
    wl_data_device_add_listener(d.device, &device_listener, NULL);
    d.thread = SDL_CreateThread(serve, "drag", NULL);
    return d.thread;
}

// The thread must be gone before SDL closes the display.
void drag_teardown(void) {
    if (!d.thread) return;
    if (write(d.stop[1], "", 1) == 1) SDL_WaitThread(d.thread, NULL);
    d.thread = NULL;
}

// The picture that follows the pointer.
static void draw_icon(SDL_Renderer *r) {
    SDL_Surface *seen = SDL_RenderReadPixels(r, NULL);
    SDL_Surface *s = seen ? SDL_ConvertSurface(seen, SDL_PIXELFORMAT_ARGB8888) : NULL;
    SDL_DestroySurface(seen);
    if (!s) return;
    int stride = s->w * 4, size = stride * s->h;
    int fd = memfd_create("drag-icon", MFD_CLOEXEC);
    char *to = fd >= 0 && !ftruncate(fd, size) ? mmap(NULL, size, PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (to != MAP_FAILED) {
        for (int y = 0; y < s->h; y++) memcpy(to + y * stride, (char *)s->pixels + y * s->pitch, stride);
        munmap(to, size);
        struct wl_shm_pool *pool = wl_shm_create_pool(d.shm, fd, size);
        d.picture = wl_shm_pool_create_buffer(pool, 0, s->w, s->h, stride, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        // Below and right of the pointer, so that it does not cover the target.
        wl_surface_attach(d.icon, d.picture, 14, 14);
        // Drawn in pixels of the display, like the window.
        float unit = SDL_GetWindowPixelDensity(d.sdl);
        if (d.viewporter && unit > 0 && unit != 1) {
            d.size = wp_viewporter_get_viewport(d.viewporter, d.icon);
            wp_viewport_set_destination(d.size, SDL_max(SDL_lroundf(s->w / unit), 1), SDL_max(SDL_lroundf(s->h / unit), 1));
        }
        wl_surface_damage(d.icon, 0, 0, s->w, s->h);
        wl_surface_commit(d.icon);
    }
    if (fd >= 0) close(fd);
    SDL_DestroySurface(s);
}

bool drag_begin(SDL_Renderer *icon, const uint8_t *uris, size_t uris_len, const uint8_t *text, size_t text_len,
                uint32_t actions) {
    if (!d.thread) return false;
    SDL_LockMutex(d.lock);
    bool ok = d.serial && uris_len <= DATA_LIMIT;
    if (ok) {
        // A new press: whoever took the last drag and never finished it has had its time.
        end_source();
        d.state.flags &= ~DRAG_ENDED;
        d.uris = copy(uris, uris_len);
        d.text = copy(text, text_len);
        d.uris_len = d.uris ? uris_len : 0;
        d.text_len = d.text ? text_len : 0;
        d.source = wl_data_device_manager_create_data_source(d.manager);
        wl_data_source_add_listener(d.source, &source_listener, NULL);
        wl_data_source_offer(d.source, URI_LIST);
        wl_data_source_offer(d.source, PLAIN);
        wl_data_source_offer(d.source, FILES);
        wl_data_source_offer(d.source, d.own);
        wl_data_source_set_actions(d.source, actions);
        d.icon = wl_compositor_create_surface(d.compositor);
        wl_data_device_start_drag(d.device, d.source, d.window, d.icon, d.serial);
        d.serial = 0;
        draw_icon(icon);
        wl_display_flush(d.display);
    }
    SDL_UnlockMutex(d.lock);
    return ok;
}

// ---- what the main thread asks ----

void drag_poll(DragState *out) {
    SDL_SetAtomicInt(&d.told, 0);
    SDL_LockMutex(d.lock); // without Wayland there is none, and this does nothing
    *out = d.state;
    // Told in units of the window; the app draws in pixels.
    float unit = SDL_GetWindowPixelDensity(d.sdl);
    if (unit > 0) {
        out->x *= unit;
        out->y *= unit;
    }
    if (d.offer) {
        out->offered = d.offer->offered;
        out->action = d.offer->action;
    }
    if (!d.ready) out->flags &= ~DRAG_DROPPED;
    d.state.flags &= ~(out->flags & (DRAG_DROPPED | DRAG_ENDED));
    if (out->flags & DRAG_DROPPED) d.dropped = d.offer;
    SDL_UnlockMutex(d.lock);
}

const char *drag_data(void) {
    // Once ready, nothing writes it until the main thread lets the offer go or another drag enters.
    static char *seen;
    SDL_LockMutex(d.lock);
    free(seen);
    seen = d.ready && d.data ? strdup(d.data) : NULL;
    SDL_UnlockMutex(d.lock);
    return seen ? seen : "";
}

void drag_answer(uint32_t actions, uint32_t preferred) {
    if (!d.thread) return;
    SDL_LockMutex(d.lock);
    if (d.offer && (!d.answered || actions != d.actions || preferred != d.preferred)) {
        d.answered = true;
        d.actions = actions;
        d.preferred = preferred;
        wl_data_offer_accept(d.offer->proxy, d.enter_serial, actions ? URI_LIST : NULL);
        wl_data_offer_set_actions(d.offer->proxy, actions, preferred);
        wl_display_flush(d.display);
    }
    SDL_UnlockMutex(d.lock);
}

void drag_finish(bool done) {
    SDL_LockMutex(d.lock);
    // Another drag may have come over the window meanwhile. It is not the one that was dropped.
    if (d.offer != d.dropped) {
        SDL_UnlockMutex(d.lock);
        return;
    }
    // Finishing without an agreed action is a protocol error.
    if (done && d.offer && d.answered && d.actions &&
        (d.offer->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY ||
         d.offer->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE))
        wl_data_offer_finish(d.offer->proxy);
    forget_incoming();
    if (d.display) wl_display_flush(d.display);
    SDL_UnlockMutex(d.lock);
}

// SDL's drops arrive as paths; they are put together as the list Wayland would have sent.
static void add_path(const char *path) {
    size_t need = d.data_len + strlen(path) * 3 + sizeof "file://\r\n";
    char *more = need <= DATA_LIMIT ? realloc(d.data, need) : NULL;
    if (!more) return;
    d.data = more;
    char *out = more + d.data_len;
    out = stpcpy(out, "file://");
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (SDL_isalnum(*p) || strchr("/-_.~", *p)) *out++ = *p;
        else out += sprintf(out, "%%%02X", *p);
    }
    out = stpcpy(out, "\r\n");
    d.data_len = out - more;
}

void drag_sdl(const SDL_Event *e) {
    if (e->type == SDL_EVENT_DROP_BEGIN) {
        forget_incoming();
        d.state.entered++;
        return;
    }
    if (e->type == SDL_EVENT_DROP_FILE && e->drop.data) add_path(e->drop.data);
    d.state.x = (int)e->drop.x;
    d.state.y = (int)e->drop.y;
    d.state.offered = d.state.action = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    d.state.flags |= DRAG_OVER;
    if (e->type == SDL_EVENT_DROP_COMPLETE) {
        // Also how SDL says that a drag left without letting go.
        d.ready = true;
        d.state.flags = d.data_len ? d.state.flags | DRAG_DROPPED : 0;
    }
    changed();
}
