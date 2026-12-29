#define _GNU_SOURCE
#include "clipboard.h"
#include "xwayland.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include "generated/ext-data-control.h"
#include "generated/ext-data-control.c"
#include "generated/wlr-data-control.h"
#include "generated/wlr-data-control.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct wl_resource Resource;
typedef struct wl_client Client;

typedef struct {
    struct wl_array mimes; // char *
    bool used, has_actions;
    bool control; // a data-control source, whose events are numbered differently
} Source;

// What Vampire itself put on the clipboard. Threads that are still sending it hold it too.
typedef struct { SDL_AtomicInt holders; char mime[32]; void *data; size_t size; } Own;
typedef struct { Own *own; int fd; } Feed;

static struct {
    struct wl_global *global, *ext, *wlr;
    struct wl_list devices;
    // Data-control clients (wl-copy, wl-paste, clipboard managers) need no focus.
    struct wl_list controls, control_offers;
    // Offers for the current selection held by the focused client. An offer's
    // user data is the source, the Own, or NULL once the offer is stale.
    struct wl_list offers;
    Resource *selection; // wl_data_source. At most one of this and own is set.
    Own *own;
    Resource *focus;     // wl_surface
    struct wl_listener focus_destroy;
} clip;

static bool focused(Client *client) {
    return clip.focus && wl_resource_get_client(clip.focus) == client;
}

static void destroy_request(Client *client, Resource *r) { wl_resource_destroy(r); }
static void unlink_resource(Resource *r) { wl_list_remove(wl_resource_get_link(r)); }

static void invalidate(struct wl_list *offers) {
    Resource *o, *next;
    wl_resource_for_each_safe(o, next, offers) {
        wl_resource_set_user_data(o, NULL);
        wl_list_remove(wl_resource_get_link(o));
        wl_list_init(wl_resource_get_link(o));
    }
}

static void invalidate_offers(void) { invalidate(&clip.offers); }

static void source_send(Resource *source, const char *mime, int fd) {
    if (((Source *)wl_resource_get_user_data(source))->control)
        wl_resource_post_event(source, EXT_DATA_CONTROL_SOURCE_V1_SEND, mime, fd);
    else wl_data_source_send_send(source, mime, fd);
}

static void source_cancel(Resource *source) {
    if (((Source *)wl_resource_get_user_data(source))->control)
        wl_resource_post_event(source, EXT_DATA_CONTROL_SOURCE_V1_CANCELLED);
    else wl_data_source_send_cancelled(source);
}

static void offer_accept(Client *client, Resource *r, uint32_t serial, const char *mime) {}

static void drop_own(Own *own) {
    if (!own || !SDL_AtomicDecRef(&own->holders)) return;
    SDL_free(own->data);
    free(own);
}

// The reader may be slow or stuck, so it gets a thread and a deadline between reads.
static int feed(void *data) {
    Feed *f = data;
    sigset_t pipe;
    sigemptyset(&pipe);
    sigaddset(&pipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe, NULL); // a reader that leaves early is not our problem
    fcntl(f->fd, F_SETFL, fcntl(f->fd, F_GETFL) | O_NONBLOCK);
    for (size_t at = 0; at < f->own->size;) {
        struct pollfd ready = {f->fd, POLLOUT, 0};
        int n = poll(&ready, 1, 10000);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        ssize_t sent = write(f->fd, (const char *)f->own->data + at, f->own->size - at);
        if (sent < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (sent <= 0) break;
        at += (size_t)sent;
    }
    close(f->fd);
    drop_own(f->own);
    free(f);
    return 0;
}

static void own_send(Own *own, const char *mime, int fd) {
    if (strcmp(mime, own->mime)) return;
    Feed *f = malloc(sizeof *f);
    if (!f) return;
    *f = (Feed){own, fcntl(fd, F_DUPFD_CLOEXEC, 0)};
    SDL_AtomicIncRef(&own->holders);
    SDL_Thread *t = f->fd >= 0 ? SDL_CreateThread(feed, "clipboard", f) : NULL;
    if (t) { SDL_DetachThread(t); return; }
    if (f->fd >= 0) close(f->fd);
    drop_own(own);
    free(f);
}

static void *selected(void) { return clip.selection ? (void *)clip.selection : clip.own; }

static void offer_receive(Client *client, Resource *r, const char *mime, int32_t fd) {
    void *source = wl_resource_get_user_data(r);
    if (source && source == clip.own) own_send(clip.own, mime, fd);
    else if (source) source_send(source, mime, fd);
    close(fd); // libwayland duplicated it
}

static void offer_finish(Client *client, Resource *r) {
    wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_FINISH, "not a drag-and-drop offer");
}

static void offer_set_actions(Client *client, Resource *r, uint32_t actions, uint32_t preferred) {
    wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_OFFER, "not a drag-and-drop offer");
}

static const struct wl_data_offer_interface offer_impl = {
    offer_accept, offer_receive, destroy_request, offer_finish, offer_set_actions,
};

static void send_selection(Resource *device) {
    if (!selected()) {
        wl_data_device_send_selection(device, NULL);
        return;
    }
    Client *client = wl_resource_get_client(device);
    Resource *o = wl_resource_create(client, &wl_data_offer_interface,
                                     wl_resource_get_version(device), 0);
    if (!o) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(o, &offer_impl, selected(), unlink_resource);
    wl_list_insert(&clip.offers, wl_resource_get_link(o));
    wl_data_device_send_data_offer(device, o);
    if (clip.own) wl_data_offer_send_offer(o, clip.own->mime);
    else {
        Source *source = wl_resource_get_user_data(clip.selection);
        char **mime;
        wl_array_for_each(mime, &source->mimes) wl_data_offer_send_offer(o, *mime);
    }
    wl_data_device_send_selection(device, o);
}

// Both data-control protocols share request and event numbering, so one set of code serves them.
typedef struct {
    void (*receive)(Client *, Resource *, const char *, int32_t);
    void (*destroy)(Client *, Resource *);
} ControlOfferImpl;
static const ControlOfferImpl control_offer_impl = {offer_receive, destroy_request};

static bool is_ext(Resource *r) { return !strncmp(wl_resource_get_class(r), "ext_", 4); }

static void send_control(Resource *device) {
    Resource *o = NULL;
    if (selected()) {
        Client *client = wl_resource_get_client(device);
        o = wl_resource_create(client, is_ext(device) ? &ext_data_control_offer_v1_interface
                                           : &zwlr_data_control_offer_v1_interface, 1, 0);
        if (!o) { wl_client_post_no_memory(client); return; }
        wl_resource_set_implementation(o, &control_offer_impl, selected(), unlink_resource);
        wl_list_insert(&clip.control_offers, wl_resource_get_link(o));
        wl_resource_post_event(device, EXT_DATA_CONTROL_DEVICE_V1_DATA_OFFER, o);
        if (clip.own) wl_resource_post_event(o, EXT_DATA_CONTROL_OFFER_V1_OFFER, clip.own->mime);
        else {
            Source *source = wl_resource_get_user_data(clip.selection);
            char **mime;
            wl_array_for_each(mime, &source->mimes)
                wl_resource_post_event(o, EXT_DATA_CONTROL_OFFER_V1_OFFER, *mime);
        }
    }
    wl_resource_post_event(device, EXT_DATA_CONTROL_DEVICE_V1_SELECTION, o);
}

static void send_to_focus(void) {
    Resource *d;
    wl_resource_for_each(d, &clip.devices)
        if (focused(wl_resource_get_client(d))) send_selection(d);
}

// Whether plain text is copied. Sends it to fd as well, unless that is -1.
bool clipboard_text(int fd) {
    if (!clip.selection) return false;
    Source *source = wl_resource_get_user_data(clip.selection);
    char **mime;
    wl_array_for_each(mime, &source->mimes) {
        if (!strcasecmp(*mime, "text/plain;charset=utf-8") || !strcmp(*mime, "text/plain") ||
            !strcmp(*mime, "UTF8_STRING")) {
            if (fd >= 0) source_send(clip.selection, *mime, fd);
            return true;
        }
    }
    return false;
}

// The selection changed: stale offers go quiet and everyone entitled hears of the new one.
static void announce(void) {
    x_selection();
    invalidate_offers();
    invalidate(&clip.control_offers);
    send_to_focus();
    Resource *d;
    wl_resource_for_each(d, &clip.controls) send_control(d);
}

static void source_offer(Client *client, Resource *r, const char *mime) {
    Source *source = wl_resource_get_user_data(r);
    if (source->control && source->used) {
        wl_resource_post_error(r, EXT_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER, "offer after set_selection");
        return;
    }
    char *copy = strdup(mime);
    char **slot = copy ? wl_array_add(&source->mimes, sizeof *slot) : NULL;
    if (!slot) { free(copy); wl_client_post_no_memory(client); return; }
    *slot = copy;
}

static void source_set_actions(Client *client, Resource *r, uint32_t actions) {
    Source *source = wl_resource_get_user_data(r);
    uint32_t all = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
                   WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE |
                   WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
    if (actions & ~all)
        wl_resource_post_error(r, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "invalid actions");
    else if (source->used || source->has_actions)
        wl_resource_post_error(r, WL_DATA_SOURCE_ERROR_INVALID_SOURCE, "actions already fixed");
    else
        source->has_actions = true;
}

static const struct wl_data_source_interface source_impl = {
    source_offer, destroy_request, source_set_actions,
};

static void source_destroyed(Resource *r) {
    Source *source = wl_resource_get_user_data(r);
    if (clip.selection == r) {
        clip.selection = NULL;
        announce();
    }
    char **mime;
    wl_array_for_each(mime, &source->mimes) free(*mime);
    wl_array_release(&source->mimes);
    free(source);
}

// Drag and drop is not supported: the drag ends as soon as it starts.
static void start_drag(Client *client, Resource *r, Resource *source_resource,
                       Resource *origin, Resource *icon, uint32_t serial) {
    if (!source_resource) return;
    Source *source = wl_resource_get_user_data(source_resource);
    if (source->used) {
        wl_resource_post_error(r, WL_DATA_DEVICE_ERROR_USED_SOURCE, "source already used");
        return;
    }
    source->used = true;
    wl_data_source_send_cancelled(source_resource);
}

static void replace_selection(Resource *source) {
    Resource *old = clip.selection;
    clip.selection = source;
    if (old) source_cancel(old);
    drop_own(clip.own); // offers of it go stale in announce, before anyone can ask
    clip.own = NULL;
    announce();
}

void clipboard_offer(const char *mime, void *data, size_t size) {
    Own *own = clip.global ? calloc(1, sizeof *own) : NULL;
    if (!own) { SDL_free(data); return; }
    SDL_SetAtomicInt(&own->holders, 1);
    snprintf(own->mime, sizeof own->mime, "%s", mime);
    own->data = data;
    own->size = size;
    Resource *old = clip.selection;
    clip.selection = NULL;
    if (old) source_cancel(old);
    drop_own(clip.own);
    clip.own = own;
    announce();
}

// Only the focused client may set the selection, so the serial is not checked.
static void set_selection(Client *client, Resource *r, Resource *source_resource, uint32_t serial) {
    Source *source = source_resource ? wl_resource_get_user_data(source_resource) : NULL;
    if (source) {
        if (source->used) {
            wl_resource_post_error(r, WL_DATA_DEVICE_ERROR_USED_SOURCE, "source already used");
            return;
        }
        if (source->has_actions) {
            wl_resource_post_error(source_resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                                   "drag-and-drop source used as selection");
            return;
        }
        source->used = true;
    }
    if (!focused(client)) {
        if (source_resource) wl_data_source_send_cancelled(source_resource);
        return;
    }
    replace_selection(source_resource);
}

static const struct wl_data_device_interface device_impl = {
    start_drag, set_selection, destroy_request,
};

static void create_data_source(Client *client, Resource *manager, uint32_t id) {
    Source *source = calloc(1, sizeof *source);
    Resource *r = source ? wl_resource_create(client, &wl_data_source_interface,
                                              wl_resource_get_version(manager), id) : NULL;
    if (!r) { free(source); wl_client_post_no_memory(client); return; }
    wl_array_init(&source->mimes);
    wl_resource_set_implementation(r, &source_impl, source, source_destroyed);
}

static void get_data_device(Client *client, Resource *manager, uint32_t id, Resource *seat) {
    Resource *r = wl_resource_create(client, &wl_data_device_interface,
                                     wl_resource_get_version(manager), id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &device_impl, NULL, unlink_resource);
    wl_list_insert(&clip.devices, wl_resource_get_link(r));
    if (focused(client)) send_selection(r);
}

static bool claim_source(Resource *device, Resource *source_resource) {
    Source *source = wl_resource_get_user_data(source_resource);
    if (source->used) {
        wl_resource_post_error(device, EXT_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE, "source already used");
        return false;
    }
    return source->used = true;
}

static void control_set_selection(Client *client, Resource *r, Resource *source) {
    if (source && !claim_source(r, source)) return;
    replace_selection(source);
}

// There is no primary selection, so such a source is over at once.
static void control_set_primary(Client *client, Resource *r, Resource *source) {
    if (source && claim_source(r, source)) source_cancel(source);
}

typedef struct {
    void (*offer)(Client *, Resource *, const char *);
    void (*destroy)(Client *, Resource *);
} ControlSourceImpl;
static const ControlSourceImpl control_source_impl = {source_offer, destroy_request};

typedef struct {
    void (*set_selection)(Client *, Resource *, Resource *);
    void (*destroy)(Client *, Resource *);
    void (*set_primary_selection)(Client *, Resource *, Resource *);
} ControlDeviceImpl;
static const ControlDeviceImpl control_device_impl = {control_set_selection, destroy_request, control_set_primary};

static void control_create_source(Client *client, Resource *manager, uint32_t id) {
    Source *source = calloc(1, sizeof *source);
    Resource *r = source ? wl_resource_create(client, is_ext(manager)
        ? &ext_data_control_source_v1_interface : &zwlr_data_control_source_v1_interface, 1, id) : NULL;
    if (!r) { free(source); wl_client_post_no_memory(client); return; }
    wl_array_init(&source->mimes);
    source->control = true;
    wl_resource_set_implementation(r, &control_source_impl, source, source_destroyed);
}

static void control_get_device(Client *client, Resource *manager, uint32_t id, Resource *seat) {
    Resource *r = wl_resource_create(client, is_ext(manager)
        ? &ext_data_control_device_v1_interface : &zwlr_data_control_device_v1_interface, 1, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &control_device_impl, NULL, unlink_resource);
    wl_list_insert(&clip.controls, wl_resource_get_link(r));
    send_control(r);
}

typedef struct {
    void (*create_data_source)(Client *, Resource *, uint32_t);
    void (*get_data_device)(Client *, Resource *, uint32_t, Resource *);
    void (*destroy)(Client *, Resource *);
} ControlManagerImpl;
static const ControlManagerImpl control_manager_impl = {control_create_source, control_get_device, destroy_request};

static void bind_control(Client *client, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(client, data, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &control_manager_impl, NULL, NULL);
}

static const struct wl_data_device_manager_interface manager_impl = {
    .create_data_source = create_data_source,
    .get_data_device = get_data_device,
};

static void bind_manager(Client *client, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(client, &wl_data_device_manager_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &manager_impl, NULL, NULL);
}

static void focus_gone(struct wl_listener *listener, void *data) {
    wl_list_remove(&listener->link);
    clip.focus = NULL;
    invalidate_offers();
}

void clipboard_focus(Resource *surface) {
    if (!clip.global || surface == clip.focus) return;
    bool same_client = surface && focused(wl_resource_get_client(surface));
    if (clip.focus) wl_list_remove(&clip.focus_destroy.link);
    clip.focus = surface;
    if (surface) {
        clip.focus_destroy.notify = focus_gone;
        wl_resource_add_destroy_listener(surface, &clip.focus_destroy);
    }
    if (same_client) return;
    invalidate_offers();
    send_to_focus();
}

bool clipboard_init(struct wl_display *display) {
    wl_list_init(&clip.devices);
    wl_list_init(&clip.offers);
    wl_list_init(&clip.controls);
    wl_list_init(&clip.control_offers);
    clip.ext = wl_global_create(display, &ext_data_control_manager_v1_interface, 1,
                                (void *)&ext_data_control_manager_v1_interface, bind_control);
    clip.wlr = wl_global_create(display, &zwlr_data_control_manager_v1_interface, 1,
                                (void *)&zwlr_data_control_manager_v1_interface, bind_control);
    clip.global = wl_global_create(display, &wl_data_device_manager_interface, 3,
                                   NULL, bind_manager);
    return clip.global && clip.ext && clip.wlr;
}

void clipboard_finish(void) {
    clipboard_focus(NULL);
    drop_own(clip.own);
    if (clip.global) wl_global_destroy(clip.global);
    if (clip.ext) wl_global_destroy(clip.ext);
    if (clip.wlr) wl_global_destroy(clip.wlr);
    memset(&clip, 0, sizeof clip);
}
