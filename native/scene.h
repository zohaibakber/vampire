#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

#define AREA_RECTS 16
typedef struct { int count; SDL_Rect rects[AREA_RECTS]; } Area;

// A picture for the screen, as Shown in brush.blood has it.
typedef struct {
    SDL_FRect from, to;
    uint64_t id, version, since;
    SDL_FRect changed;
    SDL_FRect solid;
    void *buffer;
    SDL_Rect tile;
    int radius;
} Image;
