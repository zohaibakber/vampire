// The displays that are plugged in, and getting each one's painted frame onto it.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include "present.h"

#define SCREENS 8

// The slot being painted, for the clients drawn into it.
int out_painting(void);
// The slot an SDL window shows, when the displays are windows.
int out_window_slot(SDL_WindowID window);
// Off KMS the host draws the arrow. Everything else is drawn here.
typedef enum { CURSOR_ARROW, CURSOR_HIDDEN, CURSOR_CLIENT } CursorLook;
SDL_Rect vp_draw_cursor(int slot, int x, int y); // where that was
SDL_Rect vp_cursor_box(void); // the same, from the point it points at
void vp_cursor_moved(int old, int slot);
// The pointer looks like this now. Again with CURSOR_CLIENT when its image has changed.
void out_cursor_look(CursorLook look);
// Flips finished, cursor moves and VT switches. Called by the host loop before it waits.
void out_tick(void);
// The last frame for this display is still on its way.
bool out_flipping(int slot);
uint64_t out_now(void); // nanoseconds, on the clock that displays report in
void vp_landed(int slot, Landing landing);

// Whether this display can show an app's buffer of this kind as it is.
bool out_takes(int slot, uint32_t fourcc, uint64_t modifier);
// A buffer of this size would fill one.
bool out_covered(int w, int h);
// This surface could do without drawing, given buffers that this display takes. -1: no longer.
void vp_prefer(uint64_t surface, int slot);
