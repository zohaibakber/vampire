#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

bool portal_start(struct wl_event_loop *loop);
void portal_stop(void);
void portal_publish(bool dark, uint32_t accent, bool reduce_motion);
