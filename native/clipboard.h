#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server.h>

typedef struct {
    bool (*claim_icon)(struct wl_resource *surface, bool commit);
    void (*release_icon)(struct wl_resource *surface);
    void (*mark_dirty)(void);
} DragHost;

bool clipboard_init(struct wl_display *display);
void clipboard_drag_host(const DragHost *host);
void clipboard_focus(struct wl_resource *surface);
void clipboard_offer(const char *mime, const void *bytes, size_t size);
void clipboard_finish(void);

bool clipboard_dragging(void);
bool clipboard_drag_from_x(void);
bool clipboard_drag_needs_enter(void);
bool clipboard_drag_is_touch(void);
int32_t clipboard_drag_touch_id(void);
uint32_t clipboard_drag_button(void);
bool clipboard_drag_has_icon(void);
struct wl_resource *clipboard_drag_icon(int *x, int *y);
bool clipboard_drag_offer_info(bool only_pending, uint32_t *src, uint32_t *dst, uint32_t *pref);
void clipboard_drag_set_action(uint32_t action);
void clipboard_drag_motion(struct wl_resource *surface, int sx, int sy, wl_fixed_t lx, wl_fixed_t ly);
void clipboard_drag_drop(void);
void clipboard_drag_cancel(void);

void clipboard_feed(int fd, void *data, size_t size, struct wl_client *reader);
void clipboard_x_status(bool accepted, uint32_t action);
void clipboard_x_performed(void);
void clipboard_x_finished(bool done, uint32_t action);
bool clipboard_drag_send(const char *mime, int fd);
bool clipboard_x_start(void);
void clipboard_x_types(const char *const *mimes, int count);
void clipboard_x_actions(uint32_t actions, uint32_t preferred);
void clipboard_x_leave(void);
void clipboard_x_drop(void);
void clipboard_x_gone(void);
