#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
DAEMON_PID=""
FAKE_PID=""

cleanup() {
    if [[ -n "$FAKE_PID" ]]; then kill "$FAKE_PID" 2>/dev/null || true; wait "$FAKE_PID" 2>/dev/null || true; fi
    if [[ -n "$DAEMON_PID" ]]; then kill "$DAEMON_PID" 2>/dev/null || true; wait "$DAEMON_PID" 2>/dev/null || true; fi
    rm -rf "$TMP"
}
trap cleanup EXIT

cat > "$TMP/dbus.conf" <<'EOF'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
  <listen>unix:tmpdir=/tmp</listen>
  <policy context="default">
    <allow send_destination="*"/>
    <allow receive_sender="*"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF

dbus-daemon --config-file="$TMP/dbus.conf" --print-address=3 --nofork 3>"$TMP/addr" &
DAEMON_PID=$!
for _ in $(seq 1 50); do
    if [[ -s "$TMP/addr" ]]; then break; fi
    sleep 0.05
done
export DBUS_SYSTEM_BUS_ADDRESS="$(cat "$TMP/addr")"
test -n "$DBUS_SYSTEM_BUS_ADDRESS"

python3 "$ROOT/tests/bus.py" >"$TMP/fake.out" 2>"$TMP/fake.err" &
FAKE_PID=$!
for _ in $(seq 1 50); do
    if grep -q READY "$TMP/fake.out" 2>/dev/null; then break; fi
    sleep 0.05
done
grep -q READY "$TMP/fake.out" || { cat "$TMP/fake.err" >&2; exit 1; }

mkdir -p "$TMP/pkg/src" "$TMP/pkg/native"
cp "$ROOT/src/rows.blood" "$ROOT/src/bus.blood" "$ROOT/src/network.blood" "$ROOT/src/bluetooth.blood" "$TMP/pkg/src/"
cat > "$TMP/pkg/src/bus_host.blood" <<'EOF'
namespace vampire

@repr(transparent) @derive(Copy) struct EventLoop { priv raw: u64 }

extern service Bus {
    fn start(events: EventLoop) -> bool = "bus_start"
    fn stop() = "bus_stop"
    fn call(id: u32, fields: [u8]) -> bool = "bus_call"
    fn watch(id: u32, rule: std.ffi.CStr) -> bool = "bus_watch"
    fn next(mut id: u32, mut ok: bool) -> bool = "bus_next"
    fn text() -> std.ffi.CStr = "bus_text"
    fn answer(accept: bool, value: std.ffi.CStr) = "bus_answer"
}
EOF
cp "$ROOT"/native/{bus,link}.[ch] "$ROOT/native/events.h" "$TMP/pkg/native/"

cat > "$TMP/pkg/native/test_loop.c" <<'EOF'
#include <SDL3/SDL.h>
#include <wayland-server-core.h>
#include <stdbool.h>
#include "bus.h"

static struct wl_event_loop *g_loop = NULL;

bool test_bus_init(void) {
    SDL_Init(SDL_INIT_EVENTS);
    g_loop = wl_event_loop_create();
    return g_loop && bus_start(g_loop);
}

uint64_t test_bus_now(void) { return SDL_GetTicks(); }

void test_bus_pump(int ms) {
    if (g_loop) wl_event_loop_dispatch(g_loop, ms);
}

void test_bus_done(void) {
    bus_stop();
    if (g_loop) { wl_event_loop_destroy(g_loop); g_loop = NULL; }
    SDL_Quit();
}
EOF

cat > "$TMP/pkg/package.blood" <<'EOF'
Package {
    name: "bus_e2e"
    version: "0.1.0"
    entry: "vampire.main"
    ffi: Ffi {
        symbols: ["SDL_*", "TTF_*", "vp_*", "seat_*", "bus_*", "job_*", "test_bus_*"]
        linux: Link {
            c_sources: ["native/bus.c", "native/link.c", "native/test_loop.c"]
            libs: ["SDL3", "SDL3_ttf", "wayland-server", "xkbcommon", "systemd"]
        }
    }
}
EOF

cat > "$TMP/pkg/src/driver.blood" <<'EOF'
namespace vampire

extern service TestLoop {
    fn init() -> bool = "test_bus_init"
    fn now() -> u64 = "test_bus_now"
    fn pump(ms: i32) = "test_bus_pump"
    fn done() = "test_bus_done"
}

struct Driver {
    net: Network = Network {}
    blue: Bluetooth = Bluetooth {}
    /// The ids of the replies and signals heard so far.
    heard: Vec<u32> = []
}

fn Driver.count(d: Driver, id: u32) -> u64 {
    [seen for seen in d.heard if seen == id].len()
}

fn check(ok: bool, what: str) needs { std.sys.Stdio } {
    if !ok { std.sys.Stdio.eprintln("FAIL: $what") }
    assert ok
}

/// Delivers bus traffic until `done`, failing after five seconds.
fn Driver.until(mut d: Driver, what: str, done: Driver -> bool) needs { Bus, TestLoop, std.sys.Stdio } {
    let deadline = TestLoop.now() + 5000
    loop {
        TestLoop.pump(25)
        let id = 0u32
        let ok = false
        while Bus.next(mut id, mut ok) {
            let text = Bus.text().to_str() ?? ""
            if id == 0 || (id >= 200 && id < 300) {
                let _ = d.blue.event(id, ok, text)
            } else if id >= 100 && id < 200 {
                let _ = d.net.event(id, ok, text)
            }
            d.heard.push(id)
        }
        if done(d) { break }
        check(TestLoop.now() < deadline, what)
    }
}

fn find_row(rows: Vec<Row>, title: str) -> u64 {
    for i in 0..rows.len() {
        if rows[i].title == title { return i }
    }
    999
}

/// The row with that title, or an empty one.
fn row(rows: Vec<Row>, title: str) -> Row {
    rows.get_cloned(find_row(rows, title)) ?? Row { title: "" }
}

fn restart_svc(name: str) needs { Bus } {
    let _ = Bus.call(900, bus_fields(["org.vampire.TestControl", "/org/vampire/TestControl", "org.vampire.TestControl", "RestartService", "s", name.clone()]))
}

pub fn main() -> u8 needs { std.sys.Stdio } {
    provide { Bus, TestLoop } {
        check(TestLoop.init(), "bus init")
        defer TestLoop.done()

        let d = Driver {}
        d.net.start()
        d.blue.start()

        // 1. Initial listing: merged SavedHome (88), NewLab (64). BT hides unnamed dev_3, shows battery 77.
        d.until("initial listing", { d =>
            d.net.rows().len() == 3 && row(d.net.rows(), "SavedHome").level == 88 && row(d.net.rows(), "SavedHome").detail.contains("Saved")
                && d.blue.rows().len() == 3 && row(d.blue.rows(), "FakeBuds").level == 77
        })

        // 2. Open and close discovery on Bluetooth.
        d.blue.open()
        d.until("discovery starts", { d => d.blue.rows()[0].detail == "Scanning…" })
        d.blue.close()
        d.until("discovery stops", { d => d.blue.rows()[0].detail == "On" })

        // 3. Connect to a new WPA network: wrong password, then the right one.
        d.net.choose(find_row(d.net.rows(), "NewLab"))
        check(d.net.prompt() is .Some(_), "no password prompt for NewLab")
        d.net.respond(true, "wrongpass1")
        d.until("wrong password did not re-prompt", { d => d.net.prompt() is .Some(_) })
        check(d.net.take_error() == "Wrong password", "expected Wrong password error")
        d.net.respond(true, "correcthorse")
        d.until("NewLab did not connect", { d => d.net.summary() == "NewLab" && row(d.net.rows(), "NewLab").on })

        // 4. Disconnect NewLab.
        d.net.choose(find_row(d.net.rows(), "NewLab"))
        d.until("not Offline after disconnect", { d => d.net.summary() == "Offline" && !row(d.net.rows(), "NewLab").on })

        // 5. Forget SavedHome.
        d.net.forget(find_row(d.net.rows(), "SavedHome"))
        d.until("SavedHome still saved after forget", { d =>
            d.count(NET_DELETE) == 1 && !d.net.read.busy && !row(d.net.rows(), "SavedHome").detail.contains("Saved")
        })

        // 6. Radio off and on.
        d.net.choose(0)
        d.until("Wi-Fi still on after toggle off", { d => !d.net.rows()[0].on && !d.net.rows()[0].busy })
        d.net.choose(0)
        d.until("Wi-Fi still off after toggle on", { d => d.net.rows()[0].on && !d.net.rows()[0].busy })

        // 7. Pair FakeBuds with passkey confirmation -> Trusted -> Connected.
        d.blue.choose(find_row(d.blue.rows(), "FakeBuds"))
        d.until("no passkey confirmation prompt", { d => d.blue.prompt() is .Some(_) })
        d.blue.respond(true, "")
        d.until("FakeBuds did not connect", { d => d.blue.summary() == "FakeBuds" && d.blue.flow is .None })

        // 8. Reject pairing FakeKeys.
        d.blue.choose(find_row(d.blue.rows(), "FakeKeys"))
        d.until("no prompt for FakeKeys", { d => d.blue.prompt() is .Some(_) })
        d.blue.respond(false, "")
        d.until("rejected pairing never ended", { d => d.blue.flow is .None })
        check(!row(d.blue.rows(), "FakeKeys").on, "rejected FakeKeys connected")

        // 9. Forget FakeBuds.
        d.blue.forget(find_row(d.blue.rows(), "FakeBuds"))
        d.until("FakeBuds still present after forget", { d => find_row(d.blue.rows(), "FakeBuds") == 999 })

        // 10. Service restart for BlueZ and NetworkManager.
        restart_svc("org.bluez")
        d.until("BlueZ did not come back", { d => d.count(BT_REG_AGENT) == 2 && d.blue.summary() == "On" })
        restart_svc("org.freedesktop.NetworkManager")
        d.until("NetworkManager did not come back", { d => d.count(NET_SIG_OWNER) == 2 && d.net.summary() == "Offline" })

        std.sys.Stdio.eprintln("E2E OK")
        0
    }
}
EOF

(cd "$TMP/pkg" && blood build -o "$TMP/bus_driver")
"$TMP/bus_driver"

STATUS="$(dbus-send --system --print-reply=literal --dest=org.vampire.TestControl /org/vampire/TestControl org.vampire.TestControl.Status | tr -s ' ')"
echo "STATUS:$STATUS"
# Expect: 1 remaining NM conn (NewLab, broken wrong-pass profile deleted), 2 deleted (wrong NewLab + SavedHome),
# wifi on, 2 bt devs left (FakeBuds removed), bt agent registered twice (initial + restart),
# discovery started & stopped once.
echo "$STATUS" | grep -q "nm_conns=1"
echo "$STATUS" | grep -q "deleted=2"
echo "$STATUS" | grep -q "wifi=1"
echo "$STATUS" | grep -q "bt_devs=2"
echo "$STATUS" | grep -q "bt_regs=2"
echo "$STATUS" | grep -q "bt_starts=1"
echo "$STATUS" | grep -q "bt_stops=1"
echo "PASS tests/bus.sh"
