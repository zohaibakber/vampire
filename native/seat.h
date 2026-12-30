// wl_seat v5: one keyboard, one pointer and optional touch. Call everything on the Wayland host thread.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

#define SEAT_TOUCH_LIMIT 16

bool seat_init(struct wl_display *display);
// Call after wl_display_destroy_clients() and before wl_display_destroy().
void seat_finish(void);

// Keyboard focus. NULL clears it.
void seat_focus(struct wl_resource *surface);
// Whether keys go to a client that `is` accepts, with no input method holding them.
bool seat_keys_to(bool (*is)(struct wl_client *));
// Linux evdev code, e.g. KEY_A. Repeated presses are ignored; clients do their own repeat.
void seat_key(uint32_t evdev, bool down);

// Keys released while Vampire had no keyboard are never reported, so let go of all of them. Locks stay.
void seat_forget(void);

// The button or finger held down on a surface of a client that `is` accepts.
bool seat_held(bool (*is)(struct wl_client *), struct wl_resource **origin, bool *is_touch, int32_t *touch_id,
               uint32_t *button);
struct wl_resource *seat_pointer_surface(void);
// Moves the pointer a pixel and back, for a client that `is` accepts to look again at what is under it.
void seat_pointer_again(bool (*is)(struct wl_client *));

// Keys per second and milliseconds before the first repeat.
void seat_repeat(int rate, int delay);

// Client cursor, cleared when the pointer leaves its surface.
void vp_cursor(struct wl_resource *pointer, struct wl_resource *surface, int x, int y);
// Pointer focus and position in surface-local wl_fixed_t units. NULL clears focus.
void seat_pointer(struct wl_resource *surface, wl_fixed_t x, wl_fixed_t y);
// Linux evdev code, e.g. BTN_LEFT.
void seat_button(uint32_t evdev, bool down);
// Update held button state during a drag without emitting wl_pointer.button.
void seat_button_up_silent(uint32_t evdev);
void seat_clear_buttons(void);
// Told the surface under the pointer or touch (NULL for none) on every press.
void seat_on_press(void (*fn)(struct wl_resource *surface));
// Wheel notches. Positive is right (dx) and down (dy), so negate SDL's wheel y.
void seat_axis(int dx, int dy);

// Advertise wl_seat touch capability only while a touch device exists. True if changed.
bool seat_has_touch(bool present);
void seat_touch_down(int32_t id, struct wl_resource *surface, wl_fixed_t x, wl_fixed_t y);
void seat_touch_motion(int32_t id, wl_fixed_t x, wl_fixed_t y);
void seat_touch_up(int32_t id);
void seat_touch_cancel(void);
struct wl_resource *seat_touch_surface(int32_t id);

// Validate an implicit grab serial (pointer press or active touch) for start_drag.
bool seat_validate_drag(struct wl_client *client, struct wl_resource *origin, uint32_t serial,
                        bool *is_touch, int32_t *touch_id, uint32_t *button);
void seat_end_pointer_grab(void);
uint32_t seat_next_serial(void);
// When what is being handled came about. Apps tell double clicks and flicks by it, so it must not
// stretch when there is much to do. It never goes back.
void seat_clock(uint64_t ns);
uint32_t seat_now(void);

// Helpers for input-method keyboard grabs and virtual keyboards (ime.c).
struct xkb_context;
bool seat_valid(struct wl_resource *r);
const char *seat_keymap_text(size_t *size, uint64_t *id);
void seat_modifiers(uint32_t *depressed, uint32_t *latched, uint32_t *locked, uint32_t *group);
void seat_repeat_info(int *rate, int *delay);
struct xkb_context *seat_xkb_context(void);
void seat_release_app_keys(void);
void seat_sync_app_modifiers(void);
void seat_virtual_key(uint64_t keymap_id, uint32_t format, const char *keymap_text, size_t keymap_size,
                      uint32_t time, uint32_t evdev, bool down);
void seat_virtual_modifiers(uint64_t keymap_id, uint32_t format, const char *keymap_text, size_t keymap_size,
                            uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);
