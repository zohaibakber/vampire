#include "present.h"
#include "output.h"
#include "screen.h"
#include "generated/presentation-time.h"
#include "generated/presentation-time.c"
#include <time.h>

typedef struct wl_resource Resource;

static struct wl_list *(*pending_of)(Resource *surface);
static struct { struct wl_list frames, feedback; } queues[SCREENS];

static void destroy_request(struct wl_client *c, Resource *r) { wl_resource_destroy(r); }
static void unlink_resource(Resource *r) { wl_list_remove(wl_resource_get_link(r)); }

static void feedback(struct wl_client *c, Resource *r, Resource *surface, uint32_t id) {
    Resource *f = wl_resource_create(c, &wp_presentation_feedback_interface, 1, id);
    if (!f) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(f, NULL, NULL, unlink_resource);
    wl_list_insert(pending_of(surface), wl_resource_get_link(f));
}

static const struct wp_presentation_interface impl = {destroy_request, feedback};

static void bind(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &wp_presentation_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &impl, NULL, NULL);
    wp_presentation_send_clock_id(r, CLOCK_MONOTONIC);
}

bool present_init(struct wl_display *display, struct wl_list *(*pending)(Resource *surface)) {
    pending_of = pending;
    for (int i = 0; i < SCREENS; i++) {
        wl_list_init(&queues[i].frames);
        wl_list_init(&queues[i].feedback);
    }
    return wl_global_create(display, &wp_presentation_interface, 1, NULL, bind);
}

void present_discard(struct wl_list *list) {
    Resource *f, *next;
    wl_resource_for_each_safe(f, next, list) {
        wp_presentation_feedback_send_discarded(f);
        wl_resource_destroy(f);
    }
}

static void take(struct wl_list *to, struct wl_list *from) {
    wl_list_insert_list(to->prev, from);
    wl_list_init(from);
}

void present_drawn(int slot, struct wl_list *frames, struct wl_list *list) {
    take(&queues[slot].frames, frames);
    take(&queues[slot].feedback, list);
}

bool present_waiting(int slot) {
    struct wl_list *f = &queues[slot].frames, *b = &queues[slot].feedback;
    return f->next && (!wl_list_empty(f) || !wl_list_empty(b)); // no lists without clients
}

static void sync_output(Resource *output, void *data) { wp_presentation_feedback_send_sync_output(data, output); }

void present_landed(int slot, Landing l) {
    Resource *r, *next;
    wl_resource_for_each_safe(r, next, &queues[slot].frames) {
        wl_callback_send_done(r, (uint32_t)(l.at / 1000000));
        wl_resource_destroy(r);
    }
    uint64_t seconds = l.at / 1000000000;
    uint32_t flags = l.vsync ? WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK |
                               WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION : 0;
    if (l.direct) flags |= WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY;
    wl_resource_for_each_safe(r, next, &queues[slot].feedback) {
        screen_each(slot, wl_resource_get_client(r), sync_output, r);
        wp_presentation_feedback_send_presented(r, seconds >> 32, (uint32_t)seconds, l.at % 1000000000,
                                                (uint32_t)l.period, 0, l.sequence, flags);
        wl_resource_destroy(r);
    }
}
