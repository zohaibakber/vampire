#!/usr/bin/env bash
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
build_home=$HOME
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

mkdir -p "$TMP/pkg/src"
for part in rows bus status queue link sound_server; do cp "$ROOT/src/$part.blood" "$TMP/pkg/src/"; done

cat > "$TMP/pkg/src/stubs.blood" <<'EOF'
namespace vampire

@derive(Copy) struct Rect { x: i32, y: i32, w: i32, h: i32 }
EOF

cat > "$TMP/pkg/package.blood" <<'EOF'
Package {
    name: "sound_e2e"
    version: "0.1.0"
    entry: "vampire.main"
    ffi: Ffi {}
}
EOF

cat > "$TMP/pkg/src/driver.blood" <<'EOF'
namespace vampire

layer World = { std.sys.Host, std.os.EpollSys, std.os.Libc }

linear struct Rig { st: Status, queue: Queue, server: SoundServer }

fn Rig.open() -> Rig needs { World } fails { std.os.Errno } {
    let st = Status { sysfs: "/nonexistent" }
    st.start(now_ms())
    Rig { st, queue: Queue.open()?, server: SoundServer.closed() }
}

fn Rig.close(move r: Rig) needs { World } {
    let Rig { queue, server, .. } = move r
    SoundServer.close(move server)
    Queue.close(move queue)
}

fn now_us() -> u64 needs { World } { std.sys.Clock.now() / 1000 }
fn now_ms() -> u64 needs { World } { now_us() / 1000 }

// As the desktop's own loop does it.
fn Rig.pump(mut r: Rig, rounds: i32) needs { World } {
    for _ in 0..rounds {
        for ask in std.mem.take(mut r.st.sound) {
            if ask != .Connect {
                r.server.send(ask, r.queue)
                continue
            }
            SoundServer.close(move std.mem.replace(mut r.server, SoundServer.open(sound_server_path(), sound_cookie().view_of(), r.queue)))
        }
        for fd in r.queue.news(40) { r.server.hear(fd, r.queue) }
        let _ = r.st.hear_sound(std.mem.take(mut r.server.news), now_ms())
        let _ = r.st.turn(now_ms())
    }
}

fn find_row(rows: Vec<Row>, title: str) -> u64 {
    for i in 0..rows.len() {
        if rows[i].title == title { return i }
    }
    999
}

pub fn main() -> u8 needs { std.sys.Host } fails { std.os.Errno } {
    provide { std.os.EpollSys, std.os.Libc } {
        let args = std.os.args()
        let r = Rig.open()?
        defer Rig.close(move r)

        if !args.is_empty() && args[0] == "noserver" {
            r.pump(10)
            if r.st.connected || !r.st.sound_summary().is_empty() {
                std.sys.Stdio.eprintln("FAIL: noserver reported connected")
                return 1
            }
            std.sys.Stdio.eprintln("PASS: noserver silent and clean")
            return 0
        }

        if !args.is_empty() && args[0] == "phase1" {
            r.pump(25)
            let rows = r.st.rows()
            if !r.st.connected || rows.len() != 3 {
                std.sys.Stdio.eprintln("FAIL: connected=${r.st.connected} rows=${rows.len()}")
                return 1
            }
            if r.st.current_volume() != 50 || r.st.default_sink != "sink_a" {
                std.sys.Stdio.eprintln("FAIL: initial vol=${r.st.current_volume()} sink=${r.st.default_sink}")
                return 1
            }
            let t0 = now_us()
            for _ in 0..100 { let _ = r.st.turn(now_ms()) }
            let t1 = now_us()
            r.st.volume(5, now_ms())
            let t2 = now_us()
            let _ = r.st.rows()
            let t3 = now_us()
            std.sys.Stdio.eprintln("BENCH: 100x_turn=${t1 - t0}us volume=${t2 - t1}us rows=${t3 - t2}us")

            r.pump(10)
            if r.st.current_volume() != 55 {
                std.sys.Stdio.eprintln("FAIL: expected 55 after +5, got ${r.st.current_volume()}")
                return 1
            }
            r.st.volume(100, now_ms())
            r.pump(10)
            if r.st.current_volume() != 100 {
                std.sys.Stdio.eprintln("FAIL: expected cap at 100, got ${r.st.current_volume()}")
                return 1
            }
            r.st.mute(now_ms())
            r.st.mic(now_ms())
            r.pump(10)
            if !r.st.current_muted() || r.st.sound_summary() != "Muted" {
                std.sys.Stdio.eprintln("FAIL: output not muted")
                return 1
            }
            let sb = find_row(r.st.rows(), "Sink B")
            if sb == 999 {
                std.sys.Stdio.eprintln("FAIL: Sink B row missing")
                return 1
            }
            r.st.choose(sb)
            r.pump(12)
            if r.st.default_sink != "sink_b" {
                std.sys.Stdio.eprintln("FAIL: default_sink=${r.st.default_sink}")
                return 1
            }
            std.sys.Stdio.eprintln("PASS: phase1")
            return 0
        }

        if !args.is_empty() && args[0] == "reconnect" {
            r.pump(20)
            if !r.st.connected {
                std.sys.Stdio.eprintln("FAIL: reconnect did not connect initially")
                return 1
            }
            std.sys.Stdio.write_out("READY\n") ?? ()
            let saw_down = false
            for _ in 0..150 {
                r.pump(1)
                if !r.st.connected {
                    saw_down = true
                    break
                }
            }
            if !saw_down || !r.st.sound_summary().is_empty() {
                std.sys.Stdio.eprintln("FAIL: did not detect server death")
                return 1
            }
            std.sys.Stdio.write_out("DOWN\n") ?? ()
            let saw_up = false
            for _ in 0..250 {
                r.pump(1)
                if r.st.connected && !r.st.sinks.is_empty() && !r.st.default_sink.is_empty() {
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
(cd "$TMP/pkg" && HOME="$build_home" blood build "${BUILD_FLAGS[@]}" -o "$TMP/sound_driver")

XDG_RUNTIME_DIR="$TMP/empty" PIPEWIRE_RUNTIME_DIR="$TMP/empty" "$TMP/sound_driver" noserver

"$TMP/sound_driver" phase1
echo "Checking pactl state..."
timeout 2 pactl get-sink-volume sink_a | grep -q '100%'
timeout 2 pactl get-sink-mute sink_a | grep -q 'yes'
timeout 2 pactl get-source-mute src_a | grep -q 'yes'
timeout 2 pactl get-default-sink | grep -qx 'sink_b'
echo "PASS: pactl confirms volume=100%, sink mute=yes, mic mute=yes, default=sink_b"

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
