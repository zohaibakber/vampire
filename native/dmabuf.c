#define _GNU_SOURCE
#include "dmabuf.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kms.h"
#include "output.h"
#include "generated/linux-dmabuf.h"
#include "generated/linux-dmabuf.c"

typedef struct wl_resource Resource;
typedef struct wl_client Client;

#define PLANES DMABUF_PLANES
#define MAX_PAIRS 1024

struct DmaBuf {
    Resource *buffer; // NULL once the client destroyed it
    SDL_Texture *texture;
    int holds;
    // Kept only for one that could fill a display.
    DmaPlanes planes;
    uint32_t format, fb;
};

typedef struct {
    DmaPlanes planes;
    bool used;
} Params;

// The layout of the format_table entries in the protocol.
typedef struct { uint32_t format, pad; uint64_t modifier; } Pair;

// A zwp_linux_dmabuf_feedback_v1 for one surface, which is known by its name with the client.
typedef struct { struct wl_list link; Resource *resource; uint32_t surface; } Feedback;

static const struct { uint32_t fourcc, opaque; } formats[] = {
    {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}, {DRM_FORMAT_XRGB8888, DRM_FORMAT_XRGB8888},
    {DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888}, {DRM_FORMAT_XBGR8888, DRM_FORMAT_XBGR8888},
    {DRM_FORMAT_ARGB2101010, DRM_FORMAT_XRGB2101010}, {DRM_FORMAT_XRGB2101010, DRM_FORMAT_XRGB2101010},
    {DRM_FORMAT_ABGR2101010, DRM_FORMAT_XBGR2101010}, {DRM_FORMAT_XBGR2101010, DRM_FORMAT_XBGR2101010},
};

static uint32_t without_alpha(uint32_t fourcc) {
    for (size_t i = 0; i < SDL_arraysize(formats); i++)
        if (formats[i].fourcc == fourcc) return formats[i].opaque;
    return 0;
}

static struct {
    SDL_Renderer *renderer;
    struct wl_global *global;
    EGLDisplay egl;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
    void (GL_APIENTRY *bind_texture)(GLenum, GLuint);
    void (GL_APIENTRY *get_integer)(GLenum, GLint *);
    GLenum (GL_APIENTRY *get_error)(void);
    const char *texture_property;
    int max_size;
    Pair pairs[MAX_PAIRS];
    int count;
    int table; // memfd holding pairs, for feedback
    dev_t device;
    struct wl_list feedbacks;
} dma = {.feedbacks = {&dma.feedbacks, &dma.feedbacks}};

static void destroy_request(Client *c, Resource *r) { wl_resource_destroy(r); }

static void close_planes(DmaPlanes *p) {
    for (int i = 0; i < PLANES; i++) {
        if (p->fd[i] >= 0) close(p->fd[i]);
        p->fd[i] = -1;
    }
}

static void collect(DmaBuf *b) {
    if (b->buffer || b->holds) return;
    if (b->texture) SDL_DestroyTexture(b->texture);
    kms_drop_client_fb(b->fb);
    close_planes(&b->planes);
    free(b);
}

static const struct wl_buffer_interface buffer_impl = {destroy_request};

static void buffer_destroyed(Resource *r) {
    DmaBuf *b = wl_resource_get_user_data(r);
    b->buffer = NULL;
    collect(b);
}

DmaBuf *dmabuf_from(Resource *buffer) {
    return wl_resource_instance_of(buffer, &wl_buffer_interface, &buffer_impl)
         ? wl_resource_get_user_data(buffer) : NULL;
}

SDL_Texture *dmabuf_texture(const DmaBuf *b) { return b->texture; }
void dmabuf_size(const DmaBuf *b, int *w, int *h) { *w = b->texture ? b->texture->w : 0; *h = b->texture ? b->texture->h : 0; }

static int count_planes(const DmaPlanes *p) {
    int n = 0;
    while (n < PLANES && p->fd[n] >= 0) n++;
    return n;
}

uint32_t dmabuf_framebuffer(DmaBuf *b, int slot) {
    if (b->planes.fd[0] < 0 || !out_takes(slot, without_alpha(b->format), b->planes.modifier[0])) return 0;
    if (!b->fb) {
        b->fb = kms_client_fb(&b->planes, count_planes(&b->planes), b->texture->w, b->texture->h, without_alpha(b->format));
        if (!b->fb) close_planes(&b->planes); // not asked again
    }
    return b->fb;
}

void dmabuf_hold(DmaBuf *b) { b->holds++; }

void dmabuf_drop(DmaBuf *b) {
    if (!--b->holds && b->buffer) wl_buffer_send_release(b->buffer);
    collect(b);
}

static bool advertised(uint32_t format, uint64_t modifier) {
    for (int i = 0; i < dma.count; i++)
        if (dma.pairs[i].format == format && dma.pairs[i].modifier == modifier) return true;
    return false;
}

// Everything here is untrusted; EGL checks what these bounds cannot.
static bool plausible(const DmaPlanes *p, int w, int h, uint32_t format, uint32_t flags, int *planes) {
    if (flags || w <= 0 || h <= 0 || w > dma.max_size || h > dma.max_size) return false;
    int n = count_planes(p);
    for (int i = n; i < PLANES; i++)
        if (p->fd[i] >= 0) return false;
    if (!n || !advertised(format, p->modifier[0])) return false;
    for (int i = 0; i < n; i++) {
        off_t size = lseek(p->fd[i], 0, SEEK_END); // -1 if the exporter cannot tell
        uint64_t end = p->offset[i];
        if (!i && p->modifier[0] == DRM_FORMAT_MOD_LINEAR) end += (uint64_t)p->stride[0] * h;
        if (p->modifier[i] != p->modifier[0] || !p->stride[i] ||
            (size >= 0 && end > (uint64_t)size)) return false;
    }
    *planes = n;
    return true;
}

static bool has(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *at = list; at && (at = strstr(at, name)); at += n)
        if ((at == list || at[-1] == ' ') && (at[n] == ' ' || !at[n])) return true;
    return false;
}

// What importing a dmabuf needs, whether or not clients may send any.
static bool load(SDL_Renderer *renderer) {
    const char *name = SDL_GetRendererName(renderer);
    if (!name || (strcmp(name, "opengl") && strcmp(name, "opengles2"))) return false;
    dma.texture_property = strcmp(name, "opengl") ? SDL_PROP_TEXTURE_OPENGLES2_TEXTURE_NUMBER
                                                  : SDL_PROP_TEXTURE_OPENGL_TEXTURE_NUMBER;
    dma.egl = SDL_EGL_GetCurrentDisplay(); // NULL under GLX
    if (!dma.egl || !SDL_GL_ExtensionSupported("GL_OES_EGL_image")) return false;
    dma.create_image = (PFNEGLCREATEIMAGEKHRPROC)SDL_EGL_GetProcAddress("eglCreateImageKHR");
    dma.destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)SDL_EGL_GetProcAddress("eglDestroyImageKHR");
    dma.image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)SDL_GL_GetProcAddress("glEGLImageTargetTexture2DOES");
    dma.bind_texture = (void *)SDL_GL_GetProcAddress("glBindTexture");
    dma.get_integer = (void *)SDL_GL_GetProcAddress("glGetIntegerv");
    dma.get_error = (void *)SDL_GL_GetProcAddress("glGetError");
    return dma.create_image && dma.destroy_image && dma.image_target && dma.bind_texture &&
           dma.get_integer && dma.get_error;
}

SDL_Texture *dmabuf_import(SDL_Renderer *renderer, const DmaPlanes *p, int planes, int w, int h,
                           uint32_t fourcc, SDL_PixelFormat format, SDL_TextureAccess access) {
    static const EGLint keys[PLANES][5] = {
#define PLANE(n) {EGL_DMA_BUF_PLANE##n##_FD_EXT, EGL_DMA_BUF_PLANE##n##_OFFSET_EXT, \
        EGL_DMA_BUF_PLANE##n##_PITCH_EXT, EGL_DMA_BUF_PLANE##n##_MODIFIER_LO_EXT,  \
        EGL_DMA_BUF_PLANE##n##_MODIFIER_HI_EXT}
        PLANE(0), PLANE(1), PLANE(2), PLANE(3),
    };
    if (!load(renderer)) return NULL;
    EGLint attribs[7 + PLANES * 10];
    int n = 0;
#define PUT(k, v) (attribs[n++] = (k), attribs[n++] = (EGLint)(v))
    PUT(EGL_WIDTH, w);
    PUT(EGL_HEIGHT, h);
    PUT(EGL_LINUX_DRM_FOURCC_EXT, fourcc);
    for (int i = 0; i < planes; i++) {
        PUT(keys[i][0], p->fd[i]);
        PUT(keys[i][1], p->offset[i]);
        PUT(keys[i][2], p->stride[i]);
        if (p->modifier[i] == DRM_FORMAT_MOD_INVALID) continue;
        PUT(keys[i][3], p->modifier[i] & 0xffffffff);
        PUT(keys[i][4], p->modifier[i] >> 32);
    }
#undef PUT
    attribs[n] = EGL_NONE;
    EGLImageKHR image = dma.create_image(dma.egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
    if (image == EGL_NO_IMAGE_KHR) return NULL;

    SDL_Texture *t = SDL_CreateTexture(renderer, format, access, w, h);
    GLuint name = t ? (GLuint)SDL_GetNumberProperty(SDL_GetTextureProperties(t), dma.texture_property, 0) : 0;
    bool ok = false;
    if (name && SDL_FlushRenderer(renderer)) {
        GLint bound = 0;
        dma.get_integer(GL_TEXTURE_BINDING_2D, &bound);
        while (dma.get_error() != GL_NO_ERROR) {}
        dma.bind_texture(GL_TEXTURE_2D, name);
        dma.image_target(GL_TEXTURE_2D, image);
        ok = dma.get_error() == GL_NO_ERROR;
        dma.bind_texture(GL_TEXTURE_2D, bound); // SDL caches the binding
    }
    dma.destroy_image(dma.egl, image); // the texture keeps the storage
    if (!ok) {
        if (t) SDL_DestroyTexture(t);
        return NULL;
    }
    return t;
}

// ---- When drawing is done ----

int dmabuf_fence(SDL_Renderer *renderer) {
    static PFNEGLCREATESYNCKHRPROC create;
    static PFNEGLDESTROYSYNCKHRPROC destroy;
    static PFNEGLDUPNATIVEFENCEFDANDROIDPROC take;
    static void (GL_APIENTRY *flush)(void);
    static bool tried;
    if (!tried && load(renderer)) {
        const char *(EGLAPIENTRY *query)(EGLDisplay, EGLint) = (void *)SDL_EGL_GetProcAddress("eglQueryString");
        if (query && has(query(dma.egl, EGL_EXTENSIONS), "EGL_ANDROID_native_fence_sync")) {
            create = (PFNEGLCREATESYNCKHRPROC)SDL_EGL_GetProcAddress("eglCreateSyncKHR");
            destroy = (PFNEGLDESTROYSYNCKHRPROC)SDL_EGL_GetProcAddress("eglDestroySyncKHR");
            take = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)SDL_EGL_GetProcAddress("eglDupNativeFenceFDANDROID");
            flush = (void *)SDL_GL_GetProcAddress("glFlush");
        }
    }
    tried = true;
    if (!create || !destroy || !take || !flush) return -1;
    SDL_FlushRenderer(renderer);
    EGLSyncKHR sync = create(dma.egl, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (sync == EGL_NO_SYNC_KHR) return -1;
    flush();
    int fd = take(dma.egl, sync);
    destroy(dma.egl, sync);
    return fd;
}

uint64_t dmabuf_fence_time(int fence) {
    struct sync_fence_info each[8];
    struct sync_file_info all = {.num_fences = SDL_arraysize(each), .sync_fence_info = (uintptr_t)each};
    if (fence < 0 || ioctl(fence, SYNC_IOC_FILE_INFO, &all) || all.status != 1) return 0;
    uint64_t last = 0;
    for (uint32_t i = 0; i < all.num_fences; i++) last = SDL_max(last, each[i].timestamp_ns);
    return last;
}

void dmabuf_wait(SDL_Renderer *renderer) {
    static void (GL_APIENTRY *finish)(void);
    if (!finish) finish = (void *)SDL_GL_GetProcAddress("glFinish");
    SDL_FlushRenderer(renderer);
    if (finish) finish();
}

// A client's buffer, to sample from.
static SDL_Texture *import(const DmaPlanes *p, int w, int h, uint32_t format, uint32_t flags) {
    int planes;
    if (!plausible(p, w, h, format, flags, &planes)) return NULL;
    bool alpha = false;
    for (size_t i = 0; i < SDL_arraysize(formats); i++)
        if (formats[i].fourcc == format) alpha = formats[i].opaque != format;
    // Sampled texels are already RGBA, so ABGR8888 keeps SDL from swizzling them.
    SDL_Texture *t = dmabuf_import(dma.renderer, p, planes, w, h, format,
                                   alpha ? SDL_PIXELFORMAT_ABGR8888 : SDL_PIXELFORMAT_XBGR8888,
                                   SDL_TEXTUREACCESS_STATIC);
    if (t) SDL_SetTextureBlendMode(t, alpha ? SDL_BLENDMODE_BLEND_PREMULTIPLIED : SDL_BLENDMODE_NONE);
    return t;
}

static void params_destroyed(Resource *r) {
    Params *p = wl_resource_get_user_data(r);
    close_planes(&p->planes);
    free(p);
}

static void params_add(Client *c, Resource *r, int32_t fd, uint32_t plane, uint32_t offset,
                       uint32_t stride, uint32_t hi, uint32_t lo) {
    Params *p = wl_resource_get_user_data(r);
    if (p->used)
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
    else if (plane >= PLANES)
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX, "bad plane index");
    else if (p->planes.fd[plane] >= 0)
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "plane already set");
    else {
        p->planes.fd[plane] = fd;
        p->planes.offset[plane] = offset;
        p->planes.stride[plane] = stride;
        p->planes.modifier[plane] = (uint64_t)hi << 32 | lo;
        return;
    }
    close(fd);
}

// id 0 asks for a buffer announced by the created event; otherwise it is create_immed.
static void make_buffer(Client *c, Resource *r, uint32_t id, int32_t w, int32_t h,
                        uint32_t format, uint32_t flags) {
    Params *p = wl_resource_get_user_data(r);
    if (p->used) {
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
        return;
    }
    p->used = true;
    if (p->planes.fd[0] < 0) {
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "no plane 0");
        return;
    }
    SDL_Texture *t = import(&p->planes, w, h, format, flags);
    if (!t || !out_covered(w, h)) close_planes(&p->planes);
    if (!t && !id) { zwp_linux_buffer_params_v1_send_failed(r); return; }
    DmaBuf *b = calloc(1, sizeof *b);
    Resource *buffer = b ? wl_resource_create(c, &wl_buffer_interface, 1, id) : NULL;
    if (!buffer) {
        if (t) SDL_DestroyTexture(t);
        free(b);
        wl_client_post_no_memory(c);
        return;
    }
    b->buffer = buffer;
    b->planes = p->planes;
    b->format = format;
    for (int i = 0; i < PLANES; i++) p->planes.fd[i] = -1;
    b->texture = t; // NULL: a failed create_immed leaves a wl_buffer that shows nothing
    wl_resource_set_implementation(buffer, &buffer_impl, b, buffer_destroyed);
    if (!id) zwp_linux_buffer_params_v1_send_created(r, buffer);
    else if (!t) zwp_linux_buffer_params_v1_send_failed(r);
}

static void params_create(Client *c, Resource *r, int32_t w, int32_t h, uint32_t format, uint32_t flags) {
    make_buffer(c, r, 0, w, h, format, flags);
}

static void params_create_immed(Client *c, Resource *r, uint32_t id, int32_t w, int32_t h,
                                uint32_t format, uint32_t flags) {
    make_buffer(c, r, id, w, h, format, flags);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = destroy_request, .add = params_add, .create = params_create, .create_immed = params_create_immed,
};

static void create_params(Client *c, Resource *manager, uint32_t id) {
    Params *p = calloc(1, sizeof *p);
    Resource *r = p ? wl_resource_create(c, &zwp_linux_buffer_params_v1_interface,
                                         wl_resource_get_version(manager), id) : NULL;
    if (!r) { free(p); wl_client_post_no_memory(c); return; }
    for (int i = 0; i < PLANES; i++) p->planes.fd[i] = -1;
    wl_resource_set_implementation(r, &params_impl, p, params_destroyed);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {destroy_request};

static void send_tranche(Resource *r, uint32_t flags, const uint16_t *index, int count) {
    struct wl_array indices = {count * sizeof *index, 0, (void *)index};
    struct wl_array device = {sizeof dma.device, 0, &dma.device};
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(r, &device);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(r, flags);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(r, &indices);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(r);
}

// Everything is sampled by the renderer's GPU. First comes what a display could show directly.
static void describe(Resource *r, int slot) {
    uint16_t index[MAX_PAIRS];
    struct wl_array device = {sizeof dma.device, 0, &dma.device};
    zwp_linux_dmabuf_feedback_v1_send_format_table(r, dma.table, dma.count * sizeof(Pair));
    zwp_linux_dmabuf_feedback_v1_send_main_device(r, &device);
    int n = 0;
    for (int i = 0; slot >= 0 && i < dma.count; i++)
        if (out_takes(slot, without_alpha(dma.pairs[i].format), dma.pairs[i].modifier)) index[n++] = i;
    if (n) send_tranche(r, ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT, index, n);
    for (int i = 0; i < dma.count; i++) index[i] = i;
    send_tranche(r, 0, index, dma.count);
    zwp_linux_dmabuf_feedback_v1_send_done(r);
}

static void feedback_destroyed(Resource *r) {
    Feedback *f = wl_resource_get_user_data(r);
    if (!f) return;
    wl_list_remove(&f->link);
    free(f);
}

static void make_feedback(Client *c, Resource *manager, uint32_t id, Feedback *f) {
    Resource *r = wl_resource_create(c, &zwp_linux_dmabuf_feedback_v1_interface,
                                     wl_resource_get_version(manager), id);
    if (!r) { free(f); wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &feedback_impl, f, feedback_destroyed);
    if (f) {
        f->resource = r;
        wl_list_insert(&dma.feedbacks, &f->link);
    }
    describe(r, -1);
}

static void default_feedback(Client *c, Resource *manager, uint32_t id) { make_feedback(c, manager, id, NULL); }

static void surface_feedback(Client *c, Resource *manager, uint32_t id, Resource *surface) {
    Feedback *f = calloc(1, sizeof *f);
    if (!f) { wl_client_post_no_memory(c); return; }
    f->surface = wl_resource_get_id(surface);
    make_feedback(c, manager, id, f);
}

void dmabuf_prefer(Resource *surface, int slot) {
    Feedback *f;
    wl_list_for_each(f, &dma.feedbacks, link)
        if (f->surface == wl_resource_get_id(surface) &&
            wl_resource_get_client(f->resource) == wl_resource_get_client(surface)) describe(f->resource, slot);
}

static const struct zwp_linux_dmabuf_v1_interface manager_impl = {
    destroy_request, create_params, default_feedback, surface_feedback,
};

static void bind_manager(Client *c, void *data, uint32_t version, uint32_t id) {
    Resource *r = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &manager_impl, NULL, NULL);
    if (version >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION) return;
    for (int i = 0; i < dma.count; i++) {
        const Pair *p = &dma.pairs[i];
        if (version >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
            zwp_linux_dmabuf_v1_send_modifier(r, p->format, p->modifier >> 32, p->modifier & 0xffffffff);
        else if (p->modifier == DRM_FORMAT_MOD_INVALID || p->modifier == DRM_FORMAT_MOD_LINEAR)
            zwp_linux_dmabuf_v1_send_format(r, p->format);
    }
}

static void add_pair(uint32_t format, uint64_t modifier) {
    if (dma.count < MAX_PAIRS) dma.pairs[dma.count++] = (Pair){format, 0, modifier};
}

// Only what EGL reports, and only what can be bound as GL_TEXTURE_2D.
static void query_pairs(void) {
    PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats =
        (PFNEGLQUERYDMABUFFORMATSEXTPROC)SDL_EGL_GetProcAddress("eglQueryDmaBufFormatsEXT");
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_modifiers =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)SDL_EGL_GetProcAddress("eglQueryDmaBufModifiersEXT");
    EGLint total = 0;
    dma.count = 0;
    if (!query_formats || !query_modifiers || !query_formats(dma.egl, 0, NULL, &total) || total <= 0) return;
    EGLint *known = malloc(total * sizeof *known);
    if (!known || !query_formats(dma.egl, total, known, &total)) total = 0;
    for (size_t f = 0; f < SDL_arraysize(formats); f++) {
        uint32_t fourcc = formats[f].fourcc;
        bool found = false;
        for (int i = 0; i < total; i++) found |= (uint32_t)known[i] == fourcc;
        EGLint n = 0;
        if (!found || !query_modifiers(dma.egl, fourcc, 0, NULL, NULL, &n)) continue;
        if (n <= 0) { add_pair(fourcc, DRM_FORMAT_MOD_INVALID); continue; }
        EGLuint64KHR *mods = malloc(n * sizeof *mods);
        EGLBoolean *external = malloc(n * sizeof *external);
        if (mods && external && query_modifiers(dma.egl, fourcc, n, mods, external, &n))
            for (int i = 0; i < n; i++)
                if (!external[i]) add_pair(fourcc, mods[i]);
        free(mods);
        free(external);
    }
    free(known);
}

// The renderer's render node, or 0 if EGL cannot name it.
static dev_t render_device(void) {
    PFNEGLQUERYDISPLAYATTRIBEXTPROC query_display =
        (PFNEGLQUERYDISPLAYATTRIBEXTPROC)SDL_EGL_GetProcAddress("eglQueryDisplayAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_device =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)SDL_EGL_GetProcAddress("eglQueryDeviceStringEXT");
    EGLAttrib device = 0;
    if (!query_display || !query_device || !query_display(dma.egl, EGL_DEVICE_EXT, &device)) return 0;
    const char *extensions = query_device((EGLDeviceEXT)device, EGL_EXTENSIONS);
    const char *path = NULL;
    if (has(extensions, "EGL_EXT_device_drm_render_node"))
        path = query_device((EGLDeviceEXT)device, EGL_DRM_RENDER_NODE_FILE_EXT);
    if (!path && has(extensions, "EGL_EXT_device_drm"))
        path = query_device((EGLDeviceEXT)device, EGL_DRM_DEVICE_FILE_EXT);
    struct stat st;
    return path && !stat(path, &st) ? st.st_rdev : 0;
}

// Software rasterizers cannot read other drivers' buffers, whatever they advertise.
static bool software(void) {
    PFNEGLQUERYDISPLAYATTRIBEXTPROC query_display =
        (PFNEGLQUERYDISPLAYATTRIBEXTPROC)SDL_EGL_GetProcAddress("eglQueryDisplayAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_device =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)SDL_EGL_GetProcAddress("eglQueryDeviceStringEXT");
    EGLAttrib device = 0;
    if (!query_display || !query_device || !query_display(dma.egl, EGL_DEVICE_EXT, &device)) return false;
    return has(query_device((EGLDeviceEXT)device, EGL_EXTENSIONS), "EGL_MESA_device_software");
}

static bool probe(void) {
    if (!load(dma.renderer)) return false;
    const char *(EGLAPIENTRY *query_string)(EGLDisplay, EGLint) =
        (void *)SDL_EGL_GetProcAddress("eglQueryString");
    const char *extensions = query_string ? query_string(dma.egl, EGL_EXTENSIONS) : NULL;
    if (!has(extensions, "EGL_EXT_image_dma_buf_import_modifiers") ||
        (software() && !getenv("VAMPIRE_TEST_DMABUF"))) return false;
    dma.max_size = SDL_GetNumberProperty(SDL_GetRendererProperties(dma.renderer),
                                         SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 4096);
    query_pairs();
    return dma.count > 0;
}

// Sealed, so every client can share the one copy.
static int make_table(void) {
    size_t size = dma.count * sizeof(Pair);
    int fd = memfd_create("vampire-formats", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (write(fd, dma.pairs, size) != (ssize_t)size ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool dmabuf_init(struct wl_display *display, SDL_Renderer *renderer) {
    dma.renderer = renderer;
    dma.table = -1;
    if (!probe()) return false;
    // Without a device to name, clients can still use version 3.
    dma.device = render_device();
    if (dma.device) dma.table = make_table();
    dma.global = wl_global_create(display, &zwp_linux_dmabuf_v1_interface,
                                  dma.table >= 0 ? 4 : 3, NULL, bind_manager);
    return dma.global;
}

void dmabuf_finish(void) {
    if (!dma.renderer) return;
    if (dma.table >= 0) close(dma.table);
    memset(&dma, 0, sizeof dma);
}
