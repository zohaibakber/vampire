#include "region.h"
#include <stdlib.h>
#include <string.h>

// More than any toolkit needs. A client that goes past it only blurs its own edges.
enum { STEPS = 1024 };

typedef struct { int64_t left, top, right, bottom; bool add; } Step;

// The adds and subtracts in order: the last one covering a point decides.
struct Region { int count; Step steps[]; };

static void destroy(struct wl_client *client, struct wl_resource *r) { wl_resource_destroy(r); }

static void append(struct wl_resource *r, Step step) {
    Region *old = wl_resource_get_user_data(r);
    if (old->count == STEPS || step.right <= step.left || step.bottom <= step.top) return;
    // Room is taken in powers of two.
    if (!(old->count & (old->count - 1))) {
        size_t room = old->count ? old->count * 2 : 1;
        Region *grown = realloc(old, sizeof *old + room * sizeof *old->steps);
        if (!grown) { wl_resource_post_no_memory(r); return; }
        wl_resource_set_user_data(r, old = grown);
    }
    old->steps[old->count++] = step;
}

static void add(struct wl_client *client, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    append(r, (Step){x, y, (int64_t)x + w, (int64_t)y + h, true});
}

static void subtract(struct wl_client *client, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    append(r, (Step){x, y, (int64_t)x + w, (int64_t)y + h, false});
}

static const struct wl_region_interface impl = {destroy, add, subtract};

static void destroyed(struct wl_resource *r) { free(wl_resource_get_user_data(r)); }

void region_create(struct wl_client *client, uint32_t id) {
    Region *region = calloc(1, sizeof *region);
    struct wl_resource *r = region ? wl_resource_create(client, &wl_region_interface, 1, id) : NULL;
    if (!r) { free(region); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &impl, region, destroyed);
}

Region *region_copy(struct wl_resource *resource) {
    const Region *from = wl_resource_get_user_data(resource);
    size_t size = sizeof *from + from->count * sizeof *from->steps;
    Region *copy = malloc(size);
    return copy ? memcpy(copy, from, size) : NULL;
}

bool region_has(const Region *region, int x, int y) {
    for (int i = region->count - 1; i >= 0; i--) {
        const Step *s = &region->steps[i];
        if (x >= s->left && x < s->right && y >= s->top && y < s->bottom) return s->add;
    }
    return false;
}

// One of the added rectangles that nothing was taken from later. Toolkits add one for all but the
// rounded corners.
SDL_Rect region_solid(struct wl_resource *resource) {
    const Region *region = resource ? wl_resource_get_user_data(resource) : NULL;
    const Step *best = NULL;
    int64_t most = 0;
    for (int i = 0; region && i < region->count; i++) {
        const Step *s = &region->steps[i];
        int64_t area = (s->right - s->left) * (s->bottom - s->top);
        bool whole = s->add && area > most;
        for (int k = i + 1; whole && k < region->count; k++) {
            const Step *cut = &region->steps[k];
            whole = cut->add || cut->left >= s->right || cut->right <= s->left || cut->top >= s->bottom || cut->bottom <= s->top;
        }
        if (!whole) continue;
        best = s;
        most = area;
    }
    if (!best) return (SDL_Rect){0};
    int64_t left = SDL_max(best->left, 0), top = SDL_max(best->top, 0);
    int64_t right = SDL_min(best->right, 1 << 24), bottom = SDL_min(best->bottom, 1 << 24);
    return right > left && bottom > top ? (SDL_Rect){left, top, right - left, bottom - top} : (SDL_Rect){0};
}
