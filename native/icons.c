#include "scene.h"

// The program's own pictures, made by assets/icons/draw.py. Keep the order of the Picture enum in style.blood.
static const unsigned char files[] = {
#embed "../assets/icons/files.png"
};
static const unsigned char terminal[] = {
#embed "../assets/icons/terminal.png"
};
static const unsigned char settings[] = {
#embed "../assets/icons/settings.png"
};
static const unsigned char monitor[] = {
#embed "../assets/icons/monitor.png"
};
static const unsigned char calculator[] = {
#embed "../assets/icons/calculator.png"
};
static const unsigned char notes[] = {
#embed "../assets/icons/notes.png"
};
static const unsigned char web[] = {
#embed "../assets/icons/web.png"
};
static const unsigned char mail[] = {
#embed "../assets/icons/mail.png"
};
static const unsigned char music[] = {
#embed "../assets/icons/music.png"
};
static const unsigned char photos[] = {
#embed "../assets/icons/photos.png"
};
static const unsigned char video[] = {
#embed "../assets/icons/video.png"
};
static const unsigned char app[] = {
#embed "../assets/icons/app.png"
};
static const unsigned char folder[] = {
#embed "../assets/icons/folder.png"
};
static const unsigned char page[] = {
#embed "../assets/icons/page.png"
};
static const unsigned char text[] = {
#embed "../assets/icons/text.png"
};
static const unsigned char pdf[] = {
#embed "../assets/icons/pdf.png"
};
static const unsigned char archive[] = {
#embed "../assets/icons/archive.png"
};
static const unsigned char code[] = {
#embed "../assets/icons/code.png"
};
static const unsigned char sound[] = {
#embed "../assets/icons/sound.png"
};
static const unsigned char movie[] = {
#embed "../assets/icons/movie.png"
};
static const unsigned char picture[] = {
#embed "../assets/icons/picture.png"
};
static const unsigned char sheet[] = {
#embed "../assets/icons/sheet.png"
};

static const struct { const unsigned char *data; size_t size; } pictures[] = {
    {files, sizeof files},
    {terminal, sizeof terminal},
    {settings, sizeof settings},
    {monitor, sizeof monitor},
    {calculator, sizeof calculator},
    {notes, sizeof notes},
    {web, sizeof web},
    {mail, sizeof mail},
    {music, sizeof music},
    {photos, sizeof photos},
    {video, sizeof video},
    {app, sizeof app},
    {folder, sizeof folder},
    {page, sizeof page},
    {text, sizeof text},
    {pdf, sizeof pdf},
    {archive, sizeof archive},
    {code, sizeof code},
    {sound, sizeof sound},
    {movie, sizeof movie},
    {picture, sizeof picture},
    {sheet, sizeof sheet},
};

// Scaled down once by averaging, which keeps small icons even.
SDL_Surface *icon_surface(int which, int side) {
    if (which < 0 || which >= (int)SDL_arraysize(pictures) || side < 1) return NULL;
    SDL_Surface *png = SDL_LoadPNG_IO(SDL_IOFromConstMem(pictures[which].data, pictures[which].size), true);
    SDL_Surface *from = png ? SDL_ConvertSurface(png, SDL_PIXELFORMAT_ARGB8888) : NULL;
    SDL_Surface *to = from ? SDL_CreateSurface(side, side, SDL_PIXELFORMAT_ARGB8888) : NULL;
    float step = from ? (float)from->w / side : 0;
    for (int y = 0; to && y < side; y++) {
        uint32_t *out = (uint32_t *)((uint8_t *)to->pixels + y * to->pitch);
        for (int x = 0; x < side; x++) {
            float left = x * step, top = y * step, sum[4] = {0}, all = 0;
            for (int j = (int)top; j < from->h && j < top + step; j++) {
                const uint32_t *in = (const uint32_t *)((const uint8_t *)from->pixels + j * from->pitch);
                float high = SDL_min(j + 1, top + step) - SDL_max(j, top);
                for (int i = (int)left; i < from->w && i < left + step; i++) {
                    float part = high * (SDL_min(i + 1, left + step) - SDL_max(i, left)), a = part * (in[i] >> 24);
                    all += part;
                    sum[0] += a;
                    for (int k = 1; k < 4; k++) sum[k] += a * (in[i] >> (24 - 8 * k) & 255);
                }
            }
            uint32_t v = (uint32_t)(sum[0] / SDL_max(all, 0.001f) + 0.5f);
            for (int k = 1; k < 4; k++) v = v << 8 | (uint32_t)(sum[k] / SDL_max(sum[0], 0.001f) + 0.5f);
            out[x] = v;
        }
    }
    SDL_DestroySurface(from);
    SDL_DestroySurface(png);
    return to;
}
