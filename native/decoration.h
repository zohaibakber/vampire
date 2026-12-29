// xdg-decoration v1: Vampire draws every title bar, so clients that ask are told not to.
#pragma once
#include <stdbool.h>
#include <wayland-server.h>

bool decoration_init(struct wl_display *display);
