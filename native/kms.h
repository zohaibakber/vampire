// The graphics cards: what is plugged into them, and putting pictures there. SDL renders on one of
// them; displays on any other show what that one drew.
#pragma once
#include <SDL3/SDL.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <gbm.h>
#include <stdbool.h>
#include <stdint.h>
#include "dmabuf.h"
#include "scene.h"

#define MODES 64
#define EDID 128

// A display, as its card reports it.
typedef struct {
    int card;
    uint32_t id, crtc, crtcs; // the CRTC it has, and a mask of those it can have
    char name[32];
    int mm_w, mm_h, count;
    struct drm_mode_modeinfo modes[MODES];
    uint8_t edid[EDID];
    size_t edid_size;
    bool failed; // the cable's link broke down, so the mode has to be set again even if it is the same
} Connector;

// card is what SDL opened; gbm and renderer draw on it.
void kms_start(int fd, struct gbm_device *gbm, SDL_Renderer *renderer);
void kms_stop(void);
void kms_scan(void (*found)(const Connector *c, void *data), void *data);

typedef struct {
    uint32_t fb, handle, pitch;
    struct gbm_bo *bo; // what the GPU draws on, or
    uint8_t *pixels;   // memory that a drawn picture is copied to
    size_t size;
    SDL_Texture *texture;
    Area stale;      // where the frame has changed since it was copied here
    SDL_Rect cursor; // where the pointer is drawn in it
} Buffer;

// The parts of the kernel's display pipeline are objects with numbered properties.
enum {
    CRTC_ID, FB_ID, SRC_X, SRC_Y, SRC_W, SRC_H, CRTC_X, CRTC_Y, CRTC_W, CRTC_H, IN_FENCE_FD, FB_DAMAGE_CLIPS,
    HOTSPOT_X, HOTSPOT_Y, ROTATION, ALPHA, PLANE_TYPE, IN_FORMATS,
    MODE_ID, ACTIVE, GAMMA_LUT, DEGAMMA_LUT, CTM, VRR_ENABLED,
    CONNECTOR_EDID, NON_DESKTOP, LINK_STATUS, PROPERTIES
};
typedef struct { uint32_t id, property[PROPERTIES]; } Object;

// A display that is lit.
typedef struct {
    int slot, card, w, h;
    bool modeset;  // its mode has to be set again
    bool flipping; // what was last put on it has not landed yet
    uint32_t flip; // the number of that, which its event carries too
    Buffer buffers[2];
    int back; // which of them is not on the display
    // The pointer, on a plane of its own.
    uint64_t picture; // which one it shows, for the caller
    bool pointing, moved;
    int x, y, hot_x, hot_y, front;
    Buffer pointer[2];
    // How it is wired up.
    struct drm_mode_modeinfo mode;
    Object connector, crtc, primary, cursor, others[8];
    int nothers;
    bool atomic;
    uint8_t *formats; // the kernel's list of what the primary plane takes
} Head;

// Shows black at once, so a display that cannot be driven is found out here: NULL.
Head *kms_light(int slot, const Connector *c, const struct drm_mode_modeinfo *mode);
void kms_dark(Head *h);
// Turns off what the console or the firmware left on it.
void kms_blank(const Connector *c);
// Turns off all of its card, for when what another desktop left there is in the way. Every display
// of the card has to be shown anew.
void kms_clear(Head *h);
// Lets go of cards that were pulled out, once nothing uses them.
void kms_close_gone(void);

typedef struct {
    uint32_t fb;         // 0 leaves the one there is
    const Area *changed; // since that one; NULL is everything
    int fence;           // wait for this drawing; -1 for none
    bool test;           // only ask whether it could be done
} Commit;
// Goes on at the next refresh, with wherever the pointer is. False leaves a reason in errno.
bool kms_show(Head *h, const Commit *c);
// It can wait for a fence. Some drivers offer that and then refuse.
bool kms_waits(const Head *h);
void kms_no_fences(Head *h);
// What was drawn there reaches the display's own memory, where it has some.
void kms_copy(Head *h, Buffer *b, const Area *drawn);

// False without a plane for the pointer. Otherwise how large its picture has to be.
bool kms_pointer(const Head *h, int *width, int *height);
bool kms_pointer_picture(Head *h, const SDL_Surface *picture, int hot_x, int hot_y);
void kms_point(Head *h, bool on, int x, int y);
void kms_no_pointer(Head *h); // from the next modeset on

// Whether an app's buffer of this kind could be put on the display as it is.
bool kms_takes(const Head *h, uint32_t fourcc, uint64_t modifier);
uint32_t kms_client_fb(const DmaPlanes *p, int planes, int w, int h, uint32_t fourcc);
void kms_drop_client_fb(uint32_t fb);
