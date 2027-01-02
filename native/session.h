#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

void vp_session_start(void);
bool vp_standalone(void);
void vp_sleep_ready(void);
bool vp_session_has_touch(void);

void session_drm(int fd);
void session_drm_gone(int fd);
bool session_active(void);
bool session_take_remodeset(void);
bool session_take_stale(void);
unsigned session_take_flips(void);
uint64_t session_flip(int slot, uint32_t *flip, uint32_t *sequence);
void session_bounds(int w, int h);
bool session_lid_closed(void);
void session_relayout(void);
