#include "link.h"
#include <poll.h>
#include <stdint.h>
#include <time.h>

void link_sent(Link *link) {
    int events = sd_bus_get_events(link->bus);
    wl_event_source_fd_update(link->io, (events & POLLIN ? WL_EVENT_READABLE : 0) |
                                            (events & POLLOUT ? WL_EVENT_WRITABLE : 0));
    uint64_t at;
    int wait = 0; // 0 disarms
    if (sd_bus_get_timeout(link->bus, &at) >= 0 && at != UINT64_MAX) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        uint64_t now = (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
        wait = at <= now ? 1 : (int)((at - now) / 1000 + 1);
    }
    wl_event_source_timer_update(link->timer, wait);
}

static int drain(void *data) {
    Link *link = data;
    int r;
    while ((r = sd_bus_process(link->bus, NULL)) > 0) {}
    if (r < 0) link->lost();
    else link_sent(link);
    return 0;
}

static int on_io(int fd, uint32_t mask, void *data) { return drain(data); }

bool link_start(Link *link, struct wl_event_loop *loop, void (*lost)(void)) {
    link->lost = lost;
    link->io = wl_event_loop_add_fd(loop, sd_bus_get_fd(link->bus), WL_EVENT_READABLE, on_io, link);
    link->timer = wl_event_loop_add_timer(loop, drain, link);
    if (!link->io || !link->timer) return false;
    link_sent(link);
    return true;
}

void link_stop(Link *link) {
    if (link->io) wl_event_source_remove(link->io);
    if (link->timer) wl_event_source_remove(link->timer);
    *link = (Link){.bus = sd_bus_close_unref(link->bus)};
}
