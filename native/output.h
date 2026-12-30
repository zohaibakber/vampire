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
// Flips finished, cursor moves and VT switches. Called by the host loop before it waits.
void out_tick(void);
void out_flips(unsigned slots);
