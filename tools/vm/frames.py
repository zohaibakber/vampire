#!/usr/bin/env python3
"""How often an app gets to draw in the guest, with the mouse still and with it moving.

Boot with "vm.py up", log in as vamp, run vampire-session, then run this. An app that
draws all the time should keep most of its rate while the pointer moves.
"""
import json, socket, time
import vm

APP = r"""cat > /tmp/busy.sh <<'X'
#!/bin/sh
export XDG_RUNTIME_DIR=/run/user/1500 WAYLAND_DEBUG=1 LC_ALL=C.UTF-8
export WAYLAND_DISPLAY=$(basename /run/user/1500/vampire-*.lock .lock)
exec foot sh -c 'while :; do echo $RANDOM; sleep 0.004; done' 2>/tmp/frames.log
X
chmod +x /tmp/busy.sh; setsid su vamp -c /tmp/busy.sh >/dev/null 2>&1 &"""


def guest(command):
    return vm.guest_sh(command)[1].strip()


def connect():
    """One connection for all the movements: a real mouse reports hundreds a second."""
    s = socket.socket(socket.AF_UNIX)
    s.connect(str(vm.QMP))
    f = s.makefile("rw")
    f.readline()

    def send(command, **arguments):
        f.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
        f.flush()
        while "return" not in json.loads(f.readline()):
            pass
    send("qmp_capabilities")
    return send


def read():
    frames, ticks = guest(
        "grep -c 'wl_callback.*done' /tmp/frames.log;"
        "awk '{print $14+$15}' /proc/$(basename /run/user/1500/vampire-*.lock .lock | cut -d- -f2)/stat").split()
    return int(frames), int(ticks), time.time()


guest(APP)
time.sleep(2)
send = connect()
for moving in (False, True, False, True):
    before, moves = read(), 0
    while time.time() - before[2] < 4:
        if moving:
            step = 3 if moves // 100 % 2 else -3
            send("input-send-event", events=[{"type": "rel", "data": {"axis": "x", "value": step}}])
            moves += 1
        time.sleep(0.0015)
    after = read()
    seconds = after[2] - before[2]
    print(f"{'moving' if moving else 'still'}: {(after[0] - before[0]) / seconds:.0f} frames/s, "
          f"{moves / seconds:.0f} movements/s, CPU {(after[1] - before[1]) / seconds:.0f}%")
guest("pkill -x foot")
