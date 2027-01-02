#!/usr/bin/env bash
# `vampire session` on a private bus: what the bus starts opens its windows here, not on a display that came before.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
pids=()
cleanup() {
    local status=$?
    if ((status)); then tail -n 30 "$tmp"/*.log >&2 || true; fi
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true; done
    rm -rf -- "$tmp"
}
trap cleanup EXIT

export HOME=$tmp XDG_RUNTIME_DIR=$tmp DBUS_SESSION_BUS_ADDRESS=unix:path=$tmp/bus DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus
export PULSE_SERVER=unix:$tmp/no-audio SDL_VIDEO_DRIVER=offscreen DISPLAY=:77 WAYLAND_DISPLAY=old WAYLAND_SOCKET=
unset XDG_CONFIG_HOME XDG_CURRENT_DESKTOP XDG_SESSION_DESKTOP XDG_SESSION_TYPE XMODIFIERS

mkdir "$tmp/services"
cat >"$tmp/services/org.vampire.Probe.service" <<EOF
[D-BUS Service]
Name=org.vampire.Probe
Exec=/bin/sh -c "env >$tmp/new && mv $tmp/new $tmp/started"
EOF
cat >"$tmp/bus.conf" <<EOF
<busconfig>
  <type>session</type>
  <listen>unix:path=$tmp/bus</listen>
  <servicedir>$tmp/services</servicedir>
  <policy context="default"><allow send_destination="*"/><allow own="*"/><allow eavesdrop="true"/></policy>
</busconfig>
EOF
dbus-daemon --config-file="$tmp/bus.conf" --nofork 2>"$tmp/bus.log" &
pids+=("$!")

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
owned() {
    dbus-send --session --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.NameHasOwner \
        string:org.freedesktop.Notifications 2>/dev/null | grep -q 'boolean true'
}

await 'the bus' test -S "$tmp/bus"
"$root/vampire" session 2>"$tmp/session.log" &
session=$!
pids+=("$session")
await 'the desktop on the bus' owned
await 'its display' grep -qx "WAYLAND_DISPLAY=vampire-$session" "$tmp/session.log"
dbus-send --session --dest=org.vampire.Probe / org.vampire.Probe.Start
await 'a service started by the bus' test -s "$tmp/started"
for line in "WAYLAND_DISPLAY=vampire-$session" XDG_CURRENT_DESKTOP=Vampire XDG_SESSION_DESKTOP=vampire XDG_SESSION_TYPE=wayland; do
    grep -qx "$line" "$tmp/started" || { echo "FAIL: the service was not told $line" >&2; cat "$tmp/started" >&2; exit 1; }
done
grep -qx "$(sed -n '/^DISPLAY=/p' "$tmp/session.log")" "$tmp/started" || { echo 'FAIL: the service has another X display' >&2; exit 1; }
echo 'PASS: services the bus starts are told the display of this login.'
