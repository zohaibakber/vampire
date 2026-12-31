#!/usr/bin/env bash
# Usage: tools/speed.sh [vampire binary...]
# Runs each binary twice, in turns, on a virtual display and prints what a frame costs. Compare only figures from one run.
# Needs Xvfb, xdotool, clang and python3. Set SIZE=1920x1080 for another display and TEXT for another text size.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
bins=("$@")
((${#bins[@]})) || bins=("$root/vampire")
tmp=$(mktemp -d)
pids=()
stop() { for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done; for p in "${pids[@]}"; do wait "$p" 2>/dev/null || true; done; pids=(); }
trap 'stop; rm -rf -- "$tmp"' EXIT
cc -O2 -shared -fPIC "$root/tools/speed.c" -o "$tmp/speed.so" $(pkg-config --cflags --libs sdl3) -ldl

unset WAYLAND_DISPLAY DISPLAY DBUS_SESSION_BUS_ADDRESS XDG_CONFIG_HOME XDG_STATE_HOME XDG_DATA_HOME
export XDG_RUNTIME_DIR=$tmp HOME=$tmp/home XDG_CONFIG_DIRS=$tmp
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
mkdir -p "$HOME/.config/vampire"
printf '[theme]\nfont_size = %s\n' "${TEXT:-14}" >"$HOME/.config/vampire/vampire.toml"

say() { echo "= $1" >>"$VAMPIRE_FRAMES"; }
key() { xdotool key "$1"; sleep "${2:-0.06}"; }
run() {
    export VAMPIRE_FRAMES=$tmp/$2.frames
    : >"$tmp/display"
    Xvfb -displayfd 3 -screen 0 "${SIZE:-1440x900}x24" -nolisten tcp 3>"$tmp/display" 2>/dev/null &
    pids+=($!)
    until [[ -s $tmp/display ]]; do sleep 0.02; done
    DISPLAY=:$(<"$tmp/display")
    export DISPLAY
    LD_PRELOAD=$tmp/speed.so SDL_VIDEO_DRIVER=x11 "$1" --serve 2>/dev/null &
    local server=$!
    pids+=("$server")
    until [[ -S $tmp/vampire-$server.sock ]]; do sleep 0.02; done
    sleep 1
    xdotool windowfocus "$(xdotool search --onlyvisible --name Vampire | head -1)"
    for _ in 1 2 3; do
        WAYLAND_DISPLAY=vampire-$server SDL_VIDEO_DRIVER=wayland "$1" files "$root/src" >/dev/null 2>&1 &
        pids+=($!)
        sleep 1.2
    done
    ticks() { awk '{ print ($14 + $15) * 10 }' "/proc/$server/stat"; }
    local before
    before=$(ticks)
    sleep 10
    echo "idle $(($(ticks) - before))" >>"$tmp/$2.facts"
    awk '/^Pss:/ { print "memory", int($2 / 1024) }' "/proc/$server/smaps_rollup" >>"$tmp/$2.facts"
    say open; for _ in 1 2 3 4 5 6; do key alt+space 0.35; key Escape 0.35; done
    say skip; key alt+space 0.4
    say type; for _ in 1 2 3; do for k in f i l e BackSpace BackSpace Down Up; do key "$k"; done; done
    say skip; key Escape 0.4
    say focus; for _ in {1..20}; do key alt+j 0.08; done
    say point; for ((x = 10; x < 900; x += 12)); do xdotool mousemove "$x" 18; sleep 0.012; done
    stop
}
for turn in 1 2; do for i in "${!bins[@]}"; do run "${bins[i]}" "$i"; done; done
python3 -I - "$tmp" "${bins[@]}" <<'PY'
import statistics, sys
tmp, *bins = sys.argv[1:]
print(f'{"":34}{"frames":>7}{"own ms":>8}{"cpu ms":>8}{"worst":>7}{"input to shown":>16}')
for i, name in enumerate(bins):
    kind, seen = 'skip', {}
    for line in open(f'{tmp}/{i}.frames'):
        if line.startswith('='):
            kind = line[2:].strip()
            continue
        seen.setdefault(kind, []).append([float(v) for v in line.split()])
    for kind in ['open', 'type', 'focus', 'point']:
        own, cpu, wait = zip(*seen[kind])
        wait = [w for w in wait if w >= 0]
        print(f'{name[-26:]:28}{kind:6}{len(own):7}{statistics.median(own):8.2f}{statistics.median(cpu):8.1f}'
              f'{sorted(cpu)[int(len(cpu) * .95)]:7.1f}{statistics.median(wait) if wait else 0:13.1f} ms')
    facts = [line.split() for line in open(f'{tmp}/{i}.facts')]
    print(f'{name[-26:]:28}idle for 10 s: {" and ".join(v for k, v in facts if k == "idle")} ms of work.'
          f' Memory: {" and ".join(v for k, v in facts if k == "memory")} MB')
PY
