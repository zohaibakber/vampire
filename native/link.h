// Runs an sd-bus connection from the Wayland event loop. For bus.c and notify.c.
#pragma once
#include <stdbool.h>
#include <systemd/sd-bus.h>
#include <wayland-server-core.h>

typedef struct {
    sd_bus *bus;
    struct wl_event_source *io, *timer;
    void (*lost)(void); // the bus went away; must call link_stop
} Link;

// Takes over link->bus. On failure the caller stops the link.
bool link_start(Link *link, struct wl_event_loop *loop, void (*lost)(void));
void link_stop(Link *link);
// Call after sending outside a bus callback, so what could not be written yet still goes out.
void link_sent(Link *link);
