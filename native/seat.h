#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

#define SEAT_TOUCH_LIMIT 16

bool seat_init(struct wl_display *display);
bool seat_relayout(void);
void seat_finish(void);

void seat_focus(struct wl_resource *surface);
bool seat_keys_to(bool (*is)(struct wl_client *));
void seat_key(uint32_t evdev, bool down);

void seat_forget(void);

bool seat_held(bool (*is)(struct wl_client *), struct wl_resource **origin, bool *is_touch, int32_t *touch_id,
               uint32_t *button);
struct wl_resource *seat_pointer_surface(void);
void seat_pointer_again(bool (*is)(struct wl_client *));

void seat_repeat(int rate, int delay);

void vp_cursor(struct wl_resource *pointer, struct wl_resource *surface, int x, int y);
void seat_pointer(struct wl_resource *surface, wl_fixed_t x, wl_fixed_t y);
void seat_button(uint32_t evdev, bool down);
void seat_button_up_silent(uint32_t evdev);
void seat_clear_buttons(void);
void seat_on_press(void (*fn)(struct wl_resource *surface));
void seat_axis(int dx, int dy);

bool seat_has_touch(bool present);
void seat_touch_down(int32_t id, struct wl_resource *surface, wl_fixed_t x, wl_fixed_t y);
void seat_touch_motion(int32_t id, wl_fixed_t x, wl_fixed_t y);
void seat_touch_up(int32_t id);
void seat_touch_cancel(void);
struct wl_resource *seat_touch_surface(int32_t id);

bool seat_validate_drag(struct wl_client *client, struct wl_resource *origin, uint32_t serial,
                        bool *is_touch, int32_t *touch_id, uint32_t *button);
void seat_end_pointer_grab(void);
uint32_t seat_next_serial(void);
void seat_clock(uint64_t ns);
uint32_t seat_now(void);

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
