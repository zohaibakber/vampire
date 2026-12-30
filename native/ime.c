#define _GNU_SOURCE
#include "ime.h"
#include "seat.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "generated/text-input-v3.h"
#include "generated/text-input-v3.c"
#include "generated/input-method-v2.h"
#include "generated/input-method-v2.c"
#include "generated/virtual-keyboard-v1.h"
#include "generated/virtual-keyboard-v1.c"

typedef struct wl_resource Resource;
typedef struct wl_client Client;

#define KEY_LIMIT 768
#define COORD_LIMIT 65536
#define TEXT_LIMIT 4000
#define KEYMAP_LIMIT (1024 * 1024)

typedef struct {
    char *surrounding_text;
    int32_t cursor, anchor;
    uint32_t change_cause;
    uint32_t content_hint, content_purpose;
    SDL_Rect cursor_rect;
    bool has_surrounding, has_content_type, has_cursor_rect;
    bool enabled;
} TextState;

typedef struct {
    struct wl_list link;
    Resource *resource;
    Resource *focused_surface;
    struct wl_listener surface_destroy;
    TextState pending, current;
    bool pending_enable_called;
    uint32_t commit_count;
} TextInput;

typedef struct {
    char *commit_text;
    char *preedit_text;
    int32_t cursor_begin, cursor_end;
    uint32_t delete_before, delete_after;
    bool has_commit, has_preedit;
} ImState;

typedef struct InputMethod InputMethod;

typedef struct {
    Resource *resource;
    InputMethod *im;
    bool down[KEY_LIMIT];
} KeyboardGrab;

struct ImePopup {
    struct wl_list link;
    Resource *resource;
    InputMethod *im;
    void *owner;
    SDL_Rect last_rect;
    bool sent_rect;
};

struct InputMethod {
    Resource *resource;
    bool active;
    uint32_t done_count, since; // done events sent, and how many when it last became active
    ImState pending;
    KeyboardGrab *grab;
    struct wl_list popups;
};

typedef struct {
    struct wl_list link;
    Resource *resource;
    bool has_keymap;
    uint32_t keymap_format;
    char *keymap_text;
    size_t keymap_size;
    uint64_t keymap_id;
    bool down[KEY_LIMIT];
} VirtualKeyboard;

static struct {
    struct wl_display *display;
    const ImeHost *host;
    struct wl_global *ti_global, *im_global, *vk_global;
    struct wl_list text_inputs, virtual_keyboards;
    Resource *focused_surface;
    struct wl_listener focus_destroy;
    TextInput *active_ti;
    InputMethod *im;
    uint64_t next_keymap_id;
} ime;

static int32_t clamped(int32_t v) { return SDL_clamp(v, -COORD_LIMIT, COORD_LIMIT); }

static bool same_user(Client *c) {
    uid_t uid = (uid_t)-1;
    wl_client_get_credentials(c, NULL, &uid, NULL);
    return uid == getuid();
}

static void mark_dirty(void) {
    if (ime.host && ime.host->mark_dirty) ime.host->mark_dirty();
}

static void text_state_reset(TextState *s) {
    free(s->surrounding_text);
    memset(s, 0, sizeof *s);
}

static void im_state_reset(ImState *s) {
    free(s->commit_text);
    free(s->preedit_text);
    memset(s, 0, sizeof *s);
}

static void destroy_request(Client *c, Resource *r) { wl_resource_destroy(r); }

// --- Keyboard grab helpers ---

static bool send_grab_keymap(Resource *r) {
    size_t size = 0;
    const char *text = seat_keymap_text(&size, NULL);
    if (!text || !size) return false;
    int fd = memfd_create("vampire-im-keymap", MFD_CLOEXEC);
    if (fd < 0) return false;
    bool ok = write(fd, text, size) == (ssize_t)size;
    if (ok) zwp_input_method_keyboard_grab_v2_send_keymap(r, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    close(fd);
    return ok;
}

static void send_grab_modifiers(KeyboardGrab *g, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    zwp_input_method_keyboard_grab_v2_send_modifiers(g->resource, seat_next_serial(), dep, lat, lock, grp);
}

void ime_grab_release_keys(void) {
    if (!ime.im || !ime.im->grab) return;
    KeyboardGrab *g = ime.im->grab;
    uint32_t time = seat_now();
    for (uint32_t i = 0; i < KEY_LIMIT; i++) {
        if (!g->down[i]) continue;
        g->down[i] = false;
        zwp_input_method_keyboard_grab_v2_send_key(
            g->resource, seat_next_serial(), time, i, WL_KEYBOARD_KEY_STATE_RELEASED);
    }
}

bool ime_grabbed(void) {
    return ime.im && ime.im->active && ime.im->grab;
}

void ime_grab_key(uint32_t evdev, bool down, uint32_t depressed, uint32_t latched,
                  uint32_t locked, uint32_t group, bool mods_changed) {
    if (!ime_grabbed() || evdev >= KEY_LIMIT) return;
    KeyboardGrab *g = ime.im->grab;
    // Ignore releases for keys that were pressed before this grab began.
    bool send_key = down ? !g->down[evdev] : g->down[evdev];
    g->down[evdev] = down;
    uint32_t serial = seat_next_serial();
    if (send_key) {
        zwp_input_method_keyboard_grab_v2_send_key(
            g->resource, serial, seat_now(), evdev,
            down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    if (mods_changed) {
        zwp_input_method_keyboard_grab_v2_send_modifiers(
            g->resource, serial, depressed, latched, locked, group);
    }
}

void ime_grab_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    if (!ime_grabbed()) return;
    send_grab_modifiers(ime.im->grab, depressed, latched, locked, group);
}

void ime_repeat(int rate, int delay) {
    if (ime.im && ime.im->grab)
        zwp_input_method_keyboard_grab_v2_send_repeat_info(ime.im->grab->resource, rate, delay);
}

// --- Input method state relay ---

static void im_send_state_and_done(InputMethod *im, const TextInput *ti) {
    if (ti->current.has_surrounding && ti->current.surrounding_text) {
        zwp_input_method_v2_send_surrounding_text(
            im->resource, ti->current.surrounding_text,
            (uint32_t)ti->current.cursor, (uint32_t)ti->current.anchor);
    }
    zwp_input_method_v2_send_text_change_cause(im->resource, ti->current.change_cause);
    if (ti->current.has_content_type) {
        zwp_input_method_v2_send_content_type(
            im->resource, ti->current.content_hint, ti->current.content_purpose);
    }
    zwp_input_method_v2_send_done(im->resource);
    im->done_count++;
}

static void im_activate(const TextInput *ti) {
    if (!ime.im) return;
    bool was_active = ime.im->active;
    ime.im->active = true;
    zwp_input_method_v2_send_activate(ime.im->resource);
    im_send_state_and_done(ime.im, ti);
    ime.im->since = ime.im->done_count;
    mark_dirty();
    if (!was_active && ime.im->grab) {
        seat_release_app_keys();
        uint32_t dep, lat, lock, grp;
        seat_modifiers(&dep, &lat, &lock, &grp);
        send_grab_modifiers(ime.im->grab, dep, lat, lock, grp);
    }
}

static void im_deactivate(void) {
    if (!ime.im || !ime.im->active) return;
    ime_grab_release_keys();
    ime.im->active = false;
    zwp_input_method_v2_send_deactivate(ime.im->resource);
    zwp_input_method_v2_send_done(ime.im->resource);
    ime.im->done_count++;
    ImePopup *p;
    wl_list_for_each(p, &ime.im->popups, link) p->sent_rect = false;
    seat_sync_app_modifiers();
    mark_dirty();
}

// --- zwp_text_input_v3 ---

static void ti_clear_surface(TextInput *ti) {
    if (!ti->focused_surface) return;
    wl_list_remove(&ti->surface_destroy.link);
    ti->focused_surface = NULL;
}

static void ti_surface_gone(struct wl_listener *l, void *data) {
    TextInput *ti = wl_container_of(l, ti, surface_destroy);
    ti_clear_surface(ti);
    text_state_reset(&ti->pending);
    text_state_reset(&ti->current);
    ti->pending_enable_called = false;
    if (ime.active_ti == ti) {
        ime.active_ti = NULL;
        im_deactivate();
    }
}

static void ti_send_enter(TextInput *ti, Resource *surface) {
    ti_clear_surface(ti);
    text_state_reset(&ti->pending);
    text_state_reset(&ti->current);
    ti->pending_enable_called = false;
    ti->focused_surface = surface;
    ti->surface_destroy.notify = ti_surface_gone;
    wl_resource_add_destroy_listener(surface, &ti->surface_destroy);
    zwp_text_input_v3_send_enter(ti->resource, surface);
}

static void ti_send_leave(TextInput *ti) {
    if (!ti->focused_surface) return;
    if (ime.active_ti == ti) {
        ime.active_ti = NULL;
        im_deactivate();
    }
    Resource *old = ti->focused_surface;
    ti_clear_surface(ti);
    text_state_reset(&ti->pending);
    text_state_reset(&ti->current);
    ti->pending_enable_called = false;
    zwp_text_input_v3_send_leave(ti->resource, old);
}

static void ti_enable(Client *c, Resource *r) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    text_state_reset(&ti->pending);
    ti->pending.enabled = true;
    ti->pending_enable_called = true;
}

static void ti_disable(Client *c, Resource *r) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    text_state_reset(&ti->pending);
    ti->pending.enabled = false;
    ti->pending_enable_called = false;
}

static void ti_set_surrounding(Client *c, Resource *r, const char *text, int32_t cursor, int32_t anchor) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti || !text) return;
    size_t len = strnlen(text, TEXT_LIMIT + 1);
    if (len > TEXT_LIMIT || cursor < 0 || anchor < 0 || (size_t)cursor > len || (size_t)anchor > len)
        return;
    char *copy = strdup(text);
    if (!copy) { wl_client_post_no_memory(c); return; }
    free(ti->pending.surrounding_text);
    ti->pending.surrounding_text = copy;
    ti->pending.cursor = cursor;
    ti->pending.anchor = anchor;
    ti->pending.has_surrounding = true;
}

static void ti_set_change_cause(Client *c, Resource *r, uint32_t cause) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    if (cause <= ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER) ti->pending.change_cause = cause;
}

static void ti_set_content_type(Client *c, Resource *r, uint32_t hint, uint32_t purpose) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti->pending.content_hint = hint;
    ti->pending.content_purpose = purpose;
    ti->pending.has_content_type = true;
}

static void ti_set_cursor_rect(Client *c, Resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    ti->pending.cursor_rect = (SDL_Rect){clamped(x), clamped(y), SDL_clamp(w, 0, COORD_LIMIT), SDL_clamp(h, 0, COORD_LIMIT)};
    ti->pending.has_cursor_rect = true;
}

static void ti_commit(Client *c, Resource *r) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    // The spec counts every commit on this object as the serial for done events.
    ti->commit_count++;
    uint32_t cause = ti->pending.change_cause;
    ti->pending.change_cause = ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD;
    bool re_enable = ti->pending_enable_called;
    ti->pending_enable_called = false;

    if (!ti->focused_surface) return;
    if (ti->pending.enabled && ime.active_ti && ime.active_ti != ti) return;

    char *copy = NULL;
    if (ti->pending.surrounding_text) {
        copy = strdup(ti->pending.surrounding_text);
        if (!copy) { wl_client_post_no_memory(c); return; }
    }
    text_state_reset(&ti->current);
    ti->current = ti->pending;
    ti->current.surrounding_text = copy;
    ti->current.change_cause = cause;

    if (ti->current.enabled) {
        bool was_active = (ime.active_ti == ti);
        ime.active_ti = ti;
        if (!was_active || re_enable) im_activate(ti);
        else if (ime.im) im_send_state_and_done(ime.im, ti);
    } else {
        text_state_reset(&ti->current);
        text_state_reset(&ti->pending);
        if (ime.active_ti == ti) {
            ime.active_ti = NULL;
            im_deactivate();
        }
    }
}

static const struct zwp_text_input_v3_interface ti_impl = {
    .destroy = destroy_request,
    .enable = ti_enable,
    .disable = ti_disable,
    .set_surrounding_text = ti_set_surrounding,
    .set_text_change_cause = ti_set_change_cause,
    .set_content_type = ti_set_content_type,
    .set_cursor_rectangle = ti_set_cursor_rect,
    .commit = ti_commit,
};

static void ti_destroyed(Resource *r) {
    TextInput *ti = wl_resource_get_user_data(r);
    if (!ti) return;
    if (ime.active_ti == ti) {
        ime.active_ti = NULL;
        im_deactivate();
    }
    ti_clear_surface(ti);
    wl_list_remove(&ti->link);
    text_state_reset(&ti->pending);
    text_state_reset(&ti->current);
    free(ti);
}

static void get_text_input(Client *c, Resource *manager, uint32_t id, Resource *seat_res) {
    Resource *r = wl_resource_create(c, &zwp_text_input_v3_interface, wl_resource_get_version(manager), id);
    if (!r) { wl_client_post_no_memory(c); return; }
    if (!seat_valid(seat_res)) {
        wl_resource_set_implementation(r, &ti_impl, NULL, NULL);
        return;
    }
    TextInput *ti = calloc(1, sizeof *ti);
    if (!ti) { wl_resource_destroy(r); wl_client_post_no_memory(c); return; }
    ti->resource = r;
    wl_resource_set_implementation(r, &ti_impl, ti, ti_destroyed);
    wl_list_insert(&ime.text_inputs, &ti->link);
    if (ime.focused_surface && wl_resource_get_client(ime.focused_surface) == c)
        ti_send_enter(ti, ime.focused_surface);
}

static const struct zwp_text_input_manager_v3_interface ti_manager_impl = {
    .destroy = destroy_request,
    .get_text_input = get_text_input,
};

static void bind_ti_manager(Client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zwp_text_input_manager_v3_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &ti_manager_impl, NULL, NULL);
}

// --- zwp_input_method_v2 ---

static void popup_destroyed(Resource *r) {
    ImePopup *p = wl_resource_get_user_data(r);
    if (!p) return;
    if (p->owner && ime.host && ime.host->popup_gone) ime.host->popup_gone(p->owner);
    wl_list_remove(&p->link);
    free(p);
    mark_dirty();
}

static const struct zwp_input_popup_surface_v2_interface popup_impl = {
    .destroy = destroy_request,
};

static void grab_destroyed(Resource *r) {
    KeyboardGrab *g = wl_resource_get_user_data(r);
    if (!g) return;
    if (g->im && g->im->grab == g) g->im->grab = NULL;
    free(g);
    seat_sync_app_modifiers();
}

static const struct zwp_input_method_keyboard_grab_v2_interface grab_impl = {
    .release = destroy_request,
};

static void im_commit_string(Client *c, Resource *r, const char *text) {
    InputMethod *im = wl_resource_get_user_data(r);
    if (!im || !text) return;
    if (strnlen(text, TEXT_LIMIT + 1) > TEXT_LIMIT) return;
    char *copy = strdup(text);
    if (!copy) { wl_client_post_no_memory(c); return; }
    free(im->pending.commit_text);
    im->pending.commit_text = copy;
    im->pending.has_commit = true;
}

static void im_set_preedit(Client *c, Resource *r, const char *text, int32_t begin, int32_t end) {
    InputMethod *im = wl_resource_get_user_data(r);
    if (!im || !text) return;
    size_t len = strnlen(text, TEXT_LIMIT + 1);
    if (len > TEXT_LIMIT) return;
    char *copy = strdup(text);
    if (!copy) { wl_client_post_no_memory(c); return; }
    free(im->pending.preedit_text);
    im->pending.preedit_text = copy;
    if (begin == -1 && end == -1) {
        im->pending.cursor_begin = im->pending.cursor_end = -1;
    } else {
        im->pending.cursor_begin = SDL_clamp(begin, 0, (int32_t)len);
        im->pending.cursor_end = SDL_clamp(end, 0, (int32_t)len);
    }
    im->pending.has_preedit = true;
}

static void im_delete_surrounding(Client *c, Resource *r, uint32_t before, uint32_t after) {
    InputMethod *im = wl_resource_get_user_data(r);
    if (!im) return;
    im->pending.delete_before = before;
    im->pending.delete_after = after;
}

static void im_commit(Client *c, Resource *r, uint32_t serial) {
    InputMethod *im = wl_resource_get_user_data(r);
    if (!im) return;
    ImState st = im->pending;
    memset(&im->pending, 0, sizeof im->pending);
    // The text may have changed since the input method last looked, which is fine. What it
    // meant for an earlier field is not.
    if (im->done_count - serial <= im->done_count - im->since && im->active && ime.active_ti && ime.active_ti->focused_surface) {
        TextInput *ti = ime.active_ti;
        if (st.has_preedit) {
            zwp_text_input_v3_send_preedit_string(
                ti->resource, st.preedit_text, st.cursor_begin, st.cursor_end);
        }
        if (st.has_commit)
            zwp_text_input_v3_send_commit_string(ti->resource, st.commit_text);
        if (st.delete_before || st.delete_after)
            zwp_text_input_v3_send_delete_surrounding_text(ti->resource, st.delete_before, st.delete_after);
        zwp_text_input_v3_send_done(ti->resource, ti->commit_count);
    }
    im_state_reset(&st);
}

static void im_get_popup(Client *c, Resource *r, uint32_t id, Resource *surface) {
    InputMethod *im = wl_resource_get_user_data(r);
    Resource *pr = wl_resource_create(c, &zwp_input_popup_surface_v2_interface, wl_resource_get_version(r), id);
    if (!pr) { wl_client_post_no_memory(c); return; }
    if (!im || !ime.host || !ime.host->claim_popup) {
        wl_resource_set_implementation(pr, &popup_impl, NULL, NULL);
        return;
    }
    ImePopup *p = calloc(1, sizeof *p);
    if (!p) { wl_resource_destroy(pr); wl_client_post_no_memory(c); return; }
    void *owner = ime.host->claim_popup(r, surface, p);
    if (!owner) {
        free(p);
        wl_resource_destroy(pr);
        return;
    }
    p->resource = pr;
    p->im = im;
    p->owner = owner;
    wl_resource_set_implementation(pr, &popup_impl, p, popup_destroyed);
    wl_list_insert(&im->popups, &p->link);
    if (im->active) mark_dirty();
}

static void im_grab_keyboard(Client *c, Resource *r, uint32_t id) {
    InputMethod *im = wl_resource_get_user_data(r);
    Resource *gr = wl_resource_create(c, &zwp_input_method_keyboard_grab_v2_interface, wl_resource_get_version(r), id);
    if (!gr) { wl_client_post_no_memory(c); return; }
    if (!im || im->grab) {
        wl_resource_set_implementation(gr, &grab_impl, NULL, NULL);
        return;
    }
    KeyboardGrab *g = calloc(1, sizeof *g);
    if (!g) { wl_resource_destroy(gr); wl_client_post_no_memory(c); return; }
    g->resource = gr;
    g->im = im;
    im->grab = g;
    wl_resource_set_implementation(gr, &grab_impl, g, grab_destroyed);
    if (!send_grab_keymap(gr)) { wl_client_post_no_memory(c); return; }
    int rate = 25, delay = 600;
    seat_repeat_info(&rate, &delay);
    zwp_input_method_keyboard_grab_v2_send_repeat_info(gr, rate, delay);
    if (im->active) seat_release_app_keys();
    uint32_t dep, lat, lock, grp;
    seat_modifiers(&dep, &lat, &lock, &grp);
    send_grab_modifiers(g, dep, lat, lock, grp);
}

static const struct zwp_input_method_v2_interface im_impl = {
    .commit_string = im_commit_string,
    .set_preedit_string = im_set_preedit,
    .delete_surrounding_text = im_delete_surrounding,
    .commit = im_commit,
    .get_input_popup_surface = im_get_popup,
    .grab_keyboard = im_grab_keyboard,
    .destroy = destroy_request,
};

static void im_destroyed(Resource *r) {
    InputMethod *im = wl_resource_get_user_data(r);
    if (!im) return;
    ImePopup *p, *next;
    wl_list_for_each_safe(p, next, &im->popups, link) {
        if (p->owner && ime.host && ime.host->popup_gone) ime.host->popup_gone(p->owner);
        wl_resource_set_user_data(p->resource, NULL);
        wl_list_remove(&p->link);
        free(p);
    }
    bool had_grab = im->grab != NULL;
    if (im->grab) {
        wl_resource_set_user_data(im->grab->resource, NULL);
        free(im->grab);
        im->grab = NULL;
    }
    if (ime.im == im) ime.im = NULL;
    // Clear any lingering preedit on the focused app when the input method disappears.
    if (im->active && ime.active_ti && ime.active_ti->focused_surface)
        zwp_text_input_v3_send_done(ime.active_ti->resource, ime.active_ti->commit_count);
    im_state_reset(&im->pending);
    free(im);
    if (had_grab) seat_sync_app_modifiers();
    mark_dirty();
}

static void get_input_method(Client *c, Resource *manager, Resource *seat_res, uint32_t id) {
    Resource *r = wl_resource_create(c, &zwp_input_method_v2_interface, wl_resource_get_version(manager), id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &im_impl, NULL, im_destroyed);
    if (ime.im || !seat_valid(seat_res) || !same_user(c)) {
        zwp_input_method_v2_send_unavailable(r);
        return;
    }
    InputMethod *im = calloc(1, sizeof *im);
    if (!im) { wl_client_post_no_memory(c); return; }
    im->resource = r;
    wl_list_init(&im->popups);
    wl_resource_set_user_data(r, im);
    ime.im = im;
    if (ime.active_ti && ime.active_ti->focused_surface) im_activate(ime.active_ti);
}

static const struct zwp_input_method_manager_v2_interface im_manager_impl = {
    .get_input_method = get_input_method,
    .destroy = destroy_request,
};

static void bind_im_manager(Client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zwp_input_method_manager_v2_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &im_manager_impl, NULL, NULL);
}

// --- zwp_virtual_keyboard_v1 ---

static void vk_keymap_info(const VirtualKeyboard *vk, const char **text, size_t *size) {
    if (vk->keymap_format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
        *text = NULL;
        *size = 0;
    } else if (vk->keymap_text) {
        *text = vk->keymap_text;
        *size = vk->keymap_size;
    } else {
        *text = seat_keymap_text(size, NULL);
    }
}

// Read without mmap so a client cannot cause SIGBUS with a short file and a large size.
static char *read_keymap_fd(int fd, uint32_t size, size_t *got_out) {
    char *buf = malloc((size_t)size + 1);
    if (!buf) return NULL;
    size_t got = 0;
    bool use_pread = true;
    while (got < size) {
        ssize_t n = use_pread ? pread(fd, buf + got, size - got, (off_t)got)
                              : read(fd, buf + got, size - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (use_pread && errno == ESPIPE) { use_pread = false; continue; }
            free(buf);
            return NULL;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    *got_out = got;
    return buf;
}

static void vk_keymap(Client *c, Resource *r, uint32_t format, int32_t fd, uint32_t size) {
    VirtualKeyboard *vk = wl_resource_get_user_data(r);
    if (!vk) { close(fd); return; }
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP && format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        wl_resource_post_error(r, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT, "invalid keymap format");
        return;
    }
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
        close(fd);
        free(vk->keymap_text);
        vk->keymap_text = NULL;
        vk->keymap_size = 0;
        vk->keymap_format = format;
        vk->keymap_id = ++ime.next_keymap_id;
        vk->has_keymap = true;
        return;
    }
    if (size == 0 || size > KEYMAP_LIMIT) {
        close(fd);
        wl_resource_post_error(r, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT, "invalid keymap size");
        return;
    }
    size_t got = 0;
    char *buf = read_keymap_fd(fd, size, &got);
    close(fd);
    if (!buf) { wl_client_post_no_memory(c); return; }
    size_t text_len = strnlen(buf, got);
    struct xkb_context *ctx = seat_xkb_context();
    struct xkb_keymap *km = text_len && ctx
        ? xkb_keymap_new_from_buffer(ctx, buf, text_len, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS)
        : NULL;
    if (!km) {
        free(buf);
        wl_resource_post_error(r, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_INVALID_KEYMAP_FORMAT, "invalid XKB keymap");
        return;
    }
    xkb_keymap_unref(km);

    size_t store_size = text_len + 1;
    buf[text_len] = '\0';
    size_t seat_size = 0;
    uint64_t seat_id = 0;
    const char *seat_text = seat_keymap_text(&seat_size, &seat_id);
    free(vk->keymap_text);
    if (seat_text && store_size == seat_size && memcmp(buf, seat_text, store_size) == 0) {
        free(buf);
        vk->keymap_text = NULL;
        vk->keymap_size = 0;
        vk->keymap_id = seat_id;
    } else {
        vk->keymap_text = buf;
        vk->keymap_size = store_size;
        vk->keymap_id = ++ime.next_keymap_id;
    }
    vk->keymap_format = WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1;
    vk->has_keymap = true;
}

static void vk_key(Client *c, Resource *r, uint32_t time, uint32_t key, uint32_t state) {
    VirtualKeyboard *vk = wl_resource_get_user_data(r);
    if (!vk) return;
    if (!vk->has_keymap) {
        wl_resource_post_error(r, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP, "no keymap set");
        return;
    }
    if (key >= KEY_LIMIT || (state != WL_KEYBOARD_KEY_STATE_RELEASED && state != WL_KEYBOARD_KEY_STATE_PRESSED))
        return;
    bool down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    vk->down[key] = down;
    const char *text = NULL;
    size_t size = 0;
    vk_keymap_info(vk, &text, &size);
    seat_virtual_key(vk->keymap_id, vk->keymap_format, text, size, time, key, down);
}

static void vk_modifiers(Client *c, Resource *r, uint32_t depressed, uint32_t latched,
                         uint32_t locked, uint32_t group) {
    VirtualKeyboard *vk = wl_resource_get_user_data(r);
    if (!vk) return;
    if (!vk->has_keymap) {
        wl_resource_post_error(r, ZWP_VIRTUAL_KEYBOARD_V1_ERROR_NO_KEYMAP, "no keymap set");
        return;
    }
    const char *text = NULL;
    size_t size = 0;
    vk_keymap_info(vk, &text, &size);
    seat_virtual_modifiers(vk->keymap_id, vk->keymap_format, text, size, depressed, latched, locked, group);
}

static const struct zwp_virtual_keyboard_v1_interface vk_impl = {
    .keymap = vk_keymap,
    .key = vk_key,
    .modifiers = vk_modifiers,
    .destroy = destroy_request,
};

static void vk_destroyed(Resource *r) {
    VirtualKeyboard *vk = wl_resource_get_user_data(r);
    if (!vk) return;
    bool released = false;
    if (vk->has_keymap) {
        const char *text = NULL;
        size_t size = 0;
        vk_keymap_info(vk, &text, &size);
        uint32_t time = seat_now();
        for (uint32_t i = 0; i < KEY_LIMIT; i++) {
            if (!vk->down[i]) continue;
            vk->down[i] = false;
            released = true;
            seat_virtual_key(vk->keymap_id, vk->keymap_format, text, size, time, i, false);
        }
    }
    bool custom_map = vk->has_keymap && (vk->keymap_text != NULL || vk->keymap_format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP);
    wl_list_remove(&vk->link);
    free(vk->keymap_text);
    free(vk);
    if (released || custom_map) seat_sync_app_modifiers();
}

static void create_virtual_keyboard(Client *c, Resource *manager, Resource *seat_res, uint32_t id) {
    if (!same_user(c)) {
        wl_resource_post_error(manager, ZWP_VIRTUAL_KEYBOARD_MANAGER_V1_ERROR_UNAUTHORIZED, "unauthorized");
        return;
    }
    Resource *r = wl_resource_create(c, &zwp_virtual_keyboard_v1_interface, wl_resource_get_version(manager), id);
    if (!r) { wl_client_post_no_memory(c); return; }
    if (!seat_valid(seat_res)) {
        wl_resource_set_implementation(r, &vk_impl, NULL, NULL);
        return;
    }
    VirtualKeyboard *vk = calloc(1, sizeof *vk);
    if (!vk) { wl_resource_destroy(r); wl_client_post_no_memory(c); return; }
    vk->resource = r;
    wl_resource_set_implementation(r, &vk_impl, vk, vk_destroyed);
    wl_list_insert(&ime.virtual_keyboards, &vk->link);
}

static const struct zwp_virtual_keyboard_manager_v1_interface vk_manager_impl = {
    .create_virtual_keyboard = create_virtual_keyboard,
};

static void bind_vk_manager(Client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zwp_virtual_keyboard_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &vk_manager_impl, NULL, NULL);
}

// --- Focus & popup queries ---

static void clear_focus_listener(void) {
    if (ime.focused_surface) wl_list_remove(&ime.focus_destroy.link);
    ime.focused_surface = NULL;
}

static void focus_surface_gone(struct wl_listener *l, void *data) {
    clear_focus_listener();
    if (ime.active_ti) {
        ime.active_ti = NULL;
        im_deactivate();
    }
}

void ime_focus(Resource *surface) {
    if (!ime.display || surface == ime.focused_surface) return;
    TextInput *ti;
    wl_list_for_each(ti, &ime.text_inputs, link)
        if (ti->focused_surface && ti->focused_surface != surface) ti_send_leave(ti);
    if (ime.active_ti) {
        ime.active_ti = NULL;
        im_deactivate();
    }
    // Any virtual keyboard held keys are dropped when keyboard focus leaves.
    VirtualKeyboard *vk;
    wl_list_for_each(vk, &ime.virtual_keyboards, link) memset(vk->down, 0, sizeof vk->down);

    clear_focus_listener();
    ime.focused_surface = surface;
    if (surface) {
        ime.focus_destroy.notify = focus_surface_gone;
        wl_resource_add_destroy_listener(surface, &ime.focus_destroy);
        wl_list_for_each(ti, &ime.text_inputs, link) {
            if (wl_resource_get_client(ti->resource) == wl_resource_get_client(surface))
                ti_send_enter(ti, surface);
        }
    }
}

bool ime_popup_active(const ImePopup *p) {
    return p && p->im && p->im == ime.im && p->im->active && ime.active_ti && ime.active_ti->focused_surface;
}

Resource *ime_focused_surface(SDL_Rect *cursor_rect, bool *has_cursor_rect) {
    if (!ime.active_ti || !ime.active_ti->focused_surface) return NULL;
    if (cursor_rect) *cursor_rect = ime.active_ti->current.cursor_rect;
    if (has_cursor_rect) *has_cursor_rect = ime.active_ti->current.has_cursor_rect;
    return ime.active_ti->focused_surface;
}

void ime_popup_rect(ImePopup *p, SDL_Rect local_rect) {
    if (!p || !p->resource) return;
    if (p->sent_rect && SDL_RectsEqual(&p->last_rect, &local_rect)) return;
    p->last_rect = local_rect;
    p->sent_rect = true;
    zwp_input_popup_surface_v2_send_text_input_rectangle(
        p->resource, local_rect.x, local_rect.y, local_rect.w, local_rect.h);
}

void ime_popup_surface_gone(ImePopup *p) {
    if (p) p->owner = NULL;
}

bool ime_init(struct wl_display *display, const ImeHost *host) {
    memset(&ime, 0, sizeof ime);
    ime.display = display;
    ime.host = host;
    ime.next_keymap_id = 2;
    wl_list_init(&ime.text_inputs);
    wl_list_init(&ime.virtual_keyboards);
    ime.ti_global = wl_global_create(display, &zwp_text_input_manager_v3_interface, 1, NULL, bind_ti_manager);
    ime.im_global = wl_global_create(display, &zwp_input_method_manager_v2_interface, 1, NULL, bind_im_manager);
    ime.vk_global = wl_global_create(display, &zwp_virtual_keyboard_manager_v1_interface, 1, NULL, bind_vk_manager);
    if (!ime.ti_global || !ime.im_global || !ime.vk_global) {
        ime_finish();
        return false;
    }
    return true;
}

void ime_finish(void) {
    clear_focus_listener();
    if (ime.ti_global) wl_global_destroy(ime.ti_global);
    if (ime.im_global) wl_global_destroy(ime.im_global);
    if (ime.vk_global) wl_global_destroy(ime.vk_global);
    memset(&ime, 0, sizeof ime);
}
