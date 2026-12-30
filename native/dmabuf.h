// zwp_linux_dmabuf_v1: client GPU buffers sampled in place by the host renderer.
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

// A texture over the planes' memory: clients' buffers to sample, the displays' to draw into.
// format is what SDL takes the texels to be. NULL if EGL or GL refuses. The fds stay the caller's.
SDL_Texture *dmabuf_import(SDL_Renderer *renderer, const DmaPlanes *p, int planes, int w, int h,
                           uint32_t fourcc, SDL_PixelFormat format, SDL_TextureAccess access);

// What was drawn so far is done once this file is readable. -1 if the driver has no such thing.
int dmabuf_fence(SDL_Renderer *renderer);
// When that was, or 0 if it is not done.
uint64_t dmabuf_fence_time(int fence);
// Waits until the GPU has drawn everything.
void dmabuf_wait(SDL_Renderer *renderer);

// Advertises the global only if the renderer can sample dmabufs on a GPU. Returns whether it did.
bool dmabuf_init(struct wl_display *display, SDL_Renderer *renderer);
// Call after wl_display_destroy_clients().
void dmabuf_finish(void);

// NULL if the wl_buffer is not a dmabuf.
DmaBuf *dmabuf_from(struct wl_resource *buffer);
// NULL if the import failed.
SDL_Texture *dmabuf_texture(const DmaBuf *b);
// To put the buffer on a display as it is, without its alpha. 0 if that cannot be.
uint32_t dmabuf_framebuffer(DmaBuf *b, int slot);
void dmabuf_size(const DmaBuf *b, int *w, int *h);
// Asks the surface's client for buffers that this display can show directly, or, with -1, for
// whichever the GPU likes best.
void dmabuf_prefer(struct wl_resource *surface, int slot);
// A surface shows the buffer between hold and drop. The last drop releases it to the client.
void dmabuf_hold(DmaBuf *b);
void dmabuf_drop(DmaBuf *b);
