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
  <listen>unix:path=@BUS@</listen>
  <policy context="default">
    <allow send_destination="*"/>
    <allow receive_sender="*"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF

sed -i "s|@BUS@|$TMP/system_bus|" "$TMP/dbus.conf"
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

mkdir -p "$TMP/pkg/src"
cp "$ROOT"/src/{rows,bus,network,wifi,bluetooth,wire,link,bus_link,system_bus,queue}.blood "$TMP/pkg/src/"

cat > "$TMP/pkg/package.blood" <<'EOF'
Package {
    name: "bus_e2e"
    version: "0.1.0"
    entry: "vampire.main"
    ffi: Ffi {}
}
EOF

cat > "$TMP/pkg/src/driver.blood" <<'EOF'
namespace vampire

struct Driver {
    net: Network = Network {}
    blue: Bluetooth = Bluetooth {}
    heard: Vec<u32> = []
    turns: u64 = 0
}

// The desktop's side of the bus, as the loop runs it.
linear struct BusSide { bus: SystemBus, queue: Queue }

fn Driver.count(d: Driver, id: u32) -> u64 {
    [seen for seen in d.heard if seen == id].len()
}

fn check(ok: bool, what: str) needs { std.sys.Stdio } {
    if !ok { std.sys.Stdio.eprintln("FAIL: $what") }
    assert ok
}

fn Driver.send(mut d: Driver, mut h: BusSide) needs { std.sys.Net, std.os.EpollSys } {
    let ops = std.mem.take(mut d.net.outbox)
    ops.append_move(std.mem.take(mut d.blue.outbox))
    for op in move ops {
        match move op {
            .Watch { id, rule } => if !h.bus.watch(id, rule, h.queue) { d.unsent(id) },
            .Answer { accept, value } => h.bus.answer(accept, value, h.queue),
            .Call { id, fields } => if !h.bus.call(id, fields.view_of(), d.turns * 25, h.queue) { d.unsent(id) },
        }
    }
}

fn Driver.unsent(mut d: Driver, id: u32) { if id >= 100 && id < 200 { d.net.unsent(id) } else { d.blue.unsent(id) } }

fn Driver.until(mut d: Driver, mut h: BusSide, what: str, done: Driver -> bool) needs { std.sys.Host, std.os.EpollSys } {
    let deadline = d.turns + 200
    loop {
        d.send(mut h)
        std.sys.Clock.sleep(std.time.millis(25))
        d.turns += 1
        for fd in h.queue.news() { h.bus.hear(fd, d.turns * 25, h.queue) }
        for reply in std.mem.take(mut h.bus.replies) {
            if reply.id == 0 || (reply.id >= 200 && reply.id < 300) { let _ = d.blue.event(reply.id, reply.ok, reply.text) }
            else if reply.id >= 100 && reply.id < 200 { let _ = d.net.event(reply.id, reply.ok, reply.text) }
            d.heard.push(reply.id)
        }
        d.send(mut h)
        if done(d) { break }
        check(d.turns < deadline, what)
    }
}

fn find_row(rows: Vec<Row>, title: str) -> u64 {
    for i in 0..rows.len() {
        if rows[i].title == title { return i }
    }
    999
}

fn row(rows: Vec<Row>, title: str) -> Row {
    rows.get_cloned(find_row(rows, title)) ?? Row { title: "" }
}

fn restart_svc(mut h: BusSide, name: str) needs { std.sys.Net, std.os.EpollSys } {
    let _ = h.bus.call(900, bus_fields(["org.vampire.TestControl", "/org/vampire/TestControl", "org.vampire.TestControl", "RestartService", "s", name.clone()]).view_of(), 0, h.queue)
}

pub fn main() -> u8 needs { std.sys.Host } {
    provide { std.os.EpollSys, std.os.Libc } {
        let queue = Queue.open() catch { std.os.Errno { .. } => return 1 }
        let bus = SystemBus.open(system_bus_path(std.sys.Env.var("DBUS_SYSTEM_BUS_ADDRESS") ?? ""), queue)
        check(bus.live(), "bus init")
        let h = BusSide { bus: move bus, queue: move queue }
        defer {
            let BusSide { bus: b, queue: q } = move h
            SystemBus.close(move b)
            Queue.close(move q)
        }

        let d = Driver {}
        d.net.start()
        d.blue.start()

        d.until(mut h, "initial listing", { d =>
            d.net.rows().len() == 3 && row(d.net.rows(), "SavedHome").level == 88 && row(d.net.rows(), "SavedHome").detail.contains("Saved")
                && d.blue.rows().len() == 3 && row(d.blue.rows(), "FakeBuds").level == 77
        })

        let network_reads = d.count(NET_READ)
        d.blue.open()
        d.until(mut h, "discovery starts", { d => d.blue.rows()[0].detail == "Scanning…" })
        d.blue.close()
        d.until(mut h, "discovery stops", { d => d.blue.rows()[0].detail == "On" })
        check(d.count(BT_SIG_PROPS) == 2, "missing Bluetooth discovery signals")
        check(d.count(NET_SIG_PROPS) == 0 && d.count(NET_READ) == network_reads && !d.net.read.busy,
            "Bluetooth discovery refreshed NetworkManager")

        let bluetooth_reads = d.count(BT_READ)
        d.net.choose(find_row(d.net.rows(), "NewLab"))
        check(d.net.prompt() is .Some(_), "no password prompt for NewLab")
        d.net.respond(true, "wrongpass1")
        d.until(mut h, "wrong password did not re-prompt", { d => d.net.prompt() is .Some(_) })
        check(d.net.take_error() == "Wrong password", "expected Wrong password error")
        d.net.respond(true, "correcthorse")
        d.until(mut h, "NewLab did not connect", { d => d.net.summary() == "NewLab" && row(d.net.rows(), "NewLab").on })

        d.net.choose(find_row(d.net.rows(), "NewLab"))
        d.until(mut h, "not Offline after disconnect", { d => d.net.summary() == "Offline" && !row(d.net.rows(), "NewLab").on })

        d.net.forget(find_row(d.net.rows(), "SavedHome"))
        d.until(mut h, "SavedHome still saved after forget", { d =>
            d.count(NET_DELETE) == 1 && !d.net.read.busy && !row(d.net.rows(), "SavedHome").detail.contains("Saved")
        })

        d.net.choose(0)
        d.until(mut h, "Wi-Fi still on after toggle off", { d => !d.net.rows()[0].on && !d.net.rows()[0].busy })
        d.net.choose(0)
        d.until(mut h, "Wi-Fi still off after toggle on", { d => d.net.rows()[0].on && !d.net.rows()[0].busy })
        check(d.count(NET_SIG_PROPS) == 2, "missing Wi-Fi radio signals")
        check(d.count(BT_SIG_PROPS) == 2 && d.count(BT_READ) == bluetooth_reads && !d.blue.read.busy,
            "Wi-Fi changes refreshed BlueZ")

        d.blue.choose(find_row(d.blue.rows(), "FakeBuds"))
        d.until(mut h, "no passkey confirmation prompt", { d => d.blue.prompt() is .Some(_) })
        d.blue.respond(true, "")
        d.until(mut h, "FakeBuds did not connect", { d => d.blue.summary() == "FakeBuds" && d.blue.flow is .None })

        d.blue.choose(find_row(d.blue.rows(), "FakeKeys"))
        d.until(mut h, "no prompt for FakeKeys", { d => d.blue.prompt() is .Some(_) })
        d.blue.respond(false, "")
        d.until(mut h, "rejected pairing never ended", { d => d.blue.flow is .None })
        check(!row(d.blue.rows(), "FakeKeys").on, "rejected FakeKeys connected")

        d.blue.forget(find_row(d.blue.rows(), "FakeBuds"))
        d.until(mut h, "FakeBuds still present after forget", { d => find_row(d.blue.rows(), "FakeBuds") == 999 })

        restart_svc(mut h, "org.bluez")
        d.until(mut h, "BlueZ did not come back", { d => d.count(BT_REG_AGENT) == 2 && d.blue.summary() == "On" })
        restart_svc(mut h, "org.freedesktop.NetworkManager")
        d.until(mut h, "NetworkManager did not come back", { d => d.count(NET_SIG_OWNER) == 2 && d.net.summary() == "Offline" })

        std.sys.Stdio.eprintln("E2E OK")
        0
    }
}
EOF

(cd "$TMP/pkg" && blood build -o "$TMP/bus_driver")
"$TMP/bus_driver"

STATUS="$(dbus-send --system --print-reply=literal --dest=org.vampire.TestControl /org/vampire/TestControl org.vampire.TestControl.Status | tr -s ' ')"
echo "STATUS:$STATUS"
echo "$STATUS" | grep -q "nm_conns=1"
echo "$STATUS" | grep -q "deleted=2"
echo "$STATUS" | grep -q "wifi=1"
echo "$STATUS" | grep -q "bt_devs=2"
echo "$STATUS" | grep -q "bt_regs=2"
echo "$STATUS" | grep -q "bt_starts=1"
echo "$STATUS" | grep -q "bt_stops=1"
echo "PASS tests/bus.sh"
