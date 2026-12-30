// Decoding pictures: JPEG and WebP with their own libraries, PNG and BMP with SDL. pictures.blood has
// read the size already and refused what is too large. Any thread may call this.
#include <SDL3/SDL.h>
#include <turbojpeg.h>
#include <webp/decode.h>
#include <webp/demux.h>

// Pictures made for print hold how much of each ink to leave out, black last.
static void from_inks(SDL_Surface *s) {
    for (int y = 0; y < s->h; y++) {
        Uint8 *p = (Uint8 *)s->pixels + y * s->pitch;
        for (int x = 0; x < s->w; x++, p += 4) {
            Uint8 red = p[0] * p[3] / 255;
            p[1] = p[1] * p[3] / 255;
            p[0] = p[2] * p[3] / 255;
            p[2] = red;
        }
    }
}

// Straight to the eighths of its size that are just large enough, which saves most of the work.
static SDL_Surface *jpeg(const void *data, size_t len, int w, int h) {
    SDL_Surface *s = NULL;
    tjhandle t = tj3Init(TJINIT_DECOMPRESS);
    // A progressive one is held in memory whole, and could go over it any number of times.
    if (t && !tj3Set(t, TJPARAM_MAXMEMORY, 512) && !tj3Set(t, TJPARAM_SCANLIMIT, 100) &&
        !tj3DecompressHeader(t, data, len)) {
        int full_w = tj3Get(t, TJPARAM_JPEGWIDTH), full_h = tj3Get(t, TJPARAM_JPEGHEIGHT), count = 0;
        int space = tj3Get(t, TJPARAM_COLORSPACE);
        bool inks = space == TJCS_CMYK || space == TJCS_YCCK;
        const tjscalingfactor *all = tj3GetScalingFactors(&count);
        tjscalingfactor by = {1, 1};
        for (int i = 0; i < count; i++)
            if (all[i].num * by.denom < by.num * all[i].denom && TJSCALED(full_w, all[i]) >= w && TJSCALED(full_h, all[i]) >= h)
                by = all[i];
        if (!tj3SetScalingFactor(t, by))
            s = SDL_CreateSurface(TJSCALED(full_w, by), TJSCALED(full_h, by), SDL_PIXELFORMAT_BGRX32);
        // A file cut short still shows what there is of it.
        if (s && tj3Decompress8(t, data, len, s->pixels, s->pitch, inks ? TJPF_CMYK : TJPF_BGRX) &&
            tj3GetErrorCode(t) == TJERR_FATAL) {
            SDL_DestroySurface(s);
            s = NULL;
        }
        if (s && inks) from_inks(s);
    }
    tj3Destroy(t);
    return s;
}

static SDL_Surface *webp(const Uint8 *data, size_t len, int w, int h) {
    WebPDecoderConfig c;
    if (!WebPInitDecoderConfig(&c) || WebPGetFeatures(data, len, &c.input) != VP8_STATUS_OK) return NULL;
    // Of a moving picture the first frame, which nearly always covers all of it.
    WebPDemuxer *moving = c.input.has_animation ? WebPDemux(&(WebPData){data, len}) : NULL;
    WebPIterator first = {0};
    if (c.input.has_animation) {
        if (!moving || !WebPDemuxGetFrame(moving, 1, &first) || first.width != c.input.width || first.height != c.input.height) {
            WebPDemuxReleaseIterator(&first);
            WebPDemuxDelete(moving);
            return NULL;
        }
        data = first.fragment.bytes;
        len = first.fragment.size;
    }
    SDL_Surface *s = SDL_CreateSurface(w, h, c.input.has_alpha ? SDL_PIXELFORMAT_BGRA32 : SDL_PIXELFORMAT_BGRX32);
    c.options.use_scaling = 1;
    c.options.scaled_width = w;
    c.options.scaled_height = h;
    c.output.colorspace = MODE_BGRA;
    c.output.is_external_memory = 1;
    if (s) c.output.u.RGBA = (WebPRGBABuffer){s->pixels, s->pitch, (size_t)s->pitch * h};
    bool ok = s && WebPDecode(data, len, &c) == VP8_STATUS_OK;
    WebPFreeDecBuffer(&c.output);
    WebPDemuxReleaseIterator(&first);
    WebPDemuxDelete(moving);
    if (ok) return s;
    SDL_DestroySurface(s);
    return NULL;
}

static SDL_Surface *four_bytes(SDL_Surface *s) {
    if (!s || SDL_BYTESPERPIXEL(s->format) == 4) return s;
    // One that hides all behind it is quicker to draw.
    bool solid = !SDL_ISPIXELFORMAT_INDEXED(s->format) && !SDL_ISPIXELFORMAT_ALPHA(s->format) && !SDL_SurfaceHasColorKey(s);
    SDL_Surface *wide = SDL_ConvertSurface(s, solid ? SDL_PIXELFORMAT_XRGB8888 : SDL_PIXELFORMAT_ARGB8888);
    SDL_DestroySurface(s);
    return wide;
}

// The way up that a camera noted down: 1 as it is, 2 to 8 mirrored, turned or both.
static SDL_Surface *upright(SDL_Surface *s, int turn) {
    if (!s || turn < 2 || turn > 8) return s;
    bool swap = turn >= 5, left = turn == 2 || turn == 3 || turn == 7 || turn == 8;
    bool up = turn == 3 || turn == 4 || turn == 6 || turn == 7;
    SDL_Surface *to = SDL_CreateSurface(swap ? s->h : s->w, swap ? s->w : s->h, s->format);
    for (int y = 0; to && y < to->h; y++) {
        Uint32 *row = (Uint32 *)((Uint8 *)to->pixels + y * to->pitch);
        for (int x = 0; x < to->w; x++) {
            int from_x = swap ? y : x, from_y = swap ? x : y;
            if (left) from_x = s->w - 1 - from_x;
            if (up) from_y = s->h - 1 - from_y;
            row[x] = ((Uint32 *)((Uint8 *)s->pixels + from_y * s->pitch))[from_x];
        }
    }
    SDL_DestroySurface(s);
    return to;
}

// Shrunk to w by h, its size once upright. Halving first lets every pixel count, so that a large
// picture does not turn into noise.
SDL_Surface *picture_decode(const Uint8 *data, size_t len, int w, int h, int turn) {
    if (turn >= 5) { int side = w; w = h; h = side; }
    SDL_Surface *s;
    if (len > 2 && data[0] == 0xff && data[1] == 0xd8) s = jpeg(data, len, w, h);
    else if (len > 12 && !SDL_memcmp(data, "RIFF", 4)) s = webp(data, len, w, h);
    else {
        SDL_IOStream *in = SDL_IOFromConstMem(data, len);
        s = four_bytes(in ? SDL_LoadSurface_IO(in, true) : NULL);
    }
    while (s && (s->w > w || s->h > h)) {
        SDL_Surface *less = SDL_ScaleSurface(s, SDL_max(s->w / 2, w), SDL_max(s->h / 2, h), SDL_SCALEMODE_LINEAR);
        SDL_DestroySurface(s);
        s = less;
    }
    return upright(s, turn);
}
