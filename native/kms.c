#include "kms.h"
#include <dirent.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "output.h"
#include "session.h"

#define CARDS 8
#define IDS 32
#define PLANES 128

typedef struct {
    int fd; // -1 is a free place
    dev_t device;
    bool renders; // SDL's own
    bool atomic, modifiers, gone;
    int cursor_w, cursor_h;
} Card;

static struct {
    Card cards[CARDS];
    Head *heads[SCREENS];
    struct gbm_device *gbm;
    SDL_Renderer *renderer;
} kms = {.cards = {[0 ... CARDS - 1] = {.fd = -1}}};

static int drm(int fd, unsigned long request, void *arg) {
    int r;
    do r = ioctl(fd, request, arg);
    while (r < 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static int fd_of(const Head *h) { return kms.cards[h->card].fd; }

// ---- Objects and their properties ----

enum { OVERLAY, PRIMARY, CURSOR }; // PLANE_TYPE, by the kernel's numbers

static const char *const property_names[PROPERTIES] = {
    [CRTC_ID] = "CRTC_ID", [FB_ID] = "FB_ID", [SRC_X] = "SRC_X", [SRC_Y] = "SRC_Y", [SRC_W] = "SRC_W",
    [SRC_H] = "SRC_H", [CRTC_X] = "CRTC_X", [CRTC_Y] = "CRTC_Y", [CRTC_W] = "CRTC_W", [CRTC_H] = "CRTC_H",
    [IN_FENCE_FD] = "IN_FENCE_FD", [FB_DAMAGE_CLIPS] = "FB_DAMAGE_CLIPS", [HOTSPOT_X] = "HOTSPOT_X",
    [HOTSPOT_Y] = "HOTSPOT_Y", [ROTATION] = "rotation", [ALPHA] = "alpha", [PLANE_TYPE] = "type",
    [IN_FORMATS] = "IN_FORMATS", [MODE_ID] = "MODE_ID", [ACTIVE] = "ACTIVE", [GAMMA_LUT] = "GAMMA_LUT",
    [DEGAMMA_LUT] = "DEGAMMA_LUT", [CTM] = "CTM", [VRR_ENABLED] = "VRR_ENABLED", [CONNECTOR_EDID] = "EDID",
    [NON_DESKTOP] = "non-desktop", [LINK_STATUS] = "link-status",
};

static Object object(int fd, uint32_t id, uint32_t type, uint64_t values[PROPERTIES]) {
    uint32_t ids[128];
    uint64_t all[128];
    Object o = {.id = id};
    memset(values, 0, PROPERTIES * sizeof *values);
    struct drm_mode_obj_get_properties get = {.props_ptr = (uintptr_t)ids, .prop_values_ptr = (uintptr_t)all,
                                              .count_props = SDL_arraysize(ids), .obj_id = id, .obj_type = type};
    if (drm(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &get) || get.count_props > SDL_arraysize(ids)) return o;
    for (uint32_t i = 0; i < get.count_props; i++) {
        struct drm_mode_get_property p = {.prop_id = ids[i]};
        if (drm(fd, DRM_IOCTL_MODE_GETPROPERTY, &p)) continue;
        for (int k = 0; k < PROPERTIES; k++) {
            if (strcmp(p.name, property_names[k])) continue;
            o.property[k] = ids[i];
            values[k] = all[i];
        }
    }
    return o;
}

// The caller frees it.
static uint8_t *read_blob(int fd, uint32_t id, uint32_t *size) {
    struct drm_mode_get_blob get = {.blob_id = id};
    if (!id || drm(fd, DRM_IOCTL_MODE_GETPROPBLOB, &get) || !get.length) return NULL;
    uint8_t *data = malloc(get.length);
    get.data = (uintptr_t)data;
    if (!data || drm(fd, DRM_IOCTL_MODE_GETPROPBLOB, &get)) { free(data); return NULL; }
    *size = get.length;
    return data;
}

static uint32_t make_blob(int fd, const void *data, size_t size) {
    struct drm_mode_create_blob make = {.data = (uintptr_t)data, .length = size};
    return drm(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &make) ? 0 : make.blob_id;
}

static void drop_blob(int fd, uint32_t id) {
    if (id) drm(fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &(struct drm_mode_destroy_blob){.blob_id = id});
}

// ---- Cards ----

static uint64_t capability(int fd, uint64_t which) {
    struct drm_get_cap cap = {.capability = which};
    return drm(fd, DRM_IOCTL_GET_CAP, &cap) ? 0 : cap.value;
}

static bool client(int fd, uint64_t which) {
    return !drm(fd, DRM_IOCTL_SET_CLIENT_CAP, &(struct drm_set_client_cap){which, 1});
}

static bool add_card(int fd, dev_t device, bool renders) {
    struct drm_mode_card_res res = {0};
    if (drm(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_connectors) return false;
    for (int i = 0; i < CARDS; i++) {
        Card *c = &kms.cards[i];
        if (c->fd >= 0) continue;
        *c = (Card){.fd = fd, .device = device, .renders = renders};
        c->atomic = client(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES) && !getenv("VAMPIRE_NO_ATOMIC") &&
                    client(fd, DRM_CLIENT_CAP_ATOMIC);
        // In a virtual machine, whose pointer is really the one of the desktop around it.
        if (c->atomic) client(fd, DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT);
        c->modifiers = capability(fd, DRM_CAP_ADDFB2_MODIFIERS);
        c->cursor_w = capability(fd, DRM_CAP_CURSOR_WIDTH);
        c->cursor_h = capability(fd, DRM_CAP_CURSOR_HEIGHT);
        if (!c->cursor_w || !c->cursor_h) c->cursor_w = c->cursor_h = 64;
        session_drm(fd);
        return true;
    }
    return false;
}

static bool says(const char *path, const char *what) {
    char text[16] = "";
    FILE *f = fopen(path, "re");
    if (f && !fgets(text, sizeof text, f)) text[0] = 0;
    if (f) fclose(f);
    return !strncmp(text, what, strlen(what));
}

// Before SDL_Init, which would take the first card. The one to draw on has a display, then a GPU,
// and is then the one the computer started with, which in a laptop is the frugal one.
void out_choose_card(void) {
    int best = 0;
    DIR *dir = opendir("/sys/class/drm");
    int marks[64] = {0};
    for (struct dirent *e; dir && (e = readdir(dir));) {
        char path[320];
        int card, length = 0;
        if (sscanf(e->d_name, "card%d%n", &card, &length) != 1 || card < 0 || card >= 64) continue;
        if (e->d_name[length] == '-') {
            snprintf(path, sizeof path, "/sys/class/drm/%s/status", e->d_name);
            if (says(path, "connected")) marks[card] |= 4;
            continue;
        }
        snprintf(path, sizeof path, "/sys/class/drm/%s/device/boot_vga", e->d_name);
        if (says(path, "1")) marks[card] |= 1;
        snprintf(path, sizeof path, "/sys/class/drm/%s/device/drm", e->d_name);
        DIR *nodes = opendir(path);
        for (struct dirent *n; nodes && (n = readdir(nodes));)
            if (!strncmp(n->d_name, "renderD", 7)) marks[card] |= 2;
        if (nodes) closedir(nodes);
    }
    if (dir) closedir(dir);
    for (int i = 1; i < 64; i++) if (marks[i] > marks[best]) best = i;
    char index[8];
    snprintf(index, sizeof index, "%d", best);
    if (marks[best] & 4) SDL_SetHint(SDL_HINT_KMSDRM_DEVICE_INDEX, index);
}

void kms_start(int fd, struct gbm_device *gbm, SDL_Renderer *renderer) {
    struct stat st = {0};
    kms.gbm = gbm;
    kms.renderer = renderer;
    fstat(fd, &st);
    add_card(fd, st.st_rdev, true);
}

void kms_stop(void) {
    for (int i = 0; i < CARDS; i++) kms.cards[i].fd = -1; // the kernel closes what is open
}

void kms_close_gone(void) {
    for (int i = 0; i < CARDS; i++) {
        Card *c = &kms.cards[i];
        if (c->fd < 0 || !c->gone || c->renders) continue;
        session_drm_gone(c->fd);
        c->fd = -1;
    }
}

// Cards come and go with docks. While another session has the displays, a new one is its to open.
static void find_cards(void) {
    DIR *dir = session_active() ? opendir("/dev/dri") : NULL;
    for (struct dirent *e; dir && (e = readdir(dir));) {
        struct stat st;
        if (strncmp(e->d_name, "card", 4) || fstatat(dirfd(dir), e->d_name, &st, 0)) continue;
        bool known = false;
        for (int i = 0; i < CARDS; i++) known |= kms.cards[i].fd >= 0 && kms.cards[i].device == st.st_rdev;
        int fd = known ? -1 : openat(dirfd(dir), e->d_name, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0 && !add_card(fd, st.st_rdev, false)) close(fd);
    }
    if (dir) closedir(dir);
}

// ---- What is plugged in ----

static const char *const connector_names[] = {
    "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS", "Component", "DIN",
    "DP", "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI", "Writeback", "SPI", "USB",
};

// Asking for the counts alone probes it.
static bool read_connector(int card, uint32_t id, Connector *to) {
    int fd = kms.cards[card].fd;
    struct drm_mode_get_connector c = {.connector_id = id};
    if (drm(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1 || !c.count_modes) return false;
    uint64_t values[PROPERTIES];
    object(fd, id, DRM_MODE_OBJECT_CONNECTOR, values);
    if (values[NON_DESKTOP]) return false; // a headset
    struct drm_mode_modeinfo *modes = calloc(c.count_modes, sizeof *modes);
    uint32_t *encoders = calloc(c.count_encoders + 1, sizeof *encoders);
    uint32_t room = c.count_modes, encoder_room = c.count_encoders;
    c.modes_ptr = (uintptr_t)modes;
    c.encoders_ptr = (uintptr_t)encoders;
    c.count_props = 0;
    // The kernel fills nothing if the counts grew in between; the next hotplug event reads again.
    bool ok = modes && encoders && !drm(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) && c.count_modes <= room &&
              c.count_encoders <= encoder_room;
    if (ok) {
        *to = (Connector){.card = card, .id = id, .mm_w = c.mm_width, .mm_h = c.mm_height,
                            .failed = values[LINK_STATUS] != DRM_MODE_LINK_STATUS_GOOD};
        to->count = SDL_min(c.count_modes, MODES);
        memcpy(to->modes, modes, to->count * sizeof *modes);
        snprintf(to->name, sizeof to->name, "%s-%u",
                 connector_names[c.connector_type < SDL_arraysize(connector_names) ? c.connector_type : 0],
                 c.connector_type_id);
        for (uint32_t i = 0; i < c.count_encoders; i++) {
            struct drm_mode_get_encoder e = {.encoder_id = encoders[i]};
            if (drm(fd, DRM_IOCTL_MODE_GETENCODER, &e)) continue;
            to->crtcs |= e.possible_crtcs;
            if (e.encoder_id == c.encoder_id) to->crtc = e.crtc_id;
        }
        uint32_t size = 0;
        uint8_t *edid = read_blob(fd, values[CONNECTOR_EDID], &size);
        if (size >= EDID) memcpy(to->edid, edid, to->edid_size = EDID);
        free(edid);
    }
    free(modes);
    free(encoders);
    return ok;
}

typedef struct { uint32_t connectors[IDS], crtcs[IDS]; int nconnectors, ncrtcs; } Resources;

static bool resources(int fd, Resources *r) {
    struct drm_mode_card_res res = {.connector_id_ptr = (uintptr_t)r->connectors, .count_connectors = IDS,
                                    .crtc_id_ptr = (uintptr_t)r->crtcs, .count_crtcs = IDS};
    r->nconnectors = r->ncrtcs = 0;
    if (drm(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) return false;
    if (res.count_connectors > IDS || res.count_crtcs > IDS) return true;
    r->nconnectors = res.count_connectors;
    r->ncrtcs = res.count_crtcs;
    return true;
}

// Some drivers go on answering for a card that was pulled out.
static bool there(const Card *c) {
    char path[32];
    struct stat st;
    snprintf(path, sizeof path, "/dev/dri/card%u", minor(c->device));
    return !stat(path, &st) && st.st_rdev == c->device;
}

void kms_scan(void (*found)(const Connector *, void *), void *data) {
    find_cards();
    // The card that renders comes first, as its displays cost least.
    for (int renders = 1; renders >= 0; renders--)
        for (int i = 0; i < CARDS; i++) {
            Card *card = &kms.cards[i];
            Resources r;
            if (card->fd < 0 || card->renders != renders) continue;
            card->gone = !there(card) || !resources(card->fd, &r);
            for (int k = 0; !card->gone && k < r.nconnectors; k++) {
                Connector c;
                if (read_connector(i, r.connectors[k], &c)) found(&c, data);
            }
        }
}

// ---- Buffers ----

static uint32_t add_fb(const Card *c, int w, int h, uint32_t fourcc, uint64_t modifier, int planes,
                       const uint32_t *handles, const uint32_t *offsets, const uint32_t *pitches) {
    struct drm_mode_fb_cmd2 fb = {.width = w, .height = h, .pixel_format = fourcc};
    bool tell = c->modifiers && modifier != DRM_FORMAT_MOD_INVALID;
    if (tell) fb.flags = DRM_MODE_FB_MODIFIERS;
    for (int i = 0; i < planes; i++) {
        fb.handles[i] = handles[i];
        fb.offsets[i] = offsets[i];
        fb.pitches[i] = pitches[i];
        if (tell) fb.modifier[i] = modifier;
    }
    return drm(c->fd, DRM_IOCTL_MODE_ADDFB2, &fb) ? 0 : fb.fb_id;
}

static uint32_t add_bo(const Card *c, struct gbm_bo *bo, uint32_t fourcc) {
    uint32_t handles[DMABUF_PLANES], offsets[DMABUF_PLANES], pitches[DMABUF_PLANES];
    int planes = SDL_clamp(gbm_bo_get_plane_count(bo), 1, DMABUF_PLANES);
    for (int i = 0; i < planes; i++) {
        handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
        offsets[i] = gbm_bo_get_offset(bo, i);
        pitches[i] = gbm_bo_get_stride_for_plane(bo, i);
    }
    return add_fb(c, gbm_bo_get_width(bo), gbm_bo_get_height(bo), fourcc, gbm_bo_get_modifier(bo), planes,
                  handles, offsets, pitches);
}

// The same memory on a card that did not make it. The framebuffer keeps it, not the handles.
static uint32_t add_foreign(const Card *c, const DmaPlanes *p, int planes, int w, int h) {
    uint32_t handles[DMABUF_PLANES] = {0}, fb = 0;
    bool ok = true;
    for (int i = 0; i < planes; i++) {
        struct drm_prime_handle prime = {.fd = p->fd[i]};
        ok &= !drm(c->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
        handles[i] = prime.handle;
    }
    if (ok) fb = add_fb(c, w, h, DRM_FORMAT_XRGB8888, p->modifier[0], planes, handles, p->offset, p->stride);
    for (int i = 0; i < planes; i++)
        if (handles[i]) drm(c->fd, DRM_IOCTL_GEM_CLOSE, &(struct drm_gem_close){.handle = handles[i]});
    return fb;
}

static void drop_buffer(int fd, Buffer *b) {
    SDL_DestroyTexture(b->texture);
    if (b->fb) drm(fd, DRM_IOCTL_MODE_RMFB, &b->fb);
    if (b->bo) gbm_bo_destroy(b->bo);
    if (b->pixels) munmap(b->pixels, b->size);
    if (b->handle) drm(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &(struct drm_mode_destroy_dumb){b->handle});
    *b = (Buffer){0};
}

// Plain memory that the display reads. Every card has it.
static bool make_memory(const Card *c, Buffer *b, int w, int h, uint32_t fourcc) {
    struct drm_mode_create_dumb make = {.width = w, .height = h, .bpp = 32};
    if (drm(c->fd, DRM_IOCTL_MODE_CREATE_DUMB, &make)) return false;
    b->handle = make.handle;
    b->pitch = make.pitch;
    b->size = make.size;
    b->fb = add_fb(c, w, h, fourcc, DRM_FORMAT_MOD_INVALID, 1, &make.handle, &(uint32_t){0}, &make.pitch);
    struct drm_mode_map_dumb map = {.handle = make.handle};
    if (!b->fb || drm(c->fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) return false;
    void *at = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, map.offset);
    if (at == MAP_FAILED) return false;
    b->pixels = memset(at, 0, b->size);
    return true;
}

static const struct drm_format_modifier_blob *formats(const Head *h) { return (void *)h->formats; }

static bool blob_has(const struct drm_format_modifier_blob *b, int format, uint64_t modifier) {
    const struct drm_format_modifier *m = (void *)((char *)b + b->modifiers_offset);
    for (uint32_t i = 0; i < b->count_modifiers; i++)
        if (m[i].modifier == modifier && format >= (int)m[i].offset && format < (int)m[i].offset + 64 &&
            m[i].formats >> (format - m[i].offset) & 1) return true;
    return false;
}

static int format_index(const struct drm_format_modifier_blob *b, uint32_t fourcc) {
    const uint32_t *all = (void *)((char *)b + b->formats_offset);
    for (uint32_t i = 0; i < b->count_formats; i++) if (all[i] == fourcc) return i;
    return -1;
}

bool kms_takes(const Head *h, uint32_t fourcc, uint64_t modifier) {
    if (!h->atomic || !kms.cards[h->card].renders) return false;
    if (!h->formats) return fourcc == DRM_FORMAT_XRGB8888 && modifier == DRM_FORMAT_MOD_LINEAR;
    int at = format_index(formats(h), fourcc);
    return at >= 0 && blob_has(formats(h), at, modifier);
}

// In order of preference: laid out as display and GPU like it best, as the driver sees fit, and
// as memory that every frame is copied to.
enum { BEST, PLAIN, MEMORY };

static struct gbm_bo *allocate(const Head *h, int how) {
    const uint32_t both = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
    if (!kms.cards[h->card].renders)
        return how == PLAIN ? gbm_bo_create(kms.gbm, h->w, h->h, GBM_FORMAT_XRGB8888,
                                            GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING) : NULL;
    if (how == PLAIN) {
        struct gbm_bo *bo = gbm_bo_create(kms.gbm, h->w, h->h, GBM_FORMAT_XRGB8888, both);
        return bo ? bo : gbm_bo_create(kms.gbm, h->w, h->h, GBM_FORMAT_XRGB8888, 0); // NVIDIA refuses the flags
    }
    if (!h->formats || !kms.cards[h->card].modifiers) return NULL;
    uint64_t modifiers[256];
    int count = 0, format = format_index(formats(h), DRM_FORMAT_XRGB8888);
    const struct drm_format_modifier *m = (void *)((char *)h->formats + formats(h)->modifiers_offset);
    for (uint32_t i = 0; format >= 0 && i < formats(h)->count_modifiers && count < (int)SDL_arraysize(modifiers); i++)
        if (blob_has(formats(h), format, m[i].modifier)) modifiers[count++] = m[i].modifier;
    return count ? gbm_bo_create_with_modifiers2(kms.gbm, h->w, h->h, GBM_FORMAT_XRGB8888, modifiers, count, both) : NULL;
}

// A buffer the display can show, and a texture to draw into it with.
static bool make_buffer(Head *h, Buffer *b, int how) {
    const Card *c = &kms.cards[h->card];
    if (how == MEMORY) {
        b->texture = SDL_CreateTexture(kms.renderer, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_TARGET, h->w, h->h);
        return b->texture && make_memory(c, b, h->w, h->h, DRM_FORMAT_XRGB8888);
    }
    b->bo = allocate(h, how);
    if (!b->bo) return false;
    DmaPlanes p = {.fd = {-1, -1, -1, -1}};
    int planes = SDL_clamp(gbm_bo_get_plane_count(b->bo), 1, DMABUF_PLANES);
    for (int i = 0; i < planes; i++) {
        p.fd[i] = gbm_bo_get_fd_for_plane(b->bo, i);
        p.offset[i] = gbm_bo_get_offset(b->bo, i);
        p.stride[i] = gbm_bo_get_stride_for_plane(b->bo, i);
        p.modifier[i] = gbm_bo_get_modifier(b->bo);
    }
    b->fb = c->renders ? add_bo(c, b->bo, DRM_FORMAT_XRGB8888) : add_foreign(c, &p, planes, h->w, h->h);
    // Drawn texels are RGBA to GL, so XBGR8888 keeps SDL from swapping them.
    if (b->fb) b->texture = dmabuf_import(kms.renderer, &p, planes, h->w, h->h, DRM_FORMAT_XRGB8888,
                                          SDL_PIXELFORMAT_XBGR8888, SDL_TEXTUREACCESS_TARGET);
    for (int i = 0; i < planes; i++) if (p.fd[i] >= 0) close(p.fd[i]);
    bool ok = b->texture && SDL_SetRenderTarget(kms.renderer, b->texture) &&
              SDL_SetRenderDrawColor(kms.renderer, 0, 0, 0, 255) && SDL_RenderClear(kms.renderer);
    dmabuf_wait(kms.renderer);
    SDL_SetRenderTarget(kms.renderer, NULL);
    return ok;
}

void kms_copy(Head *h, Buffer *b, const Area *drawn) {
    if (!b->pixels) return;
    for (int i = 0; i < drawn->count; i++) {
        SDL_Rect r;
        if (!SDL_GetRectIntersection(&drawn->rects[i], &(SDL_Rect){0, 0, h->w, h->h}, &r)) continue;
        SDL_Surface *s = SDL_RenderReadPixels(kms.renderer, &r);
        if (s) SDL_ConvertPixels(r.w, r.h, s->format, s->pixels, s->pitch, SDL_PIXELFORMAT_XRGB8888,
                                 b->pixels + r.y * b->pitch + r.x * 4, b->pitch);
        SDL_DestroySurface(s);
    }
}

// Mesa shares the card's handles with us and counts them itself, so gbm has to do the importing.
uint32_t kms_client_fb(const DmaPlanes *p, int planes, int w, int h, uint32_t fourcc) {
    const Card *c = NULL;
    for (int i = 0; i < CARDS; i++) if (kms.cards[i].fd >= 0 && kms.cards[i].renders) c = &kms.cards[i];
    if (!c) return 0;
    struct gbm_import_fd_modifier_data in = {.width = w, .height = h, .format = fourcc, .num_fds = planes,
                                             .modifier = p->modifier[0]};
    for (int i = 0; i < planes; i++) {
        in.fds[i] = p->fd[i];
        in.strides[i] = p->stride[i];
        in.offsets[i] = p->offset[i];
    }
    struct gbm_bo *bo = gbm_bo_import(kms.gbm, GBM_BO_IMPORT_FD_MODIFIER, &in, GBM_BO_USE_SCANOUT);
    uint32_t fb = bo ? add_bo(c, bo, fourcc) : 0;
    if (bo) gbm_bo_destroy(bo); // the framebuffer keeps the memory
    return fb;
}

void kms_drop_client_fb(uint32_t fb) {
    for (int i = 0; i < CARDS; i++)
        if (fb && kms.cards[i].fd >= 0 && kms.cards[i].renders) drm(kms.cards[i].fd, DRM_IOCTL_MODE_RMFB, &fb);
}

// ---- Commits ----

typedef struct {
    uint32_t objects[16], counts[16], properties[96];
    uint64_t values[96];
    int nobjects, nproperties;
} Request;

// What an object does not have is left out.
static void put(Request *r, const Object *o, int property, uint64_t value) {
    if (!o->property[property] || r->nproperties == SDL_arraysize(r->properties)) return;
    if (!r->nobjects || r->objects[r->nobjects - 1] != o->id) {
        if (r->nobjects == SDL_arraysize(r->objects)) return;
        r->objects[r->nobjects] = o->id;
        r->counts[r->nobjects++] = 0;
    }
    r->counts[r->nobjects - 1]++;
    r->properties[r->nproperties] = o->property[property];
    r->values[r->nproperties++] = value;
}

static void put_plane(Request *r, const Head *h, const Object *plane, uint32_t fb, SDL_Rect at) {
    put(r, plane, CRTC_ID, fb ? h->crtc.id : 0);
    put(r, plane, FB_ID, fb);
    if (!fb) return;
    put(r, plane, SRC_X, 0);
    put(r, plane, SRC_Y, 0);
    put(r, plane, SRC_W, (uint64_t)at.w << 16);
    put(r, plane, SRC_H, (uint64_t)at.h << 16);
    put(r, plane, CRTC_X, (int64_t)at.x);
    put(r, plane, CRTC_Y, (int64_t)at.y);
    put(r, plane, CRTC_W, at.w);
    put(r, plane, CRTC_H, at.h);
}

static uint32_t damage_blob(const Head *h, const Commit *c) {
    if (h->modeset || !c->changed || !c->changed->count || !h->primary.property[FB_DAMAGE_CLIPS]) return 0;
    struct drm_mode_rect rects[AREA_RECTS];
    for (int i = 0; i < c->changed->count; i++) {
        SDL_Rect r = c->changed->rects[i];
        rects[i] = (struct drm_mode_rect){r.x, r.y, r.x + r.w, r.y + r.h};
    }
    return make_blob(fd_of(h), rects, c->changed->count * sizeof *rects);
}

// What its event brings back.
static uint64_t ticket(const Head *h) { return (uint64_t)h->flip << 5 | h->slot; }

static bool commit(const Head *h, const Commit *c) {
    const Card *card = &kms.cards[h->card];
    Request r = {0};
    uint32_t mode = 0, damage = 0;
    put(&r, &h->crtc, ACTIVE, 1); // the display is part of every commit, so that it reports each
    if (h->modeset) {
        mode = make_blob(card->fd, &h->mode, sizeof h->mode);
        put(&r, &h->crtc, MODE_ID, mode);
        // What another desktop may have left.
        put(&r, &h->crtc, GAMMA_LUT, 0);
        put(&r, &h->crtc, DEGAMMA_LUT, 0);
        put(&r, &h->crtc, CTM, 0);
        put(&r, &h->crtc, VRR_ENABLED, 0);
        put(&r, &h->connector, CRTC_ID, h->crtc.id);
        put(&r, &h->connector, LINK_STATUS, DRM_MODE_LINK_STATUS_GOOD);
        for (int i = 0; i < h->nothers; i++) put_plane(&r, h, &h->others[i], 0, (SDL_Rect){0});
    }
    if (c->fb) {
        damage = damage_blob(h, c);
        put_plane(&r, h, &h->primary, c->fb, (SDL_Rect){0, 0, h->w, h->h});
        if (h->modeset) {
            put(&r, &h->primary, ROTATION, DRM_MODE_ROTATE_0);
            put(&r, &h->primary, ALPHA, 0xffff);
        }
        if (c->fence >= 0) put(&r, &h->primary, IN_FENCE_FD, c->fence);
        if (damage) put(&r, &h->primary, FB_DAMAGE_CLIPS, damage);
    }
    if (h->cursor.id && (h->moved || h->modeset)) {
        SDL_Rect at = {h->x - h->hot_x, h->y - h->hot_y, card->cursor_w, card->cursor_h};
        put_plane(&r, h, &h->cursor, h->pointing ? h->pointer[h->front].fb : 0, at);
        if (h->pointing) {
            put(&r, &h->cursor, HOTSPOT_X, h->hot_x);
            put(&r, &h->cursor, HOTSPOT_Y, h->hot_y);
        }
    }
    struct drm_mode_atomic a = {.count_objs = r.nobjects, .objs_ptr = (uintptr_t)r.objects,
                                .count_props_ptr = (uintptr_t)r.counts, .props_ptr = (uintptr_t)r.properties,
                                .prop_values_ptr = (uintptr_t)r.values, .user_data = ticket(h)};
    a.flags = (c->test ? DRM_MODE_ATOMIC_TEST_ONLY : DRM_MODE_PAGE_FLIP_EVENT) |
              (h->modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : c->test ? 0 : DRM_MODE_ATOMIC_NONBLOCK);
    bool ok = !drm(card->fd, DRM_IOCTL_MODE_ATOMIC, &a);
    int error = errno;
    drop_blob(card->fd, mode);
    drop_blob(card->fd, damage);
    errno = error;
    return ok;
}

// Drivers from before atomic commits: whole buffers only, and no plane for the pointer.
static bool legacy(const Head *h, const Commit *c) {
    uint32_t connector = h->connector.id;
    if (h->modeset) {
        struct drm_mode_crtc set = {.crtc_id = h->crtc.id, .fb_id = c->fb, .set_connectors_ptr = (uintptr_t)&connector,
                                    .count_connectors = 1, .mode = h->mode, .mode_valid = 1};
        // Another desktop's pointer would stay on top.
        drm(fd_of(h), DRM_IOCTL_MODE_CURSOR, &(struct drm_mode_cursor){.flags = DRM_MODE_CURSOR_BO, .crtc_id = h->crtc.id});
        return !drm(fd_of(h), DRM_IOCTL_MODE_SETCRTC, &set);
    }
    struct drm_mode_crtc_page_flip flip = {.crtc_id = h->crtc.id, .fb_id = c->fb,
                                           .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = ticket(h)};
    return !drm(fd_of(h), DRM_IOCTL_MODE_PAGE_FLIP, &flip);
}

bool kms_show(Head *h, const Commit *c) {
    static uint32_t flips;
    if (!c->test) h->flip = ++flips;
    if (!(h->atomic ? commit(h, c) : legacy(h, c))) return false;
    if (c->test) return true;
    h->flipping = h->atomic || !h->modeset;
    h->modeset = h->moved = false;
    return true;
}

bool kms_waits(const Head *h) { return h->atomic && h->primary.property[IN_FENCE_FD]; }
void kms_no_fences(Head *h) { h->primary.property[IN_FENCE_FD] = 0; }

// ---- The pointer ----

bool kms_pointer(const Head *h, int *width, int *height) {
    *width = kms.cards[h->card].cursor_w;
    *height = kms.cards[h->card].cursor_h;
    return h->atomic && h->cursor.id;
}

bool kms_pointer_picture(Head *h, const SDL_Surface *picture, int hot_x, int hot_y) {
    const Card *c = &kms.cards[h->card];
    int next = h->front ^ 1;
    Buffer *b = &h->pointer[next];
    if (!b->pixels && !make_memory(c, b, c->cursor_w, c->cursor_h, DRM_FORMAT_ARGB8888)) {
        drop_buffer(c->fd, b);
        return false;
    }
    SDL_ConvertPixels(c->cursor_w, c->cursor_h, picture->format, picture->pixels, picture->pitch,
                      SDL_PIXELFORMAT_ARGB8888, b->pixels, b->pitch);
    h->front = next;
    h->hot_x = hot_x;
    h->hot_y = hot_y;
    h->moved = true;
    return true;
}

void kms_point(Head *h, bool on, int x, int y) {
    if (h->pointing == on && (!on || (h->x == x && h->y == y))) return;
    h->pointing = on;
    h->x = x;
    h->y = y;
    h->moved = true;
}

void kms_no_pointer(Head *h) {
    if (h->nothers < (int)SDL_arraysize(h->others)) h->others[h->nothers++] = h->cursor;
    h->cursor = (Object){0};
    h->pointing = false;
}

// ---- Turning one on and off ----

static void turn_off(int fd, uint32_t crtc) {
    if (crtc) drm(fd, DRM_IOCTL_MODE_SETCRTC, &(struct drm_mode_crtc){.crtc_id = crtc});
}

static bool lit(int card, uint32_t crtc) {
    for (int i = 0; i < SCREENS; i++)
        if (kms.heads[i] && kms.heads[i]->card == card && kms.heads[i]->crtc.id == crtc) return true;
    return false;
}

// The CRTC it has, else one it can use that no other display holds. Its index too.
static uint32_t free_crtc(const Connector *c, const Resources *r, int *index) {
    uint32_t pick = 0;
    for (int i = 0; i < r->ncrtcs; i++) {
        if (!(c->crtcs >> i & 1) || lit(c->card, r->crtcs[i]) || (pick && r->crtcs[i] != c->crtc)) continue;
        pick = r->crtcs[i];
        *index = i;
    }
    return pick;
}

// The console may show the same on several displays.
static bool shared(int fd, const Resources *r, uint32_t crtc, uint32_t connector) {
    for (int i = 0; i < r->nconnectors; i++) {
        struct drm_mode_modeinfo mode;
        struct drm_mode_get_connector c = {.connector_id = r->connectors[i], .count_modes = 1, .modes_ptr = (uintptr_t)&mode};
        if (r->connectors[i] == connector || drm(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.encoder_id) continue;
        struct drm_mode_get_encoder e = {.encoder_id = c.encoder_id};
        if (!drm(fd, DRM_IOCTL_MODE_GETENCODER, &e) && e.crtc_id == crtc) return true;
    }
    return false;
}

static bool holds(const Head *h, uint32_t plane) {
    bool held = h->primary.id == plane || h->cursor.id == plane;
    for (int i = 0; i < h->nothers; i++) held |= h->others[i].id == plane;
    return held;
}

static void take_planes(Head *h, int index) {
    int fd = fd_of(h);
    uint32_t ids[PLANES];
    struct drm_mode_get_plane_res res = {.plane_id_ptr = (uintptr_t)ids, .count_planes = PLANES};
    if (drm(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res) || res.count_planes > PLANES) return;
    uint64_t list = 0;
    for (uint32_t i = 0; i < res.count_planes; i++) {
        struct drm_mode_get_plane p = {.plane_id = ids[i]};
        if (drm(fd, DRM_IOCTL_MODE_GETPLANE, &p) || !(p.possible_crtcs >> index & 1)) continue;
        bool taken = false;
        for (int k = 0; k < SCREENS; k++) {
            const Head *other = kms.heads[k];
            taken |= other && other->card == h->card && holds(other, ids[i]);
        }
        if (taken) continue;
        uint64_t values[PROPERTIES];
        Object o = object(fd, ids[i], DRM_MODE_OBJECT_PLANE, values);
        bool here = p.crtc_id == h->crtc.id;
        Object *to = values[PLANE_TYPE] == PRIMARY ? &h->primary
                   : values[PLANE_TYPE] == CURSOR ? &h->cursor : NULL;
        if (to && (!to->id || here)) {
            *to = o;
            if (to == &h->primary) list = values[IN_FORMATS];
        } else if (here && h->nothers < (int)SDL_arraysize(h->others)) h->others[h->nothers++] = o;
    }
    uint32_t size;
    h->formats = read_blob(fd, list, &size);
}

Head *kms_light(int slot, const Connector *c, const struct drm_mode_modeinfo *mode) {
    int index = 0, fd = kms.cards[c->card].fd;
    Resources r;
    uint32_t crtc = resources(fd, &r) ? free_crtc(c, &r, &index) : 0;
    Head *h = crtc ? calloc(1, sizeof *h) : NULL;
    if (!h) return NULL;
    uint64_t values[PROPERTIES];
    h->slot = slot;
    h->card = c->card;
    h->mode = *mode;
    h->w = mode->hdisplay;
    h->h = mode->vdisplay;
    h->modeset = true;
    h->connector = object(fd, c->id, DRM_MODE_OBJECT_CONNECTOR, values);
    h->crtc = object(fd, crtc, DRM_MODE_OBJECT_CRTC, values);
    take_planes(h, index);
    h->atomic = kms.cards[c->card].atomic && h->primary.id && h->crtc.property[MODE_ID];
    if (c->crtc && c->crtc != crtc && !lit(c->card, c->crtc)) turn_off(fd, c->crtc);
    if (shared(fd, &r, crtc, c->id)) turn_off(fd, crtc);
    kms.heads[slot] = h;
    for (int how = BEST; how <= MEMORY; how++) {
        if (make_buffer(h, &h->buffers[0], how) && make_buffer(h, &h->buffers[1], how)) {
            if (!session_active() || kms_show(h, &(Commit){.fb = h->buffers[1].fb, .fence = -1})) return h;
            if (errno == EACCES || errno == EPERM) return h; // just now lost to another session
        }
        for (int i = 0; i < 2; i++) drop_buffer(fd, &h->buffers[i]);
    }
    kms_dark(h);
    return NULL;
}

// Nothing stays on it, so that no old picture comes back with the cable.
void kms_dark(Head *h) {
    int fd = fd_of(h);
    if (session_active()) turn_off(fd, h->crtc.id);
    for (int i = 0; i < 2; i++) {
        drop_buffer(fd, &h->buffers[i]);
        drop_buffer(fd, &h->pointer[i]);
    }
    kms.heads[h->slot] = NULL;
    free(h->formats);
    free(h);
}

void kms_blank(const Connector *c) {
    if (!lit(c->card, c->crtc)) turn_off(kms.cards[c->card].fd, c->crtc);
}

void kms_clear(Head *h) {
    Resources r;
    if (!resources(fd_of(h), &r)) return;
    for (int i = 0; i < r.ncrtcs; i++) turn_off(fd_of(h), r.crtcs[i]);
    for (int i = 0; i < SCREENS; i++)
        if (kms.heads[i] && kms.heads[i]->card == h->card) kms.heads[i]->modeset = true;
}
