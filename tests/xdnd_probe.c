// Test-only probe for tests/xdnd.sh: an X11 client that speaks XDND 5 as toolkits do.
//   xdnd_probe source MODE TYPE DATA   drags DATA from its window
//   xdnd_probe target MODE TYPE        takes drops
//   xdnd_probe clip MODE DATA          owns the clipboard
//   xdnd_probe take SELECTION TYPE HOW converts a selection, as anyone may
//   xdnd_probe poke                    maps and unmaps Vampire's cover
// DATA "*N" stands for N bytes of 'x'. The modes are told apart where they differ.
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xcb/xcb.h>

enum { CHUNK = 65536, LIMIT = 1 << 20, ESCAPE = 9 };

static xcb_connection_t *c;
static xcb_window_t root, win, icon, proxy, menu;
static const char *mode, *type_name;
static uint32_t type, selection, aware, xdnd_proxy, enter, position, status, leave, drop, finished,
    copy, move, delete_target, targets, incr, property_atom, type_list, action_list, text_type, clipboard;
static uint32_t offered[64];
static int offers;

static bool in(const char *m) { return !strcmp(mode, m); }
static void pause_ms(int ms) {
    xcb_flush(c);
    nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000L}, NULL);
}
static void round_trip(void) { free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL)); }
static uint32_t atom(const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, strlen(name), name), NULL);
    assert(r);
    uint32_t a = r->atom;
    free(r);
    return a;
}
static const char *action_name(uint32_t a) {
    return a == copy ? "copy" : a == move ? "move" : a ? "other" : "none";
}
static void set(xcb_window_t w, uint32_t name, uint32_t kind, int n, const void *data) {
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, name, kind, 32, n, data);
}
static void tell(xcb_window_t to, xcb_window_t window, uint32_t kind, uint32_t a, uint32_t b, uint32_t d,
                 uint32_t e, uint32_t f) {
    xcb_client_message_event_t m = {.response_type = XCB_CLIENT_MESSAGE,
                                    .window = window,
                                    .type = kind,
                                    .format = 32,
                                    .data.data32 = {a, b, d, e, f}};
    xcb_send_event(c, 0, to, 0, (char *)&m);
}
static uint32_t read_one(xcb_window_t w, uint32_t name) {
    xcb_get_property_reply_t *r =
        xcb_get_property_reply(c, xcb_get_property(c, 0, w, name, XCB_ATOM_ANY, 0, 1), NULL);
    uint32_t v = r && r->format == 32 && r->value_len ? *(uint32_t *)xcb_get_property_value(r) : 0;
    free(r);
    return v;
}
static xcb_window_t window(int x, int y, int w, int h, uint32_t colour, int override) {
    xcb_window_t id = xcb_generate_id(c);
    xcb_create_window(c, 0, id, root, x, y, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, 0,
                      XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
                      (uint32_t[]){colour, override,
                                   XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                                       XCB_EVENT_MASK_BUTTON_MOTION | XCB_EVENT_MASK_KEY_PRESS |
                                       XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE});
    return id;
}

// ---- source ----

static struct {
    bool pressed, dragging, waiting, moved, released, accepted, dropped;
    int x0, y0, x, y;
    uint32_t state, time, action;
    xcb_window_t target, send; // under the pointer, and where its messages go
    xcb_window_t late;         // left, but not yet told so
    xcb_selection_request_event_t held;
    bool holding;
    size_t piece;
    const char *data;
    size_t size, sent;
    xcb_window_t requestor;
    uint32_t property;
} s;

// The topmost window at a point of the root, the drag's own picture aside, if it takes drops.
static xcb_window_t under(int x, int y, xcb_window_t *send) {
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(c, xcb_query_tree(c, root), NULL);
    assert(tree);
    xcb_window_t *children = xcb_query_tree_children(tree), found = 0;
    for (int i = xcb_query_tree_children_length(tree) - 1; i >= 0 && !found; i--) {
        if (children[i] == icon) continue;
        xcb_get_window_attributes_reply_t *a =
            xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, children[i]), NULL);
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, children[i]), NULL);
        if (a && g && a->map_state == XCB_MAP_STATE_VIEWABLE && x >= g->x && y >= g->y && x < g->x + g->width &&
            y < g->y + g->height)
            found = children[i];
        free(a);
        free(g);
    }
    free(tree);
    *send = found;
    if (!found) return 0;
    uint32_t through = read_one(found, xdnd_proxy);
    if (through && read_one(through, xdnd_proxy) == through) *send = through;
    return read_one(*send, aware) >= 3 ? found : 0;
}
static void send_position(void) {
    if (!s.target) return;
    if (s.waiting) {
        s.moved = true;
        return;
    }
    s.moved = false;
    s.waiting = true;
    tell(s.send, s.target, position, win, 0, (uint32_t)s.x << 16 | (uint16_t)s.y, s.time,
         s.state & XCB_MOD_MASK_SHIFT ? move : copy);
}
static void end_drag(void) {
    s.dragging = false;
    xcb_ungrab_pointer(c, XCB_CURRENT_TIME);
    xcb_ungrab_keyboard(c, XCB_CURRENT_TIME);
    xcb_destroy_window(c, icon);
    icon = 0;
}
static void let_go(void) {
    if (s.target && s.accepted) {
        puts("drop");
        s.dropped = true;
        tell(s.send, s.target, drop, win, 0, s.time, 0, 0);
    } else {
        puts("leave");
        if (s.target) tell(s.send, s.target, leave, win, 0, 0, 0, 0);
    }
    s.target = 0;
}
static void retarget(void) {
    xcb_window_t send = 0, target = under(s.x, s.y, &send);
    if (s.late && target == s.late) {
        // The news goes out, Vampire has a moment to act on it, and only then is it looked again.
        tell(send, target, leave, win, 0, 0, 0, 0);
        s.late = 0;
        round_trip();
        pause_ms(200);
        target = under(s.x, s.y, &send);
    }
    if (target != s.target) {
        // "tardy" is slow to say it left: the news arrives when the pointer is already back.
        if (s.target && !target && in("tardy"))
            s.late = s.target;
        else if (s.target)
            tell(s.send, s.target, leave, win, 0, 0, 0, 0);
        s.target = target;
        s.send = send;
        s.waiting = s.accepted = false;
        if (target) {
            printf("over %u\n", target);
            tell(send, target, enter, win, 5u << 24 | (offers > 3), offered[0], offered[1], offered[2]);
            if (in("slowpos")) pause_ms(300);
        } else
            puts("over nothing");
    }
    send_position();
}
static void moved_to(int x, int y, uint32_t state, uint32_t time) {
    s.x = x;
    s.y = y;
    s.state = state;
    s.time = time;
    if (!s.dragging) {
        if (!s.pressed || abs(x - s.x0) + abs(y - s.y0) < 8) return;
        s.dragging = true;
        s.dropped = false;
        s.target = 0;
        icon = window(x - 8, y - 8, 16, 16, 0xff00ff, 1);
        xcb_map_window(c, icon);
        xcb_set_selection_owner(c, win, selection, time);
        uint32_t actions[] = {copy, move};
        set(win, action_list, XCB_ATOM_ATOM, 2, actions);
        free(xcb_grab_keyboard_reply(c, xcb_grab_keyboard(c, 0, win, time, XCB_GRAB_MODE_ASYNC,
                                                          XCB_GRAB_MODE_ASYNC), NULL));
        free(xcb_grab_pointer_reply(c, xcb_grab_pointer(c, 0, win,
                                                        XCB_EVENT_MASK_BUTTON_RELEASE |
                                                            XCB_EVENT_MASK_BUTTON_MOTION,
                                                        XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, 0, 0, time),
                                    NULL));
        puts("dragging");
    }
    xcb_configure_window(c, icon, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y,
                         (uint32_t[]){(uint32_t)(x - 8), (uint32_t)(y - 8)});
    retarget();
}
static void answer(const xcb_selection_request_event_t *q, bool ok) {
    xcb_selection_notify_event_t n = {.response_type = XCB_SELECTION_NOTIFY,
                                      .time = q->time,
                                      .requestor = q->requestor,
                                      .selection = q->selection,
                                      .target = q->target,
                                      .property = ok ? q->property : 0};
    char packet[32] = {0};
    memcpy(packet, &n, sizeof n);
    xcb_send_event(c, 0, q->requestor, 0, packet);
}
static void send_data(const xcb_selection_request_event_t *q) {
    const char *data = q->target == text_type && q->target != type ? "second" : s.data;
    size_t size = data == s.data ? s.size : strlen(data);
    if (size <= s.piece) {
        xcb_change_property(c, 0, q->requestor, q->property, q->target, 8, size, data);
        answer(q, true);
        printf("sent %zu\n", size);
    } else {
        xcb_change_window_attributes(c, q->requestor, XCB_CW_EVENT_MASK,
                                     (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
        set(q->requestor, q->property, incr, 1, &(uint32_t){size});
        s.requestor = q->requestor;
        s.property = q->property;
        s.sent = 0;
        answer(q, true);
    }
}
static void requested(const xcb_selection_request_event_t *q) {
    bool wanted = false;
    for (int i = 0; i < offers; i++)
        wanted |= q->target == offered[i];
    if (q->target == targets) {
        set(q->requestor, q->property, XCB_ATOM_ATOM, offers, offered);
        answer(q, true);
    } else if (q->target == delete_target) {
        puts("delete asked");
        xcb_change_property(c, 0, q->requestor, q->property, XCB_ATOM_INTEGER, 32, 0, NULL);
        answer(q, true);
    } else if (!wanted) {
        answer(q, false);
    } else if (in("laggard") && !s.holding && q->target == type) {
        // Kept until something else is asked for, then answered just ahead of that.
        s.held = *q;
        s.holding = true;
        puts("holding");
    } else {
        if (s.holding) {
            send_data(&s.held);
            s.holding = false;
            pause_ms(300);
        }
        send_data(q);
    }
}
static void next_chunk(void) {
    size_t n = s.size - s.sent < s.piece ? s.size - s.sent : s.piece;
    if (in("trickle")) pause_ms(3600);
    xcb_change_property(c, 0, s.requestor, s.property, type, 8, n, s.data + s.sent);
    s.sent += n;
    if (!n) {
        printf("sent %zu\n", s.size);
        s.requestor = 0;
    }
}
static void source_event(xcb_generic_event_t *e, int kind) {
    if (kind == XCB_BUTTON_PRESS) {
        xcb_button_press_event_t *b = (void *)e;
        s.pressed = true;
        s.x0 = b->root_x;
        s.y0 = b->root_y;
        puts(menu && b->event == menu ? "pressed menu" : "pressed");
    } else if (kind == XCB_MOTION_NOTIFY) {
        xcb_motion_notify_event_t *m = (void *)e;
        moved_to(m->root_x, m->root_y, m->state, m->time);
    } else if (kind == XCB_BUTTON_RELEASE) {
        s.pressed = false;
        puts("released");
        if (!s.dragging) return;
        end_drag();
        if (in("silent")) return;
        if (s.waiting)
            s.released = true;
        else
            let_go();
    } else if (kind == XCB_KEY_PRESS && ((xcb_key_press_event_t *)e)->detail == ESCAPE && s.dragging) {
        if (s.target) tell(s.send, s.target, leave, win, 0, 0, 0, 0);
        s.target = 0;
        s.pressed = false;
        end_drag();
        puts("cancelled");
    } else if (kind == XCB_SELECTION_REQUEST) {
        requested((void *)e);
    } else if (kind == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *p = (void *)e;
        if (s.requestor && p->window == s.requestor && p->atom == s.property && p->state) next_chunk();
    } else if (kind == XCB_CLIENT_MESSAGE) {
        xcb_client_message_event_t *m = (void *)e;
        const uint32_t *d = m->data.data32;
        if (m->type == status && s.target) {
            bool accepted = d[1] & 1;
            if (accepted != s.accepted || d[4] != s.action)
                printf("status %d %s\n", accepted, action_name(d[4]));
            s.accepted = accepted;
            s.action = d[4];
            s.waiting = false;
            if (s.released) {
                s.released = false;
                let_go();
            } else if (s.moved)
                send_position();
        }
        if (m->type == finished && s.dropped) {
            s.dropped = false;
            printf("finished %u %s\n", d[1] & 1, action_name(d[2]));
        }
    }
}

// ---- target ----

static struct {
    xcb_window_t source;
    uint32_t action;
    char *data;
    size_t size;
    bool incremental, stalled, stalling;
} t;

static void finish(void) {
    printf("received %s %zu", type_name, t.size);
    if (t.size && t.size <= 200) printf(" %.*s", (int)strcspn(t.data, "\r\n"), t.data);
    if (t.size > 200) {
        size_t i = 0;
        while (i < t.size && t.data[i] == t.data[0]) i++;
        printf(" %s %c", i == t.size ? "all" : "mixed", t.data[0]);
    }
    puts("");
    if (t.action == move) xcb_convert_selection(c, win, selection, delete_target, delete_target, 0);
    if (!in("nofinish")) {
        tell(t.source, t.source, finished, win, 1, in("vague") ? 0 : t.action, 0, 0);
        puts("finishing");
    }
}
static void take(void) {
    // "stall" reads the start of its first large drop and no more, until it is cut short.
    if (in("stall") && t.stalling) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(
            c, xcb_get_property(c, 0, win, property_atom, XCB_ATOM_ANY, 0, 1), NULL);
        assert(r);
        if (!xcb_get_property_value_length(r)) {
            xcb_delete_property(c, win, property_atom);
            t.stalling = t.incremental = false;
            puts("cut short");
        }
        free(r);
        return;
    }
    if (in("stall") && t.incremental && !t.stalled) {
        t.stalled = t.stalling = true;
        puts("stalled");
        return;
    }
    xcb_get_property_reply_t *r = xcb_get_property_reply(
        c, xcb_get_property(c, 1, win, property_atom, XCB_ATOM_ANY, 0, LIMIT / 4), NULL);
    assert(r);
    if (r->type == incr) {
        t.incremental = true;
    } else {
        int n = xcb_get_property_value_length(r);
        assert(t.size + n <= LIMIT);
        memcpy(t.data + t.size, xcb_get_property_value(r), n);
        t.size += n;
        if (!t.incremental || !n) {
            t.incremental = false;
            finish();
        }
    }
    free(r);
}
static void target_event(xcb_generic_event_t *e, int kind) {
    if (kind == XCB_CLIENT_MESSAGE) {
        xcb_client_message_event_t *m = (void *)e;
        const uint32_t *d = m->data.data32;
        if (m->type == enter) {
            t.source = d[0];
            printf("enter %u", d[1] >> 24);
            uint32_t types[200] = {d[2], d[3], d[4]};
            int n = 3;
            if (d[1] & 1) {
                xcb_get_property_reply_t *r = xcb_get_property_reply(
                    c, xcb_get_property(c, 0, d[0], type_list, XCB_ATOM_ATOM, 0, 200), NULL);
                assert(r);
                n = xcb_get_property_value_length(r) / 4;
                memcpy(types, xcb_get_property_value(r), n * 4);
                free(r);
            }
            for (int i = 0; i < n; i++) {
                if (!types[i]) continue;
                xcb_get_atom_name_reply_t *r = xcb_get_atom_name_reply(c, xcb_get_atom_name(c, types[i]), NULL);
                assert(r);
                printf(" %.*s", xcb_get_atom_name_name_length(r), xcb_get_atom_name_name(r));
                free(r);
            }
            puts("");
        } else if (m->type == position) {
            printf("position %u %u %s\n", d[2] >> 16, d[2] & 0xffff, action_name(d[4]));
            t.action = d[4];
            if (in("silent")) return;
            bool ok = !in("refuse");
            if (in("lazy")) pause_ms(300);
            // Addressed to the window the drag is over, even when a proxy does the talking.
            tell(d[0], d[0], status, win, ok | 2, 0, 0, ok && !in("vague") ? d[4] : 0);
        } else if (m->type == leave) {
            puts("leave");
        } else if (m->type == drop) {
            puts("drop");
            t.size = 0;
            xcb_convert_selection(c, win, selection, type, property_atom, d[2]);
        }
    } else if (kind == XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *n = (void *)e;
        if (n->target == delete_target)
            printf("deleted %d\n", n->property != 0);
        else if (!n->property)
            puts("refused data");
        else
            take();
    } else if (kind == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *p = (void *)e;
        if (t.incremental && p->window == win && p->atom == property_atom && !p->state) take();
    }
}

// ---- anyone ----

// HOW is "root", to name the root window as requestor, "own", or "slow", reading pieces slowly.
static int convert(const char *how) {
    for (int i = 0; i < 500; i++) {
        xcb_get_selection_owner_reply_t *r =
            xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, selection), NULL);
        uint32_t owner = r ? r->owner : 0;
        free(r);
        if (owner) break;
        pause_ms(10);
    }
    win = window(0, 0, 1, 1, 0, 1);
    xcb_convert_selection(c, strcmp(how, "root") ? win : root, selection, type, property_atom, 0);
    if (!strcmp(how, "root")) {
        round_trip();
        pause_ms(500);
        puts("asked");
        return 0;
    }
    size_t size = 0;
    bool pieces = false;
    for (;;) {
        xcb_flush(c);
        xcb_generic_event_t *e = xcb_wait_for_event(c);
        if (!e) return 1;
        int kind = e->response_type & 127;
        bool refused = kind == XCB_SELECTION_NOTIFY && !((xcb_selection_notify_event_t *)e)->property;
        bool more = pieces && kind == XCB_PROPERTY_NOTIFY && !((xcb_property_notify_event_t *)e)->state &&
                    ((xcb_property_notify_event_t *)e)->atom == property_atom;
        bool first = kind == XCB_SELECTION_NOTIFY && !pieces;
        free(e);
        if (refused) {
            puts("refused data");
            return 0;
        }
        if (!first && !more) continue;
        if (!strcmp(how, "slow") && more) pause_ms(2400);
        xcb_get_property_reply_t *r = xcb_get_property_reply(
            c, xcb_get_property(c, 1, win, property_atom, XCB_ATOM_ANY, 0, LIMIT / 4), NULL);
        assert(r);
        size_t n = xcb_get_property_value_length(r);
        bool start = first && r->type == incr;
        free(r);
        if (start)
            pieces = true;
        else {
            size += n;
            if (!pieces || !n) break;
        }
    }
    printf("received %zu\n", size);
    return 0;
}
static int poke(void) {
    xcb_window_t shown = 0, hidden = 0;
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(c, xcb_query_tree(c, root), NULL);
    assert(tree);
    for (int i = 0; i < xcb_query_tree_children_length(tree); i++) {
        xcb_window_t id = xcb_query_tree_children(tree)[i];
        xcb_get_window_attributes_reply_t *a =
            xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, id), NULL);
        if (a && a->_class == XCB_WINDOW_CLASS_INPUT_ONLY && read_one(id, aware)) hidden = id;
        if (a && a->_class == XCB_WINDOW_CLASS_INPUT_OUTPUT && a->map_state == XCB_MAP_STATE_VIEWABLE) shown = id;
        free(a);
    }
    free(tree);
    assert(shown && hidden);
    // Drawing has Xwayland write to its Wayland socket and tells the window manager nothing, so that the
    // server finds that socket ready before the one with the news of the cover.
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, shown, XCB_GC_FOREGROUND, (uint32_t[]){0x808080});
    xcb_poly_fill_rectangle(c, shown, gc, 1, &(xcb_rectangle_t){0, 0, 8, 8});
    round_trip();
    pause_ms(200);
    xcb_map_window(c, hidden);
    xcb_unmap_window(c, hidden);
    round_trip();
    puts("poked");
    for (;;)
        pause_ms(1000);
}
static void load(const char *data) {
    s.data = data;
    s.size = strlen(s.data);
    if (*s.data == '*') {
        s.size = strtoul(s.data + 1, NULL, 10);
        char *bytes = malloc(s.size);
        assert(bytes);
        memset(bytes, 'x', s.size);
        s.data = bytes;
    }
}

int main(int argc, char **argv) {
    assert(argc >= 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *role = argv[1];
    bool source = !strcmp(role, "source"), clip = !strcmp(role, "clip");
    mode = argc > 2 ? argv[2] : "";
    type_name = clip ? "UTF8_STRING" : argc > 3 ? argv[3] : "UTF8_STRING";
    c = xcb_connect(NULL, NULL);
    assert(!xcb_connection_has_error(c));
    root = xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
    type = atom(type_name);
    selection = atom("XdndSelection"), aware = atom("XdndAware"), xdnd_proxy = atom("XdndProxy");
    enter = atom("XdndEnter"), position = atom("XdndPosition"), status = atom("XdndStatus");
    leave = atom("XdndLeave"), drop = atom("XdndDrop"), finished = atom("XdndFinished");
    copy = atom("XdndActionCopy"), move = atom("XdndActionMove");
    type_list = atom("XdndTypeList"), action_list = atom("XdndActionList");
    delete_target = atom("DELETE"), targets = atom("TARGETS"), incr = atom("INCR");
    property_atom = atom("TEST_DROP"), text_type = atom("text/plain;charset=utf-8");
    clipboard = atom("CLIPBOARD");
    uint32_t version = 5;
    if (!strcmp(role, "poke")) return poke();
    if (!strcmp(role, "take")) {
        assert(argc == 5);
        selection = atom(argv[2]);
        return convert(argv[4]);
    }
    if (in("many"))
        for (; offers < 40; offers++) {
            char name[32];
            snprintf(name, sizeof name, "application/x-filler-%d", offers);
            offered[offers] = atom(name);
        }
    offered[offers++] = type;
    if (in("laggard")) offered[offers++] = text_type;
    win = window(0, 0, 300, 300, 0x2040c0, 0);
    s.piece = CHUNK;
    if (clip) {
        assert(argc == 4);
        load(argv[3]);
        if (in("trickle")) s.piece = s.size / 3 + 1;
        xcb_set_selection_owner(c, win, clipboard, XCB_CURRENT_TIME);
        round_trip();
        puts("owned");
        source = true;
    } else if (source) {
        assert(argc == 5);
        load(argv[4]);
        if (offers > 3) set(win, type_list, XCB_ATOM_ATOM, offers, offered);
    } else {
        t.data = malloc(LIMIT + 1);
        assert(t.data);
        if (!strcmp(mode, "proxy")) {
            proxy = window(-10, -10, 1, 1, 0, 1);
            set(proxy, xdnd_proxy, XCB_ATOM_WINDOW, 1, &proxy);
            set(proxy, aware, XCB_ATOM_ATOM, 1, &version);
            set(win, xdnd_proxy, XCB_ATOM_WINDOW, 1, &proxy);
            // Messages for the proxy are read on this connection too.
        } else
            set(win, aware, XCB_ATOM_ATOM, 1, &version);
    }
    if (!clip) xcb_map_window(c, win);
    for (;;) {
        xcb_flush(c);
        xcb_generic_event_t *e = xcb_wait_for_event(c);
        if (!e) return 1;
        int kind = e->response_type & 127;
        if (kind == XCB_CONFIGURE_NOTIFY && ((xcb_configure_notify_event_t *)e)->window == win) {
            xcb_configure_notify_event_t *q = (void *)e;
            printf("tile %d %d %d %d\n", q->x, q->y, q->width, q->height);
            // "popup" drags from a menu that hangs inside its window, on the right half of the desktop.
            if (in("popup") && !menu) {
                menu = window(600, 300, 150, 150, 0xc0c000, 1);
                uint32_t kind = atom("_NET_WM_WINDOW_TYPE_POPUP_MENU");
                set(menu, atom("_NET_WM_WINDOW_TYPE"), XCB_ATOM_ATOM, 1, &kind);
                set(menu, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 1, &win);
                xcb_map_window(c, menu);
            }
        }
        if (source)
            source_event(e, kind);
        else
            target_event(e, kind);
        free(e);
    }
}
