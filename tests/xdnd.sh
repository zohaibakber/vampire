#!/usr/bin/env bash
# Drag and drop between X11 and Wayland clients, on a private Xvfb.
# Run after `make build`. VAMPIRE=path overrides the binary under test.
# With no arguments every section runs, spread over several desktops side by side.
# With the names of sections, those run on one.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

compile() { # directory
    local xml_xdg xml_layer libs sdl cflags
    xml_xdg=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
    xml_layer=$root/native/protocols/wlr-layer-shell-unstable-v1.xml
    wayland-scanner client-header "$xml_xdg" "$1/xdg-shell-client.h"
    wayland-scanner private-code "$xml_xdg" "$1/xdg-shell.c"
    wayland-scanner client-header "$xml_layer" "$1/wlr-layer-shell-client.h"
    wayland-scanner private-code "$xml_layer" "$1/wlr-layer-shell.c"
    read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
    read -ra sdl <<<"$(pkg-config --cflags sdl3)"
    cflags=(-Wall -Wextra -Wno-unused-parameter -Werror -I"$1")
    cc -std=c11 "${cflags[@]}" "$root/tests/dnd_probe.c" "$1/xdg-shell.c" "$1/wlr-layer-shell.c" -o "$1/probe" "${libs[@]}"
    cc -std=gnu11 "${cflags[@]}" "$root/tests/xdnd_probe.c" -lxcb -o "$1/xprobe"
    cc -std=c11 "${cflags[@]}" -shared -fPIC "${sdl[@]}" "$root/tests/touch_inject.c" -o "$1/touch_inject.so" -ldl -lpthread
}

if (($# == 0)); then
    build=$(mktemp -d)
    trap 'rm -rf -- "$build"' EXIT
    compile "$build"
    # Three desktops at a time: more starve the other suites that `make smoke` runs beside this one.
    groups=(
        'wayland_to_x slow_from_x x_to_x'
        'x_to_wayland toolkit xwayland_dies second_drag next_drag late_leave late_answer action_first text_from_x many_from_x no_nudge shift_over_files'
        'slow_to_x root_requestor last_position abandoned_transfer foreign_requestor actions text_to_x many_to_x flood socket_closes_first popup_drag menu_after_drop touch_cancel escape_stays_home'
    )
    running=()
    for i in "${!groups[@]}"; do
        read -ra names <<<"${groups[i]}"
        XDND_BUILD=$build bash "${BASH_SOURCE[0]}" "${names[@]}" >"$build/$i.out" 2>&1 &
        running+=("$!")
    done
    status=0
    for i in "${!groups[@]}"; do
        wait "${running[i]}" || status=1
        cat "$build/$i.out"
    done
    ((status)) || echo 'ALL X11 DRAG AND DROP TESTS PASSED'
    exit "$status"
fi

tmp=$(mktemp -d)
pids=()
server=
cleanup() {
    local status=$? i
    if ((status)); then
        for log in "$tmp"/*.log; do
            [[ -e $log ]] || continue
            echo "--- ${log##*/}" >&2
            tail -n 30 "$log" >&2
        done
    fi
    if [[ -n $server ]]; then kill -CONT "$server" 2>/dev/null || true; fi
    for ((i = ${#pids[@]} - 1; i >= 0; i--)); do
        kill "${pids[i]}" 2>/dev/null || true
        wait "${pids[i]}" 2>/dev/null || true
    done
    if grep -Eq "ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:" "$tmp/server.log" 2>/dev/null; then
        grep -E -A30 "ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:" "$tmp/server.log" | head -60 >&2
        status=1
    fi
    rm -rf -- "$tmp"
    exit "$status"
}
trap cleanup EXIT
if [[ -n ${XDND_BUILD:-} ]]; then cp "$XDND_BUILD"/{probe,xprobe,touch_inject.so} "$tmp"; else compile "$tmp"; fi

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio

await() { # description, command...; SLOW=1 and SLOW=2 allow for the time-outs under test
    local what=$1 tries=250
    shift
    if [[ ${SLOW:-0} == 1 ]]; then tries=600; fi
    if [[ ${SLOW:-0} == 2 ]]; then tries=1500; fi
    for ((; tries > 0; tries--)); do
        if "$@"; then return; fi
        sleep 0.02
    done
    echo "FAIL: timed out waiting for $what" >&2
    exit 1
}
has() { grep -Eqx -- "$2" "$tmp/$1.log" 2>/dev/null; }
count() { grep -Ecx -- "$2" "$tmp/$1.log" 2>/dev/null || true; }
seen() { (($(count "$1" "$2") >= $3)); }
zombie() { [[ $(ps -o stat= -p "$1") == Z* ]]; }
pixel() {
    import -window root -crop "1x1+$((left + $1))+$((top + $2))" -depth 8 txt:- |
        grep -o '#[0-9A-F]\{6\}'
}
is_pixel() { [[ $(pixel "$1" "$2") == "$3" ]]; }
fail() {
    echo "FAIL: $1" >&2
    exit 1
}

Xvfb -displayfd 3 -screen 0 1200x800x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

mkfifo "$tmp/touch.fifo"
exec {touch_fd}<>"$tmp/touch.fifo"
VAMPIRE_TOUCH_FIFO="$tmp/touch.fifo" LD_PRELOAD="$tmp/touch_inject.so" \
    SDL_VIDEO_DRIVER=x11 "${VAMPIRE:-$root/vampire}" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
socket=vampire-$server
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"
export WAYLAND_DISPLAY=$socket
nested=$(sed -n 's/^DISPLAY=//p' "$tmp/server.log")
[[ $nested =~ ^:[0-9]+$ && $nested != "$DISPLAY" ]]
read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"
ctl() { VAMPIRE_SOCKET="$tmp/$socket.sock" "${VAMPIRE:-$root/vampire}" ctl "$@"; }

declare -A pid
start_client() { # name
    rm -f "$tmp/$1.in"
    mkfifo "$tmp/$1.in"
    : >"$tmp/$1.log" # or the wait below reads what the last client of this name wrote
    "$tmp/probe" client "$1" <"$tmp/$1.in" >"$tmp/$1.log" 2>&1 &
    pid[$1]=$!
    pids+=("$!")
    exec {fd}<>"$tmp/$1.in"
    eval "fd_$1=$fd"
    await "$1 ready" has "$1" 'ready [0-9]+ [0-9]+'
}
send_cmd() { # client, command; returns once the client has carried it out
    local fd before
    before=$(count "$1" 'did .*')
    eval "fd=\$fd_$1"
    printf '%s\n' "$2" >&"$fd"
    await "$1 doing $2" seen "$1" 'did .*' $((before + 1))
}
start_probe() { # name, probe arguments...
    local name=$1
    shift
    : >"$tmp/$name.log"
    DISPLAY=$nested "$tmp/xprobe" "$@" >"$tmp/$name.log" 2>&1 &
    pid[$name]=$!
    pids+=("$!")
}
start_x() { # name, probe arguments...; waits for its window to be tiled
    start_probe "$@"
    await "$1 tiled" has "$1" 'tile [0-9]+ 87 [0-9]+ 527'
}
copy_wayland() { # bytes: the Wayland clipboard holds that many of 'w'
    head -c "$1" /dev/zero | tr '\0' w >"$tmp/copied"
    wl-copy --foreground --type 'text/plain;charset=utf-8' <"$tmp/copied" &
    pid[wlcopy]=$!
    pids+=("$!")
}
stop() { # names...
    local n
    for n; do
        kill -KILL "${pid[$n]}" 2>/dev/null || true
        wait "${pid[$n]}" 2>/dev/null || true
    done
}
mouse() { "$tmp/probe" "$@"; }
# The first of two windows is on the left. Their bodies are (12,87,502,527) and (526,87,502,527).
L=(200 250)
R=(700 250)
press() { mouse down "$1" "$2"; }
move() { mouse move "$1" "$2"; }
drag_wayland() { # client: presses in its window and waits for the drag to start
    local before
    before=$(count "$1" 'drag_started')
    press "${L[@]}"
    await "$1 drag started" seen "$1" 'drag_started' $((before + 1))
}
drag_x() { # name, x, y: presses there and moves far enough for the X client to start dragging
    local before
    before=$(count "$1" 'dragging')
    press "$2" "$3"
    await "$1 pressed" has "$1" 'pressed'
    move $(($2 + 20)) "$3"
    await "$1 dragging" seen "$1" 'dragging' $((before + 1))
}
# The desktop takes clicks: a grab that stayed behind would swallow them.
desktop_free() { # wayland client, x, y
    local before
    before=$(count "$1" 'ptr_btn .*')
    mouse click "$2" "$3"
    await "$1 clicked" seen "$1" 'ptr_btn .*' $((before + 2))
}

wayland_to_x() {
start_client src
start_x x target accept text/uri-list
await 'src tiled' has src 'ready 502 527'

# 1. A file list, with everything a source is told.
send_cmd src 'arm_drag 3 text/uri-list file:///tmp/a%20file 0 0 0 normal'
drag_wayland src
move "${R[@]}"
await 'X entered' has x 'enter 5 text/uri-list'
await 'X positioned' has x 'position [0-9]+ [0-9]+ copy'
await 'source sees copy' has src 'src_action 1'
await 'source sees the target accept' has src 'src_target text/uri-list'
mouse up
await 'X dropped' has x 'drop'
await 'X received the list' has x 'received text/uri-list 20 file:///tmp/a%20file'
await 'source drop performed' has src 'src_drop_performed'
await 'source finished' has src 'src_finished'
desktop_free src "${L[@]}"
echo 'PASS: Wayland files drop on an X11 window.'

# 2. Plain text, moved with Shift, leaving and coming back.
stop x
start_x x target accept 'text/plain;charset=utf-8'
send_cmd src 'arm_drag 3 text/plain;charset=utf-8 moved-words 0 0 0 normal'
drag_wayland src
move "${R[@]}"
await 'text entered' has x 'enter 5 text/plain;charset=utf-8 UTF8_STRING text/plain STRING'
await 'text accepted' has src 'src_target text/plain;charset=utf-8'
move "${L[@]}"
await 'X told of the leave' has x 'leave'
mouse keydown Shift_L
move "${R[@]}"
await 'entered again' seen x 'enter 5 .*' 2
await 'move proposed' has x 'position [0-9]+ [0-9]+ move'
await 'source sees move' has src 'src_action 2'
mouse up
mouse keyup Shift_L
await 'moved text received' has x 'received text/plain;charset=utf-8 11 moved-words'
await 'X asked for the deletion' has x 'deleted 1'
await 'move finished' seen src 'src_finished' 2
echo 'PASS: Wayland text moves to an X11 window.'

# 3. More than one request fits.
send_cmd src 'arm_drag 3 text/plain;charset=utf-8 *300000 0 0 0 normal'
drag_wayland src
accepted=$(count src 'src_target text/plain;charset=utf-8')
move "${R[@]}"
await 'big drag entered' seen x 'enter 5 .*' 3
await 'big drag accepted' seen src 'src_target text/plain;charset=utf-8' $((accepted + 1))
mouse up
await 'big text received' has x 'received text/plain;charset=utf-8 300000 all y'
await 'big transfer finished' seen src 'src_finished' 3
echo 'PASS: a large Wayland drop arrives in pieces.'

# 4. Through a proxy window.
stop x
start_x proxied target proxy text/uri-list
send_cmd src 'arm_drag 3 text/uri-list file:///proxy 0 0 0 normal'
drag_wayland src
accepted=$(count src 'src_target text/uri-list')
move "${R[@]}"
await 'proxy entered' has proxied 'enter 5 text/uri-list'
await 'proxy accepted' seen src 'src_target text/uri-list' $((accepted + 1))
mouse up
await 'proxy received' has proxied 'received text/uri-list 13 file:///proxy'
await 'proxy finished' seen src 'src_finished' 4
stop proxied
echo 'PASS: XdndProxy is followed.'

# 5. A target that says no.
start_x x target refuse text/uri-list
send_cmd src 'arm_drag 3 text/uri-list file:///no 0 0 0 normal'
drag_wayland src
move "${R[@]}"
await 'refusing target asked' has x 'position .*'
sleep 0.1
mouse up
await 'refused source cancelled' has src 'src_cancelled'
await 'refusing target left' has x 'leave'
[[ $(count x 'drop') == 0 ]] || fail 'dropped on a target that refused'
desktop_free src "${L[@]}"
echo 'PASS: a refused drop is cancelled.'

# 6. Targets that never answer: the pointer is free at once, and the source hears in the end.
stop x
start_x mute target silent text/uri-list
send_cmd src 'arm_drag 3 text/uri-list file:///mute 0 0 0 normal'
drag_wayland src
move "${R[@]}"
await 'silent target asked' has mute 'position .*'
move $((R[0] + 20)) "${R[1]}"
mouse up
desktop_free src "${L[@]}"
SLOW=1 await 'silent target given up on' seen src 'src_cancelled' 2
await 'silent target left' has mute 'leave'
[[ $(count mute 'drop') == 0 ]] || fail 'dropped on a target that never answered'
stop mute
echo 'PASS: an unresponsive X11 target holds nothing up.'

start_x x target nofinish text/uri-list
send_cmd src 'arm_drag 3 text/uri-list file:///never 0 0 0 normal'
drag_wayland src
accepted=$(count src 'src_target text/uri-list')
move "${R[@]}"
await 'entered before finishing never' has x 'position .*'
await 'accepted before finishing never' seen src 'src_target text/uri-list' $((accepted + 1))
mouse up
await 'data taken' has x 'received text/uri-list .*'
desktop_free src "${L[@]}"
stop x
await 'the source hears of the dead target' seen src 'src_cancelled' 3
echo 'PASS: a target that dies after the drop cancels it.'

start_x x target accept text/uri-list
send_cmd src 'arm_drag 3 text/uri-list file:///dies 0 0 0 normal'
drag_wayland src
move "${R[@]}"
await 'entered before dying' has x 'position .*'
stop x
await 'target death cancels the drag' seen src 'src_cancelled' 4
mouse up
desktop_free src "${L[@]}"
kill -0 "$server"

start_x x target silent text/uri-list
send_cmd src 'arm_drag 3 text/uri-list file:///gone 0 0 0 normal'
drag_wayland src
move "${R[@]}"
await 'entered before the source dies' has x 'position .*'
stop src
await 'source death leaves the X target' has x 'leave'
mouse up
stop x
kill -0 "$server"
echo 'PASS: either side dying mid-drag leaves the desktop working.'
}

x_to_wayland() {
start_client dst
start_x xs source good text/uri-list 'file:///tmp/from%20x'
await 'dst tiled' has dst 'ready 502 527'
# dst is on the left, the X source on the right.
send_cmd dst 'target_mode accept 3 1 text/uri-list'
drag_x xs "${R[@]}"
await 'the drag picture is drawn' is_pixel $((R[0] + 20)) "${R[1]}" '#FF00FF'
move "${L[@]}"
await 'Wayland entered' has dst 'dnd_enter main 1 1 .*'
await 'copy agreed' has dst 'dnd_action 1'
await 'X source sees the acceptance' has xs 'status 1 copy'
await 'the drag picture follows over Wayland' is_pixel "${L[@]}" '#FF00FF'
mouse up
await 'Wayland dropped' has dst 'dnd_drop'
await 'Wayland received the list' has dst 'dnd_received text/uri-list file:///tmp/from%20x'
await 'X source finished' has xs 'finished 1 copy'
desktop_free dst "${L[@]}"
await 'the picture is gone' is_pixel "${L[@]}" '#00A000'
echo 'PASS: X11 files drop on a Wayland window.'

# Again, and Shift asks for a move.
send_cmd dst 'target_mode accept 3 1 text/uri-list'
drag_x xs "${R[@]}"
move "${L[@]}"
await 'entered again' seen dst 'dnd_enter main 1 1 .*' 2
mouse keydown Shift_L
move $((L[0] + 20)) "${L[1]}"
await 'move offered' has dst 'dnd_action 2'
await 'X source sees the move' has xs 'status 1 move'
mouse up
mouse keyup Shift_L
await 'moved' has xs 'finished 1 move'
[[ $(count xs 'delete asked') == 0 ]] || fail 'asked to delete files that were dragged'
echo 'PASS: X11 asks for a move.'

# Out to X and back: the offer is made again.
send_cmd dst 'target_mode accept 3 1 text/uri-list'
drag_x xs "${R[@]}"
move "${L[@]}"
await 'in' seen dst 'dnd_enter main 1 .*' 3
leaves=$(count dst 'dnd_leave')
move "${R[@]}"
await 'out' seen dst 'dnd_leave' $((leaves + 1))
accepted=$(count xs 'status 1 copy')
move "${L[@]}"
await 'in again' seen dst 'dnd_enter main 1 .*' 4
await 'accepted again' seen xs 'status 1 copy' $((accepted + 1))
mouse up
await 'dropped after coming back' seen xs 'finished 1 copy' 2
echo 'PASS: an X11 drag can leave and come back.'

# Release over X: nothing is delivered and nothing stays grabbed.
drops=$(count dst 'dnd_drop')
drag_x xs "${R[@]}"
move "${L[@]}"
await 'in before going back' seen dst 'dnd_enter main 1 .*' 5
move "${R[@]}"
mouse up
await 'released over X' seen xs 'released' 4
[[ $(count dst 'dnd_drop') == "$drops" ]] || fail 'dropped on Wayland after release over X'
desktop_free dst "${L[@]}"

# Over something that takes nothing.
drag_x xs "${R[@]}"
move 500 20
await 'over the bar' seen xs 'over [0-9]+' 1
mouse up
await 'released over the bar' seen xs 'released' 5
desktop_free dst "${L[@]}"
echo 'PASS: releasing over X11 or the panel delivers nothing.'

# A workspace switch ends the X client's drag too.
drag_x xs "${R[@]}"
move "${L[@]}"
await 'in before the switch' seen dst 'dnd_enter main 1 .*' 6
leaves=$(count dst 'dnd_leave')
ctl workspace 2
await 'the X source is told to stop' has xs 'cancelled'
await 'Wayland left on a switch' seen dst 'dnd_leave' $((leaves + 1))
ctl workspace 1
mouse up
desktop_free dst "${L[@]}"

# Escape is the source's own.
drag_x xs "${R[@]}"
move "${L[@]}"
await 'in before Escape' seen dst 'dnd_enter main 1 .*' 7
leaves=$(count dst 'dnd_leave')
mouse key Escape
await 'Escape cancelled' seen xs 'cancelled' 2
await 'Wayland left on Escape' seen dst 'dnd_leave' $((leaves + 1))
mouse up
desktop_free dst "${L[@]}"
echo 'PASS: switching workspace or pressing Escape ends an X11 drag.'

# 7. Sources that go away.
drag_x xs "${R[@]}"
move "${L[@]}"
await 'in before the source dies' seen dst 'dnd_enter main 1 .*' 8
leaves=$(count dst 'dnd_leave')
stop xs
await 'source death leaves Wayland' seen dst 'dnd_leave' $((leaves + 1))
mouse up
await 'dst alone' has dst 'ready 1016 527'
desktop_free dst "${L[@]}"

start_x hung source silent text/uri-list file:///hung
send_cmd dst 'target_mode accept 3 1 text/uri-list'
drag_x hung "${R[@]}"
move "${L[@]}"
await 'in with a source that will hang' seen dst 'dnd_enter main 1 .*' 9
drops=$(count dst 'dnd_drop') leaves=$(count dst 'dnd_leave')
mouse up
await 'the silent source saw the release' has hung 'released'
SLOW=1 await 'silent source given up on' seen dst 'dnd_leave' $((leaves + 1))
[[ $(count dst 'dnd_drop') == "$drops" ]] || fail 'a source that never dropped was dropped'
desktop_free dst "${L[@]}"
stop hung
echo 'PASS: a source that dies or hangs is given up on.'

# 8. A large drop.
start_x xs source good 'text/plain;charset=utf-8' '*300000'
send_cmd dst 'target_mode accept 3 1 text/plain;charset=utf-8'
drag_x xs "${R[@]}"
move "${L[@]}"
await 'big X drag accepted' has xs 'status 1 copy'
mouse up
await 'big X drop received' has dst 'dnd_received text/plain;charset=utf-8 300000 all x'
await 'big X drop finished' has xs 'finished 1 copy'
stop xs
echo 'PASS: a large X11 drop arrives in pieces.'
}

x_to_x() {
# A window of a hidden workspace lies under the Wayland one. It must not take the drop meant for that.
start_x hidden target accept text/uri-list
ctl send 2
start_client dst
start_x xs source good text/uri-list file:///between
send_cmd dst 'target_mode accept 3 1 text/uri-list'
await 'dst tiled beside the source' has dst 'ready 502 527'
drag_x xs "${R[@]}"
move "${L[@]}"
await 'the Wayland window, not the hidden one' has dst 'dnd_enter main 1 .*'
await 'accepted over the hidden window' has xs 'status 1 copy'
mouse up
await 'Wayland took it' has dst 'dnd_received text/uri-list file:///between'
[[ $(count hidden 'enter .*') == 0 ]] || fail 'a hidden X window was offered the drag'
echo 'PASS: hidden X11 windows take no drops.'

stop dst hidden
await 'the source alone' has xs 'tile 12 87 1016 527'
start_x xt target accept text/uri-list
await 'two X windows' has xs 'tile 12 87 502 527'
drag_x xs "${L[@]}"
move "${R[@]}"
await 'X entered X' has xt 'enter 5 text/uri-list'
await 'X accepted X' seen xs 'status 1 copy' 2
mouse up
await 'X took it' has xt 'received text/uri-list 15 file:///between'
await 'X finished' seen xs 'finished 1 copy' 2
echo 'PASS: X11 to X11 goes straight between the clients.'
stop xs xt
}

# ---- a real toolkit ----

toolkit() {
if python3 -c 'import gi; gi.require_version("Gtk","3.0"); from gi.repository import Gtk' 2>/dev/null; then
    cat >"$tmp/gtk.py" <<'PY'
import sys, gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk, Gdk, GLib

window = Gtk.Window(title="gtk")
if sys.argv[1] == "text":
    area = Gtk.TextView()
    buffer = area.get_buffer()
    buffer.set_text("moved words")
    buffer.select_range(buffer.get_start_iter(), buffer.get_end_iter())
    def report(*_):
        GLib.timeout_add(200, lambda: print("gtk_text [%s]" % buffer.get_text(*buffer.get_bounds(), False), flush=True))
    area.connect("drag-end", report)
else:
    area = Gtk.EventBox()
    area.add(Gtk.Label(label=sys.argv[1]))
window.add(area)
uris = [Gtk.TargetEntry.new("text/uri-list", 0, 0)]
if sys.argv[1] == "source":
    area.drag_source_set(Gdk.ModifierType.BUTTON1_MASK, uris, Gdk.DragAction.COPY)
    area.connect("drag-data-get", lambda w, c, data, i, t: data.set_uris(["file:///tmp/gtk"]))
    area.connect("drag-end", lambda w, c: print("gtk_end %d" % int(c.get_selected_action()), flush=True))
elif sys.argv[1] == "target":
    area.drag_dest_set(Gtk.DestDefaults.ALL, uris, Gdk.DragAction.COPY)
    def received(w, context, x, y, data, info, time):
        print("gtk_received %s" % " ".join(data.get_uris()), flush=True)
    area.connect("drag-data-received", received)
window.connect("map-event", lambda *_: print("gtk_ready", flush=True))
window.show_all()
Gtk.main()
PY
    gtk() { # name, backend, role
        : >"$tmp/$1.log"
        GDK_BACKEND=$2 DISPLAY=$nested python3 "$tmp/gtk.py" "$3" >"$tmp/$1.log" 2>&1 &
        pid[$1]=$!
        pids+=("$!")
        await "$1 ready" has "$1" 'gtk_ready'
        sleep 0.5
    }
    slow_drag() { # from, to
        press "$1" 250
        for x in $(seq "$1" $((($2 - $1) / 10)) "$2"); do
            move "$x" 250
            sleep 0.03
        done
        sleep 0.2
        mouse up
    }

    start_client dst
    gtk gtksrc x11 source
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    slow_drag 700 200
    await 'GTK source to Wayland' has dst 'dnd_received text/uri-list file:///tmp/gtk.*'
    await 'GTK source told' has gtksrc 'gtk_end 2'
    stop gtksrc dst

    start_client src
    gtk gtkdst x11 target
    send_cmd src 'arm_drag 3 text/uri-list file:///tmp/way 0 0 0 normal'
    slow_drag 200 700
    await 'Wayland source to GTK' has gtkdst 'gtk_received file:///tmp/way'
    await 'Wayland source told by GTK' has src 'src_finished'
    stop gtkdst src

    gtk gtkleft x11 source
    gtk gtkright x11 target
    slow_drag 200 700
    await 'GTK to GTK' has gtkright 'gtk_received file:///tmp/gtk'
    stop gtkleft gtkright
    echo 'PASS: GTK 3 on X11 drags both ways, and to itself.'

    start_client dst
    gtk gtktext x11 text
    send_cmd dst 'target_mode accept 3 2 text/plain;charset=utf-8'
    press 560 95
    mouse keydown Shift_L
    for x in 540 500 400 300 200; do
        move "$x" 200
        sleep 0.03
    done
    await 'GTK offers a move' has dst 'dnd_action 2'
    mouse up
    mouse keyup Shift_L
    await 'GTK text moved to Wayland' has dst 'dnd_received text/plain;charset=utf-8 moved words'
    await 'GTK deletes what was moved' has gtktext 'gtk_text \[\]'
    echo 'PASS: moving text out of a GTK text view takes it away there.'
fi
}

# Last on its desktop: Xwayland goes.
xwayland_dies() {
start_client dst
start_x xs source good text/uri-list file:///last
send_cmd dst 'target_mode accept 3 1 text/uri-list'
drag_x xs "${R[@]}"
move "${L[@]}"
await 'in before Xwayland dies' has dst 'dnd_enter main 1 .*'
xwayland=$(pgrep -P "$server" -x Xwayland)
kill -KILL "$xwayland"
await 'Wayland left when X died' has dst 'dnd_leave'
mouse up
await 'dst alone again' seen dst 'ready 1016 527' 1
desktop_free dst "${L[@]}"
kill -0 "$server"
echo 'PASS: Xwayland dying mid-drag leaves the desktop working.'
}

# ---- what can go wrong, Wayland to X11 ----

# A large transfer into the root window would take over Vampire's own events on it.
root_requestor() {
    start_x x target accept text/uri-list
    copy_wayland 300000
    DISPLAY=$nested timeout 10 "$tmp/xprobe" take CLIPBOARD UTF8_STRING root >"$tmp/thief.log"
    start_x later target accept text/uri-list
    echo 'PASS: the root window is refused as a place to copy to.'
}

last_position() {
    start_client src
    start_x x target lazy text/uri-list
    send_cmd src 'arm_drag 3 text/uri-list file:///late 0 0 0 normal'
    drag_wayland src
    move "${R[@]}"
    await 'position sent' has x 'position .*'
    move $((R[0] + 60)) "${R[1]}"
    mouse up
    await 'dropped' has x 'drop'
    [[ $(grep -B1 -x drop "$tmp/x.log" | head -1) == "position $((R[0] + 60)) ${R[1]} copy" ]] ||
        fail 'dropped before the target heard of the last position'
    await 'received' has x 'received text/uri-list .*'
    echo 'PASS: a drop waits for the target to hear where it happened.'
}

abandoned_transfer() {
    start_client src
    start_x x target stall 'text/plain;charset=utf-8'
    send_cmd src 'arm_drag 3 text/plain;charset=utf-8 *300000 0 0 0 normal'
    drag_wayland src
    move "${R[@]}"
    await 'accepted' has src 'src_target text/plain;charset=utf-8'
    mouse up
    await 'the target stalls' has x 'stalled'
    send_cmd src 'arm_drag 3 text/plain;charset=utf-8 *200000 0 0 0 normal'
    drag_wayland src
    await 'the transfer is cut short' has x 'cut short'
    accepted=$(count src 'src_target text/plain;charset=utf-8')
    move "${R[@]}"
    await 'accepted again' seen src 'src_target text/plain;charset=utf-8' $((accepted + 1))
    mouse up
    await 'the next transfer goes through' has x 'received text/plain;charset=utf-8 200000 all y'
    echo 'PASS: a transfer left unread ends with the drag and holds up no other.'
}

foreign_requestor() {
    start_client src
    start_x x target accept text/uri-list
    send_cmd src 'arm_drag 3 text/uri-list file:///secret 0 0 0 normal'
    drag_wayland src
    move "${R[@]}"
    await 'entered' has src 'src_target text/uri-list'
    DISPLAY=$nested timeout 10 "$tmp/xprobe" take XdndSelection text/uri-list own >"$tmp/thief.log"
    has thief 'refused data' || fail 'a client the drag is not over was given its data'
    mouse up
    await 'the target still gets it' has x 'received text/uri-list .*'
    echo 'PASS: only the window under a drag can read it.'
}

actions() {
    start_client src
    start_x x target vague text/uri-list
    send_cmd src 'arm_drag 3 text/uri-list file:///vague 0 0 0 normal'
    mouse keydown Shift_L
    drag_wayland src
    move "${R[@]}"
    await 'move proposed' has src 'src_action 2'
    mouse up
    mouse keyup Shift_L
    await 'finished' has src 'src_finished'
    [[ $(sed -n '/^src_action 2$/,$p' "$tmp/src.log" | grep -cx 'src_action 1') == 0 ]] ||
        fail 'a target that named no action turned a move into a copy'
    stop x

    start_x x target accept text/uri-list
    send_cmd src 'arm_drag 7 text/uri-list file:///ask 0 0 0 normal'
    mouse keydown Shift_L
    mouse keydown Control_L
    drag_wayland src
    move "${R[@]}"
    await 'asked' has src 'src_action 4'
    mouse up
    mouse keyup Control_L
    mouse keyup Shift_L
    await 'finished' seen src 'src_finished' 2
    [[ $(grep -B1 -x src_finished "$tmp/src.log" | tail -2 | head -1) == 'src_action '[12] ]] ||
        fail 'the drag finished with no action chosen'
    echo 'PASS: actions stay what was agreed.'
}

text_to_x() {
    local type want n=0
    start_client src
    for type in STRING text/plain; do
        want=$'caf\xc3\xa9'
        if [[ $type == STRING ]]; then want=$'caf\xe9'; fi
        start_x x target accept "$type"
        send_cmd src $'arm_drag 3 text/plain;charset=utf-8 caf\xc3\xa9 0 0 0 normal'
        drag_wayland src
        move "${R[@]}"
        await "$type entered" has x 'position .*'
        mouse up
        await "$type finished" seen src 'src_finished' $((++n))
        LC_ALL=C grep -qx "received $type ${#want} $want" "$tmp/x.log" ||
            LC_ALL=C grep -qx "received $type [45] $want" "$tmp/x.log" || fail "$type did not arrive as such"
        stop x
    done
    echo 'PASS: Wayland text reaches X11 as STRING and text/plain.'
}

many_to_x() {
    start_client src
    start_x x target accept UTF8_STRING
    send_cmd src 'arm_drag 3 text/plain;charset=utf-8 words 0 0 0 many'
    drag_wayland src
    move "${R[@]}"
    await 'entered' has x 'position .*'
    mouse up
    await 'the text still has its X11 name' has x 'received UTF8_STRING 5 words'
    echo 'PASS: many types do not crowd out the text.'
}

flood() {
    start_client dst
    start_probe clipper clip good '*300000'
    await 'X owns the clipboard' has clipper 'owned'
    mouse click "${L[@]}"
    flooded() {
        send_cmd dst 'flood 20'
        has dst 'flood refused .*'
    }
    await 'the clipboard is offered' flooded
    has dst 'flood refused 12' || fail 'one client may keep any number of transfers waiting'
    echo 'PASS: a client has a bounded number of transfers waiting.'
}

# Last on its desktop: Xwayland goes.
socket_closes_first() {
    start_client dst
    start_x x target accept text/uri-list
    sleep 0.5
    kill -STOP "$server"
    start_probe poke poke
    await 'the cover is poked' has poke 'poked'
    xwayland=$(pgrep -P "$server" -x Xwayland)
    kill -KILL "$xwayland"
    # Both sockets have hung up once it is a zombie, so the server finds everything waiting at once.
    await 'Xwayland is gone' zombie "$xwayland"
    kill -CONT "$server"
    sleep 0.5
    kill -0 "$server" || fail 'the server crashed with Xwayland'
    stop x poke
    await 'dst alone' seen dst 'ready 1016 527' 2
    desktop_free dst "${L[@]}"
    echo 'PASS: Xwayland closing its Wayland socket first is survived.'
}

# ---- what can go wrong, X11 to Wayland ----

# Three windows: dst on the left, the X source above the second Wayland one on the right.
second_drag() {
    start_client dst
    start_x xs source good text/uri-list file:///first
    start_client src
    send_cmd dst 'target_mode hold 3 1 text/uri-list'
    drag_x xs 700 200
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    mouse up
    await 'dropped' has dst 'dnd_drop'
    send_cmd src 'arm_drag 3 text/uri-list file:///second 0 0 0 normal'
    press 700 500
    await 'second drag started' has src 'drag_started'
    move 700 200
    sleep 0.3
    send_cmd dst 'take'
    [[ $(count dst 'dnd_received .*second.*') == 0 ]] || fail 'the first target read the second drag'
    mouse up
    echo 'PASS: an earlier drop cannot read a later drag.'
}

next_drag() {
    start_client dst
    start_x xs source good text/uri-list file:///next
    send_cmd dst 'target_mode hold 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    mouse up
    await 'dropped' has dst 'dnd_drop'
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    accepted=$(count xs 'status 1 copy')
    move "${L[@]}"
    await 'the next drag is offered' seen dst 'dnd_enter main 1 .*' 2
    await 'and accepted' seen xs 'status 1 copy' $((accepted + 1))
    mouse up
    await 'and delivered' has dst 'dnd_received text/uri-list file:///next'
    echo 'PASS: an unread drop does not hold up the next drag.'
}

late_leave() {
    start_client dst
    start_x xs source tardy text/uri-list file:///tardy
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    move "${R[@]}"
    await 'over its own window' has xs 'over nothing'
    accepted=$(count xs 'status 1 copy')
    move "${L[@]}"
    await 'back, after saying it left' seen xs 'status 1 copy' $((accepted + 1))
    sleep 0.3
    mouse up
    await 'still dropped where the pointer is' has dst 'dnd_received text/uri-list file:///tardy'
    echo 'PASS: a late XdndLeave does not take the cover away.'
}

late_answer() {
    start_client dst
    start_x xs source laggard text/uri-list file:///stale
    send_cmd dst 'target_mode hold 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    mouse up
    await 'dropped' has dst 'dnd_drop'
    send_cmd dst 'ask'
    await 'the source keeps quiet' has xs 'holding'
    send_cmd dst 'finish'
    await 'finished' has xs 'finished 1 copy'
    send_cmd dst 'target_mode accept 3 1 text/plain;charset=utf-8'
    drag_x xs "${R[@]}"
    accepted=$(count xs 'status 1 copy')
    move "${L[@]}"
    await 'entered again' seen xs 'status 1 copy' $((accepted + 1))
    mouse up
    await 'something arrives' has dst 'dnd_received text/plain;charset=utf-8 .*'
    has dst 'dnd_received text/plain;charset=utf-8 second' || fail 'a late answer went into the next transfer'
    echo 'PASS: a late answer of another type is ignored.'
}

action_first() {
    start_client dst
    start_x xs source slowpos text/uri-list file:///slow
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'entered' has dst 'dnd_enter main 1 .*'
    [[ $(count dst 'dnd_enter main 1 0 .*') == 0 ]] || fail 'offered before any action was known'
    await 'accepted' has xs 'status 1 copy'
    mouse up
    await 'delivered' has dst 'dnd_received text/uri-list file:///slow'
    echo 'PASS: an X11 drag is offered once its action is known.'
}

text_from_x() {
    local type data n=0
    start_client dst
    send_cmd dst 'target_mode accept 3 1 text/plain;charset=utf-8'
    for type in STRING text/plain; do
        data=$'caf\xc3\xa9'
        if [[ $type == STRING ]]; then data=$'caf\xe9'; fi
        start_x xs source good "$type" "$data"
        drag_x xs "${R[@]}"
        move "${L[@]}"
        await "$type offered as text" has xs 'status 1 copy'
        mouse up
        await "$type delivered" seen dst $'dnd_received text/plain;charset=utf-8 caf\xc3\xa9' $((++n))
        stop xs
        await 'dst alone' seen dst 'ready 1016 527' $((n + 1))
    done
    echo 'PASS: X11 STRING and text/plain reach Wayland as text.'
}

many_from_x() {
    start_client dst
    start_x xs source many text/uri-list file:///many
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'the last of many types is offered' has xs 'status 1 copy'
    mouse up
    await 'delivered' has dst 'dnd_received text/uri-list file:///many'
    echo 'PASS: an X11 source may offer many types.'
}

no_nudge() {
    start_client dst
    start_x xs source good text/uri-list file:///still
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    mouse up
    await 'finished' has xs 'finished 1 copy'
    sleep 0.3
    [[ $(sed -n '/^dnd_drop$/,$p' "$tmp/dst.log" | grep -c '^ptr_motion') == 0 ]] ||
        fail 'a Wayland window was told of movement that did not happen'
    echo 'PASS: only Xwayland is nudged.'
}

# Shift goes down with the drag already over the Trash in Files, which takes only what may be moved.
shift_over_files() {
    mkdir -p "$tmp/from" "$tmp/into"
    : >"$tmp/from/thrown.txt"
    start_x xs source good text/uri-list "file://$tmp/from/thrown.txt"
    SDL_VIDEO_DRIVER=wayland "${VAMPIRE:-$root/vampire}" files "$tmp/into" >"$tmp/files.log" 2>&1 &
    pid[files]=$!
    pids+=("$!")
    await 'Files beside the source' has xs 'tile 12 87 502 527'
    sleep 0.5
    drag_x xs "${L[@]}"
    move 560 199
    await 'over Files' has xs 'over [0-9]+'
    sleep 0.3
    [[ $(count xs 'status 1 .*') == 0 ]] || fail 'the Trash took a copy'
    mouse keydown Shift_L
    move 564 199
    await 'the Trash offers to take it' has xs 'status 1 move'
    mouse up
    mouse keyup Shift_L
    await 'moved' has xs 'finished 1 move'
    await 'it left' test ! -e "$tmp/from/thrown.txt"
    echo 'PASS: Shift pressed mid-drag reaches Files.'
}

# ---- popups, touch and keys ----

popup_drag() {
    start_client dst
    start_x xs source popup text/uri-list file:///bookmark
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    press 650 350
    await 'the menu is pressed' has xs 'pressed menu'
    move 670 350
    await 'dragging out of the menu' has xs 'dragging'
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    mouse up
    await 'the source sees the button go up' has xs 'released'
    await 'delivered' has dst 'dnd_received text/uri-list file:///bookmark'
    await 'finished' has xs 'finished 1 copy'
    desktop_free dst "${L[@]}"
    echo 'PASS: dragging out of an X11 menu works.'
}

menu_after_drop() {
    start_client dst
    start_x xs source popup text/uri-list file:///menu
    send_cmd dst 'target_mode hold 3 1 text/uri-list'
    drag_x xs "${R[@]}"
    move "${L[@]}"
    await 'entered' has xs 'status 1 copy'
    mouse up
    await 'dropped' has dst 'dnd_drop'
    mouse click 650 350
    await 'the menu takes clicks while the drop is unread' has xs 'pressed menu'
    echo 'PASS: an unread drop leaves the menus of its source alone.'
}

touch_cmd() { printf '%s\n' "$1" >&"$touch_fd"; }
finger() { # verb, x, y
    local size
    size=$(xwininfo -name Vampire | awk '/Width:/ { w = $2 } /Height:/ { print w, $2 }')
    touch_cmd "$1 1 $(awk -v s="$size" -v x="$2" -v y="$3" 'BEGIN { split(s, d); print x / d[1], y / d[2] }')"
}
touch_cancel() {
    start_client dst
    start_x xs source good text/uri-list file:///touch
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    touch_cmd attach
    await 'a touchscreen' has dst 'caps 7'
    sleep 0.3
    finger down "${R[@]}"
    await 'touched' has xs 'pressed'
    finger motion $((R[0] + 30)) "${R[1]}"
    await 'dragging' has xs 'dragging'
    finger motion "${L[@]}"
    # A finger is never still, and the source looks for its target only as it moves.
    sleep 0.2
    finger motion $((L[0] + 10)) "${L[1]}"
    await 'entered' has dst 'dnd_enter main 1 .*'
    touch_cmd cancel
    await 'the drag ends with the touch' has dst 'dnd_leave'
    touch_cmd detach
    desktop_free dst "${L[@]}"
    echo 'PASS: a cancelled touch ends an X11 drag.'
}

escape_stays_home() {
    start_client dst
    start_x xs source popup text/uri-list file:///home
    send_cmd dst 'target_mode accept 3 1 text/uri-list'
    mouse click "${L[@]}"
    await 'dst has the keyboard' has dst 'kbd enter'
    press 650 350
    await 'the menu is pressed' has xs 'pressed menu'
    move 670 350
    await 'dragging' has xs 'dragging'
    move "${L[@]}"
    await 'entered' has dst 'dnd_enter main 1 .*'
    ctl workspace 2
    await 'the drag is cancelled' has dst 'dnd_leave'
    ctl workspace 1
    mouse up
    sleep 0.2
    [[ $(count dst 'key 1 .*') == 0 ]] || fail 'a Wayland window was sent Escape'
    echo 'PASS: cancelling a drag presses no key in a Wayland window.'
}

# ---- transfers that take longer than any one time-out ----

slow_from_x() {
    start_x x target accept text/uri-list
    start_probe clipper clip trickle '*300000'
    pasted() { [[ $(timeout 1 wl-paste -n 2>/dev/null | wc -c) == 300000 ]]; }
    SLOW=2 await 'a slow X11 copy arrives' pasted
    echo 'PASS: a slow copy from X11 is not cut off.'
}

slow_to_x() {
    start_x x target accept text/uri-list
    copy_wayland 300000
    start_probe taker take CLIPBOARD UTF8_STRING slow
    SLOW=2 await 'a slow X11 reader gets it all' has taker 'received 300000'
    echo 'PASS: a slow reader on X11 is not cut off.'
}

for section; do
    "$section"
    stop "${!pid[@]}"
    pid=()
done
