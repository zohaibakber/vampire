#!/usr/bin/env bash
# Drag and drop in `vampire files`, on a private Xvfb: inside one window under X11 and under
# `vampire --serve`, between two windows, and out to and in from other apps.
# Run after `make build`. VAMPIRE=path overrides the binary under test.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
xvfb=
cleanup() {
    if [[ -n $xvfb ]]; then
        kill "$xvfb" 2>/dev/null || true
        wait "$xvfb" 2>/dev/null || true
    fi
    rm -rf -- "$tmp"
}
trap cleanup EXIT

protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)
for pair in "xdg-shell $protocols/stable/xdg-shell/xdg-shell.xml" \
    "wlr-layer-shell $root/native/protocols/wlr-layer-shell-unstable-v1.xml"; do
    read -r name xml <<<"$pair"
    wayland-scanner client-header "$xml" "$tmp/$name-client.h"
    wayland-scanner private-code "$xml" "$tmp/$name.c"
done
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp" \
    "$root/tests/dnd_probe.c" "$tmp/xdg-shell.c" "$tmp/wlr-layer-shell.c" -o "$tmp/probe" "${libs[@]}"
read -ra sdl <<<"$(pkg-config --cflags sdl3)"
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -shared -fPIC "${sdl[@]}" \
    "$root/tests/touch_inject.c" -o "$tmp/touch_inject.so" -ldl -lpthread
mkfifo "$tmp/touch.fifo"

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
Xvfb -displayfd 3 -screen 0 1600x1000x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
xvfb=$!
for _ in {1..250}; do
    [[ -s $tmp/display ]] && break
    sleep 0.02
done
DISPLAY=:$(<"$tmp/display")
export DISPLAY

python3 -I "$root/tests/files_drag.py" "${VAMPIRE:-$root/vampire}" "$tmp"
