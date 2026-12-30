// Included by xwm.c. XDND 5 both ways. Vampire is the source towards the X window a Wayland drag is
// over, and the target of an X drag wherever that is over something other than X. Between two X
// clients it only keeps the right window on top.
enum {
    XDND = 5,
    TYPES = 128,      // Java, LibreOffice and GIMP offer dozens
    ALIASES = 4,      // room kept for the names plain text goes by
    NAME = 256,
    WAITING = 8,      // conversions a Wayland target may have asked for at once
    ANSWER_MS = 5000, // for a status, or for a drop once the button is up
    ENTER_MS = 500,   // for an X source that has not come to the cover when the button goes up
    FINISH_MS = 60000,
};

static uint32_t cover; // stands for all that is not X, and owns XdndSelection for a Wayland drag

// Towards an X window.
static struct {
    enum { TO_NONE, TO_ASKING, TO_DEAF, TO_OVER, TO_DROPPED } state;
    uint32_t window, send, asked; // under the drag, where its messages go, and whose answer is due
    uint32_t version, action, offered;
    int x, y;
    bool waiting, moved, drop, accepted;
    int count;
    uint32_t types[TYPES];
    char names[TYPES][NAME], mimes[TYPES][NAME]; // what X calls each, and what Wayland does
    unsigned interned[TYPES], proxy, aware;
    struct wl_event_source *timer;
} to;

// From an X client.
static struct {
    bool on, covering, dropped, accepted;
    bool away; // the cover has been gone since the source came to it
    uint32_t owner, source, raised, action, chosen, offered;
    enum { LISTING, NAMING, NAMED } state;
    int count;
    uint32_t types[TYPES];
    char names[TYPES][NAME];
    unsigned list, actions, named[TYPES];
    struct {
        uint32_t type;
        int fd;
        bool latin1;
        struct wl_client *client;
    } waiting[WAITING];
    int queued;
    struct wl_event_source *timer;
} from;

static void tell(uint32_t destination, uint32_t window, uint32_t type, uint32_t a, uint32_t b, uint32_t c,
                 uint32_t d, uint32_t e) {
    xcb_client_message_event_t m = {.response_type = XCB_CLIENT_MESSAGE,
                                    .window = window,
                                    .type = type,
                                    .format = 32,
                                    .data.data32 = {a, b, c, d, e}};
    xcb_send_event(conn, 0, destination, 0, (char *)&m);
}
static uint32_t action_atom(uint32_t action) {
    if (action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) return A(XdndActionMove);
    if (action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) return A(XdndActionAsk);
    return action ? A(XdndActionCopy) : 0;
}
// Wayland has no link or private action: those copy.
static uint32_t action_of(uint32_t atom) {
    if (atom == A(XdndActionMove)) return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    if (atom == A(XdndActionAsk)) return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
}
static uint32_t first_value(void *reply) {
    xcb_get_property_reply_t *r = reply;
    uint32_t v = r && r->format == 32 && xcb_get_property_value_length(r) >= 4
                     ? *(uint32_t *)xcb_get_property_value(r)
                     : 0;
    free(r);
    return v;
}
static void *due(unsigned *sequence) {
    void *reply = NULL;
    if (*sequence && !xcb_poll_for_reply(conn, *sequence, &reply, NULL)) return NULL;
    *sequence = 0;
    return reply;
}
static void forget(unsigned *sequence) {
    if (*sequence) xcb_discard_reply(conn, *sequence);
    *sequence = 0;
}

// ---- a Wayland drag over an X window ----

static void reset_to(void) {
    give_up_out(&carried);
    for (int i = 0; i < to.count; i++)
        forget(&to.interned[i]);
    forget(&to.proxy);
    forget(&to.aware);
    wl_event_source_timer_update(to.timer, 0);
    struct wl_event_source *timer = to.timer;
    memset(&to, 0, sizeof to);
    to.timer = timer;
}
static void give_up(void) {
    if (to.state == TO_OVER) tell(to.send, to.window, A(XdndLeave), cover, 0, 0, 0, 0);
    reset_to();
    clipboard_x_finished(false, 0);
}
static void position(void) {
    if (to.state != TO_OVER || !to.action) return;
    if (to.waiting) {
        to.moved = true;
        return;
    }
    uint32_t at = (uint32_t)SDL_clamp(to.x, 0, 0xffff) << 16 | SDL_clamp(to.y, 0, 0xffff);
    tell(to.send, to.window, A(XdndPosition), cover, 0, at, XCB_CURRENT_TIME, action_atom(to.action));
    to.waiting = true;
    to.moved = false;
}
static void drop_now(void) {
    if (!to.accepted) {
        give_up();
        return;
    }
    to.drop = false;
    to.state = TO_DROPPED;
    tell(to.send, to.window, A(XdndDrop), cover, 0, XCB_CURRENT_TIME, 0, 0);
    wl_event_source_timer_update(to.timer, FINISH_MS);
    clipboard_x_performed();
}
static void ask(uint32_t window) {
    to.asked = window;
    to.proxy = xcb_get_property(conn, 0, window, A(XdndProxy), XCB_ATOM_WINDOW, 0, 1).sequence;
    to.aware = xcb_get_property(conn, 0, window, A(XdndAware), XCB_ATOM_ANY, 0, 1).sequence;
}
static void enter(void) {
    if (to.version < 3) {
        to.state = TO_DEAF;
        clipboard_x_status(false, 0);
        if (to.drop) give_up();
        return;
    }
    to.version = SDL_min(to.version, XDND);
    to.state = TO_OVER;
    property(cover, A(XdndTypeList), XCB_ATOM_ATOM, to.count, to.types);
    uint32_t actions[3];
    int n = 0;
    for (uint32_t a = 1; a <= WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK; a <<= 1)
        if (to.offered & a) actions[n++] = action_atom(a);
    property(cover, A(XdndActionList), XCB_ATOM_ATOM, n, actions);
    tell(to.send, to.window, A(XdndEnter), cover, to.version << 24 | (to.count > 3), to.types[0],
         to.types[1], to.types[2]);
    position();
}
// The atoms were asked for first, so they have all come once the window's answer has.
static bool window_answered(void) {
    if (to.state != TO_ASKING) return false;
    void *reply = NULL;
    if (!xcb_poll_for_reply(conn, to.aware, &reply, NULL)) return false;
    to.aware = 0;
    uint32_t version = first_value(reply), proxy = first_value(due(&to.proxy));
    for (int i = 0; i < to.count; i++) {
        if (!to.interned[i]) continue;
        xcb_intern_atom_reply_t *r = due(&to.interned[i]);
        to.types[i] = r ? r->atom : 0;
        free(r);
    }
    if (to.asked == to.window) {
        to.version = version;
        if (proxy && proxy != to.window) {
            ask(proxy);
            return true;
        }
    } else if (proxy == to.asked) { // a proxy that names itself is not left over from a crash
        to.send = to.asked;
        to.version = version;
    }
    enter();
    return true;
}
static void add_type(const char *name, const char *mime) {
    if (to.count == TYPES || strlen(mime) >= NAME || strlen(name) >= NAME) return;
    for (int i = 0; i < to.count; i++)
        if (!strcmp(to.names[i], name)) return;
    strcpy(to.names[to.count], name);
    to.interned[to.count] = xcb_intern_atom(conn, 0, strlen(name), name).sequence;
    strcpy(to.mimes[to.count++], mime);
}
// The names plain text in UTF-8 goes by. STRING is one more, in Latin-1.
static const char *const text_names[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};
static bool text_name(const char *name) {
    for (int i = 0; i < 3; i++)
        if (!strcasecmp(name, text_names[i])) return true;
    return false;
}
void x_drag_enter(uint32_t xid, int x, int y, uint32_t actions, char *const *mimes, int count) {
    if (!conn || !cover) return;
    x_drag_leave();
    // Taking the selection ends what could still be read of an earlier X drag.
    if (from.on) {
        x_drag_abort();
        clipboard_x_gone();
    }
    Window *w = find_window(xid);
    if (!w) return;
    to.state = TO_ASKING;
    to.window = to.send = xid;
    to.offered = actions;
    to.x = w->x + x;
    to.y = w->y + y;
    xcb_set_selection_owner(conn, cover, A(XdndSelection), XCB_CURRENT_TIME);
    const char *text = NULL;
    for (int i = 2; i >= 0; i--)
        for (int m = 0; m < count; m++)
            if (!strcasecmp(mimes[m], text_names[i])) text = mimes[m];
    for (int i = 0; i < count && to.count < TYPES - ALIASES; i++)
        add_type(mimes[i], mimes[i]);
    if (text) {
        for (int i = 0; i < 3; i++)
            add_type(text_names[i], text);
        add_type("STRING", text);
    }
    ask(xid);
    send_now();
}
void x_drag_motion(int x, int y) {
    Window *w = conn ? find_window(to.window) : NULL;
    if (!w) return;
    to.x = w->x + x;
    to.y = w->y + y;
    position();
    send_now();
}
void x_drag_action(uint32_t action) {
    if (!conn || action == to.action) return;
    to.action = action;
    position();
    send_now();
}
void x_drag_leave(void) {
    if (!conn || !to.state) return;
    if (to.state == TO_OVER) tell(to.send, to.window, A(XdndLeave), cover, 0, 0, 0, 0);
    reset_to();
    send_now();
}
void x_drag_drop(void) {
    if (!conn || to.state == TO_NONE || to.state == TO_DEAF) {
        if (conn && to.state) reset_to();
        clipboard_x_finished(false, 0);
        return;
    }
    to.drop = true;
    wl_event_source_timer_update(to.timer, ANSWER_MS);
    if (to.state == TO_OVER && !to.waiting) drop_now();
    send_now();
}
// A target may answer with something the source never offered: then it is what was proposed.
static uint32_t offered_action(uint32_t atom) {
    uint32_t action = atom ? action_of(atom) & to.offered : 0;
    return action ? action : to.action;
}
static void target_status(const uint32_t *d) {
    if (to.state != TO_OVER || (d[0] != to.window && d[0] != to.send)) return;
    to.waiting = false;
    to.accepted = d[1] & 1;
    clipboard_x_status(to.accepted, to.accepted ? offered_action(d[4]) : 0);
    // The drop goes where the pointer was let go, so the target hears of that place first.
    if (to.moved && to.action)
        position();
    else if (to.drop)
        drop_now();
}
static void target_finished(const uint32_t *d) {
    if (to.state != TO_DROPPED || (d[0] != to.window && d[0] != to.send)) return;
    bool done = to.version < 5 || d[1] & 1;
    uint32_t action = to.version < 5 ? to.action : offered_action(d[2]);
    reset_to();
    clipboard_x_finished(done, action);
}
static int type_offered(uint32_t target) {
    for (int i = 0; i < to.count; i++)
        if (to.types[i] == target) return i;
    return -1;
}
static bool send_drag(uint32_t target, int fd) {
    int i = type_offered(target);
    carried.latin1 = target == XCB_ATOM_STRING && text_name(to.mimes[i]);
    return clipboard_drag_send(to.mimes[i], fd);
}
static uint32_t client_of(uint32_t id) { return id & ~xcb_get_setup(conn)->resource_id_mask; }
static void drag_requested(xcb_selection_request_event_t *q) {
    // What is dragged is for the window it is over, not for whoever cares to ask.
    uint32_t who = client_of(q->requestor);
    if ((to.state != TO_OVER && to.state != TO_DROPPED) ||
        (who != client_of(to.window) && who != client_of(to.send))) {
        answer(q, false);
        return;
    }
    if (to.state == TO_DROPPED) wl_event_source_timer_update(to.timer, FINISH_MS);
    if (q->target == A(TARGETS)) {
        property(q->requestor, q->property, XCB_ATOM_ATOM, to.count, to.types);
        answer(q, true);
    } else if (q->target == A(DELETE)) {
        // A move. The Wayland source deletes once it hears that the drop is done.
        property(q->requestor, q->property, XCB_ATOM_INTEGER, 0, NULL);
        answer(q, true);
    } else if (type_offered(q->target) >= 0)
        serve(&carried, q, send_drag);
    else
        answer(q, false);
}
static int target_silent(void *data) {
    give_up();
    send_now();
    return 0;
}

// ---- an X client's drag ----

// What the source shows under the pointer. It takes no input and is placed on the desktop.
static bool drag_icon(const Window *w) {
    if (!w->menu || !from.on || client_of(w->id) != client_of(from.owner)) return false;
    // One that says nothing is taken for the picture, until the drop.
    return w->kind == SAYS_PICTURE || (w->kind == SAYS_NOTHING && !from.dropped);
}
static void republish(void) {
    for (Window *w = windows; w < windows + LIMIT_X; w++)
        if (w->id && w->menu) publish(w);
}
static void forget_types(void) {
    forget(&from.list);
    forget(&from.actions);
    for (int i = 0; i < from.count; i++)
        forget(&from.named[i]);
    from.count = 0;
    from.state = LISTING;
}
static void stop_reading_drag(void) {
    for (int i = 0; i < from.queued; i++)
        close(from.waiting[i].fd);
    from.queued = 0;
    finish_in(&carried);
}
static void raise_window(uint32_t id) {
    xcb_configure_window(conn, id, XCB_CONFIG_WINDOW_STACK_MODE, (uint32_t[]){XCB_STACK_MODE_ABOVE});
}
static void set_cover(bool on) {
    if (on == from.covering) return;
    from.covering = on;
    if (on) {
        raise_window(cover);
        xcb_map_window(conn, cover);
    } else {
        xcb_unmap_window(conn, cover);
        from.away = true;
    }
}
static void end_from(void) {
    bool was = from.on;
    set_cover(false);
    forget_types();
    stop_reading_drag();
    wl_event_source_timer_update(from.timer, 0);
    struct wl_event_source *timer = from.timer;
    memset(&from, 0, sizeof from);
    from.timer = timer;
    if (was) republish();
}
static void status(void) {
    if (from.source)
        tell(from.source, from.source, A(XdndStatus), cover, from.accepted | 2, 0, 0,
             from.accepted ? action_atom(from.chosen) : 0);
}
static void drag_owner(uint32_t owner) {
    if (!cover || owner == cover) return;
    // The same window again is the same drag, unless that one has already dropped.
    if (from.on && owner == from.owner && !from.dropped && clipboard_dragging()) return;
    if (from.on) {
        if (from.dropped) x_drag_abort();
        clipboard_x_gone();
    }
    end_from();
    if (!owner) return;
    from.owner = owner;
    from.on = clipboard_x_start();
    if (from.on) republish();
}
static void source_entered(const uint32_t *d) {
    if (!from.on || from.dropped || client_of(d[0]) != client_of(from.owner)) return;
    forget_types();
    from.source = d[0];
    from.accepted = false;
    from.away = !from.covering;
    if (d[1] & 1)
        from.list = xcb_get_property(conn, 0, d[0], A(XdndTypeList), XCB_ATOM_ATOM, 0, TYPES).sequence;
    else
        for (int i = 2; i < 5; i++)
            if (d[i]) from.types[from.count++] = d[i];
    from.actions = xcb_get_property(conn, 0, d[0], A(XdndActionList), XCB_ATOM_ATOM, 0, 8).sequence;
    wl_event_source_timer_update(from.timer, clipboard_dragging() ? 0 : ANSWER_MS);
}
static void offer_actions(void) {
    if (!from.action) return;
    uint32_t actions = from.action | WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    if (from.action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) actions |= from.offered;
    clipboard_x_actions(actions, from.action);
}
static void source_positioned(const uint32_t *d) {
    if (!from.on || d[0] != from.source) {
        tell(d[0], d[0], A(XdndStatus), cover, 0, 0, 0, 0);
        return;
    }
    from.action = action_of(d[4]);
    offer_actions();
    status();
}
static void source_left(const uint32_t *d) {
    if (!from.on || from.dropped || d[0] != from.source) return;
    forget_types();
    from.source = 0;
    from.accepted = false;
    // A leave with the cover there all along means the source gave up, and the cover must not take the next
    // click. Otherwise it is late word of an X window it was over, and a release without the cover would drop
    // on whatever X window lies underneath.
    if (!from.away) set_cover(false);
    clipboard_x_leave();
    // With the button up, a leave says that it will not drop.
    if (!clipboard_dragging()) {
        clipboard_x_gone();
        end_from();
    }
}
static void source_dropped(const uint32_t *d) {
    if (!from.on || d[0] != from.source) {
        tell(d[0], d[0], A(XdndFinished), cover, 0, 0, 0, 0);
        return;
    }
    from.dropped = true;
    set_cover(false); // it has nothing left to look for, and clicks are for the windows again
    republish();      // and its menus are menus again
    wl_event_source_timer_update(from.timer, FINISH_MS);
    clipboard_x_drop();
}
// The type list and actions come first, then the names of the types.
static bool source_answered(void) {
    if (!from.source || from.state == NAMED) return false;
    void *reply = NULL;
    if (from.state == LISTING) {
        if (!xcb_poll_for_reply(conn, from.actions, &reply, NULL)) return false;
        from.actions = 0;
        xcb_get_property_reply_t *r = reply;
        from.offered = 0;
        if (r && r->format == 32) {
            uint32_t *v = xcb_get_property_value(r);
            for (int i = 0; i < xcb_get_property_value_length(r) / 4; i++)
                from.offered |= action_of(v[i]);
        }
        free(r);
        if (from.list) {
            r = due(&from.list);
            if (r && r->format == 32) {
                from.count = SDL_min(xcb_get_property_value_length(r) / 4, TYPES);
                memcpy(from.types, xcb_get_property_value(r), from.count * 4);
            }
            free(r);
        }
        for (int i = 0; i < from.count; i++)
            from.named[i] = xcb_get_atom_name(conn, from.types[i]).sequence;
        from.state = NAMING;
        offer_actions();
        return true;
    }
    if (from.count && !xcb_poll_for_reply(conn, from.named[from.count - 1], &reply, NULL)) return false;
    const char *mimes[TYPES + ALIASES];
    int n = 0;
    bool text = false;
    for (int i = 0; i < from.count; i++) {
        xcb_get_atom_name_reply_t *r = i == from.count - 1 ? reply : due(&from.named[i]);
        from.named[i] = 0;
        int length = r ? xcb_get_atom_name_name_length(r) : 0;
        if (length >= NAME) length = 0;
        if (length) memcpy(from.names[i], xcb_get_atom_name_name(r), length);
        from.names[i][length] = 0;
        free(r);
        bool string = !strcmp(from.names[i], "STRING");
        if (strchr(from.names[i], '/') || string || !strcmp(from.names[i], "UTF8_STRING"))
            mimes[n++] = from.names[i];
        if (string || text_name(from.names[i])) text = true;
    }
    for (int i = 0, offered = n; text && i < 3; i++) {
        int m = 0;
        while (m < offered && strcasecmp(mimes[m], text_names[i]))
            m++;
        if (m == offered) mimes[n++] = text_names[i];
    }
    from.state = NAMED;
    clipboard_x_types(mimes, n);
    return true;
}
static uint32_t type_named(const char *name) {
    for (int i = 0; i < from.count; i++)
        if (!strcasecmp(from.names[i], name)) return from.types[i];
    return 0;
}
// The X type to read a Wayland target's request from.
static uint32_t type_of(const char *mime) {
    uint32_t type = type_named(mime);
    if (type || !text_name(mime)) return type;
    if ((type = type_named(text_names[0])) || (type = type_named(text_names[1]))) return type;
    return (type = type_named("STRING")) ? type : type_named(text_names[2]);
}
static void read_next(void) {
    if (from.queued && !carried.receiving) convert(&carried, from.waiting[0].type, XCB_CURRENT_TIME);
}
static void drag_arrived(void *data, size_t size) {
    if (!from.queued) {
        SDL_free(data);
        return;
    }
    int fd = from.waiting[0].fd;
    bool latin1 = from.waiting[0].latin1;
    struct wl_client *reader = from.waiting[0].client;
    memmove(from.waiting, from.waiting + 1, --from.queued * sizeof *from.waiting);
    if (data && latin1) data = from_latin1(data, &size);
    if (data)
        clipboard_feed(fd, data, size, reader);
    else
        close(fd);
    if (from.dropped) wl_event_source_timer_update(from.timer, FINISH_MS);
    read_next();
}
void x_drag_receive(const char *mime, int fd, struct wl_client *reader) {
    uint32_t type = conn && from.on ? type_of(mime) : 0;
    if (!type || from.queued == WAITING) return;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return;
    from.waiting[from.queued].type = type;
    from.waiting[from.queued].latin1 = type == XCB_ATOM_STRING && text_name(mime);
    from.waiting[from.queued].client = reader;
    from.waiting[from.queued++].fd = copy;
    read_next();
    send_now();
}
void x_drag_over(uint32_t xid) {
    if (!conn || !from.on) return;
    set_cover(!xid);
    // Its own hit tests go by X stacking, where a window of a hidden workspace may lie on top.
    Window *w = find_window(xid);
    if (w && !w->menu && xid != from.raised) {
        raise_window(xid);
        // Its menus, and any other, stay above it.
        for (Window *m = windows; m < windows + LIMIT_X; m++)
            if (m->id && m->mapped && m->menu) raise_window(m->id);
        from.raised = xid;
    }
    send_now();
}
void x_drag_status(bool accepted, uint32_t action) {
    if (!conn || !from.on) return;
    accepted = accepted && action;
    if (accepted == from.accepted && action == from.chosen) return;
    from.accepted = accepted;
    from.chosen = action;
    if (from.dropped) return; // what became of it is said once, with XdndFinished
    status();
    send_now();
}
void x_drag_finished(bool done, uint32_t action) {
    if (!conn || !from.on) return;
    if (from.dropped && from.source) {
        // GTK deletes what was moved only when told to here. A file manager would delete the files
        // themselves, which whoever takes a list of them has moved already.
        if (done && action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE && !type_named("text/uri-list"))
            xcb_convert_selection(conn, cover, A(XdndSelection), A(DELETE), A(DELETE), XCB_CURRENT_TIME);
        tell(from.source, from.source, A(XdndFinished), cover, done, done ? action_atom(action) : 0, 0, 0);
    }
    end_from();
    send_now();
}
// The button is up. Over X the clients settle it between them.
void x_drag_released(void) {
    if (!conn || !from.on) return;
    if (!from.covering) {
        clipboard_x_gone();
        end_from();
    } else if (!from.dropped)
        wl_event_source_timer_update(from.timer, from.source ? ANSWER_MS : ENTER_MS);
    send_now();
}
void x_drag_abort(void) {
    if (!conn || !from.on) return;
    from.accepted = false;
    if (from.dropped && from.source)
        tell(from.source, from.source, A(XdndFinished), cover, 0, 0, 0, 0);
    else
        status();
    end_from();
    send_now();
}
static int source_silent(void *data) {
    x_drag_abort();
    clipboard_x_gone();
    return 0;
}

// ---- both ----

static void xdnd_event(xcb_generic_event_t *e, int type) {
    if (!cover) return;
    if (type == XCB_CLIENT_MESSAGE) {
        xcb_client_message_event_t *m = (void *)e;
        if (m->window != cover || m->format != 32) return;
        const uint32_t *d = m->data.data32;
        if (m->type == A(XdndStatus)) target_status(d);
        if (m->type == A(XdndFinished)) target_finished(d);
        if (m->type == A(XdndEnter)) source_entered(d);
        if (m->type == A(XdndPosition)) source_positioned(d);
        if (m->type == A(XdndLeave)) source_left(d);
        if (m->type == A(XdndDrop)) source_dropped(d);
    } else if (type == XCB_DESTROY_NOTIFY) {
        uint32_t window = ((xcb_destroy_notify_event_t *)e)->window;
        if (to.state && (window == to.window || window == to.send)) give_up();
    } else if ((type == XCB_MAP_NOTIFY && ((xcb_map_notify_event_t *)e)->window == cover) ||
               (type == XCB_UNMAP_NOTIFY && ((xcb_unmap_notify_event_t *)e)->window == cover)) {
        // An X source looks for its target only when the pointer moves.
        seat_pointer_again(x_client);
        if (client) wl_client_flush(client); // Xwayland may have hung up on Wayland before X
    }
}
static bool xdnd_reply(void) {
    bool any = window_answered();
    if (source_answered()) any = true;
    return any;
}
static void xdnd_start(void) {
    uint32_t window = xcb_generate_id(conn), version = XDND;
    carried.arrived = drag_arrived;
    to.timer = wl_event_loop_add_timer(loop, target_silent, NULL);
    from.timer = wl_event_loop_add_timer(loop, source_silent, NULL);
    if (!selection_prepare(&carried, A(XdndSelection), window) || !to.timer || !from.timer) return;
    cover = window;
    xcb_create_window(conn, 0, cover, root, 0, 0, 32767, 32767, 0, XCB_WINDOW_CLASS_INPUT_ONLY, 0,
                      XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
                      (uint32_t[]){1, XCB_EVENT_MASK_PROPERTY_CHANGE});
    property(cover, A(XdndAware), XCB_ATOM_ATOM, 1, &version);
    property(cover, A(WM_STATE), A(WM_STATE), 2, (uint32_t[]){1, 0}); // some sources look for clients
}
// Xwayland is gone, and with it the other side of any drag.
static void xdnd_stop(void) {
    if (to.state) reset_to();
    clipboard_x_finished(false, 0);
    if (from.timer) {
        clipboard_x_gone();
        end_from();
    }
    remove_watch(&to.timer);
    remove_watch(&from.timer);
    cover = carried.window = 0;
}
