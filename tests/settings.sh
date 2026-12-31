#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
bin=${VAMPIRE_BIN:-$root/vampire}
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
        if [[ -f $tmp/home/.config/vampire/vampire.toml ]]; then
            echo "--- vampire.toml" >&2
            cat "$tmp/home/.config/vampire/vampire.toml" >&2
        fi
    fi
    for ((i = ${#pids[@]} - 1; i >= 0; i--)); do
        kill "${pids[i]}" 2>/dev/null || true
        wait "${pids[i]}" 2>/dev/null || true
    done
    rm -rf -- "$tmp"
}
trap cleanup EXIT

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
unset XDG_CONFIG_HOME XDG_CONFIG_DIRS XDG_DATA_HOME XDG_CACHE_HOME XDG_STATE_HOME XDG_PICTURES_DIR
export XDG_RUNTIME_DIR=$tmp
export HOME=$tmp/home
mkdir -p "$HOME/.config/vampire" "$HOME/Pictures"

python3 - "$HOME/Pictures/wall.bmp" <<'PY'
import struct, sys
w, h = 64, 48
row = bytes([0x90, 0x40, 0xC0] * (w * h))
hdr = struct.pack('<2sIHHI', b'BM', 54 + len(row), 0, 0, 54)
dib = struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, 0, len(row), 2835, 2835, 0, 0)
open(sys.argv[1], 'wb').write(hdr + dib + row)
PY

cat > "$HOME/.config/vampire/vampire.toml" <<'EOF'
# Hand-written settings

[theme]
accent = "#ff617b" # my accent

[custom]
keep = "yes"
EOF

await() {
    local what=$1
    shift
    for _ in {1..200}; do
        if "$@"; then return; fi
        sleep 0.03
    done
    echo "FAIL: timed out waiting for $what" >&2
    exit 1
}

Xvfb -displayfd 3 -screen 0 1280x900x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

SDL_VIDEO_DRIVER=x11 "$bin" --serve 2>"$tmp/server.log" &
pids+=("$!")
srv_pid=$!
await 'vampire --serve socket' grep -q "WAYLAND_DISPLAY=vampire-$srv_pid" "$tmp/server.log"

SDL_VIDEO_DRIVER=x11 "$bin" settings 2>"$tmp/settings.log" &
pids+=("$!")
app_pid=$!

python3 - "$HOME" "$app_pid" "$bin" "$tmp/vampire-$srv_pid.sock" <<'PY'
import os, re, subprocess, sys, time
from ctypes import *

home = sys.argv[1]
app_pid = int(sys.argv[2])
vampire, sock = sys.argv[3:]
cfg_path = os.path.join(home, '.config', 'vampire', 'vampire.toml')
wall_path = os.path.join(home, 'Pictures', 'wall.bmp')

x = CDLL('libX11.so.6')
t = CDLL('libXtst.so.6')
x.XOpenDisplay.restype = c_void_p
x.XGetImage.restype = c_void_p
x.XGetPixel.restype = c_ulong
d = c_void_p(x.XOpenDisplay(None))
assert d

def find_win(name):
    found = look_for(name)
    while True:
        time.sleep(0.3)
        again = look_for(name)
        if again == found:
            return found
        found = again

def look_for(name, min_w=480, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        out = subprocess.run(['xwininfo', '-root', '-tree'], capture_output=True).stdout.decode()
        for m in re.finditer(r'(0x[0-9a-fA-F]+)\s+"%s":[^\n]*?(\d+)x(\d+)\+' % re.escape(name), out):
            wid = int(m.group(1), 16)
            w = int(m.group(2))
            if w < min_w:
                continue
            try:
                info = subprocess.check_output(['xwininfo', '-id', str(wid)], stderr=subprocess.DEVNULL).decode()
            except subprocess.CalledProcessError:
                continue
            if 'Map State: IsViewable' in info:
                return wid
        time.sleep(0.05)
    raise RuntimeError(f"window {name!r} did not appear")

vamp_win = find_win('Vampire')
set_win = find_win('Settings')

x.XMoveWindow(d, vamp_win, 0, 0)
x.XMoveWindow(d, set_win, 180, 120)
x.XRaiseWindow(d, set_win)
x.XSetInputFocus(d, set_win, 2, 0)
x.XSync(d, 0)
time.sleep(0.35)

def win_origin(wid):
    info = subprocess.check_output(['xwininfo', '-id', str(wid)]).decode()
    ox, oy = (int(v) for v in re.findall(r'Absolute.*?(-?\d+)\n', info))
    return ox, oy

def read_pixel(wid, px, py):
    img = x.XGetImage(d, wid, px, py, 1, 1, 0xFFFFFFFF, 2)
    assert img, "XGetImage failed"
    pix = x.XGetPixel(c_void_p(img), 0, 0) & 0xFFFFFF
    x.XDestroyImage(c_void_p(img))
    return pix

def until(what, check, seconds=15):
    end = time.monotonic() + seconds
    while not check():
        assert time.monotonic() < end, f"timed out waiting for {what}:\n{open(cfg_path).read()}"
        time.sleep(0.03)

def saved(text):
    until(f"{text!r} in vampire.toml", lambda: text in open(cfg_path).read())

def holds(wid, colour, left, top, wide, tall):
    img = c_void_p(x.XGetImage(d, wid, left, top, wide, tall, 0xFFFFFFFF, 2))
    found = any(x.XGetPixel(img, i, j) & 0xFFFFFF == colour for i in range(wide) for j in range(0, tall, 4))
    x.XDestroyImage(img)
    return found

# The accent is only on what you are typing into, so the launcher is where the desktop shows it.
x.XRaiseWindow(d, vamp_win); x.XSync(d, 0)
subprocess.run([vampire, 'ctl', 'apps'], check=True, env=os.environ | {'VAMPIRE_SOCKET': sock})
until('the first accent', lambda: holds(vamp_win, 0xFF617B, 100, 40, 400, 200))

x.XRaiseWindow(d, set_win); x.XSetInputFocus(d, set_win, 2, 0); x.XSync(d, 0); time.sleep(0.15)
OX, OY = win_origin(set_win)

def click(px, py):
    t.XTestFakeMotionEvent(d, -1, OX + px, OY + py, 0)
    t.XTestFakeButtonEvent(d, 1, 1, 0)
    t.XTestFakeButtonEvent(d, 1, 0, 0)
    x.XSync(d, 0)
    time.sleep(0.15)

def drag(x0, y0, x1, y1, mid_check=None):
    t.XTestFakeMotionEvent(d, -1, OX + x0, OY + y0, 0)
    t.XTestFakeButtonEvent(d, 1, 1, 0)
    x.XSync(d, 0)
    time.sleep(0.08)
    t.XTestFakeMotionEvent(d, -1, OX + x1, OY + y1, 0)
    x.XSync(d, 0)
    time.sleep(0.08)
    if mid_check:
        mid_check()
    t.XTestFakeButtonEvent(d, 1, 0, 0)
    x.XSync(d, 0)
    time.sleep(0.15)

def wheel_down(px, py, steps=6):
    t.XTestFakeMotionEvent(d, -1, OX + px, OY + py, 0)
    for _ in range(steps):
        t.XTestFakeButtonEvent(d, 5, 1, 0)
        t.XTestFakeButtonEvent(d, 5, 0, 0)
        x.XSync(d, 0)
        time.sleep(0.04)
    time.sleep(0.25)

def send_chord(mod_ks, key_ks):
    mc = x.XKeysymToKeycode(d, mod_ks)
    kc = x.XKeysymToKeycode(d, key_ks)
    assert mc and kc
    t.XTestFakeKeyEvent(d, mc, 1, 0)
    t.XTestFakeKeyEvent(d, kc, 1, 0)
    t.XTestFakeKeyEvent(d, kc, 0, 0)
    t.XTestFakeKeyEvent(d, mc, 0, 0)
    x.XSync(d, 0)
    time.sleep(0.2)

until('the accent swatch', lambda: read_pixel(set_win, 695, 319) == 0xFF617B)
until('violet', lambda: read_pixel(set_win, 741, 319) == 0x9B7BF0)
click(741, 319)
saved('"violet"')

click(820, 355)
until('the thumbnail', lambda: read_pixel(set_win, 741, 156) == 0xC04090)
click(741, 156)
saved('wallpaper =')
click(28, 27)

def assert_not_written_yet():
    txt = open(cfg_path).read()
    assert 'gap =' not in txt, f"slider wrote before release:\n{txt}"
drag(685, 427, 790, 427, mid_check=assert_not_written_yet)
saved('gap = 32')

click(80, 256)
click(540, 182)
send_chord(0xFFEB, ord('t'))
saved('"Mod+T"')

got = open(cfg_path).read()
expected = (
    "# Hand-written settings\n"
    "\n"
    "[theme]\n"
    "accent = \"violet\" # my accent\n"
    f"wallpaper = \"{wall_path}\"\n"
    "\n"
    "[custom]\n"
    "keep = \"yes\"\n"
    "\n"
    "[layout]\n"
    "gap = 32\n"
    "\n"
    "[keys]\n"
    "\"Mod+Return\" = \"none\"\n"
    "\"Mod+T\" = \"terminal\"\n"
)
assert got == expected, f"vampire.toml mismatch!\n--- expected ---\n{expected!r}\n--- got ---\n{got!r}"
print("PASS: vampire.toml matches exact expected text after colour, wallpaper, slider and shortcut edits.")

x.XRaiseWindow(d, vamp_win)
x.XSync(d, 0)
deadline = time.monotonic() + 3.5
picked = False
while time.monotonic() < deadline:
    if holds(vamp_win, 0x9B7BF0, 100, 40, 400, 200):
        picked = True
        break
    time.sleep(0.1)
assert picked, f"vampire --serve did not reload accent colour"
print("PASS: running vampire --serve reloaded the configuration and painted the violet accent.")

x.XRaiseWindow(d, set_win); x.XSetInputFocus(d, set_win, 2, 0); x.XSync(d, 0)
for gone in ('"Mod+T"', 'gap = 32', 'wallpaper =', 'violet'):
    send_chord(0xFFE3, ord('z'))
    until(f"undo of {gone!r}", lambda: gone not in open(cfg_path).read())
first = open(cfg_path).read()
assert first == '# Hand-written settings\n\n[theme]\naccent = "#ff617b" # my accent\n\n[custom]\nkeep = "yes"\n', first
print("PASS: undo goes all the way back.")

click(80, 76)
until('the Light card', lambda: read_pixel(set_win, 620, 200) == 0xFCFCFD)
click(690, 160)
saved('appearance = "light"')
assert 'accent = "#ff617b"' in open(cfg_path).read(), open(cfg_path).read()
click(376, 160)
saved('appearance = "dark"')
assert 'accent = "#ff617b"' in open(cfg_path).read(), open(cfg_path).read()
for gone in ('appearance = "dark"', 'appearance = "light"'):
    send_chord(0xFFE3, ord('z'))
    until(f"undo of {gone!r}", lambda: gone not in open(cfg_path).read())
assert open(cfg_path).read() == '# Hand-written settings\n\n[theme]\naccent = "#ff617b" # my accent\n\n[custom]\nkeep = "yes"\n', open(cfg_path).read()
print("PASS: Dark/Light cards switch base palette while preserving accent, and undo restores cleanly.")

open(cfg_path, 'a').write('\n[session]\nautostart = ["true one", "true two"]\n')
x.XSetInputFocus(d, vamp_win, 2, 0); x.XSync(d, 0); time.sleep(0.2)
x.XSetInputFocus(d, set_win, 2, 0); x.XSync(d, 0); time.sleep(0.2)
click(80, 292)
until('both startup commands', lambda: holds(set_win, 0x9C9CA0, 820, 290, 20, 20))
click(830, 264)
saved('autostart = ["true two"]')
click(80, 148)
time.sleep(0.2)
os.kill(app_pid, 0)
assert subprocess.run(['xwininfo', '-id', str(set_win)], capture_output=True).returncode == 0, 'Settings died'
print("PASS: a startup command is removed and Settings carries on.")
PY
