// wl_seat v5: one keyboard and one pointer. Call everything on the Wayland host thread.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

bool seat_init(struct wl_display *display);
// Call after wl_display_destroy_clients() and before wl_display_destroy().
void seat_finish(void);

// Keyboard focus. NULL clears it.
void seat_focus(struct wl_resource *surface);
// Linux evdev code, e.g. KEY_A. Repeated presses are ignored; clients do their own repeat.
void seat_key(uint32_t evdev, bool down);

// Keys released while Vampire had no keyboard are never reported, so let go of all of them. Locks stay.
void seat_forget(void);

// Keys per second and milliseconds before the first repeat.
void seat_repeat(int rate, int delay);

// Pointer focus and position in surface-local pixels. NULL clears focus.
void seat_pointer(struct wl_resource *surface, int x, int y);
// Linux evdev code, e.g. BTN_LEFT.
void seat_button(uint32_t evdev, bool down);
// Told the surface under the pointer (NULL for none) on every press.
void seat_on_press(void (*fn)(struct wl_resource *surface));
// Wheel notches. Positive is right (dx) and down (dy), so negate SDL's wheel y.
void seat_axis(int dx, int dy);
