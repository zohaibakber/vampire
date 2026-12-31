#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
pids=()
fds=()
cleanup() {
    local status=$? i
    if ((status)); then
        for log in "$tmp"/*.log; do
            [[ -e $log ]] || continue
            echo "--- ${log##*/}" >&2
            tail -n 40 "$log" >&2
        done
    fi
    for fd in "${fds[@]}"; do
        eval "exec ${fd}>&-" 2>/dev/null || true
    done
    for ((i = ${#pids[@]} - 1; i >= 0; i--)); do
        kill "${pids[i]}" 2>/dev/null || true
        wait "${pids[i]}" 2>/dev/null || true
    done
    rm -rf -- "$tmp"
}
trap cleanup EXIT

proto=$(pkg-config --variable=pkgdatadir wayland-protocols)
gen() {
    wayland-scanner client-header "$1" "$tmp/$2-client.h"
    wayland-scanner private-code "$1" "$tmp/$2.c"
}
gen "$proto/stable/xdg-shell/xdg-shell.xml" xdg-shell
gen "$proto/unstable/text-input/text-input-unstable-v3.xml" text-input-v3
gen "$root/native/protocols/input-method-unstable-v2.xml" input-method-v2
gen "$root/native/protocols/virtual-keyboard-unstable-v1.xml" virtual-keyboard-v1

cflags=(-std=c11 -Wall -Wextra -Wno-unused-parameter -Werror -I"$tmp")
read -ra libs <<<"$(pkg-config --cflags --libs wayland-client xkbcommon x11 xtst)"
cc "${cflags[@]}" "$root/tests/ime_probe.c" \
    "$tmp/xdg-shell.c" "$tmp/text-input-v3.c" "$tmp/input-method-v2.c" "$tmp/virtual-keyboard-v1.c" \
    -o "$tmp/probe" "${libs[@]}"

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR=$tmp HOME=$tmp XDG_CONFIG_HOME=$tmp/config XDG_STATE_HOME=$tmp/state XDG_CONFIG_DIRS=$tmp
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
mkdir -p "$XDG_CONFIG_HOME/vampire"
app_scale() {
    printf '[theme]\napp_scale = %s\n' "$1" >"$tmp/new"
    mv "$tmp/new" "$XDG_CONFIG_HOME/vampire/vampire.toml"
}
app_scale 1

await() {
    local what=$1
    shift
    for _ in {1..300}; do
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

Xvfb -displayfd 3 -screen 0 1600x1100x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

SDL_VIDEO_DRIVER=x11 "${VAMPIRE:-$root/vampire}" --serve 2>"$tmp/server.log" &
server=$!
pids+=("$server")
socket=vampire-$server
await 'the Wayland socket' has server "WAYLAND_DISPLAY=$socket"

xtest() { "$tmp/probe" xtest "$@"; }

start_proc() {
    local pv=$1 fv=$2 name=$3
    shift 3
    local fifo="$tmp/$name.in"
    mkfifo "$fifo"
    WAYLAND_DISPLAY=$socket "$tmp/probe" "$@" <"$fifo" >"$tmp/$name.log" 2>&1 &
    local pid=$!
    pids+=("$pid")
    local fd
    exec {fd}>"$fifo"
    fds+=("$fd")
    printf -v "$pv" '%s' "$pid"
    printf -v "$fv" '%s' "$fd"
}
send() { printf '%s\n' "$2" >&"$1"; }

start_proc app1_pid app1_fd app1 app app1 ff00a000
await 'app1 to render' has app1 'ready app1 1024 614'
read -r left top <<<"$(xwininfo -name Vampire |
    awk '/Absolute upper-left X/ { x = $NF } /Absolute upper-left Y/ { print x, $NF }')"
await 'app1 on screen' is_pixel 20 100 '#00A000'

start_proc app2_pid app2_fd app2 app app2 ff0060a0
await 'app1 tiled' has app1 'ready app1 508 614'
await 'app2 tiled' has app2 'ready app2 508 614'

start_proc im1_pid im1_fd im1 im im1
await 'im1 ready' has im1 'im ready im1'

start_proc im2_pid im2_fd im2 im im2
await 'im2 unavailable' has im2 'im unavailable'
send "$im2_fd" quit

app1_enters=$(count app1 'ti enter')
xtest click $((left + 100)) $((top + 150))
await 'app1 ti enter' seen app1 'ti enter' $((app1_enters + 1))

app1_leaves=$(count app1 'ti leave')
app2_enters=$(count app2 'ti enter')
xtest click $((left + 600)) $((top + 150))
await 'app1 ti leave' seen app1 'ti leave' $((app1_leaves + 1))
await 'app2 ti enter' seen app2 'ti enter' $((app2_enters + 1))

app2_leaves=$(count app2 'ti leave')
app1_enters=$(count app1 'ti enter')
xtest click $((left + 100)) $((top + 150))
await 'app2 ti leave' seen app2 'ti leave' $((app2_leaves + 1))
await 'app1 second ti enter' seen app1 'ti enter' $((app1_enters + 1))

send "$app1_fd" "enable"
send "$app1_fd" "surrounding 5 2 hello world"
send "$app1_fd" "cause 1"
send "$app1_fd" "content 3 5"
send "$app1_fd" "cursor 100 100 2 20"
send "$app1_fd" "commit"
await 'im1 activate' has im1 'im activate'
await 'im1 surrounding' has im1 'im surrounding 5 2 hello world'
await 'im1 cause 1' has im1 'im cause 1'
await 'im1 content' has im1 'im content 3 5'
await 'im1 done 1' has im1 'im done 1'

send "$app1_fd" "surrounding 6 6 hello!"
send "$app1_fd" "commit"
await 'im1 updated surrounding' has im1 'im surrounding 6 6 hello!'
await 'im1 cause reset to 0' has im1 'im cause 0'
await 'im1 done 2' has im1 'im done 2'

send "$im1_fd" "commit_str STALE"
send "$im1_fd" "commit 0"
send "$im1_fd" "commit_str LATE"
send "$im1_fd" "commit 1"
await 'late text' has app1 'ti commit LATE'
send "$im1_fd" "preedit 0 6 nihao!"
send "$im1_fd" "commit_str 你好"
send "$im1_fd" "delete 2 1"
send "$im1_fd" "commit 2"
await 'app1 ti done 2' seen app1 'ti done 2' 2
has app1 'ti preedit 0 6 nihao!' || { echo 'FAIL: missing preedit' >&2; exit 1; }
has app1 'ti commit 你好' || { echo 'FAIL: missing commit string' >&2; exit 1; }
has app1 'ti delete 2 1' || { echo 'FAIL: missing delete_surrounding_text' >&2; exit 1; }
has app1 'ti commit STALE' && { echo 'FAIL: text for an earlier field was applied' >&2; exit 1; }

send "$im1_fd" "commit 2"
await 'app1 preedit cleared' seen app1 'ti done 2' 3

xtest keydown a
await 'app1 got a down before grab' has app1 'key 30 1'

send "$im1_fd" "grab"
await 'im1 grab keymap' has im1 'grab keymap 1 [0-9a-f]{8} [0-9]+'
await 'im1 grab repeat' has im1 'grab repeat 25 600'
await 'im1 grab mods' has im1 'grab mods 0 0 0 0'
await 'app1 held key released on grab start' has app1 'key 30 0'

xtest keyup a
xtest key b
await 'im1 got b down' has im1 'grab key 48 1'
await 'im1 got b up' has im1 'grab key 48 0'
has im1 'grab key 30 0' && { echo 'FAIL: stray release of pre-grab key in IM' >&2; exit 1; }
has app1 'key 48 1' && { echo 'FAIL: grabbed key leaked to app1' >&2; exit 1; }

send "$im1_fd" "vk_create"
send "$im1_fd" "vk_keymap_seat"
await 'im1 vk seat keymap' has im1 'vk keymap [0-9a-f]{8} [0-9]+'
send "$im1_fd" "vk_key 48 1"
send "$im1_fd" "vk_key 48 0"
await 'app1 got returned b down' has app1 'key 48 1'
await 'app1 got returned b up' has app1 'key 48 0'

send "$im1_fd" "vk_key 61 1"
send "$im1_fd" "vk_key 61 0"
await 'app1 got VK F3 (not Vampire power menu)' has app1 'key 61 0'
send "$im1_fd" "vk_key 46 1"
send "$im1_fd" "vk_key 46 0"
await 'app1 still focused after VK F3' has app1 'key 46 0'

seat_hash=$(awk '/^keymap 1 / { print $3; exit }' "$tmp/app1.log")
send "$im1_fd" "vk_keymap_alt"
await 'im1 vk alt keymap' seen im1 'vk keymap [0-9a-f]{8} [0-9]+' 2
alt_hash=$(awk '/^vk keymap / { h = $3 } END { print h }' "$tmp/im1.log")
[[ $alt_hash != "$seat_hash" ]] || { echo 'FAIL: alt keymap hash matched seat keymap' >&2; exit 1; }
send "$im1_fd" "vk_key 21 1"
send "$im1_fd" "vk_key 21 0"
await 'app1 received alt keymap' has app1 "keymap 1 $alt_hash [0-9]+"
await 'app1 received key under alt keymap' has app1 'key 21 0'

xtest keydown c
await 'im1 got c down' has im1 'grab key 46 1'
send "$im1_fd" "ungrab"
await 'app1 seat keymap restored after ungrab' seen app1 "keymap 1 $seat_hash [0-9]+" 2
c_ups_before=$(count app1 'key 46 0')
xtest keyup c
xtest key d
await 'app1 got d after ungrab' has app1 'key 32 0'
(($(count app1 'key 46 0') == c_ups_before)) || { echo 'FAIL: stray release of grabbed key reached app1' >&2; exit 1; }

send "$im1_fd" "grab"
await 'im1 second grab' seen im1 'grab keymap 1 [0-9a-f]{8} [0-9]+' 2

send "$app1_fd" "open_popup 80 80 200 200"
await 'app1 xdg_popup drawn' has app1 'popup_ready 200 200'
await 'app1 xdg_popup blue on screen' is_pixel 120 220 '#0000FF'

send "$im1_fd" "popup 120 80 ffff00ff"
await 'im1 popup frame' has im1 'popup frame 120 80'
await 'im1 popup rect below cursor' has im1 'popup rect 0 -20 2 20'
await 'im1 popup drawn magenta ABOVE xdg_popup' is_pixel 120 220 '#FF00FF'

app1_leaves=$(count app1 'ti leave')
xtest click $((left + 126)) $((top + 176))
await 'im1 popup got click' has im1 'popup button 272 1 18 18'
await 'im1 popup got release' has im1 'popup button 272 0 18 18'
(($(count app1 'ti leave') == app1_leaves)) || { echo 'FAIL: clicking IME popup stole app1 focus' >&2; exit 1; }

send "$app1_fd" "close_popup"

send "$app1_fd" "cursor 100 533 2 20"
send "$app1_fd" "commit"
await 'im1 popup flipped above cursor' has im1 'popup rect 0 80 2 20'
await 'im1 flipped popup magenta above cursor' is_pixel 120 520 '#FF00FF'
await 'old popup spot cleared to green' is_pixel 120 220 '#00A000'

send "$app1_fd" "cursor 980 100 2 20"
send "$app1_fd" "commit"
await 'im1 popup clamped inside right display edge' has im1 'popup rect 68 -20 2 20'
await 'im1 clamped popup magenta near right edge' is_pixel 930 220 '#FF00FF'

send "$app1_fd" "cursor 100 100 2 20"
send "$app1_fd" "commit"
await 'im1 popup back below cursor' seen im1 'popup rect 0 -20 2 20' 2
await 'im1 popup visible before lock' is_pixel 120 220 '#FF00FF'

app_scale 1.5
await 'the popup in the scaled place' is_pixel 331 331 '#FF00FF'
last_rect() { [[ $(grep 'popup rect' "$tmp/im1.log" | tail -1) == "$1" ]]; }
await 'the cursor in popup units at 1.5' last_rect 'popup rect 0 -20 2 20'
await 'nothing left of the scaled popup' is_pixel 146 231 '#00A000'
await 'nothing below the scaled popup' is_pixel 196 343 '#00A000'
xtest click $((left + 188)) $((top + 248))
await 'the click in popup units' has im1 'popup button 272 1 20 20'
app_scale 1
await 'the popup back at scale 1' is_pixel 331 331 '#00A000'
await 'the popup at its first place' is_pixel 120 220 '#FF00FF'
await 'the cursor in popup units' last_rect 'popup rect 0 -20 2 20'

xtest key F3
await 'im1 deactivated on power panel' has im1 'im deactivate'
await 'im1 popup hidden under power panel' eval '! is_pixel 120 220 "#FF00FF"'
grab_keys_before=$(count im1 'grab key .*')
xtest key Return
app1_keys_before=$(count app1 'key .*')
xtest key e
xtest key f
send "$im1_fd" "vk_key 28 1"
send "$im1_fd" "vk_key 28 0"
send "$im1_fd" "vk_key 18 1"
send "$im1_fd" "vk_key 18 0"
app1_enters=$(count app1 'ti enter')
xtest key Return
await 'app1 ti enter restored after unlock' seen app1 'ti enter' $((app1_enters + 1))
(($(count im1 'grab key .*') == grab_keys_before)) || { echo 'FAIL: keys leaked to IM during panel/lock' >&2; exit 1; }
(($(count app1 'key .*') == app1_keys_before)) || { echo 'FAIL: keys/VK leaked to app1 during lock' >&2; exit 1; }

send "$app1_fd" "enable"
send "$app1_fd" "cursor 100 100 2 20"
send "$app1_fd" "commit"
await 'im1 reactivated after unlock' seen im1 'im activate' 2
await 'im1 popup visible again after unlock' is_pixel 120 220 '#FF00FF'

im1_dones=$(count im1 'im done [0-9]+')
send "$app1_fd" "bad_surrounding"
send "$app1_fd" "commit"
await 'im1 still alive after bad_surrounding' seen im1 'im done [0-9]+' $((im1_dones + 1))

send "$im1_fd" "double_grab"
await 'double_grab handled' has im1 'double_grab ok'

send "$im1_fd" "popup_surface_first"
await 'popup_surface_first handled' has im1 'popup_surface_first ok'

for mcase in vk_no_keymap_key vk_no_keymap_mods vk_bad_format vk_bad_xkb vk_short_fd; do
    WAYLAND_DISPLAY=$socket "$tmp/probe" misuse "$mcase" >"$tmp/mis_$mcase.log" 2>&1
    has "mis_$mcase" "misuse $mcase ok" || { echo "FAIL: misuse $mcase" >&2; exit 1; }
done

send "$im1_fd" "popup 120 80 ffff00ff"
await 'im1 popup recreated' seen im1 'popup frame 120 80' 2
im1_done=$(awk '/^im done / { n = $3 } END { print n }' "$tmp/im1.log")
send "$im1_fd" "preedit 0 3 abc"
send "$im1_fd" "commit $im1_done"
await 'app1 got preedit before IM death' has app1 'ti preedit 0 3 abc'
send "$im1_fd" "vk_key 33 1"
await 'app1 got VK key down before IM death' has app1 'key 33 1'
dones_before_kill=$(count app1 'ti done .*')

kill -KILL "$im1_pid"
wait "$im1_pid" 2>/dev/null || true
await 'app1 VK key released on IM death' has app1 'key 33 0'
await 'app1 preedit cleared on IM death' seen app1 'ti done .*' $((dones_before_kill + 1))
await 'im1 popup gone after IM death' is_pixel 120 220 '#00A000'
kill -0 "$server" || { echo 'FAIL: server died when IM was killed' >&2; exit 1; }

WAYLAND_DISPLAY=$socket "$tmp/probe" misuse popup_role_conflict >"$tmp/mis_role.log" 2>&1
has mis_role 'misuse popup_role_conflict ok' || { echo 'FAIL: popup_role_conflict' >&2; exit 1; }

start_proc im3_pid im3_fd im3 im im3
await 'im3 ready' has im3 'im ready im3'
await 'im3 immediately activated for enabled app1' has im3 'im activate'
await 'im3 done 1' has im3 'im done 1'
send "$im3_fd" "grab"
await 'im3 grab keymap' has im3 'grab keymap 1 [0-9a-f]{8} [0-9]+'
send "$im3_fd" "commit_str 🎉"
send "$im3_fd" "commit 1"
await 'app1 got emoji commit from new IM' has app1 'ti commit 🎉'

kill -KILL "$app1_pid"
wait "$app1_pid" 2>/dev/null || true
await 'im3 deactivated when focused app killed' has im3 'im deactivate'
kill -0 "$server" || { echo 'FAIL: server died when app was killed' >&2; exit 1; }

await 'app2 expanded to full tile' has app2 'ready app2 1024 614'
app2_enters=$(count app2 'ti enter')
if ! seen app2 'ti enter' $((app2_enters)); then :; fi
xtest click $((left + 200)) $((top + 200))
await 'app2 focused after app1 killed' eval '[[ $(grep "^ti " "$tmp/app2.log" | tail -n 1) == "ti enter" ]]'
send "$app2_fd" "enable"
send "$app2_fd" "commit"
await 'im3 activated for app2' seen im3 'im activate' 2
im3_done=$(awk '/^im done / { n = $3 } END { print n }' "$tmp/im3.log")
send "$im3_fd" "commit_str 日本語"
send "$im3_fd" "commit $im3_done"
await 'app2 got Japanese commit' has app2 'ti commit 日本語'

kill "$app2_pid"
app_scale 1.5
WAYLAND_DISPLAY=$socket SDL_VIDEO_DRIVER=wayland "${VAMPIRE:-$root/vampire}" settings >"$tmp/settings.log" 2>&1 &
pids+=("$!")
send "$im3_fd" "popup 120 80 ffff00ff"
await 'the first page chosen' is_pixel 250 150 '#282829'
xtest click $((left + 133)) $((top + 81))
await 'im3 activated for Settings' seen im3 'im activate' 3
await 'the popup under the search field' is_pixel 90 137 '#FF00FF'

kill -0 "$server"
echo 'PASS: text-input-v3, input-method-v2, virtual-keyboard-v1, popup, lock, crashes and misuse.'
