// wl_data_device_manager v3, selection only, between clients of this compositor.
// Call everything on the Wayland host thread.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <wayland-server.h>

bool clipboard_init(struct wl_display *display);
// Follows keyboard focus. NULL clears it. Call before sending wl_keyboard.enter,
// so the client has the selection when focus arrives.
void clipboard_focus(struct wl_resource *surface);
// Vampire's own selection, such as a screenshot. Takes over data, which SDL allocated.
void clipboard_offer(const char *mime, void *data, size_t size);
// Call after wl_display_destroy_clients() and before wl_display_destroy().
void clipboard_finish(void);
