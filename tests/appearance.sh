#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
export VAMPIRE=${VAMPIRE:-$root/vampire}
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
    rm -rf -- "$tmp"
}
trap cleanup EXIT

unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
unset XDG_CONFIG_HOME XDG_CONFIG_DIRS XDG_DATA_HOME XDG_CACHE_HOME XDG_STATE_HOME
unset XDG_CURRENT_DESKTOP VAMPIRE_SYNC_GSETTINGS GTK_THEME
export XDG_RUNTIME_DIR=$tmp HOME=$tmp/home
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$tmp/no-bus PULSE_SERVER=unix:$tmp/no-audio
mkdir -p "$HOME/.config/vampire" "$tmp/bin"
printf '[theme]\naccent = "#ff617b"\n' >"$HOME/.config/vampire/vampire.toml"

# Every server sees this shim, so a sync that should not happen is recorded instead of reaching dconf.
cat >"$tmp/bin/gsettings" <<EOF
#!/bin/sh
echo "\$*" >>"$tmp/gsettings.calls"
sleep 3
EOF
chmod +x "$tmp/bin/gsettings"
export PATH=$tmp/bin:$PATH

# No service directories: nothing can activate xdg-desktop-portal, so Vampire serves both names.
cat >"$tmp/bus.conf" <<EOF
<busconfig><type>session</type><listen>unix:path=$tmp/bus</listen><auth>EXTERNAL</auth>
<policy context="default"><allow own="*"/><allow send_destination="*"/><allow receive_sender="*"/></policy></busconfig>
EOF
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
private_bus() {
    dbus-daemon --config-file="$tmp/$1.conf" --nofork --print-address=3 3>"$tmp/$1.address" 2>"$tmp/$1-daemon.log" &
    pids+=("$!")
    await 'the private bus' test -s "$tmp/$1.address"
    export DBUS_SESSION_BUS_ADDRESS=$(<"$tmp/$1.address")
}
private_bus bus

Xvfb -displayfd 3 -screen 0 1280x900x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
pids+=("$!")
await 'Xvfb' test -s "$tmp/display"
export DISPLAY=:$(<"$tmp/display")

serve() {
    SDL_VIDEO_DRIVER=x11 "$VAMPIRE" --serve 2>"$tmp/$1.log" &
    server=$!
    pids+=("$server")
    await 'the Wayland socket' grep -q "WAYLAND_DISPLAY=vampire-$server" "$tmp/$1.log"
    await 'the control socket' test -S "$tmp/vampire-$server.sock"
    export VAMPIRE_SOCKET=$tmp/vampire-$server.sock SERVER_LOG=$tmp/$1.log SERVER_PID=$server
}

cat >"$tmp/portal.py" <<'PY'
import os, subprocess, time
from gi.repository import Gio, GLib

bus = Gio.bus_get_sync(Gio.BusType.SESSION)
PATH = '/org/freedesktop/portal/desktop'
FRONT = ('org.freedesktop.portal.Desktop', 'org.freedesktop.portal.Settings')
BACK = ('org.freedesktop.impl.portal.desktop.vampire', 'org.freedesktop.impl.portal.Settings')
NS = 'org.freedesktop.appearance'
ACCENT = (1.0, 0x61 / 255, 0x7b / 255)

def call(target, method, signature, *args, iface=None):
    name, default = target
    params = GLib.Variant(signature, args) if signature else None
    return bus.call_sync(name, PATH, iface or default, method, params, None, Gio.DBusCallFlags.NONE, 2000, None)

def read(target, key):
    return call(target, 'Read' if target is BACK else 'ReadOne', '(ss)', NS, key).unpack()[0]

def until(what, check, seconds=10):
    end = time.monotonic() + seconds
    while not check():
        assert time.monotonic() < end, f'timed out waiting for {what}'
        GLib.MainContext.default().iteration(False)
        time.sleep(0.01)

def ctl(*words):
    subprocess.run([os.environ['VAMPIRE'], 'ctl', *words], check=True, timeout=5)

def zombies():
    out = subprocess.run(['ps', '--ppid', os.environ['SERVER_PID'], '-o', 'stat='], capture_output=True, text=True).stdout
    return [s for s in out.split() if s.startswith('Z')]
PY

cat >"$tmp/gtk.py" <<'PY'
import gi
gi.require_version('Gtk', '4.0')
from gi.repository import GLib, Gtk

Gtk.init()
settings = Gtk.Settings.get_default()

def report(*_):
    scheme = settings.get_property('gtk-interface-color-scheme').value_nick
    prefer = settings.get_property('gtk-application-prefer-dark-theme')
    print(f'{scheme} prefer-dark-theme={prefer}', flush=True)

settings.connect('notify::gtk-interface-color-scheme', report)
settings.connect('notify::gtk-application-prefer-dark-theme', report)
report()
GLib.MainLoop().run()
PY

cat >"$tmp/live.py" <<'PY'
import struct
from ctypes import CDLL, byref, c_char_p, c_int, c_long, c_ubyte, c_ulong, c_void_p, POINTER, string_at
from portal import *

tmp = os.environ['XDG_RUNTIME_DIR']
config = os.path.join(os.environ['HOME'], '.config', 'vampire', 'vampire.toml')
signals = []
bus.signal_subscribe(None, None, 'SettingChanged', PATH, None, Gio.DBusSignalFlags.NONE,
                     lambda c, sender, path, iface, name, params: signals.append((iface, *params.unpack())))
ping = lambda: call(FRONT, 'Ping', None, iface='org.freedesktop.DBus.Peer')
ping()

for target in (FRONT, BACK):
    version = call(target, 'Get', '(ss)', target[1], 'version', iface='org.freedesktop.DBus.Properties').unpack()[0]
    assert version == 2, version
    expected = {'color-scheme': 1, 'accent-color': ACCENT, 'contrast': 0, 'reduced-motion': 0}
    for key, value in expected.items():
        assert read(target, key) == value, (target[1], key, read(target, key))
    assert call(target, 'ReadAll', '(as)', []).unpack()[0] == {NS: expected}
    assert call(target, 'ReadAll', '(as)', ['org.freedesktop.*']).unpack()[0] == {NS: expected}
    assert call(target, 'ReadAll', '(as)', ['org.gnome.*']).unpack()[0] == {}
    try:
        read(target, 'nope')
        raise AssertionError('an unknown key was answered')
    except GLib.Error as e:
        assert Gio.dbus_error_get_remote_error(e) == 'org.freedesktop.portal.Error.NotFound', e
wrapped = call(FRONT, 'Read', '(ss)', NS, 'color-scheme').get_child_value(0).get_variant()
assert wrapped.get_type_string() == 'v' and wrapped.get_variant().unpack() == 1, wrapped
print('PASS: both Settings interfaces report dark, #ff617b, normal contrast and full motion.')

nested = next(l[len('DISPLAY='):] for l in open(os.environ['SERVER_LOG']).read().splitlines() if l.startswith('DISPLAY='))
x = CDLL('libX11.so.6')
x.XOpenDisplay.restype = c_void_p
x.XInternAtom.restype = c_ulong
x.XGetSelectionOwner.restype = c_ulong
x.XInternAtom.argtypes = [c_void_p, c_char_p, c_int]
x.XGetSelectionOwner.argtypes = [c_void_p, c_ulong]
x.XGetWindowProperty.argtypes = [c_void_p, c_ulong, c_ulong, c_long, c_long, c_int, c_ulong, POINTER(c_ulong),
                                 POINTER(c_int), POINTER(c_ulong), POINTER(c_ulong), POINTER(POINTER(c_ubyte))]
x.XFree.argtypes = [c_void_p]
# Connecting starts Xwayland, which then stays up while this connection is open.
display = x.XOpenDisplay(nested.encode())
assert display, 'no Xwayland'
selection = x.XInternAtom(display, b'_XSETTINGS_S0', 0)
prop = x.XInternAtom(display, b'_XSETTINGS_SETTINGS', 0)

def xsettings():
    owner = x.XGetSelectionOwner(display, selection)
    if not owner:
        return {}
    kind, fmt, count, after, data = c_ulong(), c_int(), c_ulong(), c_ulong(), POINTER(c_ubyte)()
    x.XGetWindowProperty(display, owner, prop, 0, 1024, 0, prop, byref(kind), byref(fmt), byref(count),
                         byref(after), byref(data))
    if not count.value:
        return {}
    raw = string_at(data, count.value)
    x.XFree(data)
    assert raw[0] in (0, 1), f'byte order {raw[0]} would be rejected by GTK'
    end = '<' if raw[0] == 0 else '>'
    total = struct.unpack_from(end + 'I', raw, 8)[0]
    at, out = 12, {}
    for _ in range(total):
        assert raw[at] == 0, 'not an integer setting'
        length = struct.unpack_from(end + 'H', raw, at + 2)[0]
        name = raw[at + 4:at + 4 + length].decode()
        at += 4 + (length + 3) // 4 * 4
        out[name] = struct.unpack_from(end + 'i', raw, at + 4)[0]
        at += 8
    assert at == len(raw), (at, len(raw))
    return out

PREFER = 'Gtk/ApplicationPreferDarkTheme'
until('XSETTINGS', lambda: xsettings().get(PREFER) == 1)
assert xsettings()['Xft/DPI'] == 96 * 1024, xsettings()

for command, scheme, prefer in (('light', 2, 0), ('dark', 1, 1), ('toggle', 2, 0), ('toggle', 1, 1)):
    signals.clear()
    ctl('appearance', command)
    wanted = [(target[1], NS, 'color-scheme', scheme) for target in (FRONT, BACK)]
    until(f'SettingChanged after appearance {command}', lambda: all(s in signals for s in wanted))
    ping()
    assert not [s for s in signals if s[2] == 'accent-color'], signals
    for target in (FRONT, BACK):
        assert read(target, 'color-scheme') == scheme and read(target, 'accent-color') == ACCENT
    until(f'XSETTINGS after {command}', lambda: xsettings().get(PREFER) == prefer)
print('PASS: ctl appearance light, dark and toggle reach both portal interfaces and XSETTINGS.')

signals.clear()
text = open(config).read().replace('#ff617b', '#336699')
open(config, 'w').write(text + '\n[panel]\nreduce_motion = true\n')
colour = (0x33 / 255, 0x66 / 255, 0x99 / 255)
wanted = [(target[1], NS, key, value) for target in (FRONT, BACK)
          for key, value in (('accent-color', colour), ('reduced-motion', 1))]
until('SettingChanged after editing vampire.toml', lambda: all(s in signals for s in wanted))
assert read(FRONT, 'color-scheme') == 1
print('PASS: editing vampire.toml broadcasts the accent colour and reduced motion.')

assert not os.path.exists(os.path.join(tmp, 'gsettings.calls')), 'gsettings ran outside a Vampire session'
assert not zombies(), zombies()
PY

cat >"$tmp/app.py" <<'PY'
import sys
from portal import *

tmp = os.environ['XDG_RUNTIME_DIR']
server = int(os.environ['SERVER_PID'])

def owner(name):
    return bus.call_sync('org.freedesktop.DBus', '/org/freedesktop/DBus', 'org.freedesktop.DBus',
                         'GetConnectionUnixProcessID', GLib.Variant('(s)', (name,)), None,
                         Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]

assert owner(BACK[0]) == server

gtk_log = os.path.join(tmp, 'gtk.log')
env = dict(os.environ, WAYLAND_DISPLAY=f'vampire-{server}', GDK_BACKEND='wayland', GSETTINGS_BACKEND='memory',
           GTK_A11Y='none')
env.pop('DISPLAY')
env.pop('GDK_DEBUG', None)
gtk = subprocess.Popen([sys.executable, os.path.join(tmp, 'gtk.py')], env=env, stdout=open(gtk_log, 'w'),
                       stderr=open(os.path.join(tmp, 'gtk-errors.log'), 'w'))

def gtk_says(scheme):
    lines = open(gtk_log).read().splitlines()
    return bool(lines) and lines[-1].split()[0] == scheme

try:
    until('GTK to start dark', lambda: gtk_says('dark'), 30)
    assert owner(FRONT[0]) != server, 'Vampire took the name of an installed portal'
    for command, nick in (('light', 'light'), ('dark', 'dark'), ('toggle', 'light'), ('toggle', 'dark')):
        ctl('appearance', command)
        until(f'GTK to turn {nick}', lambda: gtk_says(nick))
        assert gtk.poll() is None, 'the GTK app exited'
finally:
    gtk.kill()
    gtk.wait()
print('PASS: a running GTK4 app follows ctl appearance through xdg-desktop-portal and vampire.portal.')
print('GTK4 reported:', ', '.join(open(gtk_log).read().splitlines()))
PY

cat >"$tmp/sync.py" <<'PY'
from portal import *

calls = os.path.join(os.environ['XDG_RUNTIME_DIR'], 'gsettings.calls')
prefix = 'set org.gnome.desktop.interface color-scheme '

def made():
    return open(calls).read().splitlines() if os.path.exists(calls) else []

until('the startup sync', lambda: made() == [prefix + 'prefer-dark'])
for command, scheme, count in (('light', 2, 2), ('dark', 1, 3)):
    start = time.monotonic()
    ctl('appearance', command)
    until(f'{command} on the portal', lambda: read(FRONT, 'color-scheme') == scheme)
    until(f'gsettings for {command}', lambda: len(made()) == count)
    assert time.monotonic() - start < 2.5, 'the desktop waited for gsettings'
assert made() == [prefix + v for v in ('prefer-dark', 'prefer-light', 'prefer-dark')], made()
assert not zombies(), zombies()
print('PASS: an opted-in session syncs gsettings without blocking or leaving zombies.')
PY

export PYTHONPATH=$tmp PYTHONDONTWRITEBYTECODE=1
serve server
python3 "$tmp/live.py"

kill "$server"
wait "$server" 2>/dev/null || true
VAMPIRE_SYNC_GSETTINGS=1 serve sync
python3 "$tmp/sync.py"
kill "$server"
wait "$server" 2>/dev/null || true

# The installed path: xdg-desktop-portal owns the public name and reads Vampire through the packaged files.
mkdir -p "$tmp/portals" "$tmp/services"
cp "$root/packaging/vampire.portal" "$root/packaging/vampire-portals.conf" "$tmp/portals/"
cat >"$tmp/services/org.freedesktop.portal.Desktop.service" <<EOF
[D-BUS Service]
Name=org.freedesktop.portal.Desktop
Exec=/usr/bin/env XDG_CURRENT_DESKTOP=Vampire XDG_DESKTOP_PORTAL_DIR=$tmp/portals GSETTINGS_BACKEND=memory /usr/lib/xdg-desktop-portal
EOF
sed -e "s|path=$tmp/bus<|path=$tmp/installed<|" -e "s|<auth>|<servicedir>$tmp/services</servicedir><auth>|" \
    "$tmp/bus.conf" >"$tmp/installed.conf"
private_bus installed
printf '[theme]\naccent = "#ff617b"\n' >"$HOME/.config/vampire/vampire.toml"
serve installed-server
python3 "$tmp/app.py"
echo 'Appearance OK'
