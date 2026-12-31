#include <SDL3/SDL.h>
#include <math.h>
#include <stdint.h>

// Vampire's own wallpaper: a dark moon with light behind it. It is worked out from two colours, so it follows the
// theme, and once for each screen size, so showing it costs one copy.

typedef struct { float r, g, b; } Ink;

static float linear(uint32_t v) { float c = (v & 255) / 255.f; return c * c; }
static Ink ink(uint32_t rgb) { return (Ink){linear(rgb >> 16), linear(rgb >> 8), linear(rgb)}; }
static Ink mixed(Ink a, Ink b, float t) {
    return (Ink){a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

// Interleaved noise, so the long dark slopes show no bands.
static float grain(int x, int y) {
    float v = 0.06711056f * x + 0.00583715f * y;
    v = 52.9829189f * (v - floorf(v));
    return v - floorf(v) - 0.5f;
}

static uint32_t byte(float light, float noise) { return (uint32_t)SDL_clamp(sqrtf(SDL_max(light, 0.f)) * 255.f + 0.5f + noise, 0.f, 255.f); }

SDL_Texture *picture_night(SDL_Renderer *renderer, int w, int h, uint32_t ground, uint32_t accent, bool light) {
    if (w < 1 || h < 1) return NULL;
    int by = w > 2000 ? 2 : 1;
    int tw = (w + by - 1) / by, th = (h + by - 1) / by;
    SDL_Surface *sheet = SDL_CreateSurface(tw, th, SDL_PIXELFORMAT_XRGB8888);
    if (!sheet) return NULL;
    Ink base = ink(ground), glow = ink(accent), hot = mixed(glow, (Ink){1, 1, 1}, light ? 0.55f : 0.82f);
    Ink deep = light ? mixed(base, glow, 0.10f) : mixed((Ink){0, 0, 0}, base, 0.55f);
    float radius = 0.235f * SDL_min(tw, th * 1.2f), cx = tw * 0.5f, cy = th * 0.47f;
    float lit_x = -0.62f, lit_y = 0.785f;
    for (int y = 0; y < th; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)sheet->pixels + y * sheet->pitch);
        float dy = y + 0.5f - cy;
        for (int x = 0; x < tw; x++) {
            float dx = x + 0.5f - cx, d = sqrtf(dx * dx + dy * dy), out = (d - radius) / radius;
            float side = d > 0 ? (dx * lit_x + dy * lit_y) / d : 0;
            float face = 0.5f + 0.5f * side;
            face = face * face * face;
            Ink c;
            if (out >= 0) {
                float halo = 1.f / (1.f + 5.5f * out), near = expf(-out * 26.f), far = halo * halo * halo;
                c = mixed(base, glow, SDL_clamp(far * (0.05f + 0.60f * face) * (light ? 0.55f : 1.f), 0.f, 1.f));
                c = mixed(c, hot, SDL_clamp(near * (0.04f + 1.02f * face), 0.f, 1.f));
            } else {
                float rim = expf(out * 30.f) * face;
                c = mixed(deep, glow, SDL_clamp(rim * 0.55f, 0.f, 1.f));
                float edge = SDL_clamp(-out * radius, 0.f, 1.f);
                Ink over = mixed(base, hot, SDL_clamp(0.04f + 1.02f * face, 0.f, 1.f));
                c = mixed(over, c, edge);
            }
            float n = grain(x, y);
            row[x] = 0xff000000 | byte(c.r, n) << 16 | byte(c.g, n) << 8 | byte(c.b, n);
        }
    }
    SDL_Texture *texture = SDL_CreateTextureFromSurface(renderer, sheet);
    SDL_DestroySurface(sheet);
    if (texture) SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
    return texture;
}
