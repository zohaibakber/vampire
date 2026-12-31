#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server.h>

bool bus_start(struct wl_event_loop *loop);
void bus_stop(void);
