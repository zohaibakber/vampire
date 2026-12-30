// wl_region, for input regions. Opaque regions are only a hint and are not kept.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

typedef struct Region Region;

void region_create(struct wl_client *client, uint32_t id);
// What the client built so far; the caller frees it. NULL means out of memory, never "everything".
Region *region_copy(struct wl_resource *resource);
bool region_has(const Region *region, int x, int y);
