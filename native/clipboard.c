#define _GNU_SOURCE
#include "clipboard.h"
#include "seat.h"
#include "xwayland.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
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

#define MIME_LIMIT 256
#define ALL_ACTIONS (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | \
                     WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE | \
                     WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

typedef struct {
    struct wl_array mimes; // char *
    struct wl_list dnd_offers; // DragOffer.source_link
    uint32_t actions;
    bool used, has_actions;
    bool control; // a data-control source, whose events are numbered differently
    uint32_t told; // the action its drag last heard of
    Resource *resource; // NULL for an X client's drag
} Source;

typedef struct {
    struct wl_list source_link;
    Resource *resource;
    Source *source;
    uint32_t source_actions, actions, preferred, action;
    bool accepted, dropped, finished, action_sent, needs_action;
} DragOffer;

// What Vampire itself put on the clipboard. Threads that are still sending it hold it too.
typedef struct { SDL_AtomicInt holders; char mime[32]; void *data; size_t size; } Own;
typedef struct { Own *own; int fd; SDL_AtomicInt *waiting; } Feed;

// What is still being written to each client. A reader that does not read holds its thread for a while.
enum { FEEDS = 8, FEEDERS = 32 };
static struct {
    Client *client;
    SDL_AtomicInt waiting;
} feeders[FEEDERS];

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

static struct {
    const DragHost *host;
    bool active, needs_enter, is_touch;
    bool to_x;     // over an X window, which xdnd.c speaks to
    bool x_pending; // and no action has been proposed to it yet
    bool released; // an X client's drag whose button is up, waiting for it to drop
    int32_t touch_id;
    uint32_t button, x_preferred;
    int x, y, lx, ly; // host coords (icon), target surface-local coords
    Client *origin_client;
    Resource *origin, *icon, *focus, *device;
    Source *source;
    DragOffer *offer;
    struct wl_listener origin_destroy, icon_destroy, focus_destroy;
} drag;

static Source x_source;   // an X client's drag
static Source *dropped_x; // a Wayland source dropped on an X window, which has yet to finish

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

static bool from_x(const Source *s) { return s == &x_source; }

// What a drag's source is told, and asked. An X client hears through xdnd.c, in its own terms.
static void source_deliver(Source *s, const char *mime, int fd, Client *reader) {
    if (from_x(s)) x_drag_receive(mime, fd, reader);
    else source_send(s->resource, mime, fd);
}
static void source_target(Source *s, const char *mime) {
    if (!from_x(s)) wl_data_source_send_target(s->resource, mime);
}
static bool source_speaks(const Source *s, int since) {
    return !from_x(s) && wl_resource_get_version(s->resource) >= since;
}
static void source_action(Source *s, uint32_t action) {
    s->told = action;
    if (source_speaks(s, WL_DATA_SOURCE_ACTION_SINCE_VERSION)) wl_data_source_send_action(s->resource, action);
}
static void source_finished(Source *s, uint32_t action) {
    if (from_x(s)) x_drag_finished(true, action);
    else if (source_speaks(s, WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION))
        wl_data_source_send_dnd_finished(s->resource);
}
static void source_failed(Source *s) {
    if (from_x(s)) x_drag_finished(false, 0);
    else source_cancel(s->resource);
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
    SDL_AddAtomicInt(f->waiting, -1);
    drop_own(f->own);
    free(f);
    return 0;
}

// The count of what a client has waiting, or NULL if it may not have more.
static SDL_AtomicInt *feeding(Client *client) {
    int idle = -1;
    for (int i = 0; i < FEEDERS; i++) {
        int n = SDL_GetAtomicInt(&feeders[i].waiting);
        if (!n) idle = i;
        else if (feeders[i].client == client) return n < FEEDS ? &feeders[i].waiting : NULL;
    }
    if (idle < 0) return NULL;
    feeders[idle].client = client;
    return &feeders[idle].waiting;
}

// Takes over fd.
static void pour(Own *own, int fd, Client *reader) {
    SDL_AtomicInt *waiting = fd >= 0 ? feeding(reader) : NULL;
    Feed *f = waiting ? malloc(sizeof *f) : NULL;
    if (f) {
        *f = (Feed){own, fd, waiting};
        SDL_AtomicIncRef(&own->holders);
        SDL_AddAtomicInt(waiting, 1);
        SDL_Thread *t = SDL_CreateThread(feed, "clipboard", f);
        if (t) { SDL_DetachThread(t); return; }
        SDL_AddAtomicInt(waiting, -1);
        drop_own(own);
        free(f);
    }
    if (fd >= 0) close(fd);
}

static void own_send(Own *own, const char *mime, int fd, Client *reader) {
    if (!strcmp(mime, own->mime)) pour(own, fcntl(fd, F_DUPFD_CLOEXEC, 0), reader);
}

void clipboard_feed(int fd, void *data, size_t size, Client *reader) {
    Own *own = calloc(1, sizeof *own);
    if (!own) {
        SDL_free(data);
        close(fd);
        return;
    }
    SDL_SetAtomicInt(&own->holders, 1);
    own->data = data;
    own->size = size;
    pour(own, fd, reader);
    drop_own(own);
}

static void *selected(void) { return clip.selection ? (void *)clip.selection : clip.own; }

static void offer_receive(Client *client, Resource *r, const char *mime, int32_t fd) {
    void *source = wl_resource_get_user_data(r);
    if (source && source == clip.own) own_send(clip.own, mime, fd, client);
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
    if (source->mimes.size / sizeof(char *) >= MIME_LIMIT) return;
    char *copy = strdup(mime);
    char **slot = copy ? wl_array_add(&source->mimes, sizeof *slot) : NULL;
    if (!slot) { free(copy); wl_client_post_no_memory(client); return; }
    *slot = copy;
}

static void clear_mimes(Source *source) {
    char **mime;
    wl_array_for_each(mime, &source->mimes) free(*mime);
    source->mimes.size = 0;
}

static void source_set_actions(Client *client, Resource *r, uint32_t actions) {
    Source *source = wl_resource_get_user_data(r);
    if (actions & ~ALL_ACTIONS)
        wl_resource_post_error(r, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "invalid actions");
    else if (source->used || source->has_actions)
        wl_resource_post_error(r, WL_DATA_SOURCE_ERROR_INVALID_SOURCE, "actions already fixed");
    else {
        source->actions = actions;
        source->has_actions = true;
    }
}

static const struct wl_data_source_interface source_impl = {
    source_offer, destroy_request, source_set_actions,
};

static void detach_offer(DragOffer *o) {
    if (!o->source) return;
    wl_list_remove(&o->source_link);
    wl_list_init(&o->source_link);
    o->source = NULL;
}

static void apply_action(DragOffer *o, uint32_t chosen) {
    bool changed = !o->action_sent || chosen != o->action;
    o->action = chosen;
    o->action_sent = true;
    o->needs_action = false;
    if (!changed) return;
    if (wl_resource_get_version(o->resource) >= WL_DATA_OFFER_ACTION_SINCE_VERSION)
        wl_data_offer_send_action(o->resource, chosen);
    if (!o->source) return;
    source_action(o->source, chosen);
    if (from_x(o->source)) x_drag_status(o->accepted, chosen);
}

static void dnd_offer_accept(Client *client, Resource *r, uint32_t serial, const char *mime) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (o->finished) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_OFFER, "offer already finished");
        return;
    }
    if ((!drag.active || drag.offer != o) && !o->dropped) return;
    o->accepted = mime != NULL;
    if (!o->source) return;
    source_target(o->source, mime);
    if (from_x(o->source)) x_drag_status(o->accepted, o->action);
}

static void dnd_offer_receive(Client *client, Resource *r, const char *mime, int32_t fd) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (o->finished) {
        close(fd);
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_OFFER, "offer already finished");
        return;
    }
    if (o->source) source_deliver(o->source, mime, fd, client);
    close(fd);
}

static void dnd_offer_finish(Client *client, Resource *r) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (o->finished || !o->dropped || !o->accepted ||
        o->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE ||
        o->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_FINISH, "invalid finish");
        return;
    }
    o->finished = true;
    Source *source = o->source;
    if (source) {
        detach_offer(o);
        source_finished(source, o->action);
    }
}

static void dnd_offer_set_actions(Client *client, Resource *r, uint32_t actions, uint32_t preferred) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (o->finished) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_OFFER, "offer already finished");
        return;
    }
    if (actions & ~ALL_ACTIONS) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK, "invalid actions");
        return;
    }
    if ((preferred & ~ALL_ACTIONS) || (preferred & (preferred - 1))) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_ACTION, "invalid preferred action");
        return;
    }
    if (o->dropped) {
        if (o->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
            if (preferred == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK ||
                (preferred && !(preferred & o->source_actions))) {
                wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_ACTION, "preferred action unsupported");
                return;
            }
            o->actions = actions;
            o->preferred = preferred;
            uint32_t avail = o->source_actions & actions;
            uint32_t chosen = (preferred && (avail & preferred)) ? preferred
                            : (avail & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
                            : (avail & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                            : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
            apply_action(o, chosen);
        }
        return;
    }
    o->actions = actions;
    o->preferred = preferred;
    if (drag.active && drag.offer == o) {
        o->needs_action = true;
        if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
    }
}

static const struct wl_data_offer_interface dnd_offer_impl = {
    dnd_offer_accept, dnd_offer_receive, destroy_request, dnd_offer_finish, dnd_offer_set_actions,
};

static void dnd_offer_destroyed(Resource *r) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (drag.active && drag.offer == o) drag.offer = NULL;
    Source *source = o->source;
    if (source) {
        detach_offer(o);
        if (o->dropped && !o->finished) {
            if (wl_resource_get_version(r) < 3) source_finished(source, o->action);
            else source_failed(source);
        }
    }
    free(o);
}

static void end_drag(bool send_leave) {
    if (!drag.active) return;
    drag.active = false;
    drag.needs_enter = false;
    if (send_leave && drag.focus && drag.device) wl_data_device_send_leave(drag.device);
    if (send_leave && drag.to_x) x_drag_leave();
    if (drag.focus) wl_list_remove(&drag.focus_destroy.link);
    if (drag.origin) wl_list_remove(&drag.origin_destroy.link);
    if (drag.icon) {
        wl_list_remove(&drag.icon_destroy.link);
        if (drag.host && drag.host->release_icon) drag.host->release_icon(drag.icon);
    }
    if (drag.offer) detach_offer(drag.offer);
    // An X client holds its buttons, and lets them go itself.
    if (!drag.is_touch && !from_x(drag.source)) seat_clear_buttons();
    drag.focus = drag.device = drag.origin = drag.icon = NULL;
    drag.source = NULL;
    drag.origin_client = NULL;
    drag.offer = NULL;
    drag.to_x = drag.x_pending = drag.released = false;
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
}

static void leave_drag_focus(void);

static void drag_focus_gone(struct wl_listener *listener, void *data) {
    // An X client's drag goes on, over whatever is there now.
    if (from_x(drag.source)) {
        leave_drag_focus();
        return;
    }
    wl_list_remove(&drag.focus_destroy.link);
    drag.focus = NULL;
    Resource *dev = drag.device;
    Source *src = drag.source;
    drag.device = NULL;
    if (dev) wl_data_device_send_leave(dev);
    end_drag(true);
    if (src) source_failed(src);
}

static void drag_origin_gone(struct wl_listener *listener, void *data) {
    wl_list_remove(&drag.origin_destroy.link);
    drag.origin = NULL;
    clipboard_drag_cancel();
}

static void drag_icon_gone(struct wl_listener *listener, void *data) {
    wl_list_remove(&drag.icon_destroy.link);
    drag.icon = NULL;
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
}

static void device_destroyed(Resource *r) {
    wl_list_remove(wl_resource_get_link(r));
    if (drag.active && drag.device == r) {
        Source *src = drag.source;
        drag.device = NULL;
        if (from_x(src)) {
            leave_drag_focus();
            return;
        }
        end_drag(false);
        if (src) source_failed(src);
    }
}

static void source_destroyed(Resource *r) {
    Source *source = wl_resource_get_user_data(r);
    DragOffer *o, *next;
    wl_list_for_each_safe(o, next, &source->dnd_offers, source_link) detach_offer(o);
    if (drag.active && drag.source == source) {
        drag.source = NULL;
        end_drag(true);
    }
    if (dropped_x == source) {
        dropped_x = NULL;
        x_drag_leave();
    }
    if (clip.selection == r) {
        clip.selection = NULL;
        announce();
    }
    clear_mimes(source);
    wl_array_release(&source->mimes);
    free(source);
}

static void begin_drag(Source *source, Resource *origin, bool is_touch, int32_t touch_id, uint32_t button) {
    drag.active = true;
    drag.needs_enter = true;
    drag.is_touch = is_touch;
    drag.touch_id = touch_id;
    drag.button = button;
    drag.origin_client = wl_resource_get_client(origin);
    drag.source = source;
    drag.origin = origin;
    if (source) source->told = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    drag.origin_destroy.notify = drag_origin_gone;
    wl_resource_add_destroy_listener(origin, &drag.origin_destroy);
}

static void start_drag(Client *client, Resource *r, Resource *source_resource,
                       Resource *origin, Resource *icon, uint32_t serial) {
    if (source_resource) {
        Source *source = wl_resource_get_user_data(source_resource);
        if (source->used) {
            wl_resource_post_error(r, WL_DATA_DEVICE_ERROR_USED_SOURCE, "source already used");
            return;
        }
    }
    if (icon && drag.host && drag.host->claim_icon && !drag.host->claim_icon(icon, false)) {
        wl_resource_post_error(r, WL_DATA_DEVICE_ERROR_ROLE, "icon surface already has a role");
        return;
    }
    bool is_touch = false;
    int32_t touch_id = -1;
    uint32_t button = 0;
    if (drag.released) clipboard_drag_cancel();
    if (drag.active || !seat_validate_drag(client, origin, serial, &is_touch, &touch_id, &button)) {
        if (source_resource) {
            ((Source *)wl_resource_get_user_data(source_resource))->used = true;
            wl_data_source_send_cancelled(source_resource);
        }
        return;
    }
    if (icon && drag.host && drag.host->claim_icon) drag.host->claim_icon(icon, true);
    Source *source = source_resource ? wl_resource_get_user_data(source_resource) : NULL;
    if (source) source->used = true;
    // A drop an X window never finished has had its time.
    if (dropped_x) {
        Source *stale = dropped_x;
        dropped_x = NULL;
        x_drag_leave();
        source_failed(stale);
    }
    begin_drag(source, origin, is_touch, touch_id, button);
    drag.icon = icon;
    if (icon) {
        drag.icon_destroy.notify = drag_icon_gone;
        wl_resource_add_destroy_listener(icon, &drag.icon_destroy);
    }
    if (is_touch) seat_touch_cancel();
    else seat_end_pointer_grab();
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
}

static Resource *device_for(Client *client) {
    Resource *d;
    wl_resource_for_each(d, &clip.devices)
        if (wl_resource_get_client(d) == client) return d;
    return NULL;
}

static uint32_t effective_source_actions(const Source *source) {
    if (!from_x(source) && !source_speaks(source, WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION))
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    return source->actions;
}

static void leave_drag_focus(void) {
    if (!drag.focus) return;
    if (drag.device) wl_data_device_send_leave(drag.device);
    if (drag.to_x) x_drag_leave();
    drag.to_x = drag.x_pending = false;
    wl_list_remove(&drag.focus_destroy.link);
    drag.focus = NULL;
    drag.device = NULL;
    if (drag.offer) {
        detach_offer(drag.offer);
        drag.offer = NULL;
    }
    if (drag.source) {
        source_target(drag.source, NULL);
        if (drag.source->told != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE)
            source_action(drag.source, WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
        if (from_x(drag.source)) x_drag_status(false, 0);
    }
}

void clipboard_drag_host(const DragHost *host) { drag.host = host; }
bool clipboard_dragging(void) { return drag.active && !drag.released; }
bool clipboard_drag_from_x(void) { return drag.active && from_x(drag.source); }
bool clipboard_drag_needs_enter(void) { return drag.active && drag.needs_enter; }
bool clipboard_drag_is_touch(void) { return drag.active && drag.is_touch; }
int32_t clipboard_drag_touch_id(void) { return drag.touch_id; }
uint32_t clipboard_drag_button(void) { return drag.button; }
bool clipboard_drag_has_icon(void) { return drag.active && drag.icon != NULL; }

Resource *clipboard_drag_icon(int *x, int *y) {
    if (!drag.active || !drag.icon) return NULL;
    *x = drag.x;
    *y = drag.y;
    return drag.icon;
}

bool clipboard_drag_offer_info(bool only_pending, uint32_t *src, uint32_t *dst, uint32_t *pref) {
    if (drag.active && drag.to_x) {
        if (only_pending && !drag.x_pending) return false;
        *src = effective_source_actions(drag.source);
        *dst = ALL_ACTIONS;
        *pref = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        return true;
    }
    if (!drag.active || !drag.offer) return false;
    if (only_pending ? !drag.offer->needs_action : (!drag.offer->action_sent && !drag.offer->needs_action))
        return false;
    *src = drag.offer->source_actions;
    *dst = drag.offer->actions;
    // An X source says which action it wants, which its user picked with the keys.
    *pref = from_x(drag.source) ? drag.x_preferred : drag.offer->preferred;
    return true;
}

void clipboard_drag_set_action(uint32_t action) {
    if (drag.active && drag.to_x) {
        drag.x_pending = false;
        x_drag_action(action);
    } else if (drag.active && drag.offer) apply_action(drag.offer, action);
}

static void watch_focus(Resource *surface, wl_fixed_t lx, wl_fixed_t ly) {
    drag.focus = surface;
    drag.lx = lx;
    drag.ly = ly;
    drag.focus_destroy.notify = drag_focus_gone;
    wl_resource_add_destroy_listener(surface, &drag.focus_destroy);
}

void clipboard_drag_motion(Resource *surface, int sx, int sy, wl_fixed_t lx, wl_fixed_t ly) {
    if (!drag.active || drag.released) return;
    drag.x = sx;
    drag.y = sy;
    drag.needs_enter = false;
    bool to_x = surface && x_client(wl_resource_get_client(surface));
    if (from_x(drag.source)) {
        // X finds its own windows. The rest is offered once the source has said what it carries and
        // what it would do with it.
        x_drag_over(to_x ? vp_x_xid(surface) : 0);
        if (to_x || !x_source.mimes.size || !x_source.actions) surface = NULL;
    }
    // NULL source is a client-internal drag: deliver only to the initiating client.
    if (surface && !drag.source && wl_resource_get_client(surface) != drag.origin_client)
        surface = NULL;
    if (surface == drag.focus) {
        if (surface && (lx != drag.lx || ly != drag.ly)) {
            drag.lx = lx;
            drag.ly = ly;
            if (drag.to_x) x_drag_motion(wl_fixed_to_int(lx), wl_fixed_to_int(ly));
            else if (drag.device) wl_data_device_send_motion(drag.device, seat_now(), lx, ly);
        }
        return;
    }
    leave_drag_focus();
    if (!surface) return;
    if (to_x && drag.source) {
        watch_focus(surface, lx, ly);
        drag.to_x = drag.x_pending = true;
        x_drag_enter(vp_x_xid(surface), wl_fixed_to_int(lx), wl_fixed_to_int(ly),
                     effective_source_actions(drag.source), drag.source->mimes.data,
                     drag.source->mimes.size / sizeof(char *));
        return;
    }
    Client *target_client = wl_resource_get_client(surface);
    Resource *dev = device_for(target_client);
    if (!dev) return;
    DragOffer *o = NULL;
    Resource *offer_res = NULL;
    if (drag.source) {
        o = calloc(1, sizeof *o);
        offer_res = o ? wl_resource_create(target_client, &wl_data_offer_interface,
                                           wl_resource_get_version(dev), 0) : NULL;
        if (!offer_res) { free(o); wl_client_post_no_memory(target_client); return; }
        Source *src = drag.source;
        o->resource = offer_res;
        o->source = drag.source;
        o->source_actions = effective_source_actions(drag.source);
        wl_list_insert(&src->dnd_offers, &o->source_link);
        wl_resource_set_implementation(offer_res, &dnd_offer_impl, o, dnd_offer_destroyed);
        wl_data_device_send_data_offer(dev, offer_res);
        char **mime;
        wl_array_for_each(mime, &src->mimes) wl_data_offer_send_offer(offer_res, *mime);
        if (wl_resource_get_version(offer_res) >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION)
            wl_data_offer_send_source_actions(offer_res, o->source_actions);
    }
    watch_focus(surface, lx, ly);
    drag.device = dev;
    drag.offer = o;
    wl_data_device_send_enter(dev, seat_next_serial(), surface,
                              lx, ly, offer_res);
    if (o && wl_resource_get_version(offer_res) < WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        o->actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        o->preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        o->needs_action = true;
    }
}

void clipboard_drag_drop(void) {
    if (!drag.active || drag.released) return;
    if (from_x(drag.source)) {
        // The button went up. The X client decides what that means, and says so.
        if (drag.offer) drag.released = true;
        else end_drag(false);
        x_drag_released();
        return;
    }
    if (!drag.source) {
        if (drag.focus && drag.device) wl_data_device_send_drop(drag.device);
        end_drag(false);
        return;
    }
    Source *src = drag.source;
    if (drag.to_x) {
        dropped_x = src;
        end_drag(false);
        x_drag_drop();
        return;
    }
    bool accept = false;
    if (drag.focus && drag.device && drag.offer) {
        accept = drag.offer->accepted && drag.offer->action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }
    if (accept) {
        DragOffer *o = drag.offer;
        o->dropped = true;
        wl_data_device_send_drop(drag.device);
        if (source_speaks(src, WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION))
            wl_data_source_send_dnd_drop_performed(src->resource);
        drag.offer = NULL;
        end_drag(false);
    } else {
        end_drag(true);
        source_failed(src);
    }
}

// Offers of an X drag that is over, which its source can no longer serve.
static void forget_x_offers(void) {
    DragOffer *o, *next;
    wl_list_for_each_safe(o, next, &x_source.dnd_offers, source_link) detach_offer(o);
    clear_mimes(&x_source);
    x_source.actions = 0;
    drag.x_preferred = 0;
}

void clipboard_drag_cancel(void) {
    if (!drag.active) return;
    Source *src = drag.source;
    if (from_x(src)) {
        bool held = !drag.released && drag.origin;
        end_drag(true);
        forget_x_offers();
        x_drag_abort();
        // Only the source can end its drag, and every toolkit takes Escape for that.
        if (held && seat_keys_to(x_client)) {
            seat_key(KEY_ESC, true);
            seat_key(KEY_ESC, false);
        }
        return;
    }
    end_drag(true);
    if (src) source_failed(src);
}

void clipboard_x_status(bool accepted, uint32_t action) {
    Source *source = drag.to_x ? drag.source : dropped_x;
    if (!source) return;
    if (!accepted) action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    char **mime = source->mimes.data;
    source_target(source, accepted && source->mimes.size ? *mime : NULL);
    source_action(source, action);
}

void clipboard_x_performed(void) {
    if (dropped_x && source_speaks(dropped_x, WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION))
        wl_data_source_send_dnd_drop_performed(dropped_x->resource);
}

void clipboard_x_finished(bool done, uint32_t action) {
    Source *source = dropped_x;
    if (!source) return;
    dropped_x = NULL;
    if (!done) {
        source_failed(source);
        return;
    }
    // Only a drop that was to ask hears what came of it, and never that it is still to be asked.
    if (source->told == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
        if (action != WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
            action = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        source_action(source, action);
    }
    source_finished(source, action);
}

bool clipboard_drag_send(const char *mime, int fd) {
    Source *source = drag.to_x ? drag.source : dropped_x;
    if (!source) return false;
    source_send(source->resource, mime, fd);
    return true;
}

bool clipboard_x_start(void) {
    Resource *origin;
    bool is_touch;
    int32_t touch_id;
    uint32_t button;
    if (drag.released) clipboard_drag_cancel();
    if (drag.active || !seat_held(x_client, &origin, &is_touch, &touch_id, &button)) return false;
    forget_x_offers();
    begin_drag(&x_source, origin, is_touch, touch_id, button);
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
    return true;
}

void clipboard_x_types(const char *const *mimes, int count) {
    if (!clipboard_drag_from_x()) return;
    leave_drag_focus();
    clear_mimes(&x_source);
    for (int i = 0; i < count; i++) {
        char *copy = strdup(mimes[i]);
        char **slot = copy ? wl_array_add(&x_source.mimes, sizeof *slot) : NULL;
        if (slot) *slot = copy;
        else free(copy);
    }
    drag.needs_enter = true;
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
}

void clipboard_x_actions(uint32_t actions, uint32_t preferred) {
    if (!clipboard_drag_from_x() || (actions == x_source.actions && preferred == drag.x_preferred)) return;
    if (!x_source.actions) drag.needs_enter = true;
    x_source.actions = actions;
    drag.x_preferred = preferred;
    DragOffer *o = drag.offer;
    if (o) {
        o->source_actions = actions;
        if (wl_resource_get_version(o->resource) >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION)
            wl_data_offer_send_source_actions(o->resource, actions);
        o->needs_action = true;
    }
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
}

void clipboard_x_leave(void) {
    if (!clipboard_drag_from_x()) return;
    leave_drag_focus();
    clear_mimes(&x_source);
    x_source.actions = 0;
    drag.x_preferred = 0;
}

void clipboard_x_drop(void) {
    DragOffer *o = drag.offer;
    if (!clipboard_drag_from_x() || !drag.device || !o || !o->accepted ||
        o->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE) {
        if (clipboard_drag_from_x()) end_drag(true);
        x_drag_finished(false, 0);
        return;
    }
    o->dropped = true;
    wl_data_device_send_drop(drag.device);
    drag.offer = NULL;
    end_drag(false);
}

void clipboard_x_gone(void) {
    if (clipboard_drag_from_x()) end_drag(true);
    forget_x_offers();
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
    wl_list_init(&source->dnd_offers);
    source->resource = r;
    wl_resource_set_implementation(r, &source_impl, source, source_destroyed);
}

static void get_data_device(Client *client, Resource *manager, uint32_t id, Resource *seat) {
    Resource *r = wl_resource_create(client, &wl_data_device_interface,
                                     wl_resource_get_version(manager), id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &device_impl, NULL, device_destroyed);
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
    wl_list_init(&source->dnd_offers);
    source->control = true;
    source->resource = r;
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
    wl_array_init(&x_source.mimes);
    wl_list_init(&x_source.dnd_offers);
    clip.ext = wl_global_create(display, &ext_data_control_manager_v1_interface, 1,
                                (void *)&ext_data_control_manager_v1_interface, bind_control);
    clip.wlr = wl_global_create(display, &zwlr_data_control_manager_v1_interface, 1,
                                (void *)&zwlr_data_control_manager_v1_interface, bind_control);
    clip.global = wl_global_create(display, &wl_data_device_manager_interface, 3,
                                   NULL, bind_manager);
    return clip.global && clip.ext && clip.wlr;
}

void clipboard_finish(void) {
    end_drag(false);
    forget_x_offers();
    wl_array_release(&x_source.mimes);
    dropped_x = NULL;
    clipboard_focus(NULL);
    drop_own(clip.own);
    if (clip.global) wl_global_destroy(clip.global);
    if (clip.ext) wl_global_destroy(clip.ext);
    if (clip.wlr) wl_global_destroy(clip.wlr);
    memset(&clip, 0, sizeof clip);
    memset(&drag, 0, sizeof drag);
}
