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

uint64_t vp_x_role(struct wl_resource *surface);
void vp_x_activate(uint64_t id);
void vp_x_serial(uint64_t id, uint64_t serial);
void vp_x_window(uint64_t id, uint32_t xid, const char *title, uint64_t parent, int x, int y, bool menu,
                 bool full);
