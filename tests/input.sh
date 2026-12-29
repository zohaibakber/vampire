#!/usr/bin/env bash
# End-to-end input routing: XTest -> private Xvfb -> Vampire -> two native clients.
# Run after `make build`. INPUT_COMPILE_ONLY=1 only builds the probe.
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
read -ra flags <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp" \
    "$root/tests/input_probe.c" "$tmp/xdg-shell.c" -o "$tmp/probe" "${flags[@]}"
[[ -z ${INPUT_COMPILE_ONLY:-} ]] || exit 0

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
focused() { [[ $(grep '^kbd ' "$tmp/$1.log" | tail -n 1) == 'kbd enter' ]]; }
only_focused() { focused "$1" && ! focused "$2"; }

Xvfb -displayfd 3 -screen 0 1040x660x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

SDL_VIDEO_DRIVER=x11 "$root/vampire" --serve 2>"$tmp/server.log" &
pids+=("$!")
socket=vampire-$!
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"

for name in left right; do
    WAYLAND_DISPLAY=$socket "$tmp/probe" client "$name" >"$tmp/$name.log" 2>&1 &
    pids+=("$!")
    await "$name to render" has "$name" 'ready [0-9]+ [0-9]+'
done
for name in left right; do
    await "$name to be tiled" has "$name" 'ready 502 527'
    await "$name keymap" has "$name" 'keymap 1 1'
done

# Client bodies start at (12,87) and (526,87) in the 1040x660 Vampire window.
"$tmp/probe" click 112 137
await 'keyboard focus on left only' only_focused left right
"$tmp/probe" key a
await 'key in left' has left 'key 30 0'

"$tmp/probe" click 606 147
await 'keyboard focus on right only' only_focused right left
"$tmp/probe" key b
await 'key in right' has right 'key 48 0'

sleep 0.3 # let any misrouted or duplicated events arrive
expect() { # client, event, expected lines
    local got
    got=$(grep "^$2 " "$tmp/$1.log" || true)
    [[ $got == "$3" ]] && return
    printf 'FAIL: %s %s events\nexpected:\n%s\ngot:\n%s\n' "$1" "$2" "$3" "$got" >&2
    exit 1
}
expect left key $'key 30 1\nkey 30 0'
expect right key $'key 48 1\nkey 48 0'
expect left button $'button 272 1 100 50\nbutton 272 0 100 50'
expect right button $'button 272 1 80 60\nbutton 272 0 80 60'
echo 'PASS: keyboard and pointer input reached only the clicked client.'

"$tmp/probe" key F3
await 'the power menu to take the keyboard' eval '! focused right'
"$tmp/probe" key Return # Lock is the first row
"$tmp/probe" key a
"$tmp/probe" key F2
"$tmp/probe" key Escape
sleep 0.3
expect left key $'key 30 1\nkey 30 0'
expect right key $'key 48 1\nkey 48 0'
focused left || focused right && { echo 'FAIL: a client has focus while locked' >&2; exit 1; }
"$tmp/probe" key Return
await 'focus back after unlock' only_focused right left
"$tmp/probe" key b
sleep 0.3
expect left key $'key 30 1\nkey 30 0'
expect right key $'key 48 1\nkey 48 0\nkey 48 1\nkey 48 0'
echo 'PASS: a locked desktop passes no input to clients and restores focus.'

