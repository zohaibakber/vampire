#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <wayland-server.h>

void screen_rescale(void);
bool screen_init(struct wl_display *display);
void screen_finish(void);
void screen_set(int slot, SDL_Rect box, int mhz, int mm_w, int mm_h,
                const char *name, size_t name_len, const char *about, size_t about_len);
void screen_remove(int slot);
SDL_Rect screen_box(int slot);
int screen_of(struct wl_resource *output);
void screen_enter(struct wl_resource *surface, int slot, bool entered);
void screen_each(int slot, struct wl_client *client, void (*fn)(struct wl_resource *output, void *data), void *data);
void screen_on_bound(void (*fn)(int slot, struct wl_resource *output));
