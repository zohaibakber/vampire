#!/usr/bin/env bash
# End-to-end audio test against a private PipeWire + WirePlumber + pipewire-pulse.
# Never connects to the user's real audio server or hardware.
# Set SOUND_ASAN=1 to build the driver with `blood build --asan`.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
PWPID=""
WPPID=""
PPID2=""
DBUSPID=""

cleanup() {
    local rc=$?
    for pid in "$PPID2" "$WPPID" "$PWPID" "$DBUSPID"; do
        if [[ -n "$pid" ]]; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    if ((rc)); then
        for log in "$TMP"/*.err; do
            [[ -s "$log" ]] || continue
            echo "--- ${log##*/} ---" >&2
            tail -n 30 "$log" >&2
        done
    fi
    rm -rf -- "$TMP"
}
trap cleanup EXIT

mkdir -p "$TMP/home" "$TMP/empty" "$TMP/cfg/pipewire/pipewire.conf.d" "$TMP/cfg/wireplumber/wireplumber.conf.d"
unset PULSE_SERVER WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY XMODIFIERS
export XDG_RUNTIME_DIR="$TMP"
export HOME="$TMP/home"
export XDG_CONFIG_HOME="$TMP/cfg"
export PIPEWIRE_RUNTIME_DIR="$TMP"

dbus-daemon --session --print-address=3 --nofork 3>"$TMP/dbus.addr" &
DBUSPID=$!
for _ in $(seq 1 50); do [[ -s "$TMP/dbus.addr" ]] && break; sleep 0.05; done
export DBUS_SESSION_BUS_ADDRESS="$(cat "$TMP/dbus.addr")"

cat > "$TMP/cfg/pipewire/pipewire.conf.d/null.conf" <<'EOF'
context.objects = [
    { factory = adapter
      args = { factory.name = support.null-audio-sink node.name = "sink_a" node.description = "Sink A" media.class = "Audio/Sink" audio.channels = 2 audio.position = [ FL FR ] } }
    { factory = adapter
      args = { factory.name = support.null-audio-sink node.name = "sink_b" node.description = "Sink B" media.class = "Audio/Sink" audio.channels = 2 audio.position = [ FL FR ] } }
    { factory = adapter
      args = { factory.name = support.null-audio-sink node.name = "src_a" node.description = "Mic A" media.class = "Audio/Source/Virtual" audio.channels = 2 audio.position = [ FL FR ] } }
]
EOF

cat > "$TMP/cfg/wireplumber/wireplumber.conf.d/no-hw.conf" <<'EOF'
wireplumber.profiles = {
    main = {
        monitor.alsa = disabled
        monitor.bluez = disabled
        monitor.v4l2 = disabled
        monitor.libcamera = disabled
    }
}
EOF

pipewire 2>"$TMP/pw.err" &
PWPID=$!
for _ in $(seq 1 80); do [[ -S "$TMP/pipewire-0" ]] && break; sleep 0.05; done
[[ -S "$TMP/pipewire-0" ]]

wireplumber 2>"$TMP/wp.err" &
WPPID=$!
pipewire-pulse 2>"$TMP/pwp.err" &
PPID2=$!
for _ in $(seq 1 80); do [[ -S "$TMP/pulse/native" ]] && break; sleep 0.05; done
[[ -S "$TMP/pulse/native" ]]

for _ in $(seq 1 80); do
    if timeout 2 pactl list short sinks 2>/dev/null | grep -q sink_b &&
       timeout 2 pactl list short sources 2>/dev/null | grep -q src_a &&
       timeout 2 pactl info 2>/dev/null | grep -Eq 'Default Sink: sink_[ab]'; then
        break
    fi
    sleep 0.05
done
timeout 2 pactl set-default-sink sink_a
timeout 2 pactl set-default-source src_a
timeout 2 pactl set-sink-volume sink_a 50%
timeout 2 pactl set-sink-mute sink_a 0
timeout 2 pactl set-source-mute src_a 0

# Build a minimal Blood test harness around the real native/sound.c and src/status.blood.
mkdir -p "$TMP/pkg/src" "$TMP/pkg/native"
cp "$ROOT/src/rows.blood" "$ROOT/src/bus.blood" "$ROOT/src/status.blood" "$TMP/pkg/src/"
cp "$ROOT/native/sound.c" "$ROOT/native/sound.h" "$ROOT/native/events.h" "$TMP/pkg/native/"

cat > "$TMP/pkg/src/stubs.blood" <<'EOF'
namespace vampire

extern service Sound {
    fn start() -> bool = "sound_start"
    fn stop() = "sound_stop"
    fn connect() -> bool = "sound_connect"
    fn refresh() = "sound_refresh"
    fn next(mut kind: u32, mut index: u32, mut raw: u32, mut extra: u32, mut muted: bool) -> bool = "sound_next"
    fn name() -> std.ffi.CStr = "sound_name"
    fn label() -> std.ffi.CStr = "sound_label"
    fn set_volume(is_input: bool, name: [u8], channels: u32, raw: u32) = "sound_set_volume"
    fn set_mute(is_input: bool, name: [u8], muted: bool) = "sound_set_mute"
    fn set_default(is_input: bool, name: [u8]) = "sound_set_default"
}

extern service Bus {
    fn call(id: u32, fields: [u8]) -> bool = "stub_bus_call"
    fn watch(id: u32, rule: std.ffi.CStr) -> bool = "stub_bus_watch"
    fn answer(accept: bool, value: std.ffi.CStr) = "stub_bus_answer"
}

@repr(C) @derive(Copy)
struct Rect { x: i32, y: i32, w: i32, h: i32 }
struct Theme { background: u32 = 0, surface: u32 = 0, raised: u32 = 0, line: u32 = 0, text: u32 = 0, muted: u32 = 0, accent: u32 = 0 }
fn Theme.tint(t: Theme, s: u32) -> u32 { t.accent }
struct Canvas { t: Theme = Theme {} }
fn Canvas.fill(c: Canvas, x: i32, y: i32, w: i32, h: i32, rgb: u32) {}
fn Canvas.label_in(c: Canvas, x: i32, y: i32, w: i32, rgb: u32, s: str) {}
fn Canvas.label_right(c: Canvas, x: i32, y: i32, rgb: u32, s: str) {}
fn Canvas.px(c: Canvas, n: i32) -> i32 { n }
service Host {}
EOF

cat > "$TMP/pkg/native/stubs.c" <<'EOF'
#include "events.h"
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

bool stub_bus_call(uint32_t id, const char *fields, size_t len) { (void)id, (void)fields, (void)len; return false; }
bool stub_bus_watch(uint32_t id, const char *rule) { (void)id, (void)rule; return false; }
void stub_bus_answer(bool accept, const char *value) { (void)accept, (void)value; }
bool test_sdl_init(void) { return SDL_Init(SDL_INIT_EVENTS); }
void test_sdl_quit(void) { SDL_Quit(); }
uint64_t test_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
uint64_t test_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}
bool test_wait_event(int ms) {
    SDL_Event e;
    while (SDL_WaitEventTimeout(&e, ms)) {
        if (e.type == SDL_EVENT_USER && e.user.code == EVENT_SOUND) return true;
        ms = 0;
    }
    return false;
}
EOF

cat > "$TMP/pkg/package.blood" <<'EOF'
Package {
    name: "sound_e2e"
    version: "0.1.0"
    entry: "vampire.main"
    ffi: Ffi {
        symbols: ["sound_*", "stub_*", "test_*", "SDL_*"]
        linux: Link {
            c_sources: ["native/sound.c", "native/stubs.c"]
            libs: ["SDL3", "pulse"]
        }
    }
}
EOF

cat > "$TMP/pkg/src/driver.blood" <<'EOF'
namespace vampire

extern service T {
    fn init() -> bool = "test_sdl_init"
    fn quit() = "test_sdl_quit"
    fn now_ms() -> u64 = "test_now_ms"
    fn now_us() -> u64 = "test_now_us"
    fn wait_ev(ms: i32) -> bool = "test_wait_event"
}

fn pump(mut s: Status, rounds: i32) needs { Sound, T, std.sys.Fs } {
    for _ in 0..rounds {
        let now = T.now_ms()
        let _ = T.wait_ev(40)
        let _ = s.sound_event(now)
        let _ = s.turn(now)
    }
}

fn find_row(rows: Vec<Row>, title: str) -> u64 {
    for i in 0..rows.len() {
        if rows[i].title == title { return i }
    }
    999
}

pub fn main() -> u8 needs { std.sys.Stdio, std.sys.Fs, std.sys.Env } {
    provide { Sound, Bus, T } {
        let args = std.os.args()
        if !T.init() { return 1 }
        defer T.quit()

        if !args.is_empty() && args[0] == "noserver" {
            let st = Status { sysfs: "/nonexistent" }
            st.start(T.now_ms())
            pump(mut st, 10)
            if st.connected || !st.sound_summary().is_empty() {
                std.sys.Stdio.eprintln("FAIL: noserver reported connected")
                return 1
            }
            st.stop()
            std.sys.Stdio.eprintln("PASS: noserver silent and clean")
            return 0
        }

        if !args.is_empty() && args[0] == "phase1" {
            let st = Status { sysfs: "/nonexistent" }
            st.start(T.now_ms())
            defer st.stop()
            pump(mut st, 25)
            let rows = st.rows()
            if !st.connected || rows.len() != 3 {
                std.sys.Stdio.eprintln("FAIL: connected=${st.connected} rows=${rows.len()}")
                return 1
            }
            if st.current_volume() != 50 || st.default_sink != "sink_a" {
                std.sys.Stdio.eprintln("FAIL: initial vol=${st.current_volume()} sink=${st.default_sink}")
                return 1
            }
            // Hot-path timing.
            let t0 = T.now_us()
            for _ in 0..100 { let _ = st.turn(T.now_ms()) }
            let t1 = T.now_us()
            st.volume(5, T.now_ms())
            let t2 = T.now_us()
            let _ = st.rows()
            let t3 = T.now_us()
            std.sys.Stdio.eprintln("BENCH: 100x_turn=${t1 - t0}us volume=${t2 - t1}us rows=${t3 - t2}us")

            // Step volume +5 -> 55, then cap at 100.
            pump(mut st, 10)
            if st.current_volume() != 55 {
                std.sys.Stdio.eprintln("FAIL: expected 55 after +5, got ${st.current_volume()}")
                return 1
            }
            st.volume(100, T.now_ms())
            pump(mut st, 10)
            if st.current_volume() != 100 {
                std.sys.Stdio.eprintln("FAIL: expected cap at 100, got ${st.current_volume()}")
                return 1
            }
            // Mute output and mic.
            st.mute(T.now_ms())
            st.mic(T.now_ms())
            pump(mut st, 10)
            if !st.current_muted() || st.sound_summary() != "Muted" {
                std.sys.Stdio.eprintln("FAIL: output not muted")
                return 1
            }
            // Switch default sink to Sink B.
            let sb = find_row(st.rows(), "Sink B")
            if sb == 999 {
                std.sys.Stdio.eprintln("FAIL: Sink B row missing")
                return 1
            }
            st.choose(sb)
            pump(mut st, 12)
            if st.default_sink != "sink_b" {
                std.sys.Stdio.eprintln("FAIL: default_sink=${st.default_sink}")
                return 1
            }
            std.sys.Stdio.eprintln("PASS: phase1")
            return 0
        }

        if !args.is_empty() && args[0] == "reconnect" {
            let st = Status { sysfs: "/nonexistent" }
            st.start(T.now_ms())
            defer st.stop()
            pump(mut st, 20)
            if !st.connected {
                std.sys.Stdio.eprintln("FAIL: reconnect did not connect initially")
                return 1
            }
            std.sys.Stdio.write_out("READY\n") ?? ()
            // Wait for server death (up to 6s).
            let saw_down = false
            for _ in 0..150 {
                let now = T.now_ms()
                let _ = T.wait_ev(40)
                let _ = st.sound_event(now)
                let _ = st.turn(now)
                if !st.connected {
                    saw_down = true
                    break
                }
            }
            if !saw_down || !st.sound_summary().is_empty() {
                std.sys.Stdio.eprintln("FAIL: did not detect server death")
                return 1
            }
            std.sys.Stdio.write_out("DOWN\n") ?? ()
            // Wait for server return (up to 10s).
            let saw_up = false
            for _ in 0..250 {
                let now = T.now_ms()
                let _ = T.wait_ev(40)
                let _ = st.sound_event(now)
                let _ = st.turn(now)
                if st.connected && !st.sinks.is_empty() && !st.default_sink.is_empty() {
                    saw_up = true
                    break
                }
            }
            if !saw_up {
                std.sys.Stdio.eprintln("FAIL: did not reconnect after server return")
                return 1
            }
            std.sys.Stdio.eprintln("PASS: reconnect")
            return 0
        }
        1
    }
}
EOF

BUILD_FLAGS=()
if [[ "${SOUND_ASAN:-}" == "1" ]]; then
    BUILD_FLAGS+=(--asan)
fi
(cd "$TMP/pkg" && blood build "${BUILD_FLAGS[@]}" -o "$TMP/sound_driver")

# 1. No server at all: silent and clean.
XDG_RUNTIME_DIR="$TMP/empty" PIPEWIRE_RUNTIME_DIR="$TMP/empty" "$TMP/sound_driver" noserver

# 2. Volume, mute, mic mute, default switch (verified in Blood AND via pactl).
"$TMP/sound_driver" phase1
echo "Checking pactl state..."
timeout 2 pactl get-sink-volume sink_a | grep -q '100%'
timeout 2 pactl get-sink-mute sink_a | grep -q 'yes'
timeout 2 pactl get-source-mute src_a | grep -q 'yes'
timeout 2 pactl get-default-sink | grep -qx 'sink_b'
echo "PASS: pactl confirms volume=100%, sink mute=yes, mic mute=yes, default=sink_b"

# 3. Server death and return (kill pipewire-pulse, wait for DOWN, restart, wait for reconnect).
mkfifo "$TMP/fifo"
"$TMP/sound_driver" reconnect >"$TMP/fifo" 2>"$TMP/rec.err" &
DRIVER_PID=$!
exec 3<"$TMP/fifo"
read -r line <&3
[[ "$line" == "READY" ]] || { cat "$TMP/rec.err" >&2; exit 1; }
kill "$PPID2"
wait "$PPID2" 2>/dev/null || true
PPID2=""
read -r line <&3
[[ "$line" == "DOWN" ]] || { cat "$TMP/rec.err" >&2; exit 1; }
pipewire-pulse 2>"$TMP/pwp2.err" &
PPID2=$!
for _ in $(seq 1 80); do [[ -S "$TMP/pulse/native" ]] && break; sleep 0.05; done
wait "$DRIVER_PID"
exec 3<&-
cat "$TMP/rec.err" >&2
echo "PASS tests/sound.sh"
