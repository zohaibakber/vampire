#pragma once
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <stdbool.h>
#include <stdint.h>

#define AREA_RECTS 16
typedef struct { int count; SDL_Rect rects[AREA_RECTS]; } Area;
void area_add(Area *area, SDL_Rect rect);

void scene_begin(SDL_Renderer *renderer, int slot, int w, int h);
const Area *scene_end(void);
void scene_forget(int slot);

typedef struct {
    SDL_Texture *texture;
    SDL_FRect from, to;
    uint64_t id, version, since;
    SDL_FRect changed;
    SDL_FRect solid;
    void *buffer;
} Image;
void scene_image(SDL_Renderer *renderer, const Image *image);
void scene_clip(const SDL_Rect *clip);
void scene_clip_round(const SDL_Rect *clip, int radius);
const Image *scene_only(void);
void scene_skip(void);
bool scene_covered_by(uint64_t id);
void scene_fill(SDL_Renderer *renderer, int x, int y, int w, int h, uint32_t argb);
void scene_font_closing(TTF_Font *font);
void app_icon_ready(void *request, SDL_Surface *surface);
SDL_Surface *icon_surface(int which, int side);
