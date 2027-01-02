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

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
unset SWITCHBLADE_CONTROL_SOCK SWITCHBLADE_WAYLAND_LAYER_SHELL SWITCHBLADE_HOME
export XDG_RUNTIME_DIR=$tmp
export HOME=$tmp XDG_CONFIG_HOME=$tmp/config XDG_STATE_HOME=$tmp/state XDG_CONFIG_DIRS=$tmp
export XDG_CACHE_HOME=$tmp/cache
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio

await() {
    local what=$1
    shift
    for _ in {1..250}; do
        if "$@"; then return; fi
        sleep 0.02
    done
    echo "FAIL: timed out waiting for $what" >&2
    [[ $1 != is_pixel ]] || for x in {-16..16..4}; do echo "$(($2 + x)),$3 is $(pixel $(($2 + x)) "$3")" >&2; done
    exit 1
}
has() { grep -Eqx -- "$2" "$tmp/$1.log" 2>/dev/null; }
focused() { [[ $(grep '^kbd ' "$tmp/$1.log" | tail -n 1) == 'kbd enter' ]]; }
only_focused() { focused "$1" && ! focused "$2"; }

# Leave room for SDL to center the window after resizing it.
Xvfb -displayfd 3 -screen 0 1280x1024x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

export XDG_DATA_HOME=$tmp/data
mkdir -p "$XDG_DATA_HOME/applications" "$XDG_DATA_HOME/icons/hicolor/scalable/apps"
cat >"$XDG_DATA_HOME/applications/right.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=right
Exec=true
Icon=vampire-test-right
EOF
cat >"$XDG_DATA_HOME/icons/hicolor/scalable/apps/vampire-test-right.svg" <<'EOF'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><rect width="16" height="16" fill="#12ef34"/></svg>
EOF

# Exercise the bundled path and the command arguments without a GPU or a user session.
bundle="$tmp/Vampire's desktop"
mkdir "$bundle"
cp "$root/vampire" "$bundle/vampire"
cat >"$bundle/switchblade" <<'SH'
#!/bin/sh
[ "$SWITCHBLADE_CONTROL_SOCK" = "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY-switchblade.sock" ] || exit 1
[ "$#" = 2 ] && [ "$1" = --resident ] || exit 1
echo "$2" >>"$XDG_RUNTIME_DIR/switchblade.log"
SH
chmod +x "$bundle/switchblade"
SDL_VIDEO_DRIVER=x11 "$bundle/vampire" --serve 2>"$tmp/server.log" &
pids+=("$!")
socket=vampire-$!
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"

for name in left right; do
    WAYLAND_DISPLAY=$socket "$tmp/probe" client "$name" >"$tmp/$name.log" 2>&1 &
    pids+=("$!")
    await "$name to render" has "$name" 'ready [0-9]+ [0-9]+'
done
for name in left right; do
    await "$name to be tiled" has "$name" 'ready 508 614'
    await "$name keymap" has "$name" 'keymap 1 1'
done

"$tmp/probe" click 108 88
await 'keyboard focus on left only' only_focused left right
"$tmp/probe" key a
await 'key in left' has left 'key 30 0'

"$tmp/probe" click 604 98
await 'keyboard focus on right only' only_focused right left
"$tmp/probe" key b
await 'key in right' has right 'key 48 0'

sleep 0.3
expect() {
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
"$tmp/probe" key Return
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


read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"
pointer() {
    python3 -I - "$1" "$((left + ${2:-0}))" "$((top + ${3:-0}))" <<'PY'
import ctypes as c, sys, time
x, t = c.CDLL("libX11.so.6"), c.CDLL("libXtst.so.6")
x.XOpenDisplay.restype = c.c_void_p
d = c.c_void_p(x.XOpenDisplay(None))
assert d
if sys.argv[1] == "move":
    t.XTestFakeMotionEvent(d, -1, int(sys.argv[2]), int(sys.argv[3]), 0)
else:
    t.XTestFakeButtonEvent(d, 1, sys.argv[1] == "down", 0)
x.XSync(d, 0)
time.sleep(0.05)
PY
}
tap() { pointer move "$1" "$2"; pointer down; pointer up; }
pixel() {
    import -window root -crop "1x1+$((left + $1))+$((top + $2))" -depth 8 txt:- |
        grep -o '#[0-9A-F]\{6\}'
}
is_pixel() { [[ $(pixel "$1" "$2") == "$3" ]]; }
differs() { ! is_pixel "$1" "$2" "$3"; }
count() { grep -Ecx -- "$2" "$tmp/$1.log" || true; }
seen() { (($(count "$1" "$2") >= $3)); }
right_pid=${pids[-1]}

pointer move 500 300
sleep 0.2
await 'the installed icon for the Wayland app' is_pixel 228 12 '#12EF34'
lit=$(pixel 44 18)
plain=$(pixel 85 18)
[[ $lit != "$plain" ]] || { echo 'FAIL: workspace 1 is not marked' >&2; exit 1; }
pointer move 100 18
await 'hover to light the workspace button' differs 85 18 "$plain"
hover=$(pixel 85 18)
pointer down
sleep 0.2
is_pixel 44 18 "$lit" && focused right || { echo 'FAIL: the bar acted before release' >&2; exit 1; }
pointer move 100 300
pointer up
sleep 0.3
is_pixel 44 18 "$lit" && focused right ||
    { echo 'FAIL: releasing away from a button still activated it' >&2; exit 1; }

tap 100 18
await 'workspace 2 marked' differs 85 18 "$plain"
is_pixel 44 18 "$lit" && { echo 'FAIL: two workspaces are marked' >&2; exit 1; }
await 'its empty desktop to hold no focus' eval '! focused right'
tap 60 18
await 'focus back on workspace 1' focused right

tap 240 35
tap 80 18
tap 22 35
sleep 0.3
kill -0 "$right_pid" && focused right ||
    { echo 'FAIL: a click beside or below the bar buttons acted' >&2; exit 1; }

tap 22 18
await 'the bar to summon Switchblade' has switchblade 'switchblade://search'
"$tmp/probe" key F2
await 'F2 to summon Switchblade again' seen switchblade 'switchblade://search' 2
VAMPIRE_SOCKET="$tmp/$socket.sock" "$root/vampire" ctl files
await 'Switchblade file search' has switchblade 'switchblade://command/search_files'
focused right || { echo 'FAIL: Vampire opened an overlay' >&2; exit 1; }

tap 1005 18
await 'the power menu from the bar' eval '! focused right'
"$tmp/probe" key Escape
await 'focus back from the power menu' focused right

tap 228 18
await 'the window name to maximize' has right 'ready 1024 614'
tiled=$(count right 'ready 508 614')
tap 228 18
await 'the window name to tile again' seen right 'ready 508 614' $((tiled + 1))

tap 297 18
await 'the close button to close the focused window' eval '! kill -0 "$right_pid" 2>/dev/null'
await 'the other window to take the space' has left 'ready 1024 614'
await 'the icon to leave the bar on close' differs 228 12 '#12EF34'
echo 'PASS: bar buttons hit, highlight and act only on release.'

# Run with the bundled Linux client and a software Vulkan driver on Xvfb.
[[ ${VAMPIRE_TEST_SWITCHBLADE:-0} == 1 ]] || exit 0
cp "$root/switchblade" "$bundle/switchblade"
export VAMPIRE_SOCKET="$tmp/$socket.sock"
await 'focus on the remaining window' focused left
before=$(count left 'kbd leave')
"$tmp/probe" key F2
"$tmp/probe" key F2
await 'Switchblade to take focus' seen left 'kbd leave' $((before + 1))
await 'a second summon during startup to dismiss the launcher' focused left
for dismiss in Escape F2 outside close; do
    "$tmp/probe" key F2
    await "launcher focus before $dismiss" eval '! focused left'
    case $dismiss in
        outside) tap 50 300 ;;
        close) "$root/vampire" ctl close ;;
        *) "$tmp/probe" key "$dismiss" ;;
    esac
    await "focus back after $dismiss" focused left
done
expect left button 'button 272 1 100 50
button 272 0 100 50'
"$root/vampire" ctl files
await 'file search focus' eval '! focused left'
"$tmp/probe" key F2
await 'file search dismissed' focused left
echo 'PASS: the resident Switchblade panel opens, dismisses and returns focus.'
