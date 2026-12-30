#define _GNU_SOURCE
#include "clipboard.h"
#include "seat.h"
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
} Source;

typedef struct {
    struct wl_list source_link;
    Resource *resource, *source;
    uint32_t source_actions, actions, preferred, action;
    bool accepted, dropped, finished, action_sent, needs_action;
} DragOffer;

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

static struct {
    const DragHost *host;
    bool active, needs_enter, is_touch;
    int32_t touch_id;
    uint32_t button, last_source_action;
    int x, y, lx, ly; // host coords (icon), target surface-local coords
    Client *origin_client;
    Resource *source, *origin, *icon, *focus, *device;
    DragOffer *offer;
    struct wl_listener origin_destroy, icon_destroy, focus_destroy;
} drag;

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
    if (source->mimes.size / sizeof(char *) >= MIME_LIMIT) return;
    char *copy = strdup(mime);
    char **slot = copy ? wl_array_add(&source->mimes, sizeof *slot) : NULL;
    if (!slot) { free(copy); wl_client_post_no_memory(client); return; }
    *slot = copy;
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
    if (o->source && wl_resource_get_version(o->source) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION) {
        wl_data_source_send_action(o->source, chosen);
        if (drag.active && drag.offer == o) drag.last_source_action = chosen;
    }
}

static void dnd_offer_accept(Client *client, Resource *r, uint32_t serial, const char *mime) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (o->finished) {
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_OFFER, "offer already finished");
        return;
    }
    if ((!drag.active || drag.offer != o) && !o->dropped) return;
    o->accepted = mime != NULL;
    if (o->source) wl_data_source_send_target(o->source, mime);
}

static void dnd_offer_receive(Client *client, Resource *r, const char *mime, int32_t fd) {
    DragOffer *o = wl_resource_get_user_data(r);
    if (o->finished) {
        close(fd);
        wl_resource_post_error(r, WL_DATA_OFFER_ERROR_INVALID_OFFER, "offer already finished");
        return;
    }
    if (o->source) source_send(o->source, mime, fd);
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
    if (o->source) {
        if (wl_resource_get_version(o->source) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION)
            wl_data_source_send_dnd_finished(o->source);
        detach_offer(o);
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
    if (o->source) {
        if (o->dropped && !o->finished) {
            if (wl_resource_get_version(r) < 3) {
                if (wl_resource_get_version(o->source) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION)
                    wl_data_source_send_dnd_finished(o->source);
            } else {
                wl_data_source_send_cancelled(o->source);
            }
        }
        detach_offer(o);
    }
    free(o);
}

static void end_drag(bool send_leave) {
    if (!drag.active) return;
    drag.active = false;
    drag.needs_enter = false;
    if (send_leave && drag.focus && drag.device) wl_data_device_send_leave(drag.device);
    if (drag.focus) wl_list_remove(&drag.focus_destroy.link);
    if (drag.origin) wl_list_remove(&drag.origin_destroy.link);
    if (drag.icon) {
        wl_list_remove(&drag.icon_destroy.link);
        if (drag.host && drag.host->release_icon) drag.host->release_icon(drag.icon);
    }
    if (drag.offer) detach_offer(drag.offer);
    drag.focus = drag.device = drag.origin = drag.source = drag.icon = NULL;
    drag.origin_client = NULL;
    drag.offer = NULL;
    drag.last_source_action = 0;
    if (!drag.is_touch) seat_clear_buttons();
    if (drag.host && drag.host->mark_dirty) drag.host->mark_dirty();
}

static void drag_focus_gone(struct wl_listener *listener, void *data) {
    wl_list_remove(&drag.focus_destroy.link);
    drag.focus = NULL;
    Resource *dev = drag.device, *src = drag.source;
    drag.device = NULL;
    if (dev) wl_data_device_send_leave(dev);
    end_drag(false);
    if (src) wl_data_source_send_cancelled(src);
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
        Resource *src = drag.source;
        drag.device = NULL;
        end_drag(false);
        if (src) wl_data_source_send_cancelled(src);
    }
}

static void source_destroyed(Resource *r) {
    Source *source = wl_resource_get_user_data(r);
    DragOffer *o, *next;
    wl_list_for_each_safe(o, next, &source->dnd_offers, source_link) detach_offer(o);
    if (drag.active && drag.source == r) {
        drag.source = NULL;
        end_drag(true);
    }
    if (clip.selection == r) {
        clip.selection = NULL;
        announce();
    }
    char **mime;
    wl_array_for_each(mime, &source->mimes) free(*mime);
    wl_array_release(&source->mimes);
    free(source);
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
    if (drag.active || !seat_validate_drag(client, origin, serial, &is_touch, &touch_id, &button)) {
        if (source_resource) {
            ((Source *)wl_resource_get_user_data(source_resource))->used = true;
            wl_data_source_send_cancelled(source_resource);
        }
        return;
    }
    if (icon && drag.host && drag.host->claim_icon) drag.host->claim_icon(icon, true);
    if (source_resource) ((Source *)wl_resource_get_user_data(source_resource))->used = true;
    drag.active = true;
    drag.needs_enter = true;
    drag.is_touch = is_touch;
    drag.touch_id = touch_id;
    drag.button = button;
    drag.origin_client = client;
    drag.source = source_resource;
    drag.origin = origin;
    drag.icon = icon;
    drag.last_source_action = 0;
    drag.origin_destroy.notify = drag_origin_gone;
    wl_resource_add_destroy_listener(origin, &drag.origin_destroy);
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

static uint32_t effective_source_actions(Resource *source_resource) {
    if (wl_resource_get_version(source_resource) < WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION)
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    return ((Source *)wl_resource_get_user_data(source_resource))->actions;
}

static void leave_drag_focus(void) {
    if (!drag.focus) return;
    if (drag.device) wl_data_device_send_leave(drag.device);
    wl_list_remove(&drag.focus_destroy.link);
    drag.focus = NULL;
    drag.device = NULL;
    if (drag.offer) {
        detach_offer(drag.offer);
        drag.offer = NULL;
    }
    if (drag.source) {
        wl_data_source_send_target(drag.source, NULL);
        if (wl_resource_get_version(drag.source) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION &&
            drag.last_source_action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE) {
            wl_data_source_send_action(drag.source, WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
            drag.last_source_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        }
    }
}

void clipboard_drag_host(const DragHost *host) { drag.host = host; }
bool clipboard_dragging(void) { return drag.active; }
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
    if (!drag.active || !drag.offer) return false;
    if (only_pending ? !drag.offer->needs_action : (!drag.offer->action_sent && !drag.offer->needs_action))
        return false;
    *src = drag.offer->source_actions;
    *dst = drag.offer->actions;
    *pref = drag.offer->preferred;
    return true;
}

void clipboard_drag_set_action(uint32_t action) {
    if (drag.active && drag.offer) apply_action(drag.offer, action);
}

void clipboard_drag_motion(Resource *surface, int sx, int sy, int lx, int ly) {
    if (!drag.active) return;
    drag.x = sx;
    drag.y = sy;
    drag.needs_enter = false;
    // NULL source is a client-internal drag: deliver only to the initiating client.
    if (surface && !drag.source && wl_resource_get_client(surface) != drag.origin_client)
        surface = NULL;
    if (surface == drag.focus) {
        if (surface && drag.device && (lx != drag.lx || ly != drag.ly)) {
            drag.lx = lx;
            drag.ly = ly;
            wl_data_device_send_motion(drag.device, seat_now(), wl_fixed_from_int(lx), wl_fixed_from_int(ly));
        }
        return;
    }
    leave_drag_focus();
    if (!surface) return;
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
        Source *src = wl_resource_get_user_data(drag.source);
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
    drag.focus = surface;
    drag.device = dev;
    drag.offer = o;
    drag.lx = lx;
    drag.ly = ly;
    drag.focus_destroy.notify = drag_focus_gone;
    wl_resource_add_destroy_listener(surface, &drag.focus_destroy);
    wl_data_device_send_enter(dev, seat_next_serial(), surface,
                              wl_fixed_from_int(lx), wl_fixed_from_int(ly), offer_res);
    if (o && wl_resource_get_version(offer_res) < WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        o->actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        o->preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        o->needs_action = true;
    }
}

void clipboard_drag_drop(void) {
    if (!drag.active) return;
    if (!drag.source) {
        if (drag.focus && drag.device) wl_data_device_send_drop(drag.device);
        end_drag(false);
        return;
    }
    bool accept = false;
    if (drag.focus && drag.device && drag.offer) {
        if (wl_resource_get_version(drag.offer->resource) >= 3)
            accept = drag.offer->accepted && drag.offer->action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        else
            accept = drag.offer->action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }
    if (accept) {
        DragOffer *o = drag.offer;
        Resource *src = drag.source;
        o->dropped = true;
        wl_data_device_send_drop(drag.device);
        if (wl_resource_get_version(src) >= WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION)
            wl_data_source_send_dnd_drop_performed(src);
        drag.offer = NULL;
        end_drag(false);
    } else {
        Resource *src = drag.source;
        end_drag(true);
        if (src) wl_data_source_send_cancelled(src);
    }
}

void clipboard_drag_cancel(void) {
    if (!drag.active) return;
    Resource *src = drag.source;
    end_drag(true);
    if (src) wl_data_source_send_cancelled(src);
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
    end_drag(false);
    clipboard_focus(NULL);
    drop_own(clip.own);
    if (clip.global) wl_global_destroy(clip.global);
    if (clip.ext) wl_global_destroy(clip.ext);
    if (clip.wlr) wl_global_destroy(clip.wlr);
    memset(&clip, 0, sizeof clip);
    memset(&drag, 0, sizeof drag);
}
