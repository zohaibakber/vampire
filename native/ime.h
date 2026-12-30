// text-input-unstable-v3, input-method-unstable-v2 and virtual-keyboard-unstable-v1.
// Call everything on the Wayland host thread.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

typedef struct ImePopup ImePopup;

typedef struct {
    // Give surface the input_popup role, or post ZWP_INPUT_METHOD_V2_ERROR_ROLE on im and return NULL.
    void *(*claim_popup)(struct wl_resource *im, struct wl_resource *surface, ImePopup *popup);
    void (*popup_gone)(void *owner);
    void (*mark_dirty)(void);
} ImeHost;

bool ime_init(struct wl_display *display, const ImeHost *host);
// Call after wl_display_destroy_clients() and before wl_display_destroy().
void ime_finish(void);

// Follows keyboard focus. NULL clears focus (lock screen, overlays, no window).
void ime_focus(struct wl_resource *surface);
void ime_repeat(int rate, int delay);

// Keyboard grab routing from seat.c.
bool ime_grabbed(void);
void ime_grab_key(uint32_t evdev, bool down, uint32_t depressed, uint32_t latched,
                  uint32_t locked, uint32_t group, bool mods_changed);
void ime_grab_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);
void ime_grab_release_keys(void);

// Input popup helpers for wayland.c.
bool ime_popup_active(const ImePopup *p);
struct wl_resource *ime_focused_surface(SDL_Rect *cursor_rect, bool *has_cursor_rect);
void ime_popup_rect(ImePopup *p, SDL_Rect local_rect);
void ime_popup_surface_gone(ImePopup *p);
