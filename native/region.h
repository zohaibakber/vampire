#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

typedef struct Region Region;

void region_create(struct wl_client *client, uint32_t id);
Region *region_copy(struct wl_resource *resource);
SDL_Rect region_solid(struct wl_resource *resource);
bool region_has(const Region *region, int x, int y);
