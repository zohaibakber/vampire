#!/usr/bin/env bash
# xdg_popup end to end: XTest -> private Xvfb -> Vampire -> popup_probe.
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

xml=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
wayland-scanner client-header "$xml" "$tmp/xdg-shell-client.h"
wayland-scanner private-code "$xml" "$tmp/xdg-shell.c"
cflags=(-std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp")
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc "${cflags[@]}" "$root/tests/popup_probe.c" "$tmp/xdg-shell.c" -o "$tmp/popup" "${libs[@]}"
cc "${cflags[@]}" "$root/tests/input_probe.c" "$tmp/xdg-shell.c" -o "$tmp/xtest" "${libs[@]}"

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp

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
# Pixel at Vampire window coordinates. No window manager, so SDL picks the window's place.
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
    WAYLAND_DISPLAY=$socket "$tmp/popup" >"$tmp/$1.log" 2>&1 &
    client=$!
    pids+=("$client")
    await "$1 to render" has "$1" 'ready top 1016 527'
}

start_client app
read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"
# The only window's body is 1016x527 at (12,87). Its red shadow must be cropped away.
await 'cropped window at the body origin' is_pixel 12 87 '#00A000'
is_pixel 1027 613 '#00A000' || { echo 'FAIL: window geometry not cropped' >&2; exit 1; }

"$tmp/xtest" click 112 137
await 'click on the window, geometry offset applied' has app 'button top 1 110 60'
await 'popup configure' has app 'configure menu 101 51 200 100'
await 'popup frame' has app 'ready menu 200 100'
await 'keyboard focus on the popup' has app 'kbd menu'
await 'popup on screen at its geometry' is_pixel 113 138 '#0000FF'
is_pixel 108 133 '#FF0000' || { echo 'FAIL: popup shadow not drawn around it' >&2; exit 1; }

"$tmp/xtest" click 150 160
await 'click inside the popup' has app 'button menu 1 47 32'
"$tmp/xtest" key a
await 'key in the popup' has app 'key menu 30 0'

"$tmp/xtest" key n
await 'nested popup configure' has app 'configure sub 101 11 120 60'
await 'keyboard focus on the submenu' has app 'kbd sub'
await 'submenu drawn above the menu' is_pixel 220 155 '#FFFF00'
"$tmp/xtest" click 225 160
await 'click inside the submenu' has app 'button sub 1 21 21'
await 'its release' has app 'button sub 0 21 21'

buttons=$(count app 'button .*')
"$tmp/xtest" click 900 500
await 'popup_done for both' has app 'done menu'
[[ $(grep '^done' "$tmp/app.log") == $'done sub\ndone menu' ]] ||
    { echo 'FAIL: popups not dismissed topmost first' >&2; exit 1; }
await 'keyboard focus back on the window' seen app 'kbd top' 2
await 'menu gone from the screen' is_pixel 150 160 '#00A000'
(($(count app 'button .*') == buttons)) || { echo 'FAIL: outside click reached a client' >&2; exit 1; }

"$tmp/xtest" key f
await 'flipped popup' has app 'configure menu 800 51 200 100'
await 'flipped popup focus' seen app 'kbd menu' 2
"$tmp/xtest" key r
await 'reposition token' has app 'repositioned menu 7'
await 'reposition configure' has app 'configure menu 301 201 200 100'
await 'popup moved on screen' is_pixel 313 288 '#0000FF'
"$tmp/xtest" key r # no-op move; the popup must stay usable

"$tmp/xtest" key n
await 'second submenu' seen app 'ready sub 120 60' 2
"$tmp/xtest" key x
await 'out-of-order popup destruction' has app 'destroyed'
"$tmp/xtest" key a
await 'window usable afterwards' has app 'key top 30 0'
has app 'ready top 502 527' && { echo 'FAIL: a popup became a window' >&2; exit 1; }

"$tmp/xtest" click 112 137
await 'popup before the crash' seen app 'ready menu 200 100' 3
"$tmp/xtest" key n
await 'submenu before the crash' seen app 'ready sub 120 60' 3
kill -KILL "$client"
wait "$client" 2>/dev/null || true
sleep 0.2
kill -0 "$server" || { echo 'FAIL: server died with its client' >&2; exit 1; }
"$tmp/xtest" click 150 160
start_client again
"$tmp/xtest" click 112 137
await 'popup from a new client' has again 'ready menu 200 100'
kill -0 "$server"
echo 'PASS: popups are placed, drawn, focused, dismissed and survive client death.'
