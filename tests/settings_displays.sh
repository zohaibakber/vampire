#!/usr/bin/env bash
# End-to-end test for the Displays page in Vampire Settings on a private Xvfb and private HOME.
# Exercises `vampire ctl displays`, drag and keyboard reordering, resolution/rate selection,
# on/off with last-display guard, hotplug while open, Escape revert and 15-second auto-revert.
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
    if grep -Eq "ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:" "$tmp/server.log" "$tmp/settings.log" 2>/dev/null; then
        tail -n 50 "$tmp/server.log" "$tmp/settings.log" >&2 || true
        status=1
    fi
    rm -rf -- "$tmp"
    exit "$status"
}
trap cleanup EXIT

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
unset XDG_CONFIG_HOME XDG_CONFIG_DIRS XDG_DATA_HOME XDG_CACHE_HOME XDG_STATE_HOME XDG_PICTURES_DIR
export XDG_RUNTIME_DIR=$tmp
export HOME=$tmp/home
mkdir -p "$HOME/.config/vampire"

cat > "$HOME/.config/vampire/vampire.toml" <<'EOF'
# Hand-written settings

[theme]
wallpaper = "none" # keep this comment

[custom]
keep = "yes"
EOF

plug() {
    printf '%s\n' "$@" > "$tmp/displays.new"
    mv "$tmp/displays.new" "$tmp/displays"
}
plug \
    'eDP-1 1280x800@60 290x180' \
    'eDP-1 1024x768@60' \
    'HDMI-A-1 1920x1080@144 520x290' \
    'HDMI-A-1 1920x1080@60' \
    'HDMI-A-1 1280x720@60'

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

Xvfb -displayfd 3 -screen 0 4480x1080x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

VAMPIRE_TEST_DISPLAYS=$tmp/displays SDL_VIDEO_DRIVER=x11 "$bin" --serve 2>"$tmp/server.log" &
srv_pid=$!
pids+=("$srv_pid")
await 'vampire --serve socket' grep -q "WAYLAND_DISPLAY=vampire-$srv_pid" "$tmp/server.log"
export VAMPIRE_SOCKET=$tmp/vampire-$srv_pid.sock

# Verify `vampire ctl displays` reports names, physical sizes, positions, modes and primary.
initial=$("$bin" ctl displays)
grep -q $'^display\teDP-1\ton\tprimary\t0,0\t1280x800@60000\t290x180\teDP-1$' <<<"$initial"
grep -q $'^display\tHDMI-A-1\ton\t-\t1280,0\t1920x1080@143999\t520x290\tHDMI-A-1$' <<<"$initial"
grep -q $'^modes\t1920x1080@143999\\*\t1920x1080@60000\t1280x720@60000$' <<<"$initial"
echo 'PASS: vampire ctl displays reports plugged displays, modes, sizes and primary.'

SDL_VIDEO_DRIVER=x11 "$bin" settings displays 2>"$tmp/settings.log" &
app_pid=$!
pids+=("$app_pid")

python3 - "$bin" "$HOME" "$tmp/displays" "$app_pid" <<'PY'
import os, re, subprocess, sys, time
from ctypes import *

bin_path, home, displays_file, app_pid = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
cfg_path = os.path.join(home, '.config', 'vampire', 'vampire.toml')

x = CDLL('libX11.so.6')
t = CDLL('libXtst.so.6')
x.XOpenDisplay.restype = c_void_p
x.XGetImage.restype = c_void_p
x.XGetPixel.restype = c_ulong
d = c_void_p(x.XOpenDisplay(None))
assert d

def look_for(name, min_w=480, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        out = subprocess.run(['xwininfo', '-root', '-tree'], capture_output=True).stdout.decode()
        for m in re.finditer(r'(0x[0-9a-fA-F]+)\s+"%s":[^\n]*?(\d+)x(\d+)\+' % re.escape(name), out):
            wid, w = int(m.group(1), 16), int(m.group(2))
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

def find_win(name):
    found = look_for(name)
    while True:
        time.sleep(0.3)
        again = look_for(name)
        if again == found:
            return found
        found = again

set_win = find_win('Settings')
x.XMoveWindow(d, set_win, 180, 120)
x.XRaiseWindow(d, set_win)
x.XSetInputFocus(d, set_win, 2, 0)
x.XSync(d, 0)
time.sleep(0.4)

OX, OY = 180, 120

def ctl_displays():
    return subprocess.check_output([bin_path, 'ctl', 'displays']).decode()

def cfg_text():
    return open(cfg_path).read()

def until(what, check, seconds=10.0):
    end = time.monotonic() + seconds
    while not check():
        assert time.monotonic() < end, f"timed out waiting for {what}\n--- toml ---\n{cfg_text()}\n--- ctl ---\n{ctl_displays()}"
        time.sleep(0.05)

def focus_settings():
    x.XRaiseWindow(d, set_win)
    x.XSetInputFocus(d, set_win, 2, 0)
    x.XSync(d, 0)
    time.sleep(0.15)

def click(px, py):
    focus_settings()
    t.XTestFakeMotionEvent(d, -1, OX + px, OY + py, 0)
    t.XTestFakeButtonEvent(d, 1, 1, 0)
    t.XTestFakeButtonEvent(d, 1, 0, 0)
    x.XSync(d, 0)
    time.sleep(0.2)

def drag(x0, y0, x1, y1):
    focus_settings()
    t.XTestFakeMotionEvent(d, -1, OX + x0, OY + y0, 0)
    t.XTestFakeButtonEvent(d, 1, 1, 0)
    x.XSync(d, 0)
    time.sleep(0.08)
    for step in range(1, 6):
        mx = x0 + (x1 - x0) * step // 5
        my = y0 + (y1 - y0) * step // 5
        t.XTestFakeMotionEvent(d, -1, OX + mx, OY + my, 0)
        x.XSync(d, 0)
        time.sleep(0.03)
    t.XTestFakeButtonEvent(d, 1, 0, 0)
    x.XSync(d, 0)
    time.sleep(0.25)

def press_key(ks, shift=False):
    focus_settings()
    sc = x.XKeysymToKeycode(d, 0xFFE1)
    kc = x.XKeysymToKeycode(d, ks)
    assert kc
    if shift:
        t.XTestFakeKeyEvent(d, sc, 1, 0)
    t.XTestFakeKeyEvent(d, kc, 1, 0)
    t.XTestFakeKeyEvent(d, kc, 0, 0)
    if shift:
        t.XTestFakeKeyEvent(d, sc, 0, 0)
    x.XSync(d, 0)
    time.sleep(0.2)

# Wait for Settings to load initial displays from `vampire ctl displays`.
def read_pixel(px, py):
    img = x.XGetImage(d, set_win, px, py, 1, 1, 0xFFFFFFFF, 2)
    pix = x.XGetPixel(c_void_p(img), 0, 0) & 0xFFFFFF
    x.XDestroyImage(c_void_p(img))
    return pix

# Selected eDP-1 tile has 3px accent top bar (#ff617b) around x=410, y=68.
until('initial displays painted', lambda: read_pixel(410, 68) == 0xFF617B)

# 1. Drag HDMI-A-1 (right tile, ~x=640, y=150) left of eDP-1 (~x=350, y=150).
drag(640, 150, 350, 150)
until('HDMI-A-1 primary in toml', lambda: '[display.HDMI-A-1]' in cfg_text() and 'order = 1' in cfg_text())
until('HDMI-A-1 primary live in compositor', lambda: 'display\tHDMI-A-1\ton\tprimary\t0,0\t' in ctl_displays() and 'display\teDP-1\ton\t-\t1920,0\t' in ctl_displays())
print('PASS: dragging reorders displays and makes the leftmost primary live.')

# Wait for Settings to poll the new arrangement so HDMI-A-1 is on the left.
time.sleep(0.6)

# 2. Keyboard reorder: click HDMI-A-1 tile (now on the left, ~x=440, y=150) to focus it, then Shift+Right.
click(440, 150)
press_key(0xFF53, shift=True)  # Shift + Right
until('eDP-1 primary again live', lambda: 'display\teDP-1\ton\tprimary\t0,0\t' in ctl_displays() and 'display\tHDMI-A-1\ton\t-\t1280,0\t' in ctl_displays())
print('PASS: keyboard reordering moves displays live.')

time.sleep(0.6)

# 3. Select HDMI-A-1 (now on the right, ~x=640, y=150), change refresh rate to 60 Hz, click Keep settings.
click(640, 150)
# Refresh rate dropdown (no Turned off strip, so y is 44px higher: around y=482, x=720).
click(720, 482)
press_key(0xFF54)  # Down to 60 Hz
press_key(0xFF0D)  # Return
until('mode 1920x1080@60 written', lambda: 'mode = "1920x1080@60"' in cfg_text())
until('compositor applied 60 Hz', lambda: 'display\tHDMI-A-1\ton\t-\t1280,0\t1920x1080@60000\t' in ctl_displays())
# Dialog "Keep these settings?": Keep settings button is at x=440..576, y=280..314 (center ~490, 295).
# Tab moves focus from Revert (default) to Keep settings, Return accepts it!
press_key(0xFF09)  # Tab
press_key(0xFF0D)  # Return
time.sleep(0.3)
assert 'mode = "1920x1080@60"' in cfg_text()
print('PASS: refresh rate change applies live and Keep settings confirms it.')

time.sleep(0.6)

# 4. Change resolution of HDMI-A-1 to 1280x720, then press Escape to revert immediately.
click(380, 482)  # Resolution dropdown
press_key(0xFF54)  # Down to 1280x720
press_key(0xFF0D)  # Return
until('mode 1280x720@60 written', lambda: 'mode = "1280x720@60"' in cfg_text())
until('compositor applied 1280x720', lambda: '1280x720@60000' in ctl_displays().splitlines()[2])
press_key(0xFF1B)  # Escape -> immediate revert
until('mode reverted to 1920x1080@60', lambda: 'mode = "1920x1080@60"' in cfg_text())
until('compositor reverted to 1920x1080@60', lambda: '1920x1080@60000' in ctl_displays().splitlines()[2])
print('PASS: Escape reverts a mode change immediately.')

time.sleep(0.6)

# 5. Turn HDMI-A-1 off, keep it off, verify last active display (eDP-1) cannot be turned off, then turn HDMI-A-1 back on.
# After Escape revert, the 38px status banner ("Reverted display settings.") is shown, so Enabled toggle is at y=433.
click(861, 433)
until('HDMI-A-1 off in toml', lambda: 'off = true' in cfg_text())
until('HDMI-A-1 off live', lambda: 'display\tHDMI-A-1\toff\t' in ctl_displays())
press_key(0xFF09)  # Tab to Keep settings
press_key(0xFF0D)  # Keep (clears status banner)
time.sleep(0.6)

# Select eDP-1 (now centered single tile around x=570, y=150) and click its disabled Enabled toggle (y=439 with Turned off strip, no banner).
click(570, 150)
time.sleep(0.2)
before_guard = cfg_text()
click(861, 439)
time.sleep(0.3)
assert cfg_text() == before_guard, f"last active display was turned off!\n{cfg_text()}"
assert 'display\teDP-1\ton\tprimary\t' in ctl_displays()
print('PASS: the last active display cannot be turned off.')

# Turn HDMI-A-1 back on by clicking its chip in the "Turned off" strip (~x=380, y=310) and flipping Enabled toggle (y=439).
click(380, 310)
time.sleep(0.2)
click(861, 439)
until('HDMI-A-1 back on live', lambda: 'display\tHDMI-A-1\ton\t' in ctl_displays())
print('PASS: a turned-off display can be selected and turned back on.')

# 6. Hotplug a third display (DP-1) and unplug it while Settings is open.
with open(displays_file + '.new', 'w') as f:
    f.write('\n'.join([
        'eDP-1 1280x800@60 290x180',
        'eDP-1 1024x768@60',
        'HDMI-A-1 1920x1080@144 520x290',
        'HDMI-A-1 1920x1080@60',
        'HDMI-A-1 1280x720@60',
        'DP-1 1280x720@60 480x270',
    ]) + '\n')
os.replace(displays_file + '.new', displays_file)
until('DP-1 plugged live', lambda: 'display\tDP-1\ton\t' in ctl_displays())
time.sleep(0.7)

with open(displays_file + '.new', 'w') as f:
    f.write('\n'.join([
        'eDP-1 1280x800@60 290x180',
        'eDP-1 1024x768@60',
        'HDMI-A-1 1920x1080@144 520x290',
        'HDMI-A-1 1920x1080@60',
        'HDMI-A-1 1280x720@60',
    ]) + '\n')
os.replace(displays_file + '.new', displays_file)
until('DP-1 unplugged live', lambda: 'display\tDP-1\t' not in ctl_displays())
time.sleep(0.7)
os.kill(app_pid, 0)
print('PASS: Settings follows displays being plugged and unplugged while open.')

# 7. Real 15-second auto-revert without an answer: change HDMI-A-1 resolution to 1280x720 and wait.
click(640, 150)  # HDMI-A-1
time.sleep(0.2)
click(380, 484)  # Resolution dropdown (no banner, no off strip)
press_key(0xFF54)  # Down to 1280x720
press_key(0xFF0D)  # Return
t0 = time.monotonic()
until('1280x720 written before timeout', lambda: 'mode = "1280x720@60"' in cfg_text())
until('1280x720 applied live', lambda: '1280x720@60000' in ctl_displays().splitlines()[2])
# Do not touch mouse or keyboard; wait for automatic revert after 15 seconds.
until('automatic revert after 15s', lambda: 'mode = "1920x1080@60"' in cfg_text(), seconds=19.0)
elapsed = time.monotonic() - t0
assert elapsed >= 14.0, f"reverted too early: {elapsed:.1f}s"
until('compositor restored 1920x1080@60 after timeout', lambda: '1920x1080@60000' in ctl_displays().splitlines()[2])
print(f'PASS: unanswered mode change reverted automatically after {elapsed:.1f}s.')

# 8. Comments and unrelated keys survived every display edit.
final = cfg_text()
assert '# Hand-written settings' in final, final
assert 'wallpaper = "none" # keep this comment' in final, final
assert '[custom]\nkeep = "yes"' in final, final
print('PASS: user comments and unrelated keys preserved in vampire.toml.')
PY
