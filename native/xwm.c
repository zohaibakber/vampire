#include "clipboard.h"
#include "scale.h"
#include "seat.h"
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <xcb/composite.h>
#include <xcb/xfixes.h>
#define ATOMS(X)                                                                                           \
    X(WL_SURFACE_SERIAL)                                                                                   \
    X(WM_PROTOCOLS) X(WM_DELETE_WINDOW) X(WM_TAKE_FOCUS) X(WM_STATE) X(_NET_WM_NAME) X(_NET_WM_STATE)      \
        X(_NET_WM_STATE_FULLSCREEN) X(_NET_SUPPORTED) X(_NET_SUPPORTING_WM_CHECK) X(_NET_ACTIVE_WINDOW)    \
            X(UTF8_STRING) X(CLIPBOARD) X(TARGETS) X(INCR) X(VAMPIRE_SELECTION) X(WM_S0) X(_NET_WM_CM_S0)  \
                X(DELETE) X(XdndSelection) X(XdndAware) X(XdndProxy) X(XdndTypeList) X(XdndActionList)      \
                    X(XdndEnter) X(XdndPosition) X(XdndStatus) X(XdndLeave) X(XdndDrop) X(XdndFinished)     \
                        X(XdndActionCopy) X(XdndActionMove) X(XdndActionAsk) X(_NET_WM_WINDOW_TYPE)        \
                            X(_NET_WM_WINDOW_TYPE_MENU) X(_NET_WM_WINDOW_TYPE_DROPDOWN_MENU)               \
                                X(_NET_WM_WINDOW_TYPE_POPUP_MENU) X(_NET_WM_WINDOW_TYPE_COMBO)             \
                                    X(_NET_WM_WINDOW_TYPE_UTILITY) X(_NET_WM_WINDOW_TYPE_DND)               \
                                        X(MANAGER) X(_XSETTINGS_S0) X(_XSETTINGS_SETTINGS)
#define INDEX(a) A##a,
#define NAME(a) #a,
enum { ATOMS(INDEX) COUNT };
static const char *names[] = {ATOMS(NAME)};
static xcb_atom_t atoms[COUNT];
#define A(a) atoms[A##a]
static xcb_connection_t *conn;
static uint32_t root, manager, focused;
enum { LIMIT_X = 512, PROPS = 8 };
typedef struct {
    uint32_t id, parent;
    uint64_t serial, surface;
    int x, y, w, h;
    bool menu, mapped, input, take, del, full;
    enum { SAYS_NOTHING, SAYS_MENU, SAYS_PICTURE } kind;
    char title[512], legacy[512], app[512];
    unsigned pending[PROPS];
    bool again[PROPS];
} Window;
static Window windows[LIMIT_X];
static struct {
    uint64_t id, serial;
} waiting[LIMIT_X];
static uint32_t props[PROPS];

static void send_now(void) {
    xcb_flush(conn);
    uint64_t one = 1;
    if (write(prod, &one, sizeof one) < 0) {}
}

static bool x_dark = true;
static uint32_t xsettings_serial;

static void xsettings_publish(void) {
    const struct {
        const char *name;
        int32_t value;
    } settings[] = {{"Gtk/ApplicationPreferDarkTheme", x_dark}, {"Xft/DPI", physical(96, output_scale) * 1024}};
    uint32_t serial = ++xsettings_serial, count = sizeof settings / sizeof *settings;
    uint8_t data[128] = {__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? XCB_IMAGE_ORDER_LSB_FIRST
                                                                   : XCB_IMAGE_ORDER_MSB_FIRST};
    memcpy(data + 4, &serial, 4);
    memcpy(data + 8, &count, 4);
    size_t at = 12;
    for (uint32_t i = 0; i < count; i++) {
        uint16_t len = strlen(settings[i].name);
        memcpy(data + at + 2, &len, 2);
        memcpy(data + at + 4, settings[i].name, len);
        at += 4 + ((len + 3) & ~3);
        memcpy(data + at, &serial, 4);
        memcpy(data + at + 4, &settings[i].value, 4);
        at += 8;
    }
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, manager, A(_XSETTINGS_SETTINGS), A(_XSETTINGS_SETTINGS),
                        8, at, data);
}

static void xsettings_start(void) {
    xsettings_publish();
    xcb_set_selection_owner(conn, manager, A(_XSETTINGS_S0), 0);
    xcb_client_message_event_t e = {.response_type = XCB_CLIENT_MESSAGE,
                                    .window = root,
                                    .type = A(MANAGER),
                                    .format = 32,
                                    .data.data32 = {XCB_CURRENT_TIME, A(_XSETTINGS_S0), manager}};
    xcb_send_event(conn, 0, root, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (char *)&e);
}

void x_appearance(bool dark) {
    x_dark = dark;
    if (!conn) return;
    xsettings_publish();
    send_now();
}

void x_density(void) {
    if (!conn) return;
    xsettings_publish();
    char text[32];
    int n = snprintf(text, sizeof text, "Xft.dpi:\t%d\n", physical(96, output_scale));
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, XCB_ATOM_RESOURCE_MANAGER,
                        XCB_ATOM_STRING, 8, n, text);
    send_now();
}

static Window *find_window(uint32_t id) {
    if (id)
        for (Window *w = windows; w < windows + LIMIT_X; w++)
            if (w->id == id) return w;
    return NULL;
}
static bool drag_icon(const Window *w);
static void publish(Window *w) {
    if (!w->surface) return;
    bool icon = drag_icon(w);
    Window *p = icon ? NULL : find_window(w->parent);
    vp_x_window(w->surface, w->id, *w->title ? w->title : w->legacy, w->app, p ? p->surface : 0,
                w->x - (p ? p->x : 0), w->y - (p ? p->y : 0), w->menu, w->full, icon);
}
static void pair_window(Window *w) {
    if (!w->serial || !w->mapped || w->surface) return;
    for (int i = 0; i < LIMIT_X; i++)
        if (waiting[i].serial == w->serial) {
            w->surface = waiting[i].id;
            waiting[i].serial = waiting[i].id = 0;
            if (w->menu && !w->parent) w->parent = focused;
            publish(w);
            return;
        }
}
void x_commit(uint64_t id, uint64_t serial) {
    for (int i = 0; i < LIMIT_X; i++)
        if (!waiting[i].id) {
            waiting[i].id = id;
            waiting[i].serial = serial;
            for (Window *w = windows; w < windows + LIMIT_X; w++)
                if (w->serial == serial) pair_window(w);
            return;
        }
}
void x_forget(uint64_t id) {
    for (int i = 0; i < LIMIT_X; i++) {
        if (waiting[i].id == id) waiting[i].id = waiting[i].serial = 0;
        if (windows[i].surface == id) windows[i].surface = windows[i].serial = 0;
    }
}
static void property(uint32_t id, uint32_t key, uint32_t type, int n, const void *data) {
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, id, key, type, 32, n, data);
}
static void protocol(Window *w, uint32_t atom) {
    xcb_client_message_event_t e = {.response_type = XCB_CLIENT_MESSAGE,
                                    .window = w->id,
                                    .type = A(WM_PROTOCOLS),
                                    .format = 32,
                                    .data.data32 = {atom, XCB_CURRENT_TIME}};
    xcb_send_event(conn, 0, w->id, 0, (char *)&e);
}
void x_close(uint32_t id) {
    Window *w = find_window(id);
    if (!w) return;
    if (w->del)
        protocol(w, A(WM_DELETE_WINDOW));
    else
        xcb_kill_client(conn, id);
    send_now();
}
void x_focus(uint32_t id) {
    if (!conn || focused == id) return;
    Window *w = find_window(id);
    focused = w ? id : 0;
    property(root, A(_NET_ACTIVE_WINDOW), XCB_ATOM_WINDOW, 1, &focused);
    xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, w && w->input ? id : XCB_NONE,
                        XCB_CURRENT_TIME);
    if (w && w->take) protocol(w, A(WM_TAKE_FOCUS));
    send_now();
}
static void notify_size(Window *w) {
    xcb_configure_notify_event_t e = {.response_type = XCB_CONFIGURE_NOTIFY,
                                      .event = w->id,
                                      .window = w->id,
                                      .x = w->x,
                                      .y = w->y,
                                      .width = w->w,
                                      .height = w->h};
    char packet[32] = {0};
    memcpy(packet, &e, sizeof e);
    xcb_send_event(conn, 0, w->id, XCB_EVENT_MASK_STRUCTURE_NOTIFY, packet);
}
void x_configure(uint32_t id, int x, int y, int width, int height) {
    Window *w = find_window(id);
    if (!w || (w->x == x && w->y == y && w->w == width && w->h == height)) return;
    w->x = x;
    w->y = y;
    w->w = width;
    w->h = height;
    xcb_configure_window(conn, id, 31, (uint32_t[]){x, y, width, height, 0});
    notify_size(w);
    send_now();
}
static void fetch(Window *w, int i) {
    if (w->pending[i])
        w->again[i] = true;
    else
        w->pending[i] = xcb_get_property(conn, 0, w->id, props[i], 0, 0, 128).sequence;
}
static bool contains(uint32_t *v, int n, uint32_t a) {
    for (int i = 0; i < n; i++)
        if (v[i] == a) return true;
    return false;
}
static int window_kind(uint32_t *types, int n) {
    if (contains(types, n, A(_NET_WM_WINDOW_TYPE_DND))) return SAYS_PICTURE;
    uint32_t menus[] = {A(_NET_WM_WINDOW_TYPE_MENU), A(_NET_WM_WINDOW_TYPE_DROPDOWN_MENU),
                        A(_NET_WM_WINDOW_TYPE_POPUP_MENU), A(_NET_WM_WINDOW_TYPE_COMBO),
                        A(_NET_WM_WINDOW_TYPE_UTILITY)};
    for (int i = 0; i < sizeof menus / sizeof *menus; i++)
        if (contains(types, n, menus[i])) return SAYS_MENU;
    return SAYS_NOTHING;
}
static bool properties(void) {
    bool any = false;
    for (Window *w = windows; w < windows + LIMIT_X; w++)
        if (w->id)
            for (int i = 0; i < PROPS; i++) {
                void *reply = NULL;
                if (!w->pending[i] || !xcb_poll_for_reply(conn, w->pending[i], &reply, NULL)) continue;
                w->pending[i] = 0;
                any = true;
                if (w->again[i]) {
                    w->again[i] = false;
                    fetch(w, i);
                }
                xcb_get_property_reply_t *r = reply;
                if (!r) continue;
                uint32_t *v = xcb_get_property_value(r);
                int len = xcb_get_property_value_length(r), n = r->format == 32 ? len / 4 : 0;
                bool old_input = w->input, old_take = w->take;
                if (i < 2) {
                    char *s = i ? w->legacy : w->title;
                    int bytes = r->format == 8 ? SDL_min(len, 511) : 0;
                    if (i == 1 && r->type == XCB_ATOM_STRING) {
                        const uint8_t *src = (const uint8_t *)v;
                        int out = 0;
                        for (int k = 0; k < len && out < 511; k++) {
                            uint8_t ch = src[k];
                            if (ch < 0x80) s[out++] = (char)ch;
                            else if (out + 2 <= 511) {
                                s[out++] = (char)(0xC0 | (ch >> 6));
                                s[out++] = (char)(0x80 | (ch & 0x3F));
                            } else break;
                        }
                        s[out] = 0;
                    } else {
                        if (bytes > 0) memcpy(s, v, bytes);
                        if (len > 511 && bytes > 0) {
                            while (bytes > 0 && ((unsigned char)s[bytes - 1] & 0xC0) == 0x80) bytes--;
                            if (bytes > 0 && ((unsigned char)s[bytes - 1] & 0x80) != 0) bytes--;
                        }
                        s[bytes] = 0;
                    }
                } else if (i == 2) {
                    w->del = contains(v, n, A(WM_DELETE_WINDOW));
                    w->take = contains(v, n, A(WM_TAKE_FOCUS));
                } else if (i == 3)
                    w->input = n < 2 || !(v[0] & 1) || v[1];
                else if (i == 4) {
                    if (n) w->parent = v[0];
                } else if (i == 5)
                    w->full = contains(v, n, A(_NET_WM_STATE_FULLSCREEN));
                else if (i == 6)
                    w->kind = window_kind(v, n);
                else {
                    // WM_CLASS carries the instance and then the class, each terminated by NUL.
                    const char *s = (const char *)v;
                    int bytes = r->format == 8 ? len : 0;
                    const char *end = memchr(s, 0, bytes);
                    if (end && end + 1 < s + bytes && end[1]) {
                        bytes -= (int)(end + 1 - s);
                        s = end + 1;
                    }
                    bytes = SDL_min(bytes, sizeof w->app - 1);
                    memcpy(w->app, s, bytes);
                    w->app[bytes] = 0;
                }
                if (w->id == focused && (old_input != w->input || old_take != w->take)) {
                    focused = 0;
                    x_focus(w->id);
                }
                free(r);
                publish(w);
            }
    return any;
}
#include "xselection.c"
#include "xdnd.c"

static void event(xcb_generic_event_t *e) {
    int type = e->response_type & 127;
    if (e->response_type & 128 && type != XCB_CLIENT_MESSAGE && type != XCB_SELECTION_NOTIFY) return;
    selection_event(e, type);
    xdnd_event(e, type);
    switch (type) {
    case XCB_CREATE_NOTIFY: {
        xcb_create_notify_event_t *c = (void *)e;
        if (c->parent != root || c->window == manager || find_window(c->window)) break;
        for (Window *w = windows; w < windows + LIMIT_X; w++)
            if (!w->id) {
                *w = (Window){.id = c->window,
                              .menu = c->override_redirect,
                              .x = c->x,
                              .y = c->y,
                              .w = c->width,
                              .h = c->height,
                              .input = true};
                xcb_change_window_attributes(conn, w->id, XCB_CW_EVENT_MASK,
                                             (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
                break;
            }
        break;
    }
    case XCB_MAP_REQUEST:
    case XCB_MAP_NOTIFY: {
        uint32_t id = ((xcb_map_notify_event_t *)e)->window;
        Window *w = find_window(id);
        if (!w || w->mapped) break;
        w->mapped = true;
        if (type == XCB_MAP_NOTIFY) w->menu = ((xcb_map_notify_event_t *)e)->override_redirect;
        for (int i = 0; i < PROPS; i++)
            fetch(w, i);
        if (type == XCB_MAP_REQUEST) {
            property(id, A(WM_STATE), A(WM_STATE), 2, (uint32_t[]){1, 0});
            xcb_map_window(conn, id);
        }
        pair_window(w);
        break;
    }
    case XCB_UNMAP_NOTIFY:
    case XCB_DESTROY_NOTIFY: {
        Window *w = find_window(((xcb_destroy_notify_event_t *)e)->window);
        if (!w) break;
        if (focused == w->id) x_focus(0);
        if (w->surface) vp_x_window(w->surface, 0, NULL, NULL, 0, 0, 0, false, false, false);
        w->mapped = false;
        w->surface = w->serial = 0;
        if (type == XCB_DESTROY_NOTIFY) {
            for (int i = 0; i < PROPS; i++)
                if (w->pending[i]) xcb_discard_reply(conn, w->pending[i]);
            *w = (Window){0};
        } else
            xcb_delete_property(conn, w->id, A(WM_STATE));
        break;
    }
    case XCB_CONFIGURE_REQUEST: {
        xcb_configure_request_event_t *q = (void *)e;
        Window *w = find_window(q->window);
        if (!w) break;
        if (w->mapped)
            notify_size(w);
        else {
            uint32_t values[] = {q->x,       q->y,         q->width, q->height, q->border_width,
                                 q->sibling, q->stack_mode};
            int n = 0;
            for (int i = 0; i < 7; i++)
                if (q->value_mask & (1 << i)) values[n++] = values[i];
            xcb_configure_window(conn, w->id, q->value_mask, values);
        }
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *q = (void *)e;
        Window *w = find_window(q->window);
        if (w && (w->menu || !w->mapped)) {
            w->x = q->x;
            w->y = q->y;
            w->w = q->width;
            w->h = q->height;
            publish(w);
        }
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *p = (void *)e;
        Window *w = find_window(p->window);
        if (w && w->mapped)
            for (int i = 0; i < PROPS; i++)
                if (props[i] == p->atom) fetch(w, i);
        break;
    }
    case XCB_CLIENT_MESSAGE: {
        xcb_client_message_event_t *m = (void *)e;
        Window *w = find_window(m->window);
        if (!w || m->format != 32) break;
        uint32_t *d = m->data.data32;
        if (m->type == A(_NET_ACTIVE_WINDOW) && w->mapped && !w->menu && w->surface)
            vp_x_activate(w->surface);
        if (m->type == A(WL_SURFACE_SERIAL)) {
            w->serial = ((uint64_t)d[1] << 32) | d[0];
            pair_window(w);
        }
        if (m->type == A(_NET_WM_STATE) && d[0] <= 2 && contains(d + 1, 2, A(_NET_WM_STATE_FULLSCREEN))) {
            w->full = d[0] == 2 ? !w->full : d[0];
            property(w->id, A(_NET_WM_STATE), XCB_ATOM_ATOM, w->full, &A(_NET_WM_STATE_FULLSCREEN));
            publish(w);
        }
        break;
    }
    }
}
static int receive(int fd, uint32_t mask, void *data) {
    uint64_t count;
    while (read(prod, &count, sizeof count) > 0) {}
    for (bool busy = true; busy;) {
        busy = false;
        xcb_generic_event_t *e;
        while ((e = xcb_poll_for_event(conn))) {
            event(e);
            free(e);
            busy = true;
        }
        if (properties()) busy = true;
        if (selection_reply()) busy = true;
        if (xdnd_reply()) busy = true;
        xcb_flush(conn);
    }
    if (xcb_connection_has_error(conn)) kill(pid, SIGKILL);
    return 0;
}
static void xwm_stop(void) {
    if (!conn) return;
    xdnd_stop();
    selection_stop();
    xcb_disconnect(conn);
    conn = NULL;
    focused = 0;
    memset(windows, 0, sizeof windows);
    memset(waiting, 0, sizeof waiting);
}
static bool xwm_start(int fd) {
    wm = -1;
    prod = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    conn = xcb_connect_to_fd(fd, NULL);
    if (xcb_connection_has_error(conn)) return false;
    root = xcb_setup_roots_iterator(xcb_get_setup(conn)).data->root;
    xcb_intern_atom_cookie_t cookies[COUNT];
    for (int i = 0; i < COUNT; i++)
        cookies[i] = xcb_intern_atom(conn, 0, strlen(names[i]), names[i]);
    for (int i = 0; i < COUNT; i++) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(conn, cookies[i], NULL);
        if (!r) return false;
        atoms[i] = r->atom;
        free(r);
    }
    memcpy(props,
           (uint32_t[]){A(_NET_WM_NAME), XCB_ATOM_WM_NAME, A(WM_PROTOCOLS), XCB_ATOM_WM_HINTS,
                        XCB_ATOM_WM_TRANSIENT_FOR, A(_NET_WM_STATE), A(_NET_WM_WINDOW_TYPE), XCB_ATOM_WM_CLASS},
           sizeof props);
    manager = xcb_generate_id(conn);
    xcb_create_window(conn, 0, manager, root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, 0,
                      XCB_CW_EVENT_MASK, (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
    uint32_t supported[] = {A(_NET_WM_NAME), A(_NET_WM_STATE), A(_NET_WM_STATE_FULLSCREEN),
                            A(_NET_SUPPORTING_WM_CHECK), A(_NET_ACTIVE_WINDOW)};
    property(root, A(_NET_SUPPORTED), XCB_ATOM_ATOM, sizeof supported / sizeof *supported, supported);
    property(root, A(_NET_SUPPORTING_WM_CHECK), XCB_ATOM_WINDOW, 1, &manager);
    property(manager, A(_NET_SUPPORTING_WM_CHECK), XCB_ATOM_WINDOW, 1, &manager);
    xcb_change_property(conn, 0, manager, A(_NET_WM_NAME), A(UTF8_STRING), 8, 7, "Vampire");
    xcb_set_selection_owner(conn, manager, A(_NET_WM_CM_S0), 0);
    xsettings_start();
    selection_start();
    xdnd_start();
    if (output_scale != ONE) x_density();
    xcb_change_window_attributes(
        conn, root, XCB_CW_EVENT_MASK,
        (uint32_t[]){XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY});
    xcb_composite_redirect_subwindows(conn, root, XCB_COMPOSITE_REDIRECT_MANUAL);
    xcb_set_selection_owner(conn, manager, A(WM_S0), 0);
    nudge = wl_event_loop_add_fd(loop, prod, WL_EVENT_READABLE, receive, NULL);
    io = wl_event_loop_add_fd(loop, xcb_get_file_descriptor(conn), WL_EVENT_READABLE, receive, NULL);
    receive(0, 0, NULL);
    return io && nudge;
}
