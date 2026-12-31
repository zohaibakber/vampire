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

typedef struct {
    int card;
    uint32_t id, crtc, crtcs;
    char name[32];
    int mm_w, mm_h, count;
    struct drm_mode_modeinfo modes[MODES];
    uint8_t edid[EDID];
    size_t edid_size;
    bool failed;
} Connector;

void kms_start(int fd, struct gbm_device *gbm, SDL_Renderer *renderer);
void kms_stop(void);
void kms_scan(void (*found)(const Connector *c, void *data), void *data);

typedef struct {
    uint32_t fb, handle, pitch;
    struct gbm_bo *bo;
    uint8_t *pixels;
    size_t size;
    SDL_Texture *texture;
    Area stale;
    SDL_Rect cursor;
} Buffer;

enum {
    CRTC_ID, FB_ID, SRC_X, SRC_Y, SRC_W, SRC_H, CRTC_X, CRTC_Y, CRTC_W, CRTC_H, IN_FENCE_FD, FB_DAMAGE_CLIPS,
    HOTSPOT_X, HOTSPOT_Y, ROTATION, ALPHA, PLANE_TYPE, IN_FORMATS,
    MODE_ID, ACTIVE, GAMMA_LUT, DEGAMMA_LUT, CTM, VRR_ENABLED,
    CONNECTOR_EDID, NON_DESKTOP, LINK_STATUS, PROPERTIES
};
typedef struct { uint32_t id, property[PROPERTIES]; } Object;

typedef struct {
    int slot, card, w, h;
    bool modeset;
    bool flipping;
    uint32_t flip;
    Buffer buffers[2];
    int back;
    uint64_t picture;
    bool pointing, moved;
    int x, y, hot_x, hot_y, front;
    Buffer pointer[2];
    struct drm_mode_modeinfo mode;
    Object connector, crtc, primary, cursor, others[8];
    int nothers;
    bool atomic;
    uint8_t *formats;
} Head;

Head *kms_light(int slot, const Connector *c, const struct drm_mode_modeinfo *mode);
void kms_dark(Head *h);
void kms_blank(const Connector *c);
void kms_clear(Head *h);
void kms_close_gone(void);

typedef struct {
    uint32_t fb;
    const Area *changed;
    int fence;
    bool test;
} Commit;
bool kms_show(Head *h, const Commit *c);
bool kms_waits(const Head *h);
void kms_no_fences(Head *h);
void kms_copy(Head *h, Buffer *b, const Area *drawn);

bool kms_pointer(const Head *h, int *width, int *height);
bool kms_pointer_picture(Head *h, const SDL_Surface *picture, int hot_x, int hot_y);
void kms_point(Head *h, bool on, int x, int y);
void kms_no_pointer(Head *h);

bool kms_takes(const Head *h, uint32_t fourcc, uint64_t modifier);
uint32_t kms_client_fb(const DmaPlanes *p, int planes, int w, int h, uint32_t fourcc);
void kms_drop_client_fb(uint32_t fb);
