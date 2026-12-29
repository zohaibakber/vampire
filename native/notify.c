#include "notify.h"
#include "link.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define MAX_QUEUE 128
#define MAX_ACTIONS 8
#define MAX_APP 256
#define MAX_SUMMARY 512
#define MAX_BODY 4096
#define MAX_ACT_STR 128
#define N_PATH "/org/freedesktop/Notifications"
#define N_IFACE "org.freedesktop.Notifications"
#define M_PATH "/org/mpris/MediaPlayer2"
#define M_PREFIX "org.mpris.MediaPlayer2."

typedef struct NEvent {
    struct NEvent *next;
    int32_t kind, timeout;
    uint32_t id, nact;
    uint8_t urgency;
    bool transient;
    char *app, *summary, *body, *keys[MAX_ACTIONS], *labels[MAX_ACTIONS];
} NEvent;

static struct {
    Link link;
    NEvent *first, **last, *cur;
    size_t queued;
    uint32_t next_id;
    bool owns;
} ns = {.last = &ns.first};

static void event_free(NEvent *e) {
    if (!e) return;
    free(e->app);
    free(e->summary);
    free(e->body);
    for (uint32_t i = 0; i < e->nact; i++) {
        free(e->keys[i]);
        free(e->labels[i]);
    }
    free(e);
}

static char *copy_utf8(const char *s, size_t max) {
    if (!s) s = "";
    size_t n = strnlen(s, max);
    if (n == max && s[n])
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    char *out = malloc(n + 1);
    if (out) {
        memcpy(out, s, n);
        out[n] = '\0';
    }
    return out;
}

static void emit_closed(uint32_t id, uint32_t reason) {
    if (ns.link.bus && ns.owns)
        sd_bus_emit_signal(ns.link.bus, N_PATH, N_IFACE, "NotificationClosed", "uu", id, reason);
}

static void enqueue(NEvent *e) {
    if (!e) return;
    if (ns.queued >= MAX_QUEUE && ns.first) { // bound bursts; evict oldest Notify first
        NEvent **pp = &ns.first;
        while (*pp && (*pp)->kind != 1) pp = &(*pp)->next;
        if (!*pp) pp = &ns.first;
        NEvent *drop = *pp;
        *pp = drop->next;
        if (!*pp) ns.last = pp;
        ns.queued--;
        if (drop->kind == 1) emit_closed(drop->id, 4);
        event_free(drop);
    }
    *ns.last = e;
    ns.last = &e->next;
    ns.queued++;
}

static void push_ev(int32_t kind, const char *app, const char *sum, const char *body) {
    NEvent *e = calloc(1, sizeof *e);
    if (!e) return;
    e->kind = kind;
    e->app = copy_utf8(app, MAX_APP);
    e->summary = copy_utf8(sum, MAX_APP);
    e->body = copy_utf8(body, 64);
    enqueue(e);
}

static int on_caps(sd_bus_message *m, void *d, sd_bus_error *e) {
    (void)d;
    (void)e;
    return sd_bus_reply_method_return(m, "as", 3, "body", "actions", "persistence");
}

static int on_info(sd_bus_message *m, void *d, sd_bus_error *e) {
    (void)d;
    (void)e;
    return sd_bus_reply_method_return(m, "ssss", "Vampire", "Vampire", "0.1.0", "1.2");
}

static int on_close(sd_bus_message *m, void *d, sd_bus_error *e) {
    (void)d;
    (void)e;
    uint32_t id = 0;
    if (sd_bus_message_read(m, "u", &id) < 0) return -EINVAL;
    NEvent *ev = calloc(1, sizeof *ev);
    if (ev) {
        ev->kind = 2;
        ev->id = id;
        enqueue(ev);
    }
    return sd_bus_reply_method_return(m, NULL);
}

static int on_notify(sd_bus_message *m, void *d, sd_bus_error *err) {
    (void)d;
    (void)err;
    const char *app = "", *icon = "", *sum = "", *body = "", *k = "", *l = "";
    uint32_t replaces = 0;
    int32_t timeout = -1;
    if (sd_bus_message_read(m, "susss", &app, &replaces, &icon, &sum, &body) < 0) return -EINVAL;
    NEvent *e = calloc(1, sizeof *e);
    if (!e) return -ENOMEM;
    e->kind = 1;
    e->urgency = 1;
    e->app = copy_utf8(app, MAX_APP);
    e->summary = copy_utf8(sum, MAX_SUMMARY);
    e->body = copy_utf8(body, MAX_BODY);
    if (sd_bus_message_enter_container(m, 'a', "s") >= 0) {
        while (sd_bus_message_read_basic(m, 's', &k) > 0 &&
               sd_bus_message_read_basic(m, 's', &l) > 0)
            if (e->nact < MAX_ACTIONS) {
                e->keys[e->nact] = copy_utf8(k, MAX_ACT_STR);
                e->labels[e->nact] = copy_utf8(l, MAX_ACT_STR);
                if (e->keys[e->nact] && e->labels[e->nact]) e->nact++;
            }
        sd_bus_message_exit_container(m);
    }
    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            if (sd_bus_message_read_basic(m, 's', &k) > 0) {
                if (!strcmp(k, "urgency") && sd_bus_message_enter_container(m, 'v', "y") > 0) {
                    uint8_t u = 1;
                    if (sd_bus_message_read_basic(m, 'y', &u) > 0 && u <= 2) e->urgency = u;
                    sd_bus_message_exit_container(m);
                } else if (!strcmp(k, "transient") &&
                           sd_bus_message_enter_container(m, 'v', "b") > 0) {
                    int b = 0;
                    if (sd_bus_message_read_basic(m, 'b', &b) > 0) e->transient = b != 0;
                    sd_bus_message_exit_container(m);
                } else
                    sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    if (sd_bus_message_read_basic(m, 'i', &timeout) < 0) timeout = -1;
    e->id = replaces ? replaces : (++ns.next_id ? ns.next_id : ++ns.next_id);
    e->timeout = timeout;
    enqueue(e);
    return sd_bus_reply_method_return(m, "u", e->id);
}

static const sd_bus_vtable n_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Notify", "susssasa{sv}i", "u", on_notify, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CloseNotification", "u", "", on_close, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetCapabilities", "", "as", on_caps, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetServerInformation", "", "ssss", on_info, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("NotificationClosed", "uu", 0),
    SD_BUS_SIGNAL("ActionInvoked", "us", 0),
    SD_BUS_VTABLE_END};

static int on_mpris_status(sd_bus_message *m, void *data, sd_bus_error *err) {
    (void)err;
    const char *st = "";
    if (sd_bus_message_is_method_error(m, NULL) || sd_bus_message_enter_container(m, 'v', "s") < 0)
        return 0;
    if (sd_bus_message_read_basic(m, 's', &st) <= 0) st = "";
    push_ev(3, data, sd_bus_message_get_sender(m), st);
    return 0;
}

static void probe_player(const char *name) {
    char *copy = copy_utf8(name, MAX_APP);
    sd_bus_slot *slot = NULL;
    if (!copy ||
        sd_bus_call_method_async(ns.link.bus, &slot, name, M_PATH, "org.freedesktop.DBus.Properties",
                                 "Get", on_mpris_status, copy, "ss",
                                 "org.mpris.MediaPlayer2.Player", "PlaybackStatus") < 0) {
        free(copy);
        return;
    }
    sd_bus_slot_set_destroy_callback(slot, free);
    sd_bus_slot_set_floating(slot, 1);
}

static int on_list_names(sd_bus_message *m, void *d, sd_bus_error *err) {
    (void)d;
    (void)err;
    const char *name;
    if (sd_bus_message_is_method_error(m, NULL) || sd_bus_message_enter_container(m, 'a', "s") < 0)
        return 0;
    while (sd_bus_message_read_basic(m, 's', &name) > 0)
        if (!strncmp(name, M_PREFIX, sizeof(M_PREFIX) - 1)) probe_player(name);
    sd_bus_message_exit_container(m);
    return 0;
}

static int on_name_owner(sd_bus_message *m, void *d, sd_bus_error *err) {
    (void)d;
    (void)err;
    const char *name = "", *old_o = "", *new_o = "";
    if (sd_bus_message_read(m, "sss", &name, &old_o, &new_o) < 0 ||
        strncmp(name, M_PREFIX, sizeof(M_PREFIX) - 1))
        return 0;
    push_ev(*new_o ? 3 : 4, name, *new_o ? new_o : old_o, "");
    if (*new_o) probe_player(name);
    return 0;
}

static int on_props_changed(sd_bus_message *m, void *d, sd_bus_error *err) {
    (void)d;
    (void)err;
    const char *iface = "", *k = "", *st = "", *sender = sd_bus_message_get_sender(m);
    if (sd_bus_message_read_basic(m, 's', &iface) <= 0 ||
        sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
        return 0;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        if (sd_bus_message_read_basic(m, 's', &k) > 0 && !strcmp(k, "PlaybackStatus") &&
            sd_bus_message_enter_container(m, 'v', "s") > 0) {
            if (sd_bus_message_read_basic(m, 's', &st) > 0) push_ev(5, sender, "", st);
            sd_bus_message_exit_container(m);
        } else
            sd_bus_message_skip(m, "v");
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
    return 0;
}

bool notify_start(struct wl_event_loop *loop) {
    if (ns.link.bus) return true;
    if (sd_bus_open_user(&ns.link.bus) < 0) {
        ns.link.bus = NULL;
        return false;
    }
    sd_bus_add_object_vtable(ns.link.bus, NULL, N_PATH, N_IFACE, n_vtable, NULL);
    ns.owns = sd_bus_request_name(ns.link.bus, N_IFACE, 0) >= 0;
    sd_bus_add_match_async(ns.link.bus, NULL,
                           "type='signal',interface='org.freedesktop.DBus',member='"
                           "NameOwnerChanged',arg0namespace='org.mpris.MediaPlayer2'",
                           on_name_owner, NULL, NULL);
    sd_bus_add_match_async(ns.link.bus, NULL,
                           "type='signal',path='/org/mpris/"
                           "MediaPlayer2',interface='org.freedesktop.DBus.Properties',member='"
                           "PropertiesChanged',arg0='org.mpris.MediaPlayer2.Player'",
                           on_props_changed, NULL, NULL);
    sd_bus_call_method_async(ns.link.bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                             "org.freedesktop.DBus", "ListNames", on_list_names, NULL, NULL);
    if (link_start(&ns.link, loop, notify_stop)) return true;
    notify_stop();
    return false;
}

void notify_stop(void) {
    event_free(ns.cur);
    ns.cur = NULL;
    while (ns.first) {
        NEvent *n = ns.first->next;
        event_free(ns.first);
        ns.first = n;
    }
    ns.last = &ns.first;
    ns.queued = 0;
    ns.owns = false;
    link_stop(&ns.link);
}

int32_t notify_next(void) {
    event_free(ns.cur);
    ns.cur = ns.first;
    if (!ns.cur) return 0;
    ns.first = ns.cur->next;
    if (!ns.first) ns.last = &ns.first;
    ns.queued--;
    return ns.cur->kind;
}

uint32_t notify_id(void) { return ns.cur ? ns.cur->id : 0; }

int32_t notify_timeout(void) { return ns.cur ? ns.cur->timeout : -1; }

uint8_t notify_urgency(void) { return ns.cur ? ns.cur->urgency : 1; }

bool notify_transient(void) { return ns.cur && ns.cur->transient; }

const char *notify_app(void) { return ns.cur && ns.cur->app ? ns.cur->app : ""; }

const char *notify_summary(void) { return ns.cur && ns.cur->summary ? ns.cur->summary : ""; }

const char *notify_body(void) { return ns.cur && ns.cur->body ? ns.cur->body : ""; }

uint32_t notify_action_count(void) { return ns.cur ? ns.cur->nact : 0; }

const char *notify_action_key(uint32_t i) {
    return ns.cur && i < ns.cur->nact && ns.cur->keys[i] ? ns.cur->keys[i] : "";
}

const char *notify_action_label(uint32_t i) {
    return ns.cur && i < ns.cur->nact && ns.cur->labels[i] ? ns.cur->labels[i] : "";
}

void notify_closed(uint32_t id, uint32_t reason) {
    if (!ns.link.bus) return;
    emit_closed(id, reason);
    link_sent(&ns.link);
}

void notify_invoked(uint32_t id, const char *key, size_t len) {
    if (!ns.link.bus || !ns.owns || !len || len >= MAX_ACT_STR) return;
    char buf[MAX_ACT_STR];
    memcpy(buf, key, len);
    buf[len] = '\0';
    sd_bus_emit_signal(ns.link.bus, N_PATH, N_IFACE, "ActionInvoked", "us", id, buf);
    link_sent(&ns.link);
}

void notify_mpris(const char *dest, size_t dlen, const char *method, size_t mlen) {
    if (!ns.link.bus || !dlen || dlen >= MAX_APP || !mlen || mlen >= 32) return;
    char dbuf[MAX_APP], mbuf[32];
    memcpy(dbuf, dest, dlen);
    dbuf[dlen] = '\0';
    memcpy(mbuf, method, mlen);
    mbuf[mlen] = '\0';
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(ns.link.bus, &m, dbuf, M_PATH, "org.mpris.MediaPlayer2.Player",
                                       mbuf) >= 0) {
        sd_bus_message_set_expect_reply(m, 0);
        sd_bus_send(ns.link.bus, m, NULL);
        sd_bus_message_unref(m);
    }
    link_sent(&ns.link);
}
