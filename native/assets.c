#include <stddef.h>

// What ships inside the program: Inter, so every Vampire surface has it with nothing to install.
static const unsigned char regular[] = {
#embed "../assets/fonts/Inter-Regular.otf"
};
static const unsigned char medium[] = {
#embed "../assets/fonts/Inter-Medium.otf"
};
static const unsigned char semibold[] = {
#embed "../assets/fonts/Inter-SemiBold.otf"
};
static const unsigned char display[] = {
#embed "../assets/fonts/InterDisplay-SemiBold.otf"
};

// Keep the order of the Face enum in fonts.blood.
static const struct { const unsigned char *data; size_t size; } fonts[] = {
    {regular, sizeof regular}, {medium, sizeof medium}, {semibold, sizeof semibold}, {display, sizeof display},
};

const unsigned char *asset_font(int which, size_t *size) {
    *size = fonts[which].size;
    return fonts[which].data;
}
