// One bounded transfer in each direction. INCR advances on property deletion.
#include "clipboard.h"
enum { CHUNK = 65536, MAX_TEXT = 8 * 1024 * 1024 };
static struct {
    int event;
    bool ours, incremental, receiving;
    unsigned reply;
    xcb_selection_request_event_t request;
    struct wl_event_source *reader, *timeout;
    int pipe;
    uint8_t *in, *out;
    size_t used, size, sent;
} sel = {.pipe = -1};

static void finish_out(void) {
    remove_watch(&sel.reader);
    release_fd(&sel.pipe);
    free(sel.out);
    sel.out = NULL;
    sel.size = sel.sent = 0;
    sel.request.requestor = 0;
}
static void finish_in(void) {
    if (sel.reply) xcb_discard_reply(conn, sel.reply);
    sel.reply = 0;
    sel.incremental = sel.receiving = false;
    SDL_free(sel.in);
    sel.in = NULL;
    sel.used = 0;
}
static void selection_stop(void) {
    finish_out();
    finish_in();
    remove_watch(&sel.timeout);
    sel.event = 0;
    sel.ours = false;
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
static int expire(void *data) {
    if (sel.pipe >= 0) answer(&sel.request, false);
    finish_out();
    finish_in();
    send_now();
    return 0;
}
void x_selection(void) {
    if (!sel.event) return;
    finish_in();
    bool text = clipboard_text(-1);
    if (text || sel.ours) {
        xcb_set_selection_owner(conn, text ? manager : 0, A(CLIPBOARD), 0);
        send_now();
    }
    sel.ours = text;
}
static void selection_start(void) {
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(conn, &xcb_xfixes_id);
    if (!ext || !ext->present) return;
    sel.timeout = wl_event_loop_add_timer(loop, expire, NULL);
    if (!sel.timeout) return;
    sel.event = ext->first_event + XCB_XFIXES_SELECTION_NOTIFY;
    xcb_xfixes_query_version_cookie_t version = xcb_xfixes_query_version(conn, 5, 0);
    xcb_discard_reply(conn, version.sequence);
    xcb_xfixes_select_selection_input(conn, manager, A(CLIPBOARD), 7);
    x_selection();
}
static void chunk(void) {
    xcb_selection_request_event_t *q = &sel.request;
    size_t n = SDL_min(CHUNK, sel.size - sel.sent);
    xcb_change_property(conn, 0, q->requestor, q->property, q->target, 8, n, sel.out + sel.sent);
    sel.sent += n;
    if (!n) finish_out();
}
static int read_text(int fd, uint32_t mask, void *data) {
    ssize_t n = read(fd, sel.out + sel.size, SDL_min(CHUNK, MAX_TEXT + 1 - sel.size));
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n > 0 && (sel.size += n) <= MAX_TEXT) return 0;
    remove_watch(&sel.reader);
    release_fd(&sel.pipe);
    xcb_selection_request_event_t *q = &sel.request;
    if (n != 0) {
        answer(q, false);
        finish_out();
    } else if (sel.size > CHUNK) {
        xcb_change_window_attributes(conn, q->requestor, XCB_CW_EVENT_MASK,
                                     (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
        property(q->requestor, q->property, A(INCR), 1, (uint32_t[]){sel.size});
        answer(q, true);
    } else {
        xcb_change_property(conn, 0, q->requestor, q->property, q->target, 8, sel.size, sel.out);
        answer(q, true);
        finish_out();
    }
    send_now();
    return 0;
}
static void request_text(xcb_selection_request_event_t *q) {
    if (!q->property) q->property = q->target;
    if (q->selection != A(CLIPBOARD) || !sel.ours) {
        answer(q, false);
        return;
    }
    if (q->target == A(TARGETS)) {
        property(q->requestor, q->property, XCB_ATOM_ATOM, 3,
                 (uint32_t[]){A(TARGETS), A(UTF8_STRING), XCB_ATOM_STRING});
        answer(q, true);
        return;
    }
    int p[2];
    if ((q->target != A(UTF8_STRING) && q->target != XCB_ATOM_STRING) || sel.request.requestor ||
        pipe2(p, O_CLOEXEC)) {
        answer(q, false);
        return;
    }
    sel.request = *q;
    sel.pipe = p[0];
    sel.out = malloc(MAX_TEXT + 1);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    sel.reader = wl_event_loop_add_fd(loop, p[0], WL_EVENT_READABLE, read_text, NULL);
    if (!sel.reader || !sel.out || !clipboard_text(p[1])) {
        answer(q, false);
        finish_out();
    } else
        wl_event_source_timer_update(sel.timeout, 10000);
    close(p[1]);
}
static void get_text(void) {
    if (!sel.reply)
        sel.reply = xcb_get_property(conn, 0, manager, A(VAMPIRE_SELECTION), 0, 0, MAX_TEXT / 4).sequence;
}
static void selection_event(xcb_generic_event_t *e, int type) {
    if (!sel.event) return;
    if (type == sel.event) {
        xcb_xfixes_selection_notify_event_t *n = (void *)e;
        if (n->selection != A(CLIPBOARD) || n->owner == manager) return;
        sel.ours = false;
        finish_in();
        if (!n->owner) return;
        sel.receiving = true;
        xcb_convert_selection(conn, manager, A(CLIPBOARD), A(UTF8_STRING), A(VAMPIRE_SELECTION),
                              n->timestamp);
        wl_event_source_timer_update(sel.timeout, 10000);
    } else if (type == XCB_SELECTION_REQUEST)
        request_text((void *)e);
    else if (type == XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *n = (void *)e;
        if (n->requestor == manager && sel.receiving && n->selection == A(CLIPBOARD)) {
            if (n->property == A(VAMPIRE_SELECTION))
                get_text();
            else if (n->target == A(UTF8_STRING))
                xcb_convert_selection(conn, manager, A(CLIPBOARD), XCB_ATOM_STRING, A(VAMPIRE_SELECTION),
                                      n->time);
            else
                finish_in();
        }
    } else if (type == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *p = (void *)e;
        if (p->window == manager && p->atom == A(VAMPIRE_SELECTION) && sel.receiving && !p->state) {
            if (sel.incremental) get_text();
        }
        if (sel.request.requestor == p->window && sel.request.property == p->atom && sel.pipe < 0 &&
            p->state)
            chunk();
    }
}
static bool selection_reply(void) {
    void *reply = NULL;
    if (!sel.reply || !xcb_poll_for_reply(conn, sel.reply, &reply, NULL)) return false;
    sel.reply = 0;
    xcb_get_property_reply_t *r = reply;
    if (!r || r->bytes_after) {
        free(r);
        finish_in();
        return true;
    }
    size_t n = xcb_get_property_value_length(r);
    if (r->type == A(INCR) && !sel.incremental)
        sel.incremental = true;
    else if (r->format != 8 || n > MAX_TEXT - sel.used)
        finish_in();
    else {
        if (!sel.in) sel.in = SDL_malloc(sel.incremental ? MAX_TEXT : n + 1);
        if (!sel.in) {
            free(r);
            finish_in();
            return true;
        }
        memcpy(sel.in + sel.used, xcb_get_property_value(r), n);
        sel.used += n;
        if (!sel.incremental || !n) {
            void *bytes = sel.in;
            sel.in = NULL;
            clipboard_offer("text/plain;charset=utf-8", bytes, sel.used);
        }
    }
    free(r);
    // Acknowledge only after consuming the reply. Otherwise the next INCR chunk can race it.
    xcb_delete_property(conn, manager, A(VAMPIRE_SELECTION));
    return true;
}
