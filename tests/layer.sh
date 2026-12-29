#!/usr/bin/env bash
# wlr-layer-shell, viewporter and hostile clients end to end:
# XTest -> private Xvfb -> Vampire -> layer_probe.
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
    rm -rf -- "$tmp"
}
trap cleanup EXIT

protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)
generate() { # xml, name
    wayland-scanner client-header "$1" "$tmp/$2-client.h"
    wayland-scanner private-code "$1" "$tmp/$2.c"
}
generate "$protocols/stable/xdg-shell/xdg-shell.xml" xdg-shell
generate "$protocols/stable/viewporter/viewporter.xml" viewporter
generate "$protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml" linux-dmabuf
generate "$root/native/protocols/wlr-layer-shell-unstable-v1.xml" layer
cflags=(-std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp")
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc "${cflags[@]}" "$root/tests/layer_probe.c" "$tmp/xdg-shell.c" "$tmp/viewporter.c" \
    "$tmp/linux-dmabuf.c" "$tmp/layer.c" -o "$tmp/layer" "${libs[@]}"
cc "${cflags[@]}" "$root/tests/input_probe.c" "$tmp/xdg-shell.c" -o "$tmp/xtest" "${libs[@]}"

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp XDG_CONFIG_HOME=$tmp/config XDG_STATE_HOME=$tmp/state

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
keyboard() { [[ $(grep '^kbd ' "$tmp/$1.log" | tail -n 1) == "kbd $2" ]]; }
pixel() {
    import -window root -crop "1x1+$((left + $1))+$((top + $2))" -depth 8 txt:- |
        grep -o '#[0-9A-F]\{6\}'
}
is_pixel() { [[ $(pixel "$1" "$2") == "$3" ]]; }

Xvfb -displayfd 3 -screen 0 1600x1100x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

SDL_VIDEO_DRIVER=x11 "${VAMPIRE:-$root/vampire}" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
socket=vampire-$server
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"

start_client() {
    WAYLAND_DISPLAY=$socket "$tmp/layer" show >"$tmp/$1.log" 2>&1 &
    client=$!
    pids+=("$client")
    await "$1 window" has "$1" 'ready app 1016 52[37]'
    await "$1 wall" has "$1" 'configure wall 1040 660'
    await "$1 bar" has "$1" 'configure bar 1040 4'
}

start_client app
read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"
await 'background layer below the windows' is_pixel 2 300 '#203040'
await 'window above the background layer' is_pixel 500 332 '#00A000'
await 'top layer above the desktop' is_pixel 500 1 '#FF00FF'
await 'keyboard on the window' keyboard app app

"$tmp/xtest" key l
await 'launcher configure' has app 'configure launcher 200 100'
await 'exclusive keyboard focus' keyboard app launcher
await 'launcher above the window, scaled by its viewport' is_pixel 422 284 '#FFFF00'
is_pixel 618 380 '#FFFF00' || { echo 'FAIL: viewport destination ignored' >&2; exit 1; }
is_pixel 415 332 '#00A000' || { echo 'FAIL: launcher too large' >&2; exit 1; }
"$tmp/xtest" key a
await 'typing reaches the launcher' has app 'key launcher 30 1'
has app 'key app 30 1' && { echo 'FAIL: the window also got the key' >&2; exit 1; }

"$tmp/xtest" click 520 332
await 'click on the launcher' has app 'button launcher 100 50'
await 'popup on a layer surface' has app 'configure menu 101 51 80 60'
await 'popup keyboard grab' keyboard app menu
await 'popup drawn' is_pixel 560 360 '#0000FF'
"$tmp/xtest" click 540 350
await 'click in the popup' has app 'button menu 19 17'

keys=$(count app 'key .*')
"$tmp/xtest" key F3 # Vampire's own overlay takes the keys, though the launcher stays on screen
"$tmp/xtest" key b
sleep 0.3
(($(count app 'key .*') == keys)) || { echo 'FAIL: a key reached a client under an overlay' >&2; exit 1; }
"$tmp/xtest" key Return # Lock
await 'no layer keyboard on the lock screen' keyboard app none
await 'locked screen hides the launcher' eval '! is_pixel 430 290 "#FFFF00"'
"$tmp/xtest" key b
sleep 0.3
(($(count app 'key .*') == keys)) || { echo 'FAIL: a locked desktop passed a key' >&2; exit 1; }
keyboard app none || { echo 'FAIL: a layer surface has focus while locked' >&2; exit 1; }
"$tmp/xtest" key Return
await 'focus back after unlock' keyboard app menu

"$tmp/xtest" click 100 300
await 'outside click closes the popup' has app 'done menu'
await 'keyboard back on the launcher' keyboard app launcher

"$tmp/xtest" key u
await 'unmap' has app 'unmapped launcher'
await 'configured again after unmap' seen app 'configure launcher 200 100' 2
await 'focused again after remap' keyboard app launcher
"$tmp/xtest" key x
await 'out-of-order destruction' has app 'destroyed launcher'
await 'keyboard back on the window' keyboard app app
await 'launcher gone' is_pixel 430 290 '#00A000'

"$tmp/xtest" key d
await 'dock configure' has app 'configure dock 300 40'
await 'on-demand surface takes the keyboard when it appears' keyboard app dock
await 'dock at the bottom edge' is_pixel 520 640 '#00FFFF'
"$tmp/xtest" click 100 300
await 'clicking a window takes it back' keyboard app app
"$tmp/xtest" click 520 640
await 'clicking the dock returns it' keyboard app dock
has app 'ready app 502 52[37]' && { echo 'FAIL: a layer surface became a window' >&2; exit 1; }

kill -KILL "$client"
wait "$client" 2>/dev/null || true
sleep 0.2
kill -0 "$server" || { echo 'FAIL: server died with its client' >&2; exit 1; }

WAYLAND_DISPLAY=$socket timeout 30 "$tmp/layer" bad >"$tmp/bad.log" 2>&1 ||
    { echo 'FAIL: hostile clients' >&2; exit 1; }
kill -0 "$server" || { echo 'FAIL: a hostile client killed the server' >&2; exit 1; }
WAYLAND_DISPLAY=$socket "$tmp/layer" damage >"$tmp/damage.log" 2>&1 &
client=$!
pids+=("$client")
await 'the changed half of a window' is_pixel 400 332 '#00FF00'
is_pixel 700 332 '#FF0000' || { echo 'FAIL: more was uploaded than the client changed' >&2; exit 1; }
kill "$client"
wait "$client" 2>/dev/null || true
start_client again
kill -0 "$server"
echo 'PASS: layer surfaces are stacked, placed, focused and dismissed; bad clients are contained.'
