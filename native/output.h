// The displays that are plugged in, and getting each one's painted frame onto it.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

#define SCREENS 8

// The slot being painted, for the clients drawn into it.
int out_painting(void);
// The slot an SDL window shows, when the displays are windows.
int out_window_slot(SDL_WindowID window);
// A scaled client cursor replaces the host pointer until focus changes.
bool vp_draw_cursor(int slot, int x, int y);
void vp_cursor_moved(int old, int slot);
void out_client_cursor(bool active);
// Flips finished, cursor moves and VT switches. Called by the host loop before it waits.
void out_tick(void);
void out_flips(unsigned slots);
