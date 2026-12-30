#!/usr/bin/env bash
# Fractional and integer clients on a private Xvfb.
# Run after `make build`. VAMPIRE=path overrides the binary under test.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
pids=()
cleanup() {
    local status=$? i
    if ((status)); then
        for log in "$tmp"/*.log; do
            [[ -e $log ]] || continue
            echo "--- ${log##*/}" >&2
            tail -n 30 "$log" >&2
        done
    fi
    for ((i = ${#pids[@]} - 1; i >= 0; i--)); do
        kill "${pids[i]}" 2>/dev/null || true
        wait "${pids[i]}" 2>/dev/null || true
    done
    if grep -Eq "ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:" "$tmp/server.log" 2>/dev/null; then
        tail -n 50 "$tmp/server.log" >&2
        status=1
    fi
    rm -rf -- "$tmp"
    exit "$status"
}
trap cleanup EXIT

protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)
generate() { # xml, name
    wayland-scanner client-header "$1" "$tmp/$2-client.h"
    wayland-scanner private-code "$1" "$tmp/$2.c"
}
generate "$protocols/stable/xdg-shell/xdg-shell.xml" xdg-shell
generate "$protocols/unstable/xdg-output/xdg-output-unstable-v1.xml" xdg-output
generate "$root/native/protocols/wlr-layer-shell-unstable-v1.xml" layer
generate "$protocols/staging/fractional-scale/fractional-scale-v1.xml" fractional
generate "$protocols/stable/viewporter/viewporter.xml" viewporter
cc -Wall -Werror "$root/tests/scale_unit.c" -o "$tmp/unit"
"$tmp/unit"
cc -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -I"$tmp" "$root/tests/scale_probe.c" "$tmp"/*.c \
    -lwayland-client -o "$tmp/probe"

cp "$tmp/layer-client.h" "$tmp/wlr-layer-shell-client.h"
cc -I"$tmp" "$root/tests/dnd_probe.c" "$tmp/xdg-shell.c" "$tmp/layer.c" -lwayland-client -lX11 -lXtst -o "$tmp/dnd"
cc -shared -fPIC "$root/tests/touch_inject.c" -o "$tmp/inject.so" -ldl -lpthread
mkfifo "$tmp/touch"
exec {touch}<>"$tmp/touch"

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp XDG_CONFIG_HOME=$tmp/config XDG_STATE_HOME=$tmp/state XDG_CONFIG_DIRS=$tmp
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
mkdir -p "$XDG_CONFIG_HOME/vampire"
settings() {
    printf '[theme]\nwallpaper = "none"\napp_scale = %s\n' "$1" >"$tmp/new"
    mv "$tmp/new" "$XDG_CONFIG_HOME/vampire/vampire.toml"
}
await() {
    for _ in {1..250}; do
        if "$@"; then return; fi
        sleep 0.02
    done
    echo "Timed out waiting for $*" >&2
    exit 1
}
has() { grep -Fxq -- "$2" "$tmp/$1.log" 2>/dev/null; }
Xvfb -displayfd 3 -screen 0 1600x1100x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")
settings 1
VAMPIRE_TOUCH_FIFO=$tmp/touch LD_PRELOAD=$tmp/inject.so SDL_VIDEO_DRIVER=x11 "${VAMPIRE:-$root/vampire}" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
export WAYLAND_DISPLAY=vampire-$server
await has server "WAYLAND_DISPLAY=$WAYLAND_DISPLAY"
"$tmp/probe" >"$tmp/app.log" 2>&1 &
app=$!
pids+=("$app")
read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"

# Sample every pixel of two full rows and columns, plus both edges of each overlay.
pixels() {
    import -window Vampire -depth 8 rgb:- | python3 -c '
import sys
s = int(sys.argv[1])
rgb = sys.stdin.buffer.read()
def pixel(x,y):
    i = (y*1040+x)*3
    return int.from_bytes(rgb[i:i+3], "big")
def check(x,y,expected):
    got = pixel(x,y)
    if got != expected: sys.exit(f"{x},{y}: {got:06x} != {expected:06x}")
def px(x): return (x*s+60)//120
for x in range(1016):
    for y in (0,526):
        check(x+12,y+87,0xff00ff if sys.argv[2] else 0xffffff*((x^y)&1))
for y in range(527):
    for x in (0,1015):
        check(x+12,y+87,0xff00ff if sys.argv[2] else 0xffffff*((x^y)&1))
for x,y,w,h,color in [(40,32,32,16,0x00ff00),(120,80,40,24,0xff0000)]:
    check(12+px(x),87+px(y),color)
    check(11+px(x+w),86+px(y+h),color)
    assert pixel(12+px(x+w),87+px(y)) != color
check(1039,px(4),255)
check(0,px(16)-1,255)
assert pixel(0,px(16)) != 255
' "$1" "${2:-}" 2>"$tmp/pixels.log"
}
point() {
    python3 - "$((left + 12 + $1))" "$((top + 87 + $2))" <<'PY'
import ctypes as c, sys
x = c.CDLL("libX11.so.6")
x.XOpenDisplay.restype = c.c_void_p
d = c.c_void_p(x.XOpenDisplay(None))
assert d
c.CDLL("libXtst.so.6").XTestFakeMotionEvent(d,-1,int(sys.argv[1]),int(sys.argv[2]),0)
x.XSync(d,0)
PY
    await has app "pointer $scale $3 $(($4*256)) $(($5*256))"
}
color() { import -window Vampire -crop "1x1+$1+$2" -depth 8 txt:- | grep -q "#$3"; }
# Whether the host pointer shows: hidden, its image is transparent.
arrow() {
    [[ $1 == "$(python3 - <<'PY'
import ctypes as c
class Image(c.Structure):
    _fields_ = [("x", c.c_short), ("y", c.c_short), ("w", c.c_ushort), ("h", c.c_ushort), ("hx", c.c_ushort),
                ("hy", c.c_ushort), ("serial", c.c_ulong), ("pixels", c.POINTER(c.c_ulong))]
x, f = c.CDLL("libX11.so.6"), c.CDLL("libXfixes.so.3")
x.XOpenDisplay.restype = c.c_void_p
f.XFixesGetCursorImage.restype = c.POINTER(Image)
i = f.XFixesGetCursorImage(c.c_void_p(x.XOpenDisplay(None))).contents
print("shown" if any(i.pixels[k] >> 24 & 255 for k in range(i.w * i.h)) else "hidden")
PY
    )" ]]
}
logical() { echo $(( ($1*120 + scale - 61) / scale )); }
for pair in '1 120' '1.25 150' '2 240' '1.5 180'; do
    read -r factor scale <<<"$pair"
    if ((scale != 120)); then settings "$factor"; fi
    n=$(((scale+119)/120))
    await has app "tile $scale $n $n $(logical 1016) $(logical 527)"
    await has app "output $(logical 1040) $(logical 660)"
    await has app "panel $(logical 1040) 12"
    await pixels "$scale"
    point $((44*scale/120)) $((36*scale/120)) tile 44 36
    await arrow shown
    point $((52*scale/120)) $((40*scale/120)) sub 12 8
    point $((132*scale/120)) $((88*scale/120)) menu 12 8
    await arrow hidden
    point $((80*scale/120-12)) $((8*scale/120-87)) panel 80 4
    await arrow hidden
    if ((scale == 120)); then
        await color 75 3 FFFF00
        await color 81 9 FFFF00
    fi
done
await color 114 6 FFFF00
await color 125 17 FFFF00
kill "$app"
wait "$app" || true
"$tmp/probe" legacy >"$tmp/legacy.log" 2>&1 &
legacy=$!
pids+=("$legacy")
await has legacy "tile 0 0 2 $(logical 1016) $(logical 527)"
await pixels 180 legacy
kill "$legacy"
wait "$legacy" || true
echo 'PASS: exact pixels, live scale, logical output, panel, popup, subsurface, input and integer fallback.'

mkfifo "$tmp/client"
exec {client}<>"$tmp/client"
"$tmp/dnd" client scaled <"$tmp/client" >"$tmp/drag.log" 2>&1 &
drag=$!
pids+=("$drag")
await has drag 'ready 677 351'
echo attach >&"$touch"
await has drag 'caps 7'
echo 'down 1 0.15 0.35' >&"$touch"
await has drag 'touch_down main 0 96 96'
echo 'motion 1 0.30 0.35' >&"$touch"
await has drag 'touch_motion 0 200 96'
echo 'up 1 0.30 0.35' >&"$touch"
echo 'arm_drag 3 text/plain scaled 1 -16 -16 normal' >&"$client"
await grep -q '^did arm_drag' "$tmp/drag.log"
"$tmp/dnd" down 162 237
await has drag 'dnd_enter main 1 3 100 100'
"$tmp/dnd" move 312 237
await has drag 'dnd_motion 200 100'
await color 290 215 FF00FF
"$tmp/dnd" up
kill "$drag"
wait "$drag" || true
echo 'PASS: scaled cursor hotspot, touch, drag coordinates and icon offset.'

if python3 -c 'import gi; gi.require_version("Gtk","4.0"); from gi.repository import Gtk' 2>/dev/null; then
    GSK_RENDERER=cairo GDK_BACKEND=wayland timeout 12 python3 - <<'PY'
import gi
gi.require_version("Gtk","4.0")
from gi.repository import Gtk, GLib
w = Gtk.Window(decorated=False)
w.set_child(Gtk.Label(label="Scaled"))
loop = GLib.MainLoop()
def painted(clock):
    surface = w.get_surface()
    if surface and surface.get_width() == 677 and surface.get_height() == 351:
        assert surface.get_scale() == 1.5
        loop.quit()
w.present()
w.get_frame_clock().connect("after-paint", painted)
loop.run()
print("PASS: GTK4 at 150%")
PY
fi

# A native SDL app draws its sidebar at 1.5x and then 2x in the same tile.
accent() { color "$1" "$2" FF617B; }
SDL_VIDEO_DRIVER=wayland "${VAMPIRE:-$root/vampire}" settings 2>"$tmp/settings.log" &
settings_pid=$!
pids+=("$settings_pid")
await accent 25 175
settings 2
await accent 29 204
if accent 29 195; then exit 1; fi
"$tmp/dnd" down 132 259
"$tmp/dnd" up
await accent 29 259
kill "$settings_pid"
wait "$settings_pid" || true
echo 'PASS: Settings repainted at native density.'

nested=$(sed -n 's/^DISPLAY=//p' "$tmp/server.log")
if [[ $nested =~ ^:[0-9]+$ && $nested != "$DISPLAY" ]] && command -v xprop >/dev/null; then
    dpi() { DISPLAY=$nested xprop -root RESOURCE_MANAGER | grep -q "Xft.dpi.*$1"; }
    await dpi 192
    settings 1.25
    await dpi 120
    echo 'PASS: Xft.dpi follows the live scale.'
fi
