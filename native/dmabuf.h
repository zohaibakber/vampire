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

// Advertises the global only if the renderer can sample dmabufs on a GPU. Returns whether it did.
bool dmabuf_init(struct wl_display *display, SDL_Renderer *renderer);
// Call after wl_display_destroy_clients().
void dmabuf_finish(void);

// NULL if the wl_buffer is not a dmabuf.
DmaBuf *dmabuf_from(struct wl_resource *buffer);
// NULL if the import failed.
SDL_Texture *dmabuf_texture(const DmaBuf *b);
// A surface shows the buffer between hold and drop. The last drop releases it to the client.
void dmabuf_hold(DmaBuf *b);
void dmabuf_drop(DmaBuf *b);
