#include <xcb/xcb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

static xcb_connection_t *c;
static xcb_window_t root, win, menu;
static xcb_atom_t atom(const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, strlen(name), name), NULL);
    assert(r);
    uint32_t a = r->atom;
    free(r);
    return a;
}
static uint32_t create(int x, int y, int popup) {
    uint32_t id = xcb_generate_id(c);
    xcb_create_window(c, 0, id, root, x, y, 160, 100, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, 0,
                      XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
                      (uint32_t[]){popup ? 0x0033ff : 0x00a000, popup,
                                   XCB_EVENT_MASK_FOCUS_CHANGE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_BUTTON_PRESS |
                                       XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE});
    return id;
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    c = xcb_connect(NULL, NULL);
    assert(!xcb_connection_has_error(c));
    root = xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
    win = create(0, 0, 0);
    uint32_t utf = atom("UTF8_STRING"), clip = atom("CLIPBOARD"), incr = atom("INCR"),
             prop = atom("TEST_TEXT"), del = atom("WM_DELETE_WINDOW");
    int x = 0, y = 0, read_mode = 0, writing = 0;
    xcb_selection_request_event_t req = {0};
    if (argc == 1) {
        xcb_change_property(c, 0, win, atom("_NET_WM_NAME"), utf, 8, 9, "Tile test");
        xcb_change_property(c, 0, win, atom("WM_PROTOCOLS"), XCB_ATOM_ATOM, 32, 1, &del);
        static const char wm_class[] = "instance\0TestClass";
        xcb_change_property(c, 0, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof wm_class, wm_class);
        xcb_map_window(c, win);
    } else if (!strcmp(argv[1], "paste"))
        xcb_convert_selection(c, win, clip, utf, prop, 0);
    else
        xcb_set_selection_owner(c, win, clip, 0);
    for (;;) {
        xcb_flush(c);
        xcb_generic_event_t *e = xcb_wait_for_event(c);
        if (!e) return 1;
        int t = e->response_type & 127;
        if (t == XCB_CONFIGURE_NOTIFY) {
            xcb_configure_notify_event_t *q = (void *)e;
            if (q->window == win) {
                x = q->x;
                y = q->y;
                printf("tile %d %d %d %d\n", x, y, q->width, q->height);
            }
        }
        if (t == XCB_CLIENT_MESSAGE && ((xcb_client_message_event_t *)e)->data.data32[0] == del) {
            puts("closed");
            return 0;
        }
        if (t == XCB_FOCUS_IN) puts("focus");
        if (t == XCB_KEY_PRESS) {
            int code = ((xcb_key_press_event_t *)e)->detail;
            printf("key %d\n", code);
            if (code == 54)
                xcb_change_property(c, 0, win, atom("_NET_WM_NAME"), utf, 8, 7, "Changed");
            if (code == 56) {
                xcb_client_message_event_t msg = {.response_type = XCB_CLIENT_MESSAGE,
                                                  .window = win,
                                                  .type = atom("_NET_WM_STATE"),
                                                  .format = 32,
                                                  .data.data32 = {2, atom("_NET_WM_STATE_FULLSCREEN")}};
                xcb_send_event(c, 0, root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT, (char *)&msg);
            }
        }
        if (t == XCB_BUTTON_PRESS) {
            xcb_button_press_event_t *b = (void *)e;
            printf("%s %d %d\n", b->event == menu ? "menu" : "button", b->event_x, b->event_y);
            if (!menu) {
                menu = create(x + 120, y + 60, 1);
                xcb_change_property(c, 0, menu, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &win);
                xcb_map_window(c, menu);
            }
        }
        if (t == XCB_SELECTION_REQUEST) {
            req = *(xcb_selection_request_event_t *)e;
            xcb_change_window_attributes(c, req.requestor, XCB_CW_EVENT_MASK,
                                         (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
            xcb_change_property(c, 0, req.requestor, req.property, incr, 32, 1, (uint32_t[]){131072});
            xcb_selection_notify_event_t n = {.response_type = XCB_SELECTION_NOTIFY,
                                              .time = req.time,
                                              .requestor = req.requestor,
                                              .target = req.target,
                                              .selection = clip,
                                              .property = req.property};
            char packet[32] = {0};
            memcpy(packet, &n, sizeof n);
            xcb_send_event(c, 0, req.requestor, 0, packet);
            writing = 3;
        }
        xcb_property_notify_event_t *p = (void *)e;
        if (t == XCB_PROPERTY_NOTIFY && writing && p->atom == req.property && p->state) {
            char block[65536];
            memset(block, 'X', sizeof block);
            xcb_change_property(c, 0, req.requestor, req.property, utf, 8, --writing ? sizeof block : 0,
                                block);
            if (!strcmp(argv[1], "interrupt")) {
                xcb_flush(c);
                puts("partial");
                writing = 0;
            }
            if (!writing) puts("sent");
        }
        if (t == XCB_SELECTION_NOTIFY ||
            (t == XCB_PROPERTY_NOTIFY && read_mode && p->atom == prop && !p->state)) {
            xcb_get_property_reply_t *r =
                xcb_get_property_reply(c, xcb_get_property(c, 1, win, prop, 0, 0, 65536), NULL);
            assert(r && r->type);
            if (r->type == incr)
                read_mode = 1;
            else {
                int n = xcb_get_property_value_length(r);
                fwrite(xcb_get_property_value(r), 1, n, stdout);
                if (!n || !read_mode) return 0;
            }
            free(r);
        }
        free(e);
    }
}
