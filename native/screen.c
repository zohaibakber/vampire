// wl_output and xdg_output: what clients are told about each display. A display that goes
// away keeps its object, inert, for a while: a client may still be about to bind it.
#include "screen.h"
#include "scale.h"
#include <stdlib.h>
#include <string.h>
#include "output.h"
#include "generated/xdg-output.h"
#include "generated/xdg-output.c"

#define LINGER_MS 5000

typedef struct wl_resource Resource;
typedef struct wl_client Client;

typedef struct {
    struct wl_list link; // among the retired
    struct wl_global *global;
    struct wl_event_source *timer;
    struct wl_list outputs, logical; // resources
    SDL_Rect box;
    int mhz, mm_w, mm_h;
    char name[32], about[128];
} Head;

static struct wl_display *server;
static Head *heads[SCREENS];
static struct wl_list retired;
static void (*bound)(int slot, Resource *output);

static void destroy_request(Client *c, Resource *r) { wl_resource_destroy(r); }
static void unlink_resource(Resource *r) { wl_list_remove(wl_resource_get_link(r)); }
static const struct wl_output_interface output_impl = {destroy_request};
static const struct zxdg_output_v1_interface logical_impl = {destroy_request};

static void describe(Resource *r, const Head *h, bool first) {
    int scale = client_scale(r);
    int version = wl_resource_get_version(r);
    wl_output_send_geometry(r, logical(h->box.x, scale), logical(h->box.y, scale), h->mm_w, h->mm_h, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "Vampire", h->about, WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, h->box.w, h->box.h, h->mhz);
    if (version >= 2) wl_output_send_scale(r, integer_scale(scale));
    if (version >= 4) {
        if (first) wl_output_send_name(r, h->name);
        wl_output_send_description(r, h->about);
    }
    if (version >= 2) wl_output_send_done(r);
}

static void describe_logical(Resource *r, const Head *h) {
    int scale = client_scale(r);
    int x = logical(h->box.x, scale), y = logical(h->box.y, scale);
    zxdg_output_v1_send_logical_position(r, x, y);
    zxdg_output_v1_send_logical_size(r, logical(h->box.x + h->box.w, scale) - x,
                                    logical(h->box.y + h->box.h, scale) - y);
    if (wl_resource_get_version(r) < 3) zxdg_output_v1_send_done(r);
}

static void bind_output(Client *c, void *data, uint32_t version, uint32_t id) {
    Head *h = data;
    Resource *r = wl_resource_create(c, &wl_output_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    int slot = -1;
    for (int i = 0; i < SCREENS; i++)
        if (heads[i] == h) slot = i;
    wl_resource_set_implementation(r, &output_impl, slot < 0 ? NULL : h, unlink_resource);
    if (slot < 0) { wl_list_init(wl_resource_get_link(r)); return; }
    wl_list_insert(&h->outputs, wl_resource_get_link(r));
    describe(r, h, true);
    if (bound) bound(slot, r);
}

static void get_logical(Client *c, Resource *manager, uint32_t id, Resource *output) {
    Head *h = wl_resource_get_user_data(output);
    Resource *r = wl_resource_create(c, &zxdg_output_v1_interface, wl_resource_get_version(manager), id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &logical_impl, NULL, unlink_resource);
    if (!h) { wl_list_init(wl_resource_get_link(r)); return; }
    wl_list_insert(&h->logical, wl_resource_get_link(r));
    if (wl_resource_get_version(r) >= 2) {
        zxdg_output_v1_send_name(r, h->name);
        zxdg_output_v1_send_description(r, h->about);
    }
    describe_logical(r, h);
    if (wl_resource_get_version(r) >= 3 && wl_resource_get_version(output) >= 2) wl_output_send_done(output);
}

static const struct zxdg_output_manager_v1_interface manager_impl = {destroy_request, get_logical};

static void bind_manager(Client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zxdg_output_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &manager_impl, NULL, NULL);
}

bool screen_init(struct wl_display *display) {
    server = display;
    wl_list_init(&retired);
    return wl_global_create(display, &zxdg_output_manager_v1_interface, 3, NULL, bind_manager);
}

static int discard(void *data) {
    Head *h = data;
    wl_list_remove(&h->link);
    wl_event_source_remove(h->timer);
    wl_global_destroy(h->global);
    free(h);
    return 0;
}

// Its resources stay until their clients drop them, standing for nothing.
static void orphan(struct wl_list *list) {
    Resource *r, *next;
    wl_resource_for_each_safe(r, next, list) {
        wl_resource_set_user_data(r, NULL);
        wl_list_remove(wl_resource_get_link(r));
        wl_list_init(wl_resource_get_link(r));
    }
}

void screen_remove(int slot) {
    Head *h = heads[slot];
    if (!h) return;
    heads[slot] = NULL;
    orphan(&h->outputs);
    orphan(&h->logical);
    wl_global_remove(h->global);
    wl_list_insert(&retired, &h->link);
    h->timer = wl_event_loop_add_timer(wl_display_get_event_loop(server), discard, h);
    if (h->timer) wl_event_source_timer_update(h->timer, LINGER_MS);
}

void screen_set(int slot, SDL_Rect box, int mhz, int mm_w, int mm_h,
                const char *name, size_t name_len, const char *about, size_t about_len) {
    if (slot < 0 || slot >= SCREENS) return;
    Head *h = heads[slot];
    char text[sizeof h->about] = {0};
    SDL_memcpy(text, about, SDL_min(about_len, sizeof text - 1));
    bool fresh = !h;
    if (fresh) {
        h = calloc(1, sizeof *h);
        if (!h) return;
        wl_list_init(&h->outputs);
        wl_list_init(&h->logical);
        SDL_memcpy(h->name, name, SDL_min(name_len, sizeof h->name - 1));
    } else if (SDL_RectsEqual(&h->box, &box) && h->mhz == mhz && h->mm_w == mm_w && h->mm_h == mm_h &&
               !strcmp(h->about, text))
        return;
    h->box = box;
    h->mhz = mhz;
    h->mm_w = mm_w;
    h->mm_h = mm_h;
    SDL_memcpy(h->about, text, sizeof h->about);
    if (fresh) {
        h->global = wl_global_create(server, &wl_output_interface, 4, h, bind_output);
        if (h->global) heads[slot] = h;
        else free(h);
        return;
    }
    Resource *r;
    wl_resource_for_each(r, &h->logical) describe_logical(r, h);
    wl_resource_for_each(r, &h->outputs) describe(r, h, false);
}

void screen_rescale(void) {
    for (int i = 0; i < SCREENS; i++) {
        Head *h = heads[i];
        if (!h) continue;
        Resource *r;
        wl_resource_for_each(r, &h->logical) describe_logical(r, h);
        wl_resource_for_each(r, &h->outputs) describe(r, h, false);
    }
}

SDL_Rect screen_box(int slot) {
    return slot >= 0 && slot < SCREENS && heads[slot] ? heads[slot]->box : (SDL_Rect){0};
}

int screen_of(Resource *output) {
    for (int i = 0; output && i < SCREENS; i++)
        if (heads[i] && heads[i] == wl_resource_get_user_data(output)) return i;
    return -1;
}

void screen_each(int slot, Client *client, void (*fn)(Resource *output, void *data), void *data) {
    if (slot < 0 || slot >= SCREENS || !heads[slot]) return;
    Resource *r;
    wl_resource_for_each(r, &heads[slot]->outputs)
        if (wl_resource_get_client(r) == client) fn(r, data);
}

static void enter(Resource *output, void *surface) { wl_surface_send_enter(surface, output); }
static void leave(Resource *output, void *surface) { wl_surface_send_leave(surface, output); }

void screen_enter(Resource *surface, int slot, bool entered) {
    screen_each(slot, wl_resource_get_client(surface), entered ? enter : leave, surface);
}

void screen_on_bound(void (*fn)(int slot, Resource *output)) { bound = fn; }

void screen_finish(void) {
    Head *h, *next;
    wl_list_for_each_safe(h, next, &retired, link) discard(h);
    for (int i = 0; i < SCREENS; i++) {
        free(heads[i]); // the display's destruction takes the global
        heads[i] = NULL;
    }
}
