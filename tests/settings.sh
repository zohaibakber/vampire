#!/usr/bin/env bash
# End-to-end test for Vampire Settings on a private display and private HOME.
# Drives colour, wallpaper, slider and shortcut edits, checks exact TOML text,
# and verifies a running `vampire --serve` reloads the change.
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

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
unset XDG_CONFIG_HOME XDG_CONFIG_DIRS XDG_DATA_HOME XDG_CACHE_HOME XDG_STATE_HOME XDG_PICTURES_DIR
export XDG_RUNTIME_DIR=$tmp
export HOME=$tmp/home
mkdir -p "$HOME/.config/vampire" "$HOME/Pictures"

# Seed a valid 64x48 BMP wallpaper in ~/Pictures.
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

python3 - "$HOME" "$app_pid" <<'PY'
import os, re, subprocess, sys, time
from ctypes import *

home = sys.argv[1]
app_pid = int(sys.argv[2])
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
    """SDL replaces its first window while it picks a renderer, so wait for one that stays."""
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
        # It fails when a window goes away while it is listing them.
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

# Keep windows apart so XTest clicks never hit the wrong window.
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

# Confirm compositor currently draws original accent (#ff617b) on active workspace underline.
# desk_button(0) is x=132..168, y=7..37, 2px accent underline at y=35..36.
x.XRaiseWindow(d, vamp_win); x.XSync(d, 0); 
until('the first accent', lambda: read_pixel(vamp_win, 145, 35) == 0xFF617B)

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

# 1. Change Accent colour using the colour picker quick swatch (#38bdf8, index 7).
# Accent swatch button is at x=666..700, y=185..217 -> click (683, 200).
until('the accent swatch', lambda: read_pixel(set_win, 683, 200) == 0xFF617B)
click(683, 200)
# Picker opens at y=224..378; quick swatches start at rx=459, sw_y=316, sw_sz=20, step=23.
# Index 7 (0x38BDF8) is at x = 459 + 7*23 + 10 = 630, y = 326.
until('the colour picker', lambda: read_pixel(set_win, 630, 326) == 0x38BDF8)
click(630, 326)
saved('#38bdf8')
# Close colour picker
click(683, 200)

# 2. Change Wallpaper by scrolling down and clicking the lazy-loaded wall.bmp thumbnail.
wheel_down(500, 400, steps=6)
# After scrolling down to bottom, wall.bmp thumbnail is the first card in the grid.
# Scroll enough to reach bottom, then click first thumbnail card at (320, 560).
until('the thumbnail', lambda: read_pixel(set_win, 320, 560) == 0xC04090)
click(320, 560)
saved('wallpaper =')

# 3. Switch to Windows page and drag the Window gap slider to 32 (writing only on release).
click(80, 100)
def assert_not_written_yet():
    txt = open(cfg_path).read()
    assert 'gap =' not in txt, f"slider wrote before release:\n{txt}"
# Window gap slider track is x=257..796, y=170; midpoint x=526 gives 32.
drag(350, 172, 526, 172, mid_check=assert_not_written_yet)
saved('gap = 32')

# 4. Switch to Shortcuts page, click Terminal row, press Super+T to bind Mod+T.
click(80, 202)
# Terminal is row 2: y = 50 + 32 + 46 + 2*38 + 19 = 223.
click(400, 223)
send_chord(0xFFEB, ord('t')) # Super_L + t
saved('"Mod+T"')

# 5. Check exact text of vampire.toml.
got = open(cfg_path).read()
expected = (
    "# Hand-written settings\n"
    "\n"
    "[theme]\n"
    "accent = \"#38bdf8\" # my accent\n"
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

# 6. Verify the running `vampire --serve` picks up the new accent colour (#38bdf8).
x.XRaiseWindow(d, vamp_win)
x.XSync(d, 0)
deadline = time.monotonic() + 3.5
picked = False
last_pix = 0
while time.monotonic() < deadline:
    last_pix = read_pixel(vamp_win, 145, 35)
    if last_pix == 0x38BDF8:
        picked = True
        break
    time.sleep(0.1)
assert picked, f"vampire --serve did not reload accent colour; pixel remained {last_pix:#06x}"
print("PASS: running vampire --serve reloaded the configuration and painted accent #38bdf8.")

# 7. Undo takes back every edit, one at a time, down to the file as it was written by hand.
x.XRaiseWindow(d, set_win); x.XSetInputFocus(d, set_win, 2, 0); x.XSync(d, 0)
for gone in ('"Mod+T"', 'gap = 32', 'wallpaper =', '#38bdf8'):
    send_chord(0xFFE3, ord('z'))  # Control_L + z
    until(f"undo of {gone!r}", lambda: gone not in open(cfg_path).read())
first = open(cfg_path).read()
assert first == '# Hand-written settings\n\n[theme]\naccent = "#ff617b" # my accent\n\n[custom]\nkeep = "yes"\n', first
print("PASS: undo goes all the way back.")

# 8. Removing the first of two startup commands leaves the other, and the app running.
open(cfg_path, 'a').write('\n[session]\nautostart = ["true one", "true two"]\n')
x.XSetInputFocus(d, vamp_win, 2, 0); x.XSync(d, 0); time.sleep(0.2)
x.XSetInputFocus(d, set_win, 2, 0); x.XSync(d, 0); time.sleep(0.2)
click(80, 236)  # Apps
until('both startup commands', lambda: read_pixel(set_win, 820, 427) == 0x231F29)
click(850, 389)  # Remove, beside the first
saved('autostart = ["true two"]')
click(80, 100)
time.sleep(0.2)
os.kill(app_pid, 0)
assert subprocess.run(['xwininfo', '-id', str(set_win)], capture_output=True).returncode == 0, 'Settings died'
print("PASS: a startup command is removed and Settings carries on.")
PY
