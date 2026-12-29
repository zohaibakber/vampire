#!/usr/bin/env python3
"""Drives Vampire's notifications and media keys on a private session bus and display."""
import ctypes
import ctypes.util
import os
import subprocess
import sys
import time
import threading

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib


def x11_helper():
    """Minimal X11/XTest helper using ctypes (no C compile needed)."""
    x11_name = ctypes.util.find_library("X11") or "libX11.so.6"
    xtst_name = ctypes.util.find_library("Xtst") or "libXtst.so.6"
    x11 = ctypes.CDLL(x11_name)
    xtst = ctypes.CDLL(xtst_name)
    x11.XOpenDisplay.restype = ctypes.c_void_p
    x11.XDefaultRootWindow.restype = ctypes.c_ulong
    x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
    x11.XGetImage.restype = ctypes.c_void_p
    x11.XGetImage.argtypes = [
        ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
        ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_int,
    ]
    x11.XDestroyImage.argtypes = [ctypes.c_void_p]
    x11.XGetPixel.restype = ctypes.c_ulong
    x11.XGetPixel.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    x11.XFlush.argtypes = [ctypes.c_void_p]
    x11.XKeysymToKeycode.restype = ctypes.c_ubyte
    x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    x11.XStringToKeysym.restype = ctypes.c_ulong
    x11.XStringToKeysym.argtypes = [ctypes.c_char_p]
    xtst.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
    xtst.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
    xtst.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]

    dpy = x11.XOpenDisplay(None)
    assert dpy, "cannot open X display"
    root = x11.XDefaultRootWindow(dpy)
    x11.XQueryTree.argtypes = [
        ctypes.c_void_p, ctypes.c_ulong,
        ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
        ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)), ctypes.POINTER(ctypes.c_uint),
    ]
    x11.XGetGeometry.argtypes = [
        ctypes.c_void_p, ctypes.c_ulong,
        ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
        ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
        ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
    ]

    def find_win():
        rr, pp = ctypes.c_ulong(), ctypes.c_ulong()
        ch, nc = ctypes.POINTER(ctypes.c_ulong)(), ctypes.c_uint()
        x11.XQueryTree(dpy, root, ctypes.byref(rr), ctypes.byref(pp), ctypes.byref(ch), ctypes.byref(nc))
        for i in range(nc.value):
            r = ctypes.c_ulong()
            x, y = ctypes.c_int(), ctypes.c_int()
            w, h, b, d = ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint()
            x11.XGetGeometry(dpy, ch[i], ctypes.byref(r), ctypes.byref(x), ctypes.byref(y),
                             ctypes.byref(w), ctypes.byref(h), ctypes.byref(b), ctypes.byref(d))
            if w.value == 1040 and h.value == 660:
                return ch[i], x.value, y.value
        return root, 0, 0

    win, wx, wy = find_win()
    assert win != root, "Vampire window not found"
    x11.XMoveWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int]
    x11.XSetInputFocus.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
    x11.XMoveWindow(dpy, win, 0, 0)
    x11.XSetInputFocus(dpy, win, 1, 0)  # RevertToPointerRoot
    x11.XFlush(dpy)
    wx, wy = 0, 0

    def region_hash(x, y, w, h):
        img = x11.XGetImage(dpy, win, x, y, w, h, 0xFFFFFFFF, 2)  # ZPixmap
        if not img:
            raise RuntimeError("XGetImage failed")
        try:
            vals = []
            # Sample every 4px horizontally and vertically for speed.
            for yy in range(0, h, 4):
                for xx in range(0, w, 4):
                    vals.append(x11.XGetPixel(img, xx, yy) & 0xFFFFFF)
            return bytes(v for px in vals for v in (px & 0xFF, (px >> 8) & 0xFF, (px >> 16) & 0xFF))
        finally:
            x11.XDestroyImage(img)

    def click(x, y, button=1):
        xtst.XTestFakeMotionEvent(dpy, -1, wx + x, wy + y, 0)
        xtst.XTestFakeButtonEvent(dpy, button, 1, 0)
        xtst.XTestFakeButtonEvent(dpy, button, 0, 0)
        x11.XFlush(dpy)

    def key(name):
        sym = x11.XStringToKeysym(name.encode())
        kc = x11.XKeysymToKeycode(dpy, sym)
        assert kc, f"no keycode for {name}"
        xtst.XTestFakeKeyEvent(dpy, kc, 1, 0)
        xtst.XTestFakeKeyEvent(dpy, kc, 0, 0)
        x11.XFlush(dpy)

    return region_hash, click, key


def main():
    region, click, key = x11_helper()
    vampire_socket = os.environ["VAMPIRE_SOCKET"]
    vampire_pid = int(os.environ["VAMPIRE_PID"])

    def ctl(cmd):
        r = subprocess.run([os.environ["VAMPIRE_BIN"], "ctl", *cmd.split()], capture_output=True, text=True)
        assert r.returncode == 0, f"ctl {cmd!r} failed: {r.stderr}"

    loop = GLib.MainLoop()
    ctx = GLib.MainContext.default()

    def pump(timeout=0.05):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            while ctx.pending():
                ctx.iteration(False)
            time.sleep(0.01)

    def wait_for(pred, desc, timeout=5.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            while ctx.pending():
                ctx.iteration(False)
            if pred():
                return
            time.sleep(0.02)
        raise AssertionError(f"timed out waiting for {desc}")

    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    N_NAME = "org.freedesktop.Notifications"
    N_PATH = "/org/freedesktop/Notifications"
    N_IFACE = "org.freedesktop.Notifications"

    # Wait for Vampire to own org.freedesktop.Notifications.
    def has_owner():
        res = bus.call_sync(
            "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "NameHasOwner", GLib.Variant("(s)", (N_NAME,)), None, Gio.DBusCallFlags.NONE, 2000, None,
        )
        return res.unpack()[0]

    wait_for(has_owner, "org.freedesktop.Notifications owner")

    closed_events = []
    action_events = []

    def on_signal(conn, sender, path, iface, sig, params):
        vals = params.unpack()
        if sig == "NotificationClosed":
            closed_events.append(vals)
        elif sig == "ActionInvoked":
            action_events.append(vals)

    bus.signal_subscribe(
        None, N_IFACE, None, N_PATH, None, Gio.DBusSignalFlags.NONE, on_signal,
    )

    def notify(app="test", replaces=0, icon="", summary="hi", body="there", actions=None, hints=None, timeout=-1):
        actions = actions or []
        hints = hints or {}
        res = bus.call_sync(
            N_NAME, N_PATH, N_IFACE, "Notify",
            GLib.Variant("(susssasa{sv}i)", (app, replaces, icon, summary, body, actions, hints, timeout)),
            GLib.VariantType("(u)"), Gio.DBusCallFlags.NONE, 5000, None,
        )
        return res.unpack()[0]

    def close_n(nid):
        bus.call_sync(
            N_NAME, N_PATH, N_IFACE, "CloseNotification",
            GLib.Variant("(u)", (nid,)), None, Gio.DBusCallFlags.NONE, 5000, None,
        )

    # 1. Capabilities and ServerInformation.
    caps = bus.call_sync(N_NAME, N_PATH, N_IFACE, "GetCapabilities", None, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]
    assert set(caps) == {"body", "actions", "persistence"}, f"unexpected caps: {caps}"
    info = bus.call_sync(N_NAME, N_PATH, N_IFACE, "GetServerInformation", None, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()
    assert info[0] == "Vampire" and info[3] == "1.2", f"unexpected info: {info}"
    print("PASS: capabilities and server info")

    # Top-right popup area in 1040x660 window (area is x=6,y=48,w=1028,h=572 -> card x=686..1026, y=56..160).
    POP = (680, 52, 352, 120)
    BELL = (300, 6, 618, 32)  # the bar up to the clock: where the bell lands depends on the battery
    pump(0.25)
    base_pop = region(*POP)
    base_bell = region(*BELL)

    # 2. Show (prefer notify-send if installed to also prove CLI compatibility).
    if subprocess.run(["which", "notify-send"], capture_output=True).returncode == 0:
        subprocess.run(["notify-send", "-t", "5000", "Hello", "<b>World</b> &amp; friends"], check=True)
    else:
        notify(summary="Hello", body="<b>World</b> &amp; friends", timeout=5000)
    wait_for(lambda: region(*POP) != base_pop, "popup to appear")
    wait_for(lambda: region(*BELL) != base_bell, "bell unread dot")
    print("PASS: show notification and unread dot")

    # 3. Replace.
    id1 = notify(summary="First", body="one", timeout=0)
    pump(0.1)
    id2 = notify(replaces=id1, summary="Second", body="two", timeout=0)
    assert id2 == id1, f"replace changed id: {id1} -> {id2}"
    close_n(id1)
    wait_for(lambda: (id1, 3) in closed_events, "close after replace")
    print("PASS: replace notification")

    # 4. Expire.
    closed_events.clear()
    exp_id = notify(summary="Expiring", body="bye", timeout=350)
    wait_for(lambda: (exp_id, 1) in closed_events, "NotificationClosed reason 1 (expired)", timeout=3.0)
    print("PASS: expire notification")

    # Clear all popups left from notify-send.
    ctl("notifications")
    pump(0.15)
    key("Escape")
    pump(0.15)
    wait_for(lambda: region(*BELL) == base_bell, "bell unread cleared after opening panel")
    # Close any remaining popups via Clear all.
    ctl("notifications")
    pump(0.1)
    key("Down")
    key("Return")
    key("Escape")
    pump(0.2)
    wait_for(lambda: region(*POP) == base_pop, "popups cleared")

    # 5. Action click (button), default click (body), right-click dismiss.
    closed_events.clear()
    action_events.clear()
    act_id = notify(summary="Msg", body="tap reply", actions=["default", "Open", "reply", "Reply"], timeout=0)
    wait_for(lambda: region(*POP) != base_pop, "action card visible")
    # Card is x=686, y=56, w=340, h=104. Single non-default button: x=700..1016, y=122..150.
    click(800, 136, button=1)
    wait_for(lambda: (act_id, "reply") in action_events and (act_id, 2) in closed_events, "action button signal")

    action_events.clear()
    closed_events.clear()
    def_id = notify(summary="Default", body="tap card", actions=["default", "Open"], timeout=0)
    wait_for(lambda: region(*POP) != base_pop, "default action card visible")
    click(800, 80, button=1)
    wait_for(lambda: (def_id, "default") in action_events and (def_id, 2) in closed_events, "default action signal")

    closed_events.clear()
    rc_id = notify(summary="RightClick", body="dismiss", timeout=0)
    wait_for(lambda: region(*POP) != base_pop, "right-click card visible")
    click(800, 80, button=3)
    wait_for(lambda: (rc_id, 2) in closed_events, "right-click dismiss signal")
    wait_for(lambda: region(*POP) == base_pop, "desktop clear after dismiss")
    print("PASS: action button, default action, and right-click dismiss")

    # 6. Quiet (do not disturb): normal hidden, critical shown.
    ctl("quiet")
    pump(0.1)
    q_norm = notify(summary="Muted", body="no popup", timeout=0)
    pump(0.25)
    assert region(*POP) == base_pop, "normal popup appeared while quiet"
    q_crit = notify(summary="Urgent", body="must show", hints={"urgency": GLib.Variant("y", 2)}, timeout=0)
    wait_for(lambda: region(*POP) != base_pop, "critical popup while quiet")
    close_n(q_crit)
    close_n(q_norm)
    ctl("quiet")  # toggle back off
    wait_for(lambda: region(*POP) == base_pop, "quiet cleanup")
    print("PASS: quiet hides normal and shows critical")

    # 7. Locked: nothing appears over lock screen, history/unread still collected.
    ctl("notifications")  # clear unread
    pump(0.1)
    key("Escape")
    pump(0.1)
    ctl("lock")
    pump(0.25)
    locked_pop = region(*POP)
    l_crit = notify(summary="Secret", body="hidden on lock", hints={"urgency": GLib.Variant("y", 2)}, timeout=0)
    pump(0.25)
    assert region(*POP) == locked_pop, "popup leaked onto lock screen!"
    key("Return")  # unlock (windowed mode)
    pump(0.25)
    assert region(*POP) == base_pop, "notification received while locked popped up on unlock!"
    assert region(*BELL) != base_bell, "unread dot missing after locked notification"
    close_n(l_crit)
    print("PASS: locked hides popups and counts unread")

    # 8. Client dying abruptly.
    child_code = (
        "from gi.repository import Gio, GLib; "
        "b = Gio.bus_get_sync(Gio.BusType.SESSION, None); "
        "r = b.call_sync('org.freedesktop.Notifications', '/org/freedesktop/Notifications', "
        "'org.freedesktop.Notifications', 'Notify', "
        "GLib.Variant('(susssasa{sv}i)', ('dead', 0, '', 'Ghost', 'client died', ['default', 'Open'], {}, 0)), "
        "GLib.VariantType('(u)'), Gio.DBusCallFlags.NONE, 2000, None); "
        "print(r.unpack()[0], flush=True)"
    )
    ghost_id = int(subprocess.check_output([sys.executable, "-c", child_code], text=True).strip())
    wait_for(lambda: region(*POP) != base_pop, "ghost card visible")
    click(800, 80, button=3)
    wait_for(lambda: (ghost_id, 2) in closed_events, "closed after client died")
    print("PASS: client dying")

    # 9. 1 MB body.
    big_body = "<b>" + ("A" * 500_000) + "&amp;" + ("B" * 548_500) + "</b>"
    t0 = time.monotonic()
    big_id = notify(summary="Big", body=big_body, timeout=0)
    big_ms = (time.monotonic() - t0) * 1000
    wait_for(lambda: region(*POP) != base_pop, "1MB card visible")
    close_n(big_id)
    wait_for(lambda: (big_id, 3) in closed_events, "1MB card closed")
    print(f"PASS: 1 MB body ({big_ms:.1f} ms)")

    # 10. 1000 notifications in a burst.
    t0 = time.monotonic()
    last_id = 0
    for i in range(1000):
        last_id = notify(summary=f"Burst {i}", body=f"msg {i}", timeout=200)
    burst_ms = (time.monotonic() - t0) * 1000
    pump(0.5)
    info2 = bus.call_sync(N_NAME, N_PATH, N_IFACE, "GetServerInformation", None, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()
    assert info2[0] == "Vampire"
    print(f"PASS: 1000-notification burst ({burst_ms:.1f} ms, {burst_ms/1000:.2f} ms/msg)")

    # 11. MPRIS media keys: Playing player wins over most recently seen.
    mpris_xml = """
    <node>
      <interface name='org.mpris.MediaPlayer2.Player'>
        <method name='PlayPause'/>
        <method name='Next'/>
        <method name='Previous'/>
        <property name='PlaybackStatus' type='s' access='read'/>
      </interface>
    </node>
    """
    node_info = Gio.DBusNodeInfo.new_for_xml(mpris_xml)
    iface_info = node_info.lookup_interface("org.mpris.MediaPlayer2.Player")
    calls = []

    def make_player(name, status):
        state = {"status": status}
        pbus = Gio.DBusConnection.new_for_address_sync(
            os.environ["DBUS_SESSION_BUS_ADDRESS"],
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None,
        )
        def on_call(conn, sender, path, iface, method, params, inv):
            calls.append((name, method))
            inv.return_value(None)
        def on_get(conn, sender, path, iface, prop):
            return GLib.Variant("s", state["status"])
        reg = pbus.register_object("/org/mpris/MediaPlayer2", iface_info, on_call, on_get, None)
        own = Gio.bus_own_name_on_connection(pbus, name, Gio.BusNameOwnerFlags.NONE, None, None)
        def set_status(new_s):
            state["status"] = new_s
            pbus.emit_signal(
                None, "/org/mpris/MediaPlayer2", "org.freedesktop.DBus.Properties", "PropertiesChanged",
                GLib.Variant("(sa{sv}as)", ("org.mpris.MediaPlayer2.Player", {"PlaybackStatus": GLib.Variant("s", new_s)}, [])),
            )
        return pbus, reg, own, set_status

    p_a = make_player("org.mpris.MediaPlayer2.alpha", "Paused")
    pump(0.2)
    p_b = make_player("org.mpris.MediaPlayer2.beta", "Playing")
    pump(0.25)
    calls.clear()
    ctl("media play")
    ctl("media next")
    ctl("media previous")
    wait_for(lambda: len(calls) == 3, "3 MPRIS calls to beta")
    assert calls == [
        ("org.mpris.MediaPlayer2.beta", "PlayPause"),
        ("org.mpris.MediaPlayer2.beta", "Next"),
        ("org.mpris.MediaPlayer2.beta", "Previous"),
    ], f"wrong MPRIS calls: {calls}"

    p_b[3]("Paused")
    pump(0.15)
    p_c = make_player("org.mpris.MediaPlayer2.gamma", "Paused")
    pump(0.25)
    calls.clear()
    ctl("media play")
    wait_for(lambda: len(calls) == 1, "MPRIS call to gamma")
    assert calls == [("org.mpris.MediaPlayer2.gamma", "PlayPause")], f"expected gamma, got {calls}"
    print("PASS: MPRIS media keys")

    # 12. Optional 10 s idle CPU check when MEASURE_IDLE=1.
    if os.environ.get("MEASURE_IDLE") == "1":
        def read_ticks():
            with open(f"/proc/{vampire_pid}/stat") as f:
                parts = f.read().split()
            return int(parts[13]) + int(parts[14])
        # Wait for burst popups to expire first.
        pump(0.8)
        t_start = read_ticks()
        time.sleep(10.0)
        t_end = read_ticks()
        print(f"IDLE_CPU_TICKS_10S={t_end - t_start}")

    print("ALL NOTIFY E2E TESTS PASSED")


if __name__ == "__main__":
    main()
