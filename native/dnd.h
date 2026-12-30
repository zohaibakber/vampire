// Drag and drop for Vampire's own apps, beside SDL, which has no drag source and only accepts copies.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

// What a drag over this window, or out of it, has come to. files_drag.blood reads the same layout.
typedef struct {
    int32_t x, y;     // in the window, in pixels, while DRAG_OVER
    uint32_t offered; // actions the source allows
    uint32_t action;  // the one agreed for this target
    uint32_t flags;
    uint32_t entered; // counts the drags that came over the window
} DragState;

enum {
    DRAG_OVER = 1,     // a drag is over this window
    DRAG_OWN = 2,      // and it is this process's
    DRAG_FILES = 4,    // or another Vampire Files window's
    DRAG_DROPPED = 8,  // once: let go here, and the list of files is complete
    DRAG_ENDED = 16,   // once: the drag this process started is over
};

#define DRAG_EVENT 30 // SDL user event: something in DragState changed

// Wayland only; false leaves SDL's own drops in charge.
bool drag_setup(SDL_Window *win);
void drag_teardown(void);
// The icon is what the renderer's current target holds. `uris` and `text` are copied.
bool drag_begin(SDL_Renderer *icon, const uint8_t *uris, size_t uris_len, const uint8_t *text, size_t text_len,
                uint32_t actions);
void drag_poll(DragState *out);
// The text/uri-list of the drag over the window, "" until it has arrived. Valid until the next poll.
const char *drag_data(void);
void drag_answer(uint32_t actions, uint32_t preferred);
void drag_finish(bool done);
// SDL's drop events, for X11.
void drag_sdl(const SDL_Event *e);
