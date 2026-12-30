#!/usr/bin/env bash
# An app is told when each of its frames was shown, and of those that never were.
# Run after `make build`. VAMPIRE=path overrides the binary under test.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
pids=()
cleanup() {
    local status=$?
    if ((status)); then tail -n 30 "$tmp"/*.log >&2 || true; fi
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    wait 2>/dev/null || true
    rm -rf -- "$tmp"
    exit "$status"
}
trap cleanup EXIT
protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)
for xml in stable/xdg-shell/xdg-shell stable/presentation-time/presentation-time; do
    wayland-scanner client-header "$protocols/$xml.xml" "$tmp/${xml##*/}-client.h"
    wayland-scanner private-code "$protocols/$xml.xml" "$tmp/${xml##*/}.c"
done
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp" "$root/tests/present_probe.c" \
    "$tmp/xdg-shell.c" "$tmp/presentation-time.c" -o "$tmp/probe" $(pkg-config --cflags --libs wayland-client)

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp XDG_CONFIG_HOME=$tmp/config
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
await() {
    for _ in {1..250}; do
        if "$@"; then return; fi
        sleep 0.02
    done
    echo "Timed out waiting for $*" >&2
    exit 1
}
Xvfb -displayfd 3 -screen 0 1100x700x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await test -s "$tmp/display"
DISPLAY=:$(<"$tmp/display") SDL_VIDEO_DRIVER=x11 "${VAMPIRE:-$root/vampire}" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
await grep -qx "WAYLAND_DISPLAY=vampire-$server" "$tmp/server.log"
WAYLAND_DISPLAY=vampire-$server timeout 20 "$tmp/probe" 40 >"$tmp/app.log" 2>&1
grep -qx 'done shown 30 discarded 1 outputs 1' "$tmp/app.log"
grep -qx 'discarded 1' "$tmp/app.log"
# A window has no refresh to report.
grep -Eqx 'shown 0 refresh 0 flags 0' "$tmp/app.log"
echo 'PASS: each frame reports when it was shown, and the one replaced that it was not.'
