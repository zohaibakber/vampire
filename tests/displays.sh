#!/usr/bin/env bash
# Several displays end to end: placement, hotplug, lock, lid and settings. A private Xvfb holds one
# window for each display that VAMPIRE_TEST_DISPLAYS lists, side by side as on the desktop.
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
generate "$root/native/protocols/wlr-layer-shell-unstable-v1.xml" wlr-layer-shell
cflags=(-std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp")
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc "${cflags[@]}" "$root/tests/displays_probe.c" "$tmp/xdg-shell.c" "$tmp/xdg-output.c" "$tmp/layer.c" \
    -o "$tmp/probe" "${libs[@]}"
cc "${cflags[@]}" "$root/tests/dnd_probe.c" "$tmp/xdg-shell.c" "$tmp/wlr-layer-shell.c" -o "$tmp/dnd" "${libs[@]}"
cc "${cflags[@]}" "$root/tests/input_probe.c" "$tmp/xdg-shell.c" -o "$tmp/xtest" "${libs[@]}"
read -ra sdl_cflags <<<"$(pkg-config --cflags sdl3)"
cc "${cflags[@]}" -shared -fPIC "${sdl_cflags[@]}" "$root/tests/touch_inject.c" -o "$tmp/inject.so" -ldl -lpthread

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp XDG_CONFIG_HOME=$tmp/config XDG_STATE_HOME=$tmp/state
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
mkdir -p "$XDG_CONFIG_HOME/vampire"
settings() { # extra lines
    printf '[theme]\nwallpaper = "none"\n[apps]\nlauncher = "builtin"\n%b' "${1:-}" >"$XDG_CONFIG_HOME/vampire/vampire.toml"
}
settings
plug() { # one line for each display
    printf '%s\n' "$@" >"$tmp/displays.new"
    mv "$tmp/displays.new" "$tmp/displays"
}
laptop='eDP-1 1280x800 290x180'
monitor='HDMI-A-1 1920x1080 520x290'
third='DP-1 1280x720'

await() { # description, command...
    local what=$1
    shift
    for _ in {1..250}; do
        if "$@"; then return; fi
        sleep 0.02
    done
    echo "FAIL: timed out waiting for $what" >&2
    exit 1
}
has() { grep -Eqx -- "$2" "$tmp/$1.log" 2>/dev/null; }
count() { grep -Ecx -- "$2" "$tmp/$1.log" || true; }
seen() { (($(count "$1" "$2") >= $3)); } # log, line, times
last() { [[ $(grep -E "^$2" "$tmp/$1.log" | tail -n 1) == "$3" ]]; } # log, kind, line
# The display at x on the desktop is at x on the X screen.
pixel() { import -window root -crop "1x1+$1+$2" -depth 8 txt:- | grep -o '#[0-9A-F]\{6\}'; }
is_pixel() { [[ $(pixel "$1" "$2") == "$3" ]]; }
uncovered() { ! is_pixel "$1" "$2" "$covered"; }
red='#C00000' green='#00C000' blue='#0000C0' yellow='#C0C000' covered='#110F15'

Xvfb -displayfd 3 -screen 0 4480x1080x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

plug "$laptop" "$monitor"
vampire=${VAMPIRE:-$root/vampire}
mkfifo "$tmp/input"
exec {input}<>"$tmp/input"
inject() { printf '%s\n' "$1" >&"$input"; }
VAMPIRE_TOUCH_FIFO=$tmp/input LD_PRELOAD=$tmp/inject.so VAMPIRE_TEST_DISPLAYS=$tmp/displays SDL_VIDEO_DRIVER=x11 "$vampire" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
socket=vampire-$server
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"
ctl() { VAMPIRE_SOCKET=$tmp/$socket.sock "$vampire" ctl "$@"; }
client() { # log, probe arguments...
    local log=$1
    shift
    WAYLAND_DISPLAY=$socket "$tmp/probe" "$@" >"$tmp/$log.log" 2>&1 &
    pids+=("$!")
}

client a window a c00000
await 'the laptop as an output' has a 'output eDP-1 0,0 1280x800@60000 290x180 eDP-1'
await 'the monitor beside it' has a 'output HDMI-A-1 1280,0 1920x1080@60000 520x290 HDMI-A-1'
await 'its place in xdg-output' has a 'logical HDMI-A-1 1280,0 1920x1080'
await 'the first window on the primary display' has a 'enter eDP-1'
await 'the first window on screen' is_pixel 640 400 "$red"

ctl 'workspace 2'
client b window b 00c000
await 'a window on the second display' has b 'enter HDMI-A-1'
await 'it on screen there' is_pixel 2240 540 "$green"
is_pixel 640 400 "$red" || { echo 'FAIL: the first display lost its window' >&2; exit 1; }
await 'its focus' last b kbd 'kbd in'
ctl 'workspace 1'
await 'choosing a shown workspace focuses its display' last a kbd 'kbd in'
ctl 'workspace 2'
await 'the second display again' last b kbd 'kbd in'
"$tmp/probe" click 640 400
await 'a click moves focus to its display' last a kbd 'kbd in'
ctl 'workspace 2'
! has a 'enter HDMI-A-1' && ! has b 'enter eDP-1' || { echo 'FAIL: a window entered both displays' >&2; exit 1; }
echo 'PASS: each display shows its own workspace.'

# Something dragged from a window on one display to a window on the other.
dragger() { # log, command for it
    mkfifo "$tmp/$1.in"
    WAYLAND_DISPLAY=$socket "$tmp/dnd" client "$1" <"$tmp/$1.in" >"$tmp/$1.log" 2>&1 &
    pids+=("$!")
    exec {fd}<>"$tmp/$1.in"
    await "$1 to open" has "$1" 'ready [0-9]+ [0-9]+'
    printf '%s\n' "$2" >&"$fd"
    await "$1 to listen" has "$1" 'did .*'
}
dragger dst 'target_mode accept 3 1 text/plain'
dst=${pids[-1]}
ctl 'workspace 1'
dragger src 'arm_drag 3 text/plain across 1 -10 -10 normal'
src=${pids[-1]}
inject 'point 950 400'
inject press
await 'the drag to start' has src 'drag_started'
await 'its icon under the pointer' is_pixel 945 395 '#FF00FF'
inject 'point 2720 540'
await 'the drag over a window of the other display' has dst 'dnd_enter main 1 3 .*'
await 'the icon there' is_pixel 2715 535 '#FF00FF'
is_pixel 945 395 '#FF00FF' && { echo 'FAIL: the icon stayed behind' >&2; exit 1; }
inject release
await 'the data' has dst 'dnd_received text/plain across'
await 'the drag to end' has src 'src_finished'
kill "$src" "$dst"
await 'the tiles back on the laptop' is_pixel 950 400 "$red"
await 'the tiles back on the monitor' is_pixel 2720 540 "$green"
ctl 'workspace 2'
await 'focus on the second display' last b kbd 'kbd in'
inject 'down 1 0.5 0.5'
inject 'up 1 0.5 0.5'
await 'a tap moving focus to its display' last a kbd 'kbd in'
ctl 'workspace 2'
await 'focus on the second display again' last b kbd 'kbd in'
echo 'PASS: a drag crosses from one display to another.'

client bar bar 0000c0 eDP-1
await 'a bar on the display it asked for' has bar 'configure 1280x20'
await 'the bar on that display' is_pixel 640 790 "$blue"
is_pixel 2240 1070 "$blue" && { echo 'FAIL: the bar is on the focused display too' >&2; exit 1; }

client full window full c0c000 fullscreen
await 'fullscreen on its own display' has full 'configure 1920x1080 fullscreen'
await 'it covering that display' is_pixel 1290 10 "$yellow"
is_pixel 640 400 "$red" || { echo 'FAIL: fullscreen spread to another display' >&2; exit 1; }
kill "${pids[-1]}"
await 'the tiles back' is_pixel 2240 540 "$green"
echo 'PASS: layer surfaces and fullscreen stay on their display.'

plug "$laptop"
await 'the monitor removed' has b 'gone HDMI-A-1'
await 'the window told it left' has b 'leave HDMI-A-1'
await 'the window on the remaining display' has b 'enter eDP-1'
await 'its workspace shown there' is_pixel 640 400 "$green"
await 'focus kept' last b kbd 'kbd in'
plug "$laptop" "$monitor"
await 'the workspace back on the monitor' seen b 'enter HDMI-A-1' 2
await 'it on screen there again' is_pixel 2240 540 "$green"
await 'the laptop showing its own again' is_pixel 640 400 "$red"
await 'focus still on the window' last b kbd 'kbd in'
echo 'PASS: unplugging and plugging back keep windows and focus.'

client monitorbar bar 0000c0 HDMI-A-1
await 'a bar on the monitor' has monitorbar 'configure 1920x20'
plug "$laptop"
await 'its bar closed with the display' has monitorbar 'closed'
plug "$laptop" "$monitor"
await 'the monitor again' is_pixel 2240 540 "$green"

ctl lock
await 'the laptop covered' is_pixel 640 400 "$covered"
await 'the monitor covered' is_pixel 2240 540 "$covered"
await 'no client focused' last b kbd 'kbd out'
plug "$laptop" "$monitor" "$third"
await 'a window for the new display' xwininfo -name DP-1
await 'the new display covered' is_pixel 3840 360 "$covered"
! uncovered 3416 10 || { echo 'FAIL: the new display shows its bar while locked' >&2; exit 1; }
for at in '640 400' '2240 540' '3840 360' '640 790' '2240 1070'; do
    read -r x y <<<"$at"
    is_pixel "$x" "$y" "$covered" || { echo "FAIL: something shows through the lock at $at" >&2; exit 1; }
done
! has b 'enter DP-1' || { echo 'FAIL: a window moved while locked' >&2; exit 1; }
"$tmp/xtest" key Return
await 'the desktop back' is_pixel 640 400 "$red"
# The chip of its workspace in the bar, where the cover is bare.
await 'the new display showing a workspace' uncovered 3416 10
echo 'PASS: every display is covered while locked, one plugged in then too.'

plug ''
sleep 1.3
kill -0 "$server" || { echo 'FAIL: left with no display' >&2; exit 1; }
plug 'DP-2 1024x768'
await 'a display after none' has b 'enter DP-2'
await 'the focused window on it' is_pixel 512 400 "$green"
await 'focus with it' last b kbd 'kbd in'
echo 'PASS: losing every display is survived.'

plug "$laptop" "$monitor" 'lid closed'
await 'the laptop off with its lid shut' last b enter 'enter HDMI-A-1'
await 'the monitor alone at the left' has b 'output HDMI-A-1 0,0 1920x1080@60000 520x290 HDMI-A-1'
await 'the window on it' is_pixel 960 540 "$green"
plug "$laptop" "$monitor"
await 'the laptop back' has b 'output HDMI-A-1 1280,0 1920x1080@60000 520x290 HDMI-A-1'
settings '[display.HDMI-A-1]\norder = 1\n'
await 'the order from the settings' has b 'logical eDP-1 1920,0 1280x800'
settings '[display.eDP-1]\noff = true\n'
await 'a display turned off in the settings' seen b 'gone eDP-1' 2
kill -0 "$server"
echo 'PASS: lid and settings choose and order the displays.'

# One that cannot be driven, here for its size, is left out and the others close the gap.
settings
plug "$laptop" 'DP-3 99999x720' "$monitor"
await 'the refusal' grep -q 'cannot drive DP-3' "$tmp/server.log"
client w window w c000c0
await 'the outputs without it' has w 'output HDMI-A-1 1280,0 1920x1080@60000 520x290 HDMI-A-1'
! grep -q DP-3 "$tmp/w.log" || { echo 'FAIL: clients heard of a display that is dark' >&2; exit 1; }
plug "$laptop" 'DP-3 99999x720' 'DP-3 1024x768' "$monitor"
await 'its other mode' has w 'output DP-3 1280,0 1024x768@.*'
plug "$laptop" "$monitor"
echo 'PASS: a display that cannot be driven is left out, after its other modes were tried.'
