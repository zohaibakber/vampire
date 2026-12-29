#!/usr/bin/env bash
# End-to-end notifications and MPRIS test on a private Xvfb + private session bus.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TMP="$(mktemp -d)"
PIDS=()

cleanup() {
    local status=$? i
    if ((status)); then
        for log in "$TMP"/*.log; do
            [[ -e $log ]] || continue
            echo "--- ${log##*/}" >&2
            tail -n 30 "$log" >&2
        done
    fi
    for ((i = ${#PIDS[@]} - 1; i >= 0; i--)); do
        kill "${PIDS[i]}" 2>/dev/null || true
        wait "${PIDS[i]}" 2>/dev/null || true
    done
    rm -rf -- "$TMP"
}
trap cleanup EXIT

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
export XDG_RUNTIME_DIR="$TMP"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$TMP/none"  # the real one would change the bar mid-test
export HOME="$TMP/home"
mkdir -p "$HOME"

cat > "$TMP/dbus.conf" <<'EOF'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=/tmp</listen>
  <policy context="default">
    <allow send_destination="*"/>
    <allow receive_sender="*"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF

dbus-daemon --config-file="$TMP/dbus.conf" --print-address=3 --nofork 3>"$TMP/addr" 2>"$TMP/dbus.log" &
PIDS+=("$!")
for _ in $(seq 1 100); do [[ -s "$TMP/addr" ]] && break; sleep 0.02; done
export DBUS_SESSION_BUS_ADDRESS="$(<"$TMP/addr")"
test -n "$DBUS_SESSION_BUS_ADDRESS"

Xvfb -displayfd 3 -screen 0 1040x660x24 -nolisten tcp 3>"$TMP/display" 2>"$TMP/xvfb.log" &
PIDS+=("$!")
for _ in $(seq 1 100); do [[ -s "$TMP/display" ]] && break; sleep 0.02; done
export DISPLAY=":$(<"$TMP/display")"

VAMPIRE_BIN="${VAMPIRE_BIN:-$ROOT/vampire}"
SDL_VIDEO_DRIVER=x11 SDL_VIDEO_WINDOW_POS=0,0 "$VAMPIRE_BIN" --serve 2>"$TMP/server.log" &
VPID=$!
PIDS+=("$VPID")
export VAMPIRE_BIN VAMPIRE_PID="$VPID" VAMPIRE_SOCKET="$TMP/vampire-$VPID.sock"

for _ in $(seq 1 250); do
    [[ -S "$VAMPIRE_SOCKET" ]] && grep -q "WAYLAND_DISPLAY=" "$TMP/server.log" && break
    sleep 0.02
done
[[ -S "$VAMPIRE_SOCKET" ]] || { echo "FAIL: vampire socket did not appear" >&2; exit 1; }

python3 "$ROOT/tests/notify.py"
echo "PASS tests/notify.sh"
