// logind session: input, VT switching, sleep and display hotplug. See session.c.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

// Main thread. Idempotent; starts on the first call, which must follow window creation.
void vp_session_start(void);
// True when Vampire drives the display itself and holds its logind session.
bool vp_standalone(void);
// The lock frame is on screen, so the system may sleep.
void vp_sleep_ready(void);
// True when libinput currently sees at least one direct touch device.
bool vp_session_has_touch(void);

// What the display code asks of the session.
void session_drm(int fd);          // a graphics card: report its flips, and share it with other sessions
void session_drm_gone(int fd);     // was pulled out; closes it
bool session_active(void);         // our VT is showing
bool session_take_remodeset(void); // the display modes are gone
bool session_take_stale(void);     // old frames must not be shown again
unsigned session_take_flips(void); // slots whose flip finished
// When a slot's last flip finished, in nanoseconds, and the display's own count of refreshes.
uint64_t session_flip(int slot, uint32_t *flip, uint32_t *sequence);
void session_bounds(int w, int h); // of all displays, for absolute pointers
bool session_lid_closed(void);
