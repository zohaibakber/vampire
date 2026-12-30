// The clipboard and what an X drag carries. Each selection has one bounded transfer in each
// direction. INCR advances on property deletion.
#include "clipboard.h"
enum { CHUNK = 65536, MAX_BYTES = 8 * 1024 * 1024 };
typedef struct {
    uint32_t selection, window; // the window Vampire owns it with, and reads it into
    // Out to an X client, from whoever writes into the pipe.
    xcb_selection_request_event_t request;
    struct wl_event_source *reader, *out_timeout;
    int pipe;
    uint8_t *out;
    size_t size, sent, out_room;
    bool latin1; // the reader asked for STRING, and the pipe carries UTF-8
    // In from an X client.
    struct wl_event_source *in_timeout;
    unsigned reply;
    uint32_t target;
    bool receiving, incremental;
    uint8_t *in;
    size_t used, in_room;
    void (*arrived)(void *data, size_t size); // takes data, which is NULL if none came
} Selection;
static Selection copied = {.pipe = -1}, carried = {.pipe = -1};
static int xfixes_event;
static bool clipboard_ours;

static void drag_owner(uint32_t owner);
static void drag_requested(xcb_selection_request_event_t *q);

// The timers are gone by the time the last of this is torn down.
static void arm(struct wl_event_source *timeout, int ms) {
    if (timeout) wl_event_source_timer_update(timeout, ms);
}
// Each piece that moves gets this long for the next.
static void progress(struct wl_event_source *timeout) { arm(timeout, 10000); }
static void finish_out(Selection *s) {
    remove_watch(&s->reader);
    release_fd(&s->pipe);
    free(s->out);
    s->out = NULL;
    s->size = s->sent = s->out_room = 0;
    s->latin1 = false;
    s->request.requestor = 0;
    arm(s->out_timeout, 0);
}
static void finish_in(Selection *s) {
    if (s->reply) xcb_discard_reply(conn, s->reply);
    s->reply = 0;
    s->incremental = s->receiving = false;
    SDL_free(s->in);
    s->in = NULL;
    s->used = s->in_room = 0;
    arm(s->in_timeout, 0);
}
static void fail_in(Selection *s) {
    bool was = s->receiving;
    finish_in(s);
    if (was) s->arrived(NULL, 0);
}
static void answer(xcb_selection_request_event_t *q, bool ok) {
    xcb_selection_notify_event_t n = {.response_type = XCB_SELECTION_NOTIFY,
                                      .time = q->time,
                                      .requestor = q->requestor,
                                      .selection = q->selection,
                                      .target = q->target,
                                      .property = ok ? q->property : 0};
    char buf[32] = {0};
    memcpy(buf, &n, sizeof n);
    xcb_send_event(conn, 0, q->requestor, 0, buf);
}
// The reader of a transfer in pieces takes an empty one for its end.
static void give_up_out(Selection *s) {
    xcb_selection_request_event_t *q = &s->request;
    if (s->pipe >= 0)
        answer(q, false);
    else if (q->requestor)
        xcb_change_property(conn, 0, q->requestor, q->property, q->target, 8, 0, NULL);
    finish_out(s);
}
static int expire_out(void *data) {
    give_up_out(data);
    send_now();
    return 0;
}
static int expire_in(void *data) {
    fail_in(data);
    send_now();
    return 0;
}
void x_selection(void) {
    if (!xfixes_event) return;
    finish_in(&copied);
    bool text = clipboard_text(-1);
    if (text || clipboard_ours) {
        xcb_set_selection_owner(conn, text ? manager : 0, A(CLIPBOARD), 0);
        send_now();
    }
    clipboard_ours = text;
}
static void convert(Selection *s, uint32_t target, uint32_t time) {
    finish_in(s);
    s->receiving = true;
    s->target = target;
    xcb_convert_selection(conn, s->window, s->selection, target, A(VAMPIRE_SELECTION), time);
    progress(s->in_timeout);
}
// Takes over data, which SDL allocated. NULL if there is no room for it.
static void *from_latin1(const uint8_t *data, size_t *size) {
    uint8_t *out = data ? SDL_malloc(*size * 2 + 1) : NULL;
    size_t n = 0;
    for (size_t at = 0; out && at < *size; at++) {
        if (data[at] < 0x80)
            out[n++] = data[at];
        else {
            out[n++] = 0xc0 | data[at] >> 6;
            out[n++] = 0x80 | (data[at] & 0x3f);
        }
    }
    SDL_free((void *)data);
    *size = out ? n : 0;
    return out;
}
static void copy_arrived(void *data, size_t size) {
    if (data && copied.target == XCB_ATOM_STRING) data = from_latin1(data, &size);
    if (data) clipboard_offer("text/plain;charset=utf-8", data, size);
}
static bool selection_prepare(Selection *s, uint32_t selection, uint32_t window) {
    s->selection = selection;
    s->window = window;
    s->out_timeout = wl_event_loop_add_timer(loop, expire_out, s);
    s->in_timeout = wl_event_loop_add_timer(loop, expire_in, s);
    return s->out_timeout && s->in_timeout;
}
static void selection_start(void) {
    copied.arrived = copy_arrived;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(conn, &xcb_xfixes_id);
    if (!selection_prepare(&copied, A(CLIPBOARD), manager) || !ext || !ext->present) return;
    xfixes_event = ext->first_event + XCB_XFIXES_SELECTION_NOTIFY;
    xcb_xfixes_query_version_cookie_t version = xcb_xfixes_query_version(conn, 5, 0);
    xcb_discard_reply(conn, version.sequence);
    xcb_xfixes_select_selection_input(conn, manager, A(CLIPBOARD), 7);
    xcb_xfixes_select_selection_input(conn, manager, A(XdndSelection), 7);
    x_selection();
}
static void selection_stop(void) {
    Selection *both[] = {&copied, &carried};
    for (int i = 0; i < 2; i++) {
        finish_out(both[i]);
        finish_in(both[i]);
        remove_watch(&both[i]->out_timeout);
        remove_watch(&both[i]->in_timeout);
    }
    xfixes_event = 0;
    clipboard_ours = false;
}
static void chunk(Selection *s) {
    xcb_selection_request_event_t *q = &s->request;
    size_t n = SDL_min(CHUNK, s->size - s->sent);
    xcb_change_property(conn, 0, q->requestor, q->property, q->target, 8, n, s->out + s->sent);
    s->sent += n;
    if (!n)
        finish_out(s);
    else
        progress(s->out_timeout);
}
// STRING is Latin-1. Characters it has no code for become '?'.
static size_t to_latin1(uint8_t *text, size_t size) {
    size_t out = 0;
    for (size_t at = 0; at < size;) {
        uint8_t first = text[at++];
        if (first < 0x80)
            text[out++] = first;
        else if ((first == 0xc2 || first == 0xc3) && at < size && (text[at] & 0xc0) == 0x80)
            text[out++] = (first & 3) << 6 | (text[at++] & 0x3f);
        else {
            while (at < size && (text[at] & 0xc0) == 0x80)
                at++;
            text[out++] = '?';
        }
    }
    return out;
}
static bool make_room(Selection *s) {
    if (s->size < s->out_room) return true;
    size_t room = SDL_clamp(s->out_room * 2, CHUNK, MAX_BYTES + 1);
    uint8_t *more = realloc(s->out, room);
    if (!more) return false;
    s->out = more;
    s->out_room = room;
    return true;
}
static int read_out(int fd, uint32_t mask, void *data) {
    Selection *s = data;
    ssize_t n = -1;
    if (make_room(s)) {
        n = read(fd, s->out + s->size, SDL_min(CHUNK, s->out_room - s->size));
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    }
    if (n > 0 && (s->size += n) <= MAX_BYTES) {
        progress(s->out_timeout);
        return 0;
    }
    remove_watch(&s->reader);
    release_fd(&s->pipe);
    xcb_selection_request_event_t *q = &s->request;
    if (n != 0) {
        answer(q, false);
        finish_out(s);
        send_now();
        return 0;
    }
    if (s->latin1) s->size = to_latin1(s->out, s->size);
    if (s->size > CHUNK) {
        xcb_change_window_attributes(conn, q->requestor, XCB_CW_EVENT_MASK,
                                     (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
        property(q->requestor, q->property, A(INCR), 1, (uint32_t[]){s->size});
        answer(q, true);
        progress(s->out_timeout);
    } else {
        xcb_change_property(conn, 0, q->requestor, q->property, q->target, 8, s->size, s->out);
        answer(q, true);
        finish_out(s);
    }
    send_now();
    return 0;
}
// write_to hands the far end of the pipe to whoever has the data, or says it has none of that kind.
static void serve(Selection *s, xcb_selection_request_event_t *q, bool (*write_to)(uint32_t, int)) {
    int p[2];
    if (s->request.requestor || pipe2(p, O_CLOEXEC)) {
        answer(q, false);
        return;
    }
    s->request = *q;
    s->pipe = p[0];
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    s->reader = wl_event_loop_add_fd(loop, p[0], WL_EVENT_READABLE, read_out, s);
    if (!s->reader || !write_to(q->target, p[1])) {
        answer(q, false);
        finish_out(s);
    } else
        progress(s->out_timeout);
    close(p[1]);
}
static bool copy_text(uint32_t target, int fd) {
    copied.latin1 = target == XCB_ATOM_STRING;
    return clipboard_text(fd);
}
static void requested(xcb_selection_request_event_t *q) {
    // Writing into the root window, or asking to hear of its changes, would undo Vampire's own hold on it.
    if (q->requestor == root || q->requestor == manager || q->requestor == carried.window) return;
    if (!q->property) q->property = q->target;
    if (carried.window && q->owner == carried.window && q->selection == carried.selection)
        drag_requested(q);
    else if (q->selection != A(CLIPBOARD) || !clipboard_ours)
        answer(q, false);
    else if (q->target == A(TARGETS)) {
        property(q->requestor, q->property, XCB_ATOM_ATOM, 3,
                 (uint32_t[]){A(TARGETS), A(UTF8_STRING), XCB_ATOM_STRING});
        answer(q, true);
    } else if ((q->target == A(UTF8_STRING) || q->target == XCB_ATOM_STRING) && clipboard_text(-1))
        serve(&copied, q, copy_text);
    else
        answer(q, false);
}
static void read_property(Selection *s) {
    if (!s->reply)
        s->reply = xcb_get_property(conn, 0, s->window, A(VAMPIRE_SELECTION), 0, 0, MAX_BYTES / 4).sequence;
}
static void converted(Selection *s, xcb_selection_notify_event_t *n) {
    // An answer to an earlier question, come late, is not about what is being read now.
    if (n->requestor != s->window || n->selection != s->selection || n->target != s->target || !s->receiving)
        return;
    if (n->property == A(VAMPIRE_SELECTION))
        read_property(s);
    else if (s == &copied && n->target == A(UTF8_STRING))
        convert(s, XCB_ATOM_STRING, n->time);
    else
        fail_in(s);
}
static void changed_property(Selection *s, xcb_property_notify_event_t *p) {
    if (p->window == s->window && p->atom == A(VAMPIRE_SELECTION) && s->receiving && !p->state &&
        s->incremental)
        read_property(s);
    if (s->request.requestor == p->window && s->request.property == p->atom && s->pipe < 0 && p->state)
        chunk(s);
}
static void selection_event(xcb_generic_event_t *e, int type) {
    if (xfixes_event && type == xfixes_event) {
        xcb_xfixes_selection_notify_event_t *n = (void *)e;
        if (n->selection == A(XdndSelection))
            drag_owner(n->owner);
        else if (n->selection == A(CLIPBOARD) && n->owner != manager) {
            clipboard_ours = false;
            finish_in(&copied);
            if (n->owner) convert(&copied, A(UTF8_STRING), n->timestamp);
        }
    } else if (type == XCB_SELECTION_REQUEST)
        requested((void *)e);
    else if (type == XCB_SELECTION_NOTIFY) {
        converted(&copied, (void *)e);
        converted(&carried, (void *)e);
    } else if (type == XCB_PROPERTY_NOTIFY) {
        changed_property(&copied, (void *)e);
        changed_property(&carried, (void *)e);
    }
}
static bool take_reply(Selection *s) {
    void *reply = NULL;
    if (!s->reply || !xcb_poll_for_reply(conn, s->reply, &reply, NULL)) return false;
    s->reply = 0;
    xcb_get_property_reply_t *r = reply;
    if (!r || r->bytes_after) {
        free(r);
        fail_in(s);
        return true;
    }
    size_t n = xcb_get_property_value_length(r);
    void *bytes = NULL;
    size_t size = 0;
    if (r->type == A(INCR) && !s->incremental)
        s->incremental = true;
    else if (r->format != 8 || n > MAX_BYTES - s->used) {
        free(r);
        fail_in(s);
        return true;
    } else {
        if (!s->in || s->used + n > s->in_room) {
            size_t room = SDL_max(s->used + n, SDL_min(s->in_room * 2, MAX_BYTES));
            uint8_t *more = SDL_realloc(s->in, room);
            if (!more) {
                free(r);
                fail_in(s);
                return true;
            }
            s->in = more;
            s->in_room = room;
        }
        memcpy(s->in + s->used, xcb_get_property_value(r), n);
        s->used += n;
        if (!s->incremental || !n) {
            bytes = s->in;
            size = s->used;
            s->in = NULL;
        }
    }
    free(r);
    progress(s->in_timeout);
    // Acknowledge only after consuming the reply. Otherwise the next INCR chunk can race it.
    xcb_delete_property(conn, s->window, A(VAMPIRE_SELECTION));
    if (bytes) {
        finish_in(s);
        s->arrived(bytes, size);
    }
    return true;
}
static bool selection_reply(void) {
    bool any = take_reply(&copied);
    if (take_reply(&carried)) any = true;
    return any;
}
