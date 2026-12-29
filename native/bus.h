// Asynchronous D-Bus client for the system bus. Replies and signals arrive as JSON.
// Call everything on the host thread. No service names or policy here.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server.h>

bool bus_start(struct wl_event_loop *loop);
void bus_stop(void);
