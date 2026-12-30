// logind session: input, VT switching and sleep. See session.c.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>

// Main thread. Idempotent; starts on the first call, which must follow window creation.
void vp_session_start(void);
// Main thread, before each wait: repaints what the session thread asked for.
void vp_session_tick(void);
// True when Vampire drives the display itself and holds its logind session.
bool vp_standalone(void);
// SDL_RenderPresent, plus the pointer and the switched-away case when standalone.
bool vp_present(SDL_Renderer *r);
// True once the frame painted last has been flipped to the screen, or, while another
// VT is shown, is what will be flipped on return.
bool vp_shown(void);
// The lock frame is on screen, so the system may sleep.
void vp_sleep_ready(void);
// True when libinput currently sees at least one direct touch device.
bool vp_session_has_touch(void);
