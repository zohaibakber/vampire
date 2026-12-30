// What is on each display, as the list of things drawn there. A frame is described anew every
// time, compared with the one before, and only drawn where the two differ. Nobody has to say
// what changed, so nobody can forget to.
#pragma once
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <stdbool.h>
#include <stdint.h>

// A few rectangles that do not overlap.
#define AREA_RECTS 8
typedef struct { int count; SDL_Rect rects[AREA_RECTS]; } Area;
void area_add(Area *area, SDL_Rect rect);

// From here to scene_end, drawing goes into the list for this display. Otherwise it is done at once.
void scene_begin(SDL_Renderer *renderer, int slot, int w, int h);
// Draws what changed into the render target, which still holds the frame before. Where that was
// stays readable until the next scene_begin.
const Area *scene_end(void);
// What this display holds is lost, or no longer what the list says. -1 is every display.
void scene_forget(int slot);

typedef struct {
    SDL_Texture *texture;
    SDL_FRect from, to;
    // The same picture keeps its id. A new version of it differs from the version `since` only in
    // `changed`, which is in pixels of the texture.
    uint64_t id, version, since;
    SDL_FRect changed;
    SDL_FRect solid; // the part of `to` that nothing shows through
    void *buffer;    // a DmaBuf that the display itself might show
} Image;
void scene_image(SDL_Renderer *renderer, const Image *image);
void scene_clip(const SDL_Rect *clip); // for the images that follow; NULL ends it
// The image that is all there is to see, if that is so and only until scene_end.
const Image *scene_only(void);
// Instead of scene_end: nothing was drawn, and what the render target holds is out of date.
void scene_skip(void);
// Whether this image covers the display, whatever may lie on it.
bool scene_covered_by(uint64_t id);
void scene_fill(SDL_Renderer *renderer, int x, int y, int w, int h, uint32_t argb);
void scene_font_closing(TTF_Font *font);
