#include <SDL3/SDL.h>
#include <libudev.h>
#include <wayland-server-core.h>
#include "events.h"

// The kernel says when the backlight or a battery changes, so nothing here is read on a timer.
enum { BACKLIGHT = 1, SUPPLY = 2, HOTKEY = 4 };

static struct udev *udev;
static struct udev_monitor *monitor;
static struct wl_event_source *source;
static unsigned news;

static int heard(int fd, uint32_t mask, void *data) {
    (void)fd; (void)mask; (void)data;
    unsigned before = news;
    struct udev_device *d;
    while ((d = udev_monitor_receive_device(monitor))) {
        const char *kind = udev_device_get_subsystem(d), *from = udev_device_get_property_value(d, "SOURCE");
        if (kind && !SDL_strcmp(kind, "backlight")) news |= BACKLIGHT | (from && !SDL_strcmp(from, "hotkey") ? HOTKEY : 0);
        else news |= SUPPLY;
        udev_device_unref(d);
    }
    if (news && !before) SDL_PushEvent(&(SDL_Event){.user = {.type = SDL_EVENT_USER, .code = EVENT_DEVICE}});
    return 0;
}

bool vp_devices_start(struct wl_event_loop *loop) {
    udev = udev_new();
    monitor = udev ? udev_monitor_new_from_netlink(udev, "udev") : NULL;
    if (!monitor || udev_monitor_filter_add_match_subsystem_devtype(monitor, "backlight", NULL) < 0 ||
        udev_monitor_filter_add_match_subsystem_devtype(monitor, "power_supply", NULL) < 0 ||
        udev_monitor_enable_receiving(monitor) < 0) return false;
    source = wl_event_loop_add_fd(loop, udev_monitor_get_fd(monitor), WL_EVENT_READABLE, heard, NULL);
    return source;
}

unsigned vp_devices_news(void) {
    unsigned was = news;
    news = 0;
    return was;
}

void vp_devices_stop(void) {
    if (source) wl_event_source_remove(source);
    source = NULL;
    monitor = udev_monitor_unref(monitor);
    udev = udev_unref(udev);
}
