"""Draws Vampire's own icons. Run it after changing one: python3 assets/icons/draw.py (needs skia-python).

Every icon lives on a grid of 24 units. An app's rounded square takes the middle 22, and the rest is room for its shadow.
"""
import math
import pathlib
import re
import skia

SIDE = 128
OUT = pathlib.Path(__file__).parent
FONTS = OUT.parent / "fonts"


def colour(c, alpha=1.0):
    if isinstance(c, tuple):
        c, alpha = c
    return skia.Color((c >> 16) & 255, (c >> 8) & 255, c & 255, round(alpha * 255))


def squircle(cx, cy, r, n=5.0):
    path = skia.Path()
    for i in range(361):
        a = math.tau * i / 360
        c, s = math.cos(a), math.sin(a)
        x, y = cx + r * math.copysign(abs(c) ** (2 / n), c), cy + r * math.copysign(abs(s) ** (2 / n), s)
        path.lineTo(x, y) if i else path.moveTo(x, y)
    path.close()
    return path


def lines(d):
    """The few path commands the icons use."""
    path, x, y = skia.Path(), 0.0, 0.0
    for command, rest in re.findall(r"([MmLlHhVvCcAaZz])([^MmLlHhVvCcAaZz]*)", d):
        n = [float(v) for v in re.findall(r"-?(?:\d*\.\d+|\d+)", rest)]
        near, kind = command.islower(), command.upper()
        if kind == "Z":
            path.close()
            continue
        step = {"M": 2, "L": 2, "H": 1, "V": 1, "C": 6, "A": 7}[kind]
        for i in range(0, len(n), step):
            p, ox, oy = n[i:i + step], x if near else 0, y if near else 0
            if kind == "M":
                x, y = ox + p[0], oy + p[1]
                path.moveTo(x, y)
                kind = "L"
            elif kind == "L":
                x, y = ox + p[0], oy + p[1]
                path.lineTo(x, y)
            elif kind == "H":
                x = ox + p[0]
                path.lineTo(x, y)
            elif kind == "V":
                y = oy + p[0]
                path.lineTo(x, y)
            elif kind == "C":
                a = [(oy if j % 2 else ox) + p[j] for j in range(6)]
                path.cubicTo(*a)
                x, y = a[4], a[5]
            else:
                x, y = ox + p[5], oy + p[6]
                path.arcTo(p[0], p[1], p[2], skia.Path.kLarge_ArcSize if p[3] else skia.Path.kSmall_ArcSize,
                           skia.PathDirection.kCW if p[4] else skia.PathDirection.kCCW, x, y)
    return path


class Icon:
    def __init__(self):
        self.surface = skia.Surface(SIDE, SIDE)
        self.c = self.surface.getCanvas()
        self.c.clear(0)
        self.c.scale(SIDE / 24, SIDE / 24)
        self.c.translate(12, 12)

    def save(self, name):
        self.surface.makeImageSnapshot().save(str(OUT / f"{name}.png"), skia.kPNG)

    def paint(self, c):
        return c if isinstance(c, skia.Paint) else skia.Paint(AntiAlias=True, Color=colour(c))

    def down(self, y0, y1, *colours):
        p = skia.Paint(AntiAlias=True, Dither=True)
        p.setShader(skia.GradientShader.MakeLinear([(0, y0), (0, y1)], [colour(c) for c in colours]))
        return p

    def round(self, x, y, w, h, r, c):
        self.c.drawRRect(skia.RRect.MakeRectXY(skia.Rect.MakeXYWH(x, y, w, h), r, r), self.paint(c))

    def disc(self, x, y, r, c):
        self.c.drawCircle(x, y, r, self.paint(c))

    def stroke(self, x, y, size, d, c, width):
        self.c.save()
        self.c.translate(x, y)
        self.c.scale(size / 24, size / 24)
        p = skia.Paint(AntiAlias=True, Color=colour(c), Style=skia.Paint.kStroke_Style, StrokeWidth=width * 24 / size,
                       StrokeCap=skia.Paint.kRound_Cap, StrokeJoin=skia.Paint.kRound_Join)
        self.c.drawPath(lines(d), p)
        self.c.restore()

    def body(self, top, bottom):
        path = squircle(0, -.3, 10.7)
        soft = skia.Paint(AntiAlias=True, Color=colour(0, .34))
        soft.setMaskFilter(skia.MaskFilter.MakeBlur(skia.kNormal_BlurStyle, .7))
        self.c.save()
        self.c.translate(0, .7)
        self.c.drawPath(squircle(0, -.3, 10.3), soft)
        self.c.restore()
        self.c.drawPath(path, self.down(-11, 10.4, top, bottom))
        light = self.down(-11, 10.4, (0xffffff, .34), (0xffffff, .04))
        light.setStyle(skia.Paint.kStroke_Style)
        light.setStrokeWidth(.5)
        self.c.save()
        self.c.clipPath(path, skia.ClipOp.kIntersect, True)
        self.c.drawPath(path, light)
        self.c.restore()
        self.c.translate(0, -.3)


def files(k):
    k.body(0xF4F6F9, 0xD5DAE2)
    k.round(-7, -5.6, 7, 4, 1.3, 0x4A86E0)
    k.round(-7, -4, 14, 9.8, 1.7, k.down(-5.6, 5.4, 0x5E9BF2, 0x3F7DE0))
    k.round(-7, -2, 14, 7.8, 1.7, k.down(-2.6, 5.8, 0x86B8FF, 0x5592F0))


def terminal(k):
    k.body(0x2C2C2F, 0x111113)
    k.stroke(-6.6, -5.2, 9, "M5 5l6 6l-6 6", 0xEDEDF0, 1.45)
    k.round(.2, 2.4, 5, 1.4, .2, 0xEDEDF0)


def settings(k):
    k.body(0xA9ABB1, 0x6C6E75)
    for x, y in ((2.6, -4), (-2.6, 0), (1.2, 4)):
        k.round(-6, y - .55, 12, 1.1, .55, (0x1C1C1F, .55))
        k.disc(x, y + .25, 2.05, (0, .25))
        k.disc(x, y, 1.95, k.down(y - 2, y + 2, 0xFFFFFF, 0xDADBDF))


def monitor(k):
    k.body(0x26292C, 0x141618)
    dial = skia.Paint(AntiAlias=True, Color=colour(0x4A4F54), Style=skia.Paint.kStroke_Style, StrokeWidth=2, StrokeCap=skia.Paint.kRound_Cap)
    ring = skia.Rect.MakeXYWH(-6.4, -5.2, 12.8, 12.8)
    k.c.drawArc(ring, 150, 240, False, dial)
    dial.setColor(colour(0x6FE0A4))
    k.c.drawArc(ring, 150, 150, False, dial)
    k.stroke(-12, -12, 24, "M12 13.2L15.3 9.4", 0xF2F2F4, 1.5)
    k.disc(0, 1.2, 1.5, 0xF2F2F4)


def calculator(k):
    k.body(0x5A6C8C, 0x36435C)
    for x, y, d in ((-4, -4, "M12 8.8v6.4M8.8 12h6.4"), (4, -4, "M8.8 12h6.4"), (-4, 4, "M9.7 9.7l4.6 4.6M14.3 9.7l-4.6 4.6")):
        k.stroke(x - 12, y - 12, 24, d, 0xF4F6FA, 1.5)
    k.stroke(-8, -8, 24, "M8.8 10.6h6.4M8.8 13.4h6.4", 0xFFC978, 1.5)


def notes(k):
    k.body(0xF7F1E3, 0xE2D8C2)
    for i, w in enumerate((10.4, 10.4, 5.4)):
        k.round(-5.2, i * 3.4 - 4.6, w, .9, .4, 0xB9AB8D)
    k.stroke(-3.6, -4.4, 13, "M3 21l1.2-5L16.500 3.700l3.800 3.800L8 19.800z", 0x4F4636, 1.35)


def web(k):
    k.body(0x6FB6FF, 0x2D6FE4)
    k.stroke(-7.4, -7.4, 14.8, "M12 3a9 9 0 1 0 0 18a9 9 0 1 0 0-18M3 12h18M12 3c5 5 5 13 0 18M12 3c-5 5-5 13 0 18", 0xFFFFFF, 1.05)


def mail(k):
    k.body(0xF3F5F9, 0xD6DCE6)
    k.round(-7, -4.9, 14, 9.8, 2, k.down(-5, 5, 0x5B7CF0, 0x3E5ED8))
    k.stroke(-7, -5.2, 14, "M2.6 4.600l9.400 7.600l9.400-7.600", 0xFFFFFF, 1.15)


def music(k):
    k.body(0x3A2A4A, 0x1F1629)
    for i, h in enumerate((5, 10.4, 7.4, 12, 6)):
        k.round(i * 2.9 - 6.65, -h / 2, 1.7, h, .85, k.down(-6, 6, 0xFFB08A, 0xE8628C))


def photos(k):
    k.body(0x9ED8E6, 0x4C9DBE)
    k.disc(3.6, -3.8, 2.1, 0xFFF3C9)
    k.c.save()
    k.c.clipPath(squircle(0, 0, 10.7), skia.ClipOp.kIntersect, True)
    k.c.drawPath(lines("M-12 5L-4.2 -3.2L3 5.2L-12 12z"), k.paint(0x2F6F78))
    k.c.drawPath(lines("M-12 12L-6 6L3.6 -.4L12 7V12z"), k.paint(0x1F4F5C))
    k.c.restore()


def video(k):
    k.body(0x9A7BF2, 0x5B3FD0)
    path = lines("M-3.2 -5.2L5.4 0L-3.2 5.2z")
    k.c.drawPath(path, skia.Paint(AntiAlias=True, Color=colour(0xFFFFFF), Style=skia.Paint.kStrokeAndFill_Style, StrokeWidth=1.4,
                                  StrokeJoin=skia.Paint.kRound_Join))


def app(k):
    k.body(0x6A6C73, 0x3E4045)


def folder(k):
    x, y = -10, -7.6
    k.round(x, y, 9.5, 6, 1.8, 0x3E7BD8)
    k.round(x, y + 2, 20, 13.4, 2.1, k.down(y, y + 14, 0x4F8DEA, 0x3B78DB))
    k.round(x, y + 4.4, 20, 11, 2.1, k.down(y + 4, y + 15, 0x7EB1FB, 0x558FEE))
    k.round(x + 1.6, y + 4.5, 16.8, .5, .2, (0xFFFFFF, .35))


def page(tag, c):
    def draw(k):
        x, y = -7, -9
        k.c.drawPath(lines(f"M{x + 2} {y}h7.2l4.8 4.8v11.2a2 2 0 0 1-2 2h-10a2 2 0 0 1-2-2v-14a2 2 0 0 1 2-2z"), k.down(y, y + 18, 0xF7F7F9, 0xDCDDE1))
        k.c.drawPath(lines(f"M{x + 9.2} {y}v4.8h4.8z"), k.paint(0xBFC1C8))
        if tag == "lines":
            for i in range(4):
                k.round(x + 2.6, y + 7.4 + i * 2.1, 8.6 if i < 3 else 5, .85, .3, 0x9A9CA5)
        elif tag:
            k.round(x + 1.4, y + 9.9, 11.2, 5.4, 1.1, c)
            font = skia.Font(skia.Typeface.MakeFromFile(str(FONTS / "Inter-SemiBold.otf")), 4.3)
            font.setSubpixel(True)
            wide = font.measureText(tag)
            k.c.drawString(tag, -wide / 2, y + 12.6 + 1.56, font, k.paint(0xFFFFFF))
    return draw


ICONS = dict(files=files, terminal=terminal, settings=settings, monitor=monitor, calculator=calculator, notes=notes, web=web,
             mail=mail, music=music, photos=photos, video=video, app=app, folder=folder, page=page("", 0), text=page("lines", 0),
             pdf=page("PDF", 0xE0564A), archive=page("ZIP", 0x8E9096), code=page("</>", 0x4A86E0), sound=page("MP3", 0xE5476B),
             movie=page("MP4", 0x7257DE), picture=page("IMG", 0x3FA27A), sheet=page("CSV", 0x3C9C5A))

if __name__ == "__main__":
    for name, draw in ICONS.items():
        icon = Icon()
        draw(icon)
        icon.save(name)
