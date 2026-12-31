#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>

typedef struct DmaBuf DmaBuf;

#define DMABUF_PLANES 4
typedef struct {
    int fd[DMABUF_PLANES];
    uint32_t offset[DMABUF_PLANES], stride[DMABUF_PLANES];
    uint64_t modifier[DMABUF_PLANES];
} DmaPlanes;

SDL_Texture *dmabuf_import(SDL_Renderer *renderer, const DmaPlanes *p, int planes, int w, int h,
                           uint32_t fourcc, SDL_PixelFormat format, SDL_TextureAccess access);

int dmabuf_fence(SDL_Renderer *renderer);
uint64_t dmabuf_fence_time(int fence);
void dmabuf_wait(SDL_Renderer *renderer);

bool dmabuf_init(struct wl_display *display, SDL_Renderer *renderer);
void dmabuf_finish(void);

DmaBuf *dmabuf_from(struct wl_resource *buffer);
SDL_Texture *dmabuf_texture(const DmaBuf *b);
uint32_t dmabuf_framebuffer(DmaBuf *b, int slot);
void dmabuf_size(const DmaBuf *b, int *w, int *h);
void dmabuf_prefer(struct wl_resource *surface, int slot);
void dmabuf_hold(DmaBuf *b);
void dmabuf_drop(DmaBuf *b);
