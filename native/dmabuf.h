// zwp_linux_dmabuf_v1: client GPU buffers sampled in place by the host renderer.
#pragma once
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <wayland-server.h>

typedef struct DmaBuf DmaBuf;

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
