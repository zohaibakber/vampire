#!/usr/bin/env bash
set -euo pipefail
command -v weston-simple-shm >/dev/null || { echo 'Need weston-simple-shm on PATH' >&2; exit 1; }
export XDG_RUNTIME_DIR
XDG_RUNTIME_DIR=$(mktemp -d)
unset WAYLAND_SOCKET DBUS_SESSION_BUS_ADDRESS
export HOME=$XDG_RUNTIME_DIR XDG_CONFIG_HOME=$XDG_RUNTIME_DIR/config XDG_STATE_HOME=$XDG_RUNTIME_DIR/state XDG_CONFIG_DIRS=$XDG_RUNTIME_DIR
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$XDG_RUNTIME_DIR/no-bus PULSE_SERVER=unix:$XDG_RUNTIME_DIR/no-audio
SDL_VIDEO_DRIVER=dummy ./vampire --serve 2>"$XDG_RUNTIME_DIR/server.log" &
server=$!
clients=()
cleanup() {
    for pid in "${clients[@]}" "$server"; do
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    rm -rf -- "$XDG_RUNTIME_DIR"
}
trap cleanup EXIT
export WAYLAND_DISPLAY=vampire-$server
await_message() {
    for _ in {1..150}; do
        if grep -Eq "$2" "$1"; then return; fi
        sleep 0.02
    done
    tail -n 20 "$1" >&2
    exit 1
}
await_message "$XDG_RUNTIME_DIR/server.log" "WAYLAND_DISPLAY=$WAYLAND_DISPLAY"
start_client() {
    WAYLAND_DEBUG=client weston-simple-shm 2>"$1" &
    clients+=("$!")
    await_message "$1" 'wl_buffer.*release'
    await_message "$1" 'wl_callback.*done\([1-9]'
}
left="$XDG_RUNTIME_DIR/left"
right="$XDG_RUNTIME_DIR/right"
start_client "$left"
start_client "$right"
await_message "$left" 'xdg_toplevel.*configure\(502, 594,'
await_message "$right" 'xdg_toplevel.*configure\(502, 594,'
kill -KILL "${clients[0]}"
wait "${clients[0]}" 2>/dev/null || true
clients=("${clients[1]}")
await_message "$right" 'xdg_toplevel.*configure\(1016, 594,'
echo 'Two clients rendered and the survivor expanded after disconnect.'
