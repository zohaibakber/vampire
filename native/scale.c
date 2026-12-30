#include "scale.h"
#include "xwayland.h"
#include "generated/fractional-scale.h"
#include "generated/fractional-scale.c"

typedef struct wl_resource Resource;
int output_scale = ONE;
static Resource **(*fraction_for)(Resource *);

int client_scale(Resource *r) {
    return output_scale == ONE || x_client(wl_resource_get_client(r)) ? ONE : output_scale;
}

void scale_prefer(Resource *surface, Resource *fractional) {
    int scale = client_scale(surface);
    if (wl_resource_get_version(surface) >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION)
        wl_surface_send_preferred_buffer_scale(surface, integer_scale(scale));
    if (fractional) wp_fractional_scale_v1_send_preferred_scale(fractional, scale);
}

static void destroy(struct wl_client *c, Resource *r) { wl_resource_destroy(r); }
static const struct wp_fractional_scale_v1_interface impl = {destroy};

static void gone(Resource *r) {
    Resource **slot = wl_resource_get_user_data(r);
    *slot = NULL;
}

static void get_scale(struct wl_client *c, Resource *manager, uint32_t id, Resource *surface) {
    Resource **slot = fraction_for(surface);
    if (*slot) {
        wl_resource_post_error(manager, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "fractional scale exists");
        return;
    }
    *slot = wl_resource_create(c, &wp_fractional_scale_v1_interface, 1, id);
    if (!*slot) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(*slot, &impl, slot, gone);
    wp_fractional_scale_v1_send_preferred_scale(*slot, client_scale(surface));
}

static const struct wp_fractional_scale_manager_v1_interface manager_impl = {destroy, get_scale};

static void bind_scale(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &wp_fractional_scale_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &manager_impl, NULL, NULL);
}

bool scale_init(struct wl_display *display, Resource **(*slot)(Resource *)) {
    fraction_for = slot;
    return wl_global_create(display, &wp_fractional_scale_manager_v1_interface, 1, NULL, bind_scale);
}
