// Typed text for Vampire's own fields. Clients interpret keys themselves; this state is only ours.
#include <SDL3/SDL.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

static struct xkb_context *context;
static struct xkb_keymap *keymap;
static struct xkb_state *state;
static struct xkb_compose_state *compose;
static char typed[64];

static bool start(void) {
    if (state) return true;
    if (!context) context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!context) return false;
    if (!keymap) keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) return false;
    const char *name = getenv("LC_ALL");
    if (!name || !*name) name = getenv("LC_CTYPE");
    if (!name || !*name) name = getenv("LANG");
    struct xkb_compose_table *table =
        xkb_compose_table_new_from_locale(context, name && *name ? name : "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (table) {
        compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
        xkb_compose_table_unref(table);
    }
    return (state = xkb_state_new(keymap));
}

// Feed every key. Returns the printable text a press produces, or "".
const char *text_key(uint32_t evdev, bool down) {
    explicit_bzero(typed, sizeof typed);
    if (!start()) return typed;
    xkb_keycode_t code = evdev + 8;
    if (down) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(state, code);
        enum xkb_compose_status status = XKB_COMPOSE_NOTHING;
        if (compose && xkb_compose_state_feed(compose, sym) == XKB_COMPOSE_FEED_ACCEPTED)
            status = xkb_compose_state_get_status(compose);
        if (status == XKB_COMPOSE_COMPOSED)
            xkb_compose_state_get_utf8(compose, typed, sizeof typed);
        else if (status == XKB_COMPOSE_NOTHING)
            xkb_state_key_get_utf8(state, code, typed, sizeof typed);
        if ((unsigned char)typed[0] < 32 || typed[0] == 127) typed[0] = 0;
    }
    xkb_state_update_key(state, code, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    return typed;
}

bool text_caps(void) {
    return state && xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
}

// Keys released while another window had the keyboard never reach us.
void text_reset(void) {
    if (!state) return;
    xkb_mod_mask_t locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED);
    xkb_layout_index_t layout = xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_LOCKED);
    struct xkb_state *fresh = xkb_state_new(keymap);
    if (!fresh) return;
    xkb_state_unref(state);
    state = fresh;
    xkb_state_update_mask(state, 0, 0, locked, 0, 0, layout);
    if (compose) xkb_compose_state_reset(compose);
}

// "NAME=value", ending in NUL. For libraries and children that read the environment.
bool text_environment(const char *assignment, size_t len) {
    char *kept = len && !assignment[len - 1] ? strdup(assignment) : NULL;
    return kept && !putenv(kept);
}

// text ends in NUL.
bool text_copy(const char *text, size_t len) { return len && !text[len - 1] && SDL_SetClipboardText(text); }

// Valid until the next call.
const char *text_paste(void) {
    static char *pasted;
    SDL_free(pasted);
    pasted = SDL_GetClipboardText();
    return pasted ? pasted : "";
}
