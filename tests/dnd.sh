#!/usr/bin/env bash
# End-to-end drag-and-drop and touch tests on a private Xvfb.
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

xml_xdg=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
xml_layer=$root/native/protocols/wlr-layer-shell-unstable-v1.xml
wayland-scanner client-header "$xml_xdg" "$tmp/xdg-shell-client.h"
wayland-scanner private-code "$xml_xdg" "$tmp/xdg-shell.c"
wayland-scanner client-header "$xml_layer" "$tmp/wlr-layer-shell-client.h"
wayland-scanner private-code "$xml_layer" "$tmp/wlr-layer-shell.c"
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client x11 xtst)"
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp" \
    "$root/tests/dnd_probe.c" "$tmp/xdg-shell.c" "$tmp/wlr-layer-shell.c" -o "$tmp/probe" "${libs[@]}"
read -ra sdl_cflags <<<"$(pkg-config --cflags sdl3)"
cc -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -shared -fPIC "${sdl_cflags[@]}" \
    "$root/tests/touch_inject.c" -o "$tmp/touch_inject.so" -ldl -lpthread

# Nothing below may reach the host session.
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio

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
count() { grep -Ecx -- "$2" "$tmp/$1.log" 2>/dev/null || true; }
seen() { (($(count "$1" "$2") >= $3)); }
pixel() {
    import -window root -crop "1x1+$((left + $1))+$((top + $2))" -depth 8 txt:- |
        grep -o '#[0-9A-F]\{6\}'
}
is_pixel() { [[ $(pixel "$1" "$2") == "$3" ]]; }

Xvfb -displayfd 3 -screen 0 1200x800x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

mkfifo "$tmp/touch.fifo"
exec {tfd}<>"$tmp/touch.fifo"
VAMPIRE_TOUCH_FIFO="$tmp/touch.fifo" LD_PRELOAD="$tmp/touch_inject.so" \
    SDL_VIDEO_DRIVER=x11 "${VAMPIRE:-$root/vampire}" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
socket=vampire-$server
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"
export WAYLAND_DISPLAY=$socket

read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"

start_client() {
    local name=$1
    mkfifo "$tmp/$name.in"
    WAYLAND_DISPLAY=$socket "$tmp/probe" client "$name" <"$tmp/$name.in" >"$tmp/$name.log" 2>&1 &
    local pid=$!
    pids+=("$pid")
    eval "pid_$name=$pid"
    exec {fd}<>"$tmp/$name.in"
    eval "fd_$name=$fd"
    await "$name ready" has "$name" 'ready [0-9]+ [0-9]+'
}
send_cmd() { # client, command; returns once the client has carried it out
    local fd before
    before=$(count "$1" 'did .*')
    eval "fd=\$fd_$1"
    printf '%s\n' "$2" >&"$fd"
    await "$1 doing $2" seen "$1" 'did .*' $((before + 1))
}
touch_cmd() { printf '%s\n' "$1" >&"$tfd"; }
start_ptr_drag() { # client, x, y
    local prev
    prev=$(count "$1" 'drag_started')
    "$tmp/probe" down "$2" "$3"
    await "$1 drag started" seen "$1" 'drag_started' $((prev + 1))
}

start_client src
start_client dst
for n in src dst; do
    await "$n tiled" has "$n" 'ready 502 527'
done

# 1. Without a touch device, wl_seat must NOT advertise WL_SEAT_CAPABILITY_TOUCH (bit 4).
await 'seat caps without touch' has src 'caps 3'
echo 'PASS: wl_seat omits touch capability when no touch device exists.'

# Client bodies in 1040x660 Vampire window: left=(12,87,502,527), right=(526,87,502,527).

# 2. Wrong serial is ignored: no enter/drop, no icon drawn.
send_cmd src 'arm_drag 3 text/plain ignored 1 -10 -10 bad_serial'
"$tmp/probe" down 100 200
"$tmp/probe" move 600 200
sleep 0.1
is_pixel 595 195 '#00A000' || { echo 'FAIL: drag icon drawn for bad serial' >&2; exit 1; }
"$tmp/probe" up
await 'bad serial cancelled' has src 'src_cancelled'
[[ $(count dst 'dnd_enter .*') -eq 0 ]] || { echo 'FAIL: bad serial entered target' >&2; exit 1; }
echo 'PASS: wrong serial ignored.'

# 3. Accepted drop with icon drawn at offset, data received intact, finish -> dnd_finished, icon gone afterwards.
send_cmd dst 'target_mode accept 3 1 text/plain'
send_cmd src 'arm_drag 3 text/plain hello-vampire-dnd 1 -16 -16 normal'
"$tmp/probe" down 100 200
await 'drag entered src' has src 'dnd_enter main 1 3 .*'
"$tmp/probe" move 620 220
await 'drag entered dst' has dst 'dnd_enter main 1 3 .*'
await 'drag action copy' has dst 'dnd_action 1'
await 'drag icon drawn at offset' is_pixel 610 210 '#FF00FF'
"$tmp/probe" up
await 'drop delivered' has dst 'dnd_drop'
await 'data received intact' has dst 'dnd_received text/plain hello-vampire-dnd'
await 'source drop performed' has src 'src_drop_performed'
await 'source finished' has src 'src_finished'
await 'drag icon gone after drop' is_pixel 610 210 '#00A000'
echo 'PASS: accepted drop with data, finish, and drag icon offset/cleanup.'

# 4. Move vs Copy with Shift / Ctrl modifiers, plus ASK resolved on drop.
send_cmd dst 'target_mode accept 7 1 text/plain'
send_cmd src 'arm_drag 7 text/plain move-payload 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'initial copy action' seen dst 'dnd_action 1' 2
"$tmp/probe" keydown Shift_L
await 'Shift selects move' has dst 'dnd_action 2'
await 'source sees move' has src 'src_action 2'
"$tmp/probe" keydown Control_L
await 'Shift+Ctrl selects ask' has dst 'dnd_action 4'
"$tmp/probe" keyup Shift_L
await 'Ctrl selects copy' seen dst 'dnd_action 1' 3
"$tmp/probe" keyup Control_L
"$tmp/probe" keydown Shift_L
await 'Shift selects move again' seen dst 'dnd_action 2' 2
"$tmp/probe" up
"$tmp/probe" keyup Shift_L
await 'move drop received' has dst 'dnd_received text/plain move-payload'
await 'move finished' seen src 'src_finished' 2

# ASK drop (target prefers ASK, resolves to MOVE after drop before finish).
send_cmd dst 'target_mode accept 7 4 text/plain'
send_cmd src 'arm_drag 7 text/plain ask-payload 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'ask action chosen' seen dst 'dnd_action 4' 2
"$tmp/probe" up
await 'ask resolved to move' seen src 'src_action 2' 3
await 'ask payload received' has dst 'dnd_received text/plain ask-payload'
await 'ask finished' seen src 'src_finished' 3
echo 'PASS: Shift/Ctrl move/copy negotiation and ASK resolution.'

# 5. Refused drop (accept(NULL)) cancels source and sends leave, no drop.
drops_before=$(count dst 'dnd_drop')
send_cmd dst 'target_mode refuse 3 1 text/plain'
send_cmd src 'arm_drag 3 text/plain refused-data 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'refused target entered' seen dst 'dnd_enter main 1 .*' 4
"$tmp/probe" up
await 'refused source cancelled' seen src 'src_cancelled' 2
[[ $(count dst 'dnd_drop') -eq $drops_before ]] || { echo 'FAIL: refused drop delivered drop' >&2; exit 1; }
echo 'PASS: refused drop cancelled without delivering drop.'

# 6. Escape cancels mid-drag, removes icon, sends leave to target & cancelled to source.
send_cmd dst 'target_mode accept 3 1 text/plain'
send_cmd src 'arm_drag 3 text/plain esc-data 1 -16 -16 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'icon visible before escape' is_pixel 610 210 '#FF00FF'
leaves_before=$(count dst 'dnd_leave')
"$tmp/probe" key Escape
await 'escape cancelled source' seen src 'src_cancelled' 3
await 'escape left target' seen dst 'dnd_leave' $((leaves_before + 1))
await 'icon gone after escape' is_pixel 610 210 '#00A000'
"$tmp/probe" up
echo 'PASS: Escape cancels drag cleanly.'

# 7. Release over top bar cancels drag AND compositor bar does not open Apps panel.
send_cmd src 'arm_drag 3 text/plain bar-data 1 -8 -8 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 50 20
await 'icon drawn over top bar' is_pixel 48 18 '#FF00FF'
"$tmp/probe" up
await 'release over bar cancelled' seen src 'src_cancelled' 4
# If Apps panel had opened, keyboard focus would have been stolen from windows.
"$tmp/probe" click 600 200
await 'desktop still responsive after bar drag' has dst 'kbd enter'
echo 'PASS: release over bar cancels drag without activating compositor shell.'

# 8. Lock mid-drag cancels drag and hides icon.
send_cmd src 'arm_drag 3 text/plain lock-data 1 -16 -16 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'icon visible before lock' is_pixel 610 210 '#FF00FF'
VAMPIRE_SOCKET="$tmp/$socket.sock" "${VAMPIRE:-$root/vampire}" ctl lock
await 'lock cancelled source' seen src 'src_cancelled' 5
"$tmp/probe" up
"$tmp/probe" key Return
await 'unlocked and tiled again' is_pixel 610 210 '#00A000'
echo 'PASS: lock mid-drag cancels drag.'

# 9. NULL source (client-internal drag): delivers ONLY to initiating client, never to dst.
dst_enters=$(count dst 'dnd_enter .*')
src_drops=$(count src 'dnd_drop')
send_cmd src 'arm_drag 0 text/plain internal 0 0 0 null_source'
start_ptr_drag src 100 200
await 'internal enter on src' has src 'dnd_enter main 0 0 .*'
"$tmp/probe" move 620 220
sleep 0.1
[[ $(count dst 'dnd_enter .*') -eq $dst_enters ]] || { echo 'FAIL: NULL source entered other client' >&2; exit 1; }
"$tmp/probe" move 150 220
"$tmp/probe" up
await 'internal drop on src' seen src 'dnd_drop' $((src_drops + 1))
echo 'PASS: NULL source delivers only to initiating client.'

# 10. Subsurface, popup, and layer surface targets.
send_cmd dst 'add_sub 20 20 100 100'
await 'dst subsurface ready' has dst 'ready_sub'
send_cmd src 'arm_drag 3 text/plain sub-data 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 560 120
await 'drag entered subsurface' has dst 'dnd_enter sub 1 3 .*'
"$tmp/probe" up
await 'subsurface received data' has dst 'dnd_received text/plain sub-data'

# Holes in its input region let the pointer through to the window, as Firefox and GTK rely on.
send_cmd dst 'sub_input 0 0 100 100 0 0 30 30'
await 'input region' seen dst 'sub_input' 1
in_main=$(count dst 'dnd_enter main .*') in_sub=$(count dst 'dnd_enter sub .*')
send_cmd src 'arm_drag 3 text/plain hole 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 560 120
await 'the hole leads to the window' seen dst 'dnd_enter main .*' $((in_main + 1))
"$tmp/probe" move 586 147
await 'the rest is the subsurface' seen dst 'dnd_enter sub .*' $((in_sub + 1))
send_cmd dst 'sub_input 0 0 0 0 0 0 0 0'
await 'empty input region' seen dst 'sub_input' 2
"$tmp/probe" move 590 150
await 'an empty region takes nothing' seen dst 'dnd_enter main .*' $((in_main + 2))
"$tmp/probe" key Escape
"$tmp/probe" up
echo 'PASS: input regions decide what the pointer meets.'

send_cmd dst 'add_popup 150 20'
await 'dst popup ready' has dst 'ready_popup'
send_cmd src 'arm_drag 3 text/plain popup-data 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 700 130
await 'drag entered popup' has dst 'dnd_enter popup 1 3 .*'
"$tmp/probe" up
await 'popup received data' has dst 'dnd_received text/plain popup-data'

send_cmd dst 'add_layer'
await 'dst layer ready' has dst 'ready_layer'
send_cmd src 'arm_drag 3 text/plain layer-data 0 0 0 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 960 75
await 'drag entered layer' has dst 'dnd_enter layer 1 3 .*'
"$tmp/probe" up
await 'layer received data' has dst 'dnd_received text/plain layer-data'
echo 'PASS: drag reaches subsurface, popup, and layer surface.'

# 11. Target killed mid-drag, source killed mid-drag, and origin surface destroyed mid-drag.
send_cmd src 'arm_drag 3 text/plain kill-dst 1 -16 -16 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'icon on dst before kill' is_pixel 610 210 '#FF00FF'
kill -KILL "$pid_dst"
wait "$pid_dst" 2>/dev/null || true
await 'target death cancelled source' seen src 'src_cancelled' 6
"$tmp/probe" up
kill -0 "$server"

start_client dst2
await 'dst2 tiled' has dst2 'ready 502 527'
send_cmd dst2 'target_mode accept 3 1 text/plain'
send_cmd src 'arm_drag 3 text/plain kill-src 1 -16 -16 normal'
start_ptr_drag src 100 200
"$tmp/probe" move 620 220
await 'dst2 entered before src kill' has dst2 'dnd_enter main 1 3 .*'
kill -KILL "$pid_src"
wait "$pid_src" 2>/dev/null || true
await 'source death sent leave to target' has dst2 'dnd_leave'
"$tmp/probe" up
kill -0 "$server"

# Origin surface destroyed mid-drag while hovering over dst2.
start_client src2
await 'src2 tiled' has src2 'ready 502 527'
# Note: dst2 is left (first) and src2 is right (second) now!
send_cmd src2 'arm_drag 3 text/plain destroy-orig 0 0 0 normal'
start_ptr_drag src2 620 220
"$tmp/probe" move 100 220
await 'dst2 entered before origin destroy' seen dst2 'dnd_enter main 1 3 .*' 2
send_cmd src2 'destroy_origin'
await 'origin destroy cancelled source' has src2 'src_cancelled'
await 'origin destroy left target' seen dst2 'dnd_leave' 2
"$tmp/probe" up
kill "$pid_src2" 2>/dev/null || true
wait "$pid_src2" 2>/dev/null || true
echo 'PASS: source killed, target killed, and origin destroyed mid-drag survive cleanly.'

# 12. Protocol misuse checks (errors named by the Wayland spec).
check_proto() {
    local tag=$1 cmd=$2 expect=$3
    start_client "$tag"
    send_cmd "$tag" "$cmd"
    await "proto error $tag" has "$tag" "$expect"
}
check_proto p1 'proto used_source' 'proto_error wl_data_device 1'
check_proto p2 'proto bad_icon_role' 'proto_error wl_data_device 0'
check_proto p3 'proto bad_src_actions' 'proto_error wl_data_source 0'

start_client p4
send_cmd p4 'error_mode bad_offer_mask'
send_cmd dst2 'arm_drag 3 text/plain err 0 0 0 normal'
start_ptr_drag dst2 100 200
"$tmp/probe" move 620 220
await 'bad_offer_mask error' has p4 'proto_error wl_data_offer 1'
"$tmp/probe" up

start_client p5
send_cmd p5 'error_mode bad_offer_pref'
send_cmd dst2 'arm_drag 3 text/plain err 0 0 0 normal'
start_ptr_drag dst2 100 200
"$tmp/probe" move 620 220
await 'bad_offer_pref error' has p5 'proto_error wl_data_offer 2'
"$tmp/probe" up

start_client p6
send_cmd p6 'error_mode bad_offer_finish_early'
send_cmd dst2 'arm_drag 3 text/plain err 0 0 0 normal'
start_ptr_drag dst2 100 200
"$tmp/probe" move 620 220
await 'bad_offer_finish_early error' has p6 'proto_error wl_data_offer 0'
"$tmp/probe" up

start_client p7
send_cmd p7 'error_mode after_finish'
send_cmd p7 'target_mode accept 3 1 text/plain'
send_cmd dst2 'arm_drag 3 text/plain err 0 0 0 normal'
start_ptr_drag dst2 100 200
"$tmp/probe" move 620 220
await 'p7 entered' has p7 'dnd_enter main 1 3 .*'
"$tmp/probe" up
await 'after_finish error' has p7 'proto_error wl_data_offer 3'
echo 'PASS: protocol misuse posts spec error codes.'

# 13. Touch capability advertisement, fixed focus at down, tap focuses tile, bar/close touch, bounded points, touch-drag.
start_client t2
await 't2 tiled' has t2 'ready 502 527'
touch_cmd attach
await 'dst2 sees touch cap' has dst2 'caps 7'
await 't2 sees touch cap' has t2 'caps 7'

# Tap left tile (dst2) to focus it (t2 is currently focused).
touch_cmd 'down 1 0.15 0.35'
touch_cmd 'up 1 0.15 0.35'
await 'tap focused dst2' has dst2 'kbd enter'
await 'dst2 got touch down' has dst2 'touch_down main 0 .*'
await 'dst2 got touch up' has dst2 'touch_up 0'

# Fixed surface focus at down: touch down on left (dst2), drag finger onto right (t2) & top bar.
t2_downs=$(count t2 'touch_down .*')
touch_cmd 'down 2 0.15 0.35'
await 'dst2 got second touch down' seen dst2 'touch_down main 0 .*' 2
touch_cmd 'motion 2 0.70 0.35'
touch_cmd 'motion 2 0.05 0.03'
await 'dst2 got motion outside its bounds' has dst2 'touch_motion 0 [5-9][0-9][0-9] .*'
touch_cmd 'up 2 0.05 0.03'
[[ $(count t2 'touch_down .*') -eq $t2_downs ]] || { echo 'FAIL: touch leaked to right tile' >&2; exit 1; }

# Bounded touch points: 20 simultaneous fingers down -> only 16 tracked, no crash.
for fid in $(seq 10 29); do
    touch_cmd "down $fid 0.15 0.40"
done
sleep 0.1
touch_cmd 'cancel'
await 'touch cancel received' has dst2 'touch_cancel'
kill -0 "$server"

# Touch-initiated drag from left (dst2) to right (t2).
send_cmd t2 'target_mode accept 3 1 text/plain'
send_cmd dst2 'arm_drag 3 text/plain touch-drag-ok 0 0 0 normal'
touch_cmd 'down 40 0.15 0.35'
await 'touch drag cancelled touch on dst2' seen dst2 'touch_cancel' 2
touch_cmd 'motion 40 0.70 0.35'
await 'touch drag entered t2' has t2 'dnd_enter main 1 3 .*'
touch_cmd 'up 40 0.70 0.35'
await 'touch drag received intact' has t2 'dnd_received text/plain touch-drag-ok'
await 'touch drag finished' has dst2 'src_finished'

# Touch on Vampire's top bar (Apps button) opens overlay, touch outside closes it.
touch_cmd 'down 50 0.05 0.03'
touch_cmd 'up 50 0.05 0.03'
await 'touch on Apps button stole focus' has dst2 'kbd leave'
touch_cmd 'down 51 0.01 0.15'
touch_cmd 'up 51 0.01 0.15'
await 'touch outside dismissed overlay' seen dst2 'kbd enter' 2

# Touch on close button of right tile (t2: x~1010/1040=0.971, y~69/660=0.105) closes t2.
touch_cmd 'down 52 0.971 0.105'
touch_cmd 'up 52 0.971 0.105'
await 'touch closed right tile' has t2 'closed'

# Vampire's own apps take a tap as a click. Settings opens in the right tile; its second page is 60,102 in.
WAYLAND_DISPLAY=$socket SDL_VIDEO_DRIVER=wayland "${VAMPIRE:-$root/vampire}" settings 2>"$tmp/settings.log" &
settings=$!
pids+=("$settings")
await 'Settings on its first page' is_pixel 535 155 '#FF617B'
touch_cmd 'down 60 0.563 0.286'
touch_cmd 'up 60 0.563 0.286'
await 'a tap turning the page' is_pixel 535 189 '#FF617B'
kill "$settings"

# Detach touch device -> WL_SEAT_CAPABILITY_TOUCH removed!
touch_cmd detach
await 'touch cap removed' seen dst2 'caps 3' 2
echo 'PASS: touch capability, fixed focus, shell controls, bounded points, and touch drag.'

# 14. Optional real GTK4 drag-and-drop test when PyGObject + GTK4 is installed.
if python3 -c 'import gi; gi.require_version("Gtk","4.0"); from gi.repository import Gtk' 2>/dev/null; then
    cat >"$tmp/gtk4_dnd.py" <<'PY'
import sys, gi
gi.require_version("Gtk", "4.0")
from gi.repository import Gtk, Gdk, Gio, GObject

class App(Gtk.Application):
    def do_activate(self):
        self.src_win = Gtk.ApplicationWindow(application=self, title="gtk-src")
        src_box = Gtk.Label(label="DRAG ME")
        ds = Gtk.DragSource(actions=Gdk.DragAction.COPY)
        ds.connect("prepare", lambda s, x, y: Gdk.ContentProvider.new_for_value("gtk4-real-dnd"))
        src_box.add_controller(ds)
        self.src_win.set_child(src_box)
        self.src_win.present()

        self.dst_win = Gtk.ApplicationWindow(application=self, title="gtk-dst")
        dst_box = Gtk.Label(label="DROP HERE")
        dt = Gtk.DropTarget.new(GObject.TYPE_STRING, Gdk.DragAction.COPY)
        def on_drop(t, val, x, y):
            print(f"gtk4_dropped {val}", flush=True)
            self.quit()
            return True
        dt.connect("drop", on_drop)
        dst_box.add_controller(dt)
        self.dst_win.set_child(dst_box)
        self.dst_win.present()
        print("gtk4_ready", flush=True)

App(application_id="org.vampire.dndtest", flags=Gio.ApplicationFlags.NON_UNIQUE).run([])
PY
    kill -KILL "$pid_dst2" 2>/dev/null || true
    wait "$pid_dst2" 2>/dev/null || true
    GSK_RENDERER=cairo GDK_BACKEND=wayland WAYLAND_DISPLAY=$socket python3 "$tmp/gtk4_dnd.py" >"$tmp/gtk4.log" 2>&1 &
    pids+=("$!")
    await 'GTK4 windows ready' has gtk4 'gtk4_ready'
    sleep 0.5
    "$tmp/probe" down 150 250
    for x in 170 220 300 450 600 700; do
        "$tmp/probe" move "$x" 250
        sleep 0.03
    done
    "$tmp/probe" up
    await 'GTK4 drop completed' has gtk4 'gtk4_dropped gtk4-real-dnd'
    echo 'PASS: real GTK4 drag and drop succeeded.'
fi

echo 'ALL DND AND TOUCH TESTS PASSED'
