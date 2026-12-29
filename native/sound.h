// Asynchronous libpulse client on a threaded mainloop. Call on the host thread.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SOUND_STATE = 1,
    SOUND_DEFAULT_SINK = 2,
    SOUND_DEFAULT_SOURCE = 3,
    SOUND_SINK = 4,
    SOUND_SOURCE = 5,
    SOUND_SINK_REMOVE = 6,
    SOUND_SOURCE_REMOVE = 7,
};

bool sound_start(void);
void sound_stop(void);
bool sound_connect(void);
void sound_refresh(void);
bool sound_next(uint32_t *kind, uint32_t *index, uint32_t *raw, uint32_t *extra, bool *muted);
const char *sound_name(void);
const char *sound_label(void);
void sound_set_volume(bool is_input, const char *name, size_t len, uint32_t channels, uint32_t raw);
void sound_set_mute(bool is_input, const char *name, size_t len, bool muted);
void sound_set_default(bool is_input, const char *name, size_t len);
