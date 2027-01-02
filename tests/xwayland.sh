#!/usr/bin/env bash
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

xml=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
wayland-scanner client-header "$xml" "$tmp/xdg-shell-client.h"
wayland-scanner private-code "$xml" "$tmp/xdg-shell.c"
cflags=(-std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp")
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc "${cflags[@]}" "$root/tests/input_probe.c" "$tmp/xdg-shell.c" -o "$tmp/xtest" "${libs[@]}"

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp
export HOME=$tmp DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
export XDG_DATA_HOME=$tmp/data
mkdir -p "$XDG_DATA_HOME/applications"
magick -size 32x32 xc:'#A234E0' "$tmp/test icon.png"
cat >"$XDG_DATA_HOME/applications/otherwise-unrelated.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Tile test
Exec=true
StartupWMClass=testclass
Icon=$tmp/test icon.png
EOF
cat >"$tmp/bus.conf" <<EOF
<busconfig><type>session</type><listen>unix:path=$tmp/bus</listen><policy context="default"><allow own="*"/><allow send_destination="*"/><allow receive_sender="*"/></policy></busconfig>
EOF
dbus-daemon --config-file="$tmp/bus.conf" --nofork --print-address=3 3>"$tmp/address" &
pids+=("$!")
while ! test -s "$tmp/address"; do sleep .02; done
export DBUS_SESSION_BUS_ADDRESS=$(<"$tmp/address")

await() {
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
seen() { (($(count "$1" "$2") >= $3)); }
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

export WAYLAND_DISPLAY=$socket
nested=$(sed -n 's/^DISPLAY=//p' "$tmp/server.log")
[[ $nested =~ ^:[0-9]+$ && $nested != "$DISPLAY" ]]
await "control socket" test -S "$tmp/$socket.sock"
VAMPIRE_SOCKET="$tmp/$socket.sock" "${VAMPIRE:-$root/vampire}" ctl run "printenv DISPLAY >$tmp/child-display"
await "nested DISPLAY" grep -qx "$nested" "$tmp/child-display"
if pgrep -P "$server" -x Xwayland; then exit 1; fi
read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"
cc -Wall -Werror "$root/tests/xwayland_probe.c" -lxcb -o "$tmp/probe"
start() {
    DISPLAY=$nested "$tmp/probe" >"$tmp/$1.log" 2>&1 &
    app=$!
    pids+=("$app")
    await "$1 tile" has "$1" 'tile 8 38 1024 614'
}
start one
xp=$(pgrep -P "$server" -x Xwayland)
await 'X window' is_pixel 20 100 '#00A000'
await 'the installed icon for the X11 class' is_pixel 228 12 '#A234E0'
await 'focus on the first window' has one focus
"$tmp/xtest" key a
await keyboard has one 'key 38'
"$tmp/xtest" key c
await 'title update key' has one 'key 54'
await 'client fills the top of the tile' is_pixel 20 54 '#00A000'
if [[ ${IDLE:-0} == 1 ]]; then
    ticks() { awk '{print $14+$15}' "/proc/$server/stat"; }
    sleep 1
    before=$(ticks)
    sleep 10
    echo "Idle ticks: $(( $(ticks) - before ))"
fi
"$tmp/xtest" click 108 88
await pointer has one 'button 100 50'
await menu is_pixel 128 98 '#0033FF'
if [[ -n ${SCREENSHOT:-} ]]; then import -window Vampire "$SCREENSHOT"; fi
"$tmp/xtest" click 141 121
await 'menu click' has one 'menu 13 23'
DISPLAY=$nested "$tmp/probe" interrupt >"$tmp/partial.log" &
partial=$!
pids+=("$partial")
await 'first clipboard chunk' has partial partial
kill -KILL "$partial"
wait "$partial" 2>/dev/null || true
DISPLAY=$nested "$tmp/probe" copy >"$tmp/copy.log" &
copy=$!
pids+=("$copy")
await 'X selection' has copy sent
python -c 'import sys;sys.stdout.write("X"*131072)' >"$tmp/expected"
timeout 3 wl-paste -n >"$tmp/out"
cmp "$tmp/expected" "$tmp/out"
tr X W <"$tmp/expected" >"$tmp/input"
wl-copy --foreground --type 'text/plain;charset=utf-8' <"$tmp/input" &
pids+=("$!")
selected() { timeout 1 wl-paste -n 2>/dev/null | cmp -s "$tmp/input" -; }
await 'Wayland copy' selected
DISPLAY=$nested timeout 4 "$tmp/probe" paste >"$tmp/out"
cmp "$tmp/input" "$tmp/out"
"$tmp/xtest" click 1005 53
await 'former close button belongs to the client' has one 'button 997 15'
VAMPIRE_SOCKET="$tmp/$socket.sock" "${VAMPIRE:-$root/vampire}" ctl close
await close has one closed
start two
kill -KILL "$app"
wait "$app" 2>/dev/null || true
start three
kill -KILL "$xp"
wait "$app" 2>/dev/null || true
start four
[[ $(pgrep -P "$server" -x Xwayland) != "$xp" ]]
DISPLAY=$nested "$tmp/probe" >"$tmp/five.log" 2>&1 &
pids+=("$!")
await 'left tile' has four 'tile 8 38 508 614'
await 'right tile' has five 'tile 524 38 508 614'
await 'focus on the new window' has five focus
"$tmp/xtest" key b
await fullscreen has five 'tile 0 0 1040 660'
"$tmp/xtest" key b
await 'restore tile' seen five 'tile 524 38 508 614' 3
echo 'Xwayland OK'
