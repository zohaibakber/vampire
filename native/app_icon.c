#include "events.h"
#include "scene.h"
#include <librsvg/rsvg.h>
#include <string.h>

// Only names from installed desktop entries reach here. Keep both hits and misses
// for the life of the desktop. Only the compositor thread touches textures.
typedef struct AppIcon {
    struct AppIcon *next;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    int side;
    size_t length;
    char name[];
} AppIcon;

static char *theme_name(void) {
    const char *settings[] = {"gtk-4.0", "gtk-3.0"};
    for (size_t i = 0; i < SDL_arraysize(settings); i++) {
        g_autofree char *path = g_build_filename(g_get_user_config_dir(), settings[i], "settings.ini", NULL);
        g_autoptr(GKeyFile) file = g_key_file_new();
        if (!g_key_file_load_from_file(file, path, 0, NULL)) continue;
        char *theme = g_key_file_get_string(file, "Settings", "gtk-icon-theme-name", NULL);
        if (theme && *theme && !strchr(theme, '/')) return theme;
        g_free(theme);
    }
    return g_strdup("hicolor");
}

static char *in_dir(const char *dir, const char *name) {
    const char *suffixes[] = {".png", ".svg", ""};
    for (size_t i = 0; i < SDL_arraysize(suffixes); i++) {
        char *path = g_strconcat(dir, "/", name, suffixes[i], NULL);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) return path;
        g_free(path);
    }
    return NULL;
}

// A theme can be spread across several XDG roots. Use its index to find the
// closest application size, including scalable icons and inherited themes.
static char *in_theme(GPtrArray *roots, const char *theme, const AppIcon *icon, int depth) {
    if (depth > 4 || !*theme || strchr(theme, '/')) return NULL;
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_key_file_set_list_separator(file, ',');
    for (guint i = 0; i < roots->len; i++) {
        g_autofree char *path = g_build_filename(roots->pdata[i], theme, "index.theme", NULL);
        if (g_key_file_load_from_file(file, path, 0, NULL)) break;
    }
    g_auto(GStrv) dirs = g_key_file_get_string_list(file, "Icon Theme", "Directories", NULL, NULL);
    char *best = NULL;
    int distance = G_MAXINT;
    for (int j = 0; dirs && dirs[j]; j++) {
        const char *dir = dirs[j];
        g_autofree char *context = g_key_file_get_string(file, dir, "Context", NULL);
        if (context && strcmp(context, "Applications") && strcmp(context, "Apps")) continue;
        int size = g_key_file_get_integer(file, dir, "Size", NULL);
        if (size <= 0 || size > 8192) continue;
        int diff = abs(size - icon->side);
        g_autofree char *type = g_key_file_get_string(file, dir, "Type", NULL);
        if (type && !strcmp(type, "Scalable")) diff = 0;
        if (diff >= distance) continue;
        for (guint i = 0; i < roots->len; i++) {
            g_autofree char *folder = g_build_filename(roots->pdata[i], theme, dir, NULL);
            char *path = in_dir(folder, icon->name);
            if (!path) continue;
            g_free(best);
            if (!diff) return path;
            best = path;
            distance = diff;
            break;
        }
    }
    if (best) return best;
    g_auto(GStrv) parents = g_key_file_get_string_list(file, "Icon Theme", "Inherits", NULL, NULL);
    for (int i = 0; parents && parents[i]; i++) {
        if (!strcmp(parents[i], "hicolor")) continue;
        char *path = in_theme(roots, parents[i], icon, depth + 1);
        if (path) return path;
    }
    return NULL;
}

static char *icon_path(const AppIcon *icon) {
    if (g_path_is_absolute(icon->name)) return g_strdup(icon->name);
    if (strchr(icon->name, '/')) return NULL;
    g_autoptr(GPtrArray) roots = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(roots, g_build_filename(g_get_home_dir(), ".icons", NULL));
    g_ptr_array_add(roots, g_build_filename(g_get_user_data_dir(), "icons", NULL));
    const char *const *system = g_get_system_data_dirs();
    for (int i = 0; system[i]; i++) g_ptr_array_add(roots, g_build_filename(system[i], "icons", NULL));
    g_autofree char *theme = theme_name();
    char *path = in_theme(roots, theme, icon, 0);
    if (!path && strcmp(theme, "hicolor")) path = in_theme(roots, "hicolor", icon, 0);
    for (guint i = 0; !path && i < roots->len; i++) path = in_dir(roots->pdata[i], icon->name);
    for (int i = 0; !path && system[i]; i++) {
        g_autofree char *dir = g_build_filename(system[i], "pixmaps", NULL);
        path = in_dir(dir, icon->name);
    }
    return path;
}

static SDL_Surface *render_icon(const char *path, int side) {
    if (!path || !g_file_test(path, G_FILE_TEST_IS_REGULAR)) return NULL;
    SDL_Surface *surface = SDL_CreateSurface(side, side, SDL_PIXELFORMAT_ARGB8888);
    if (!surface) return NULL;
    cairo_surface_t *target = cairo_image_surface_create_for_data(surface->pixels, CAIRO_FORMAT_ARGB32, side, side, surface->pitch);
    cairo_t *cr = cairo_create(target);
    bool ok = false;
    if (g_str_has_suffix(path, ".svg")) {
        RsvgHandle *svg = rsvg_handle_new_from_file(path, NULL);
        if (svg) {
            ok = rsvg_handle_render_document(svg, cr, &(RsvgRectangle){0, 0, side, side}, NULL);
            g_object_unref(svg);
        }
    } else {
        cairo_surface_t *png = cairo_image_surface_create_from_png(path);
        int w = cairo_image_surface_get_width(png), h = cairo_image_surface_get_height(png);
        if (w > 0 && h > 0) {
            double scale = (double)side / MAX(w, h);
            cairo_translate(cr, (side - w * scale) / 2, (side - h * scale) / 2);
            cairo_scale(cr, scale, scale);
            cairo_set_source_surface(cr, png, 0, 0);
            cairo_rectangle(cr, 0, 0, w, h);
            cairo_clip(cr);
            cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
            cairo_paint(cr);
            ok = true;
        }
        cairo_surface_destroy(png);
    }
    ok = ok && cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_destroy(target);
    if (ok) return surface;
    SDL_DestroySurface(surface);
    return NULL;
}

static void load_icon(void *data, void *unused) {
    (void)unused;
    AppIcon *icon = data;
    g_autofree char *path = icon_path(icon);
    SDL_Surface *surface = render_icon(path, icon->side);
    if (!surface) return;
    SDL_Event e = {.user = {.type = SDL_EVENT_USER, .code = EVENT_APP_ICON, .data1 = icon, .data2 = surface}};
    if (!SDL_PushEvent(&e)) SDL_DestroySurface(surface);
}

void app_icon_ready(void *data, SDL_Surface *surface) {
    AppIcon *icon = data;
    icon->texture = SDL_CreateTextureFromSurface(icon->renderer, surface);
    SDL_DestroySurface(surface);
    if (icon->texture) SDL_SetTextureBlendMode(icon->texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
}

bool scene_app_icon(SDL_Renderer *r, const char *name, size_t len, int x, int y, int side) {
    static AppIcon *icons;
    static GThreadPool *loader;
    if (!len || len > 4096 || side < 1 || side > 128) return false;
    for (AppIcon *icon = icons; icon; icon = icon->next) {
        if (icon->renderer != r || icon->side != side || icon->length != len || memcmp(icon->name, name, len)) continue;
        if (!icon->texture) return false;
        scene_image(r, &(Image){.texture = icon->texture, .id = (uintptr_t)icon | 1ull << 63,
                                .from = {0, 0, side, side}, .to = {x, y, side, side}});
        return true;
    }
    if (!loader) loader = g_thread_pool_new(load_icon, NULL, 1, false, NULL);
    if (!loader) return false;
    AppIcon *icon = g_malloc0(sizeof *icon + len + 1);
    *icon = (AppIcon){.next = icons, .renderer = r, .side = side, .length = len};
    memcpy(icon->name, name, len);
    icons = icon;
    g_thread_pool_push(loader, icon, NULL);
    return false;
}
