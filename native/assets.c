#include <stddef.h>

// What ships inside the program. The order is that of the Picture enum in style.blood, then of the Face enum in fonts.blood.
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
static const unsigned char mark[] = {
#embed "../assets/icons/mark.png"
};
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

static const struct { const unsigned char *data; size_t size; } assets[] = {
    {files, sizeof files}, {terminal, sizeof terminal}, {settings, sizeof settings}, {monitor, sizeof monitor},
    {calculator, sizeof calculator}, {notes, sizeof notes}, {web, sizeof web}, {mail, sizeof mail},
    {music, sizeof music}, {photos, sizeof photos}, {video, sizeof video}, {app, sizeof app},
    {mark, sizeof mark}, {regular, sizeof regular}, {medium, sizeof medium}, {semibold, sizeof semibold},
    {display, sizeof display},
};

const unsigned char *asset(int which, size_t *size) {
    *size = assets[which].size;
    return assets[which].data;
}
