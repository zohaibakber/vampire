// wl_output and xdg_output: what clients are told about each display. See screen.c.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <wayland-server.h>

void screen_rescale(void);
bool screen_init(struct wl_display *display);
// Call after wl_display_destroy_clients() and before wl_display_destroy().
void screen_finish(void);
// Announce the display in a slot, or what changed about it. box is on the shared desktop.
// The name stays what it was first; remove the slot to give it another.
void screen_set(int slot, SDL_Rect box, int mhz, int mm_w, int mm_h,
                const char *name, size_t name_len, const char *about, size_t about_len);
void screen_remove(int slot);
// Its size and place; empty when there is none.
SDL_Rect screen_box(int slot);
// The slot a client's wl_output stands for, or -1.
int screen_of(struct wl_resource *output);
void screen_enter(struct wl_resource *surface, int slot, bool entered);
// Every wl_output through which this client knows the display.
void screen_each(int slot, struct wl_client *client, void (*fn)(struct wl_resource *output, void *data), void *data);
// Told of every wl_output a client binds.
void screen_on_bound(void (*fn)(int slot, struct wl_resource *output));
