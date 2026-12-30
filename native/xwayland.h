#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

bool x_client(struct wl_client *c);
void x_density(void);
void x_start(struct wl_display *display);
void x_stop(void);
const char *x_display(void);
void x_commit(uint64_t id, uint64_t serial);
void x_forget(uint64_t id);
void x_configure(uint32_t xid, int x, int y, int w, int h);
void x_focus(uint32_t xid);
void x_close(uint32_t xid);
void x_selection(void);
bool clipboard_text(int fd);

// A Wayland drag over an X window, at a point of it. The mime types are the source's. See xdnd.c.
void x_drag_enter(uint32_t xid, int x, int y, uint32_t actions, char *const *mimes, int count);
void x_drag_motion(int x, int y);
void x_drag_action(uint32_t action);
void x_drag_leave(void);
void x_drag_drop(void);
// An X client's drag. xid is the X window under it, 0 over anything else.
void x_drag_over(uint32_t xid);
void x_drag_status(bool accepted, uint32_t action);
void x_drag_receive(const char *mime, int fd, struct wl_client *reader);
void x_drag_released(void);
void x_drag_finished(bool done, uint32_t action);
void x_drag_abort(void);

uint64_t vp_x_role(struct wl_resource *surface);
uint32_t vp_x_xid(struct wl_resource *surface);
void vp_x_activate(uint64_t id);
void vp_x_serial(uint64_t id, uint64_t serial);
void vp_x_window(uint64_t id, uint32_t xid, const char *title, uint64_t parent, int x, int y, bool menu,
                 bool full, bool icon);
