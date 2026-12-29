#include "decoration.h"
#include "generated/xdg-decoration.h"
#include "generated/xdg-decoration.c"

typedef struct wl_resource Resource;

static void destroy_request(struct wl_client *c, Resource *r) { wl_resource_destroy(r); }

// Vampire always answers server-side. The next xdg_surface.configure applies it.
static void answer(Resource *r) {
    zxdg_toplevel_decoration_v1_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void set_mode(struct wl_client *c, Resource *r, uint32_t mode) { answer(r); }

static void unset_mode(struct wl_client *c, Resource *r) { answer(r); }

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    destroy_request, set_mode, unset_mode,
};

static void get_decoration(struct wl_client *c, Resource *manager, uint32_t id, Resource *toplevel) {
    Resource *r = wl_resource_create(c, &zxdg_toplevel_decoration_v1_interface, 1, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &decoration_impl, NULL, NULL);
    answer(r);
}

static const struct zxdg_decoration_manager_v1_interface manager_impl = {destroy_request, get_decoration};

static void bind(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zxdg_decoration_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &manager_impl, NULL, NULL);
}

bool decoration_init(struct wl_display *display) {
    return wl_global_create(display, &zxdg_decoration_manager_v1_interface, 1, NULL, bind);
}
