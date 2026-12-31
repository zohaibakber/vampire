#include <SDL3/SDL.h>
#include <math.h>
#include <stdint.h>

// Vampire's own wallpaper: heavy cloth in folds, graphite or pale grey. The cloth is worked out on a coarse grid and
// smoothed up to the screen, once for each screen size, so showing it costs one copy.

enum { COARSE = 6 };

typedef struct { float depth, near, far; } Cloth;

static float hill(float x, float y, float cx, float cy, float w, float h) {
    float a = (x - cx) / w, b = (y - cy) / h;
    return expf(-(a * a + b * b));
}

static Cloth cloth(float u, float v) {
    float across = u * 0.62f + v * 0.95f + 0.22f * sinf(2.1f * v + 1.1f * u + 0.6f) + 0.10f * sinf(4.3f * v - 2.2f * u + 2.1f)
                 + 0.18f * sinf(1.7f * u + 0.4f) + 0.07f * sinf(3.9f * u + 1.5f * v + 0.8f);
    // Each fold rises slowly and turns over sharply.
    float p = across * 1.35f + 0.07f * sinf(3 * u - 2 * v), f = p - floorf(p);
    f = f < 0.86f ? powf(f / 0.86f, 1.5f) : powf((1 - f) / 0.14f, 1.3f);
    float fine = 0.5f + 0.5f * sinf((across * 3.1f + 0.25f * sinf(2.3f * u + v)) * 2 * SDL_PI_F);
    return (Cloth){SDL_clamp(0.80f * f + 0.13f * fine * f, 0.f, 1.f), hill(u, v, 1.18f, 0.25f, 0.85f, 0.72f), hill(u, v, 0.25f, 0.95f, 0.60f, 0.50f)};
}

// Interleaved noise, so the long dark slopes show no bands.
static float grain(int x, int y) {
    float v = 0.06711056f * x + 0.00583715f * y;
    v = 52.9829189f * (v - floorf(v));
    return v - floorf(v) - 0.5f;
}

SDL_Texture *picture_folds(SDL_Renderer *renderer, int w, int h, bool light) {
    if (w < 1 || h < 1) return NULL;
    int by = w > 2000 ? 2 : 1, tw = (w + by - 1) / by, th = (h + by - 1) / by;
    int gw = tw / COARSE + 3, gh = th / COARSE + 3;
    float (*grid)[3] = SDL_malloc(sizeof(*grid) * gw * gh);
    SDL_Surface *sheet = grid ? SDL_CreateSurface(tw, th, SDL_PIXELFORMAT_XRGB8888) : NULL;
    for (int y = 0; sheet && y < gh; y++)
        for (int x = 0; x < gw; x++) {
            Cloth c = cloth(1.6f * x * COARSE / tw, (float)y * COARSE / th);
            float *at = grid[y * gw + x];
            if (light) {
                float k = SDL_clamp(0.30f + 0.75f * c.depth * (0.55f + 0.45f * c.near), 0.f, 1.f);
                at[0] = 0.775f + 0.200f * k; at[1] = 0.790f + 0.187f * k; at[2] = 0.820f + 0.162f * k;
            } else {
                float cool = (0.16f + 0.84f * c.near) * c.depth * 0.78f, warm = 0.42f * c.far * c.depth * 0.6f;
                at[0] = 0.026f + 0.300f * cool + 0.330f * warm;
                at[1] = 0.027f + 0.318f * cool + 0.305f * warm;
                at[2] = 0.030f + 0.360f * cool + 0.300f * warm;
            }
        }
    for (int y = 0; sheet && y < th; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)sheet->pixels + y * sheet->pitch);
        const float (*top)[3] = (const float (*)[3])&grid[y / COARSE * gw], (*low)[3] = top + gw;
        float down = (float)(y % COARSE) / COARSE;
        for (int x = 0; x < tw; x++) {
            int g = x / COARSE;
            float right = (float)(x % COARSE) / COARSE, noise = grain(x, y) * 1.4f + 0.5f;
            uint32_t out = 0xff;
            for (int k = 0; k < 3; k++) {
                float a = top[g][k] + (top[g + 1][k] - top[g][k]) * right, b = low[g][k] + (low[g + 1][k] - low[g][k]) * right;
                out = out << 8 | (uint32_t)SDL_clamp((a + (b - a) * down) * 255.f + noise, 0.f, 255.f);
            }
            row[x] = out;
        }
    }
    SDL_free(grid);
    SDL_Texture *texture = sheet ? SDL_CreateTextureFromSurface(renderer, sheet) : NULL;
    SDL_DestroySurface(sheet);
    if (texture) SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
    return texture;
}
