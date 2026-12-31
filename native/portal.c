#include "portal.h"
#include "link.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define P_PATH "/org/freedesktop/portal/desktop"
#define P_FRONT "org.freedesktop.portal.Settings"
#define P_BACK "org.freedesktop.impl.portal.Settings"
#define P_FRONT_NAME "org.freedesktop.portal.Desktop"
#define P_BACK_NAME "org.freedesktop.impl.portal.desktop.vampire"
#define APPEARANCE "org.freedesktop.appearance"

enum { SCHEME, ACCENT, CONTRAST, MOTION, KEYS };
static const char *keys[KEYS] = {"color-scheme", "accent-color", "contrast", "reduced-motion"};

static struct {
    Link link;
    uint32_t accent;
    bool dark, reduce, published, front, back;
} ps = {.dark = true};

static int append_value(sd_bus_message *m, int key) {
    if (key == ACCENT)
        return sd_bus_message_append(m, "v", "(ddd)", ((ps.accent >> 16) & 255) / 255.0,
                                     ((ps.accent >> 8) & 255) / 255.0, (ps.accent & 255) / 255.0);
    uint32_t value = key == SCHEME ? (ps.dark ? 1 : 2) : key == MOTION ? ps.reduce : 0;
    return sd_bus_message_append(m, "v", "u", value);
}

static bool matches(const char *pattern) {
    size_t n = strlen(pattern);
    if (!n) return true;
    if (!strcmp(pattern, "*")) return true;
    if (n >= 2 && !strcmp(pattern + n - 2, ".*")) return !strncmp(APPEARANCE, pattern, n - 1);
    return !strcmp(APPEARANCE, pattern);
}

static int on_read_all(sd_bus_message *m, void *data, sd_bus_error *err) {
    const char *pattern;
    bool any = false, wanted = false;
    int r = sd_bus_message_enter_container(m, 'a', "s");
    if (r < 0) return r;
    while ((r = sd_bus_message_read_basic(m, 's', &pattern)) > 0) {
        any = true;
        wanted = wanted || matches(pattern);
    }
    if (r < 0) return r;
    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "{sa{sv}}");
    if (r >= 0 && (!any || wanted)) {
        r = sd_bus_message_open_container(reply, 'e', "sa{sv}");
        if (r >= 0) r = sd_bus_message_append(reply, "s", APPEARANCE);
        if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "{sv}");
        for (int i = 0; r >= 0 && i < KEYS; i++) {
            r = sd_bus_message_open_container(reply, 'e', "sv");
            if (r >= 0) r = sd_bus_message_append(reply, "s", keys[i]);
            if (r >= 0) r = append_value(reply, i);
            if (r >= 0) r = sd_bus_message_close_container(reply);
        }
        if (r >= 0) r = sd_bus_message_close_container(reply);
        if (r >= 0) r = sd_bus_message_close_container(reply);
    }
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int reply_one(sd_bus_message *m, sd_bus_error *err, bool wrapped) {
    const char *space, *key;
    int r = sd_bus_message_read(m, "ss", &space, &key);
    if (r < 0) return r;
    int found = -1;
    if (!strcmp(space, APPEARANCE))
        for (int i = 0; i < KEYS; i++)
            if (!strcmp(key, keys[i])) found = i;
    if (found < 0)
        return sd_bus_error_set(err, "org.freedesktop.portal.Error.NotFound", "Requested setting not found");
    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r >= 0 && wrapped) r = sd_bus_message_open_container(reply, 'v', "v");
    if (r >= 0) r = append_value(reply, found);
    if (r >= 0 && wrapped) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int on_read(sd_bus_message *m, void *data, sd_bus_error *err) { return reply_one(m, err, false); }

static int on_read_wrapped(sd_bus_message *m, void *data, sd_bus_error *err) {
    return reply_one(m, err, true);
}

static const uint32_t version = 2;

static const sd_bus_vtable back_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("version", "u", NULL, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("ReadAll", "as", "a{sa{sv}}", on_read_all, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Read", "ss", "v", on_read, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("SettingChanged", "ssv", 0),
    SD_BUS_VTABLE_END};

static const sd_bus_vtable front_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("version", "u", NULL, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("ReadAll", "as", "a{sa{sv}}", on_read_all, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Read", "ss", "v", on_read_wrapped,
                  SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_DEPRECATED),
    SD_BUS_METHOD("ReadOne", "ss", "v", on_read, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("SettingChanged", "ssv", 0),
    SD_BUS_VTABLE_END};

static void emit(const char *iface, int key) {
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_signal(ps.link.bus, &m, P_PATH, iface, "SettingChanged") >= 0 &&
        sd_bus_message_append(m, "ss", APPEARANCE, keys[key]) >= 0 && append_value(m, key) >= 0)
        sd_bus_send(ps.link.bus, m, NULL);
    sd_bus_message_unref(m);
}

// An installed xdg-desktop-portal is usually not running yet; owning its name would stop it from
// ever starting, taking file choosers and screen sharing with it.
static bool activatable(const char *name) {
    sd_bus_message *reply = NULL;
    char **list = NULL;
    bool found = false;
    if (sd_bus_call_method(ps.link.bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                           "org.freedesktop.DBus", "ListActivatableNames", NULL, &reply, "") >= 0 &&
        sd_bus_message_read_strv(reply, &list) >= 0)
        for (char **s = list; s && *s; s++) {
            found = found || !strcmp(*s, name);
            free(*s);
        }
    free(list);
    sd_bus_message_unref(reply);
    return found;
}

static void sync_gsettings(void) {
    const char *desktop = getenv("XDG_CURRENT_DESKTOP"), *force = getenv("VAMPIRE_SYNC_GSETTINGS");
    if (!(desktop && strstr(desktop, "Vampire")) && !(force && !strcmp(force, "1"))) return;
    const char *scheme = ps.dark ? "prefer-dark" : "prefer-light";
    pid_t child = fork();
    if (!child) {
        if (!fork()) {
            int null = open("/dev/null", O_RDWR);
            if (null >= 0) {
                dup2(null, 0);
                dup2(null, 1);
                dup2(null, 2);
                if (null > 2) close(null);
            }
            execlp("gsettings", "gsettings", "set", "org.gnome.desktop.interface", "color-scheme", scheme,
                   (char *)NULL);
        }
        _exit(0);
    }
    if (child > 0)
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
}

bool portal_start(struct wl_event_loop *loop) {
    if (ps.link.bus) return true;
    if (sd_bus_open_user(&ps.link.bus) < 0) {
        ps.link.bus = NULL;
        return false;
    }
    sd_bus_add_object_vtable(ps.link.bus, NULL, P_PATH, P_BACK, back_vtable, (void *)&version);
    sd_bus_add_object_vtable(ps.link.bus, NULL, P_PATH, P_FRONT, front_vtable, (void *)&version);
    ps.back = sd_bus_request_name(ps.link.bus, P_BACK_NAME, 0) >= 0;
    ps.front = !activatable(P_FRONT_NAME) && sd_bus_request_name(ps.link.bus, P_FRONT_NAME, 0) >= 0;
    if (link_start(&ps.link, loop, portal_stop)) return true;
    portal_stop();
    return false;
}

void portal_stop(void) {
    ps.front = ps.back = ps.published = false;
    link_stop(&ps.link);
}

void portal_publish(bool dark, uint32_t accent, bool reduce_motion) {
    bool all = !ps.published;
    bool changed[KEYS] = {all || dark != ps.dark, all || accent != ps.accent, all,
                          all || reduce_motion != ps.reduce};
    ps.dark = dark;
    ps.accent = accent;
    ps.reduce = reduce_motion;
    if (!ps.link.bus) return;
    ps.published = true;
    for (int i = 0; i < KEYS; i++) {
        if (!changed[i]) continue;
        if (ps.back) emit(P_BACK, i);
        if (ps.front) emit(P_FRONT, i);
    }
    if (changed[SCHEME]) sync_gsettings();
    link_sent(&ps.link);
}
