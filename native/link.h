#pragma once
#include <stdbool.h>
#include <systemd/sd-bus.h>
#include <wayland-server-core.h>

typedef struct {
    sd_bus *bus;
    struct wl_event_source *io, *timer;
    void (*lost)(void);
} Link;

bool link_start(Link *link, struct wl_event_loop *loop, void (*lost)(void));
void link_stop(Link *link);
void link_sent(Link *link);
