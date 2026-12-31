#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int32_t x, y;
    uint32_t offered;
    uint32_t action;
    uint32_t flags;
    uint32_t entered;
} DragState;

enum {
    DRAG_OVER = 1,
    DRAG_OWN = 2,
    DRAG_FILES = 4,
    DRAG_DROPPED = 8,
    DRAG_ENDED = 16,
};

bool drag_setup(SDL_Window *win);
void drag_teardown(void);
bool drag_begin(SDL_Renderer *icon, const uint8_t *uris, size_t uris_len, const uint8_t *text, size_t text_len,
                uint32_t actions);
void drag_poll(DragState *out);
const char *drag_data(void);
void drag_answer(uint32_t actions, uint32_t preferred);
void drag_finish(bool done);
void drag_sdl(const SDL_Event *e);
