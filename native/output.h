#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include "present.h"

#define SCREENS 8

int out_painting(void);
int out_window_slot(SDL_WindowID window);
typedef enum { CURSOR_ARROW, CURSOR_HIDDEN, CURSOR_CLIENT } CursorLook;
SDL_Rect vp_draw_cursor(int slot, int x, int y);
void vp_show_cursor(int slot, int x, int y);
SDL_Rect vp_cursor_box(void);
void vp_cursor_moved(int old, int slot);
void out_cursor_look(CursorLook look);
void out_tick(void);
bool out_flipping(int slot);
uint64_t out_now(void);
void vp_landed(int slot, Landing landing);

bool out_takes(int slot, uint32_t fourcc, uint64_t modifier);
bool out_covered(int w, int h);
void vp_prefer(uint64_t surface, int slot);
