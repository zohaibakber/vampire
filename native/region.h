// wl_region, for the parts of a surface that take input or cover what is below.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

typedef struct Region Region;

void region_create(struct wl_client *client, uint32_t id);
// What the client built so far; the caller frees it. NULL means out of memory, never "everything".
Region *region_copy(struct wl_resource *resource);
// A large rectangle that is all in what the client built so far; NULL is an empty region.
SDL_Rect region_solid(struct wl_resource *resource);
bool region_has(const Region *region, int x, int y);
