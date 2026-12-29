#!/usr/bin/env python3
"""Screenshots end to end: a private display and home, real key presses, then the files and the clipboard."""
import ctypes, os, pathlib, signal, subprocess, sys, tempfile, time

vampire = os.path.abspath(sys.argv[1])
tmp = tempfile.TemporaryDirectory()
home = pathlib.Path(tmp.name)
env = {k: v for k, v in os.environ.items() if not k.startswith(('XDG_', 'WAYLAND_', 'DBUS_', 'DISPLAY'))}
env |= {'HOME': str(home), 'XDG_RUNTIME_DIR': str(home), 'SDL_VIDEO_DRIVER': 'x11'}
read, write = os.pipe()
xvfb = subprocess.Popen(['Xvfb', '-displayfd', str(write), '-screen', '0', '1200x800x24', '-nolisten', 'tcp'],
                        pass_fds=[write], stderr=subprocess.DEVNULL)
env['DISPLAY'] = os.environ['DISPLAY'] = ':' + os.read(read, 16).decode().strip()
server = subprocess.Popen([vampire, '--serve'], env=env, stderr=subprocess.PIPE, text=True)


def check(what, ok):
    if not ok:
        print('FAIL:', what)
        sys.exit(1)


def wait(what, test, seconds=8):
    end = time.time() + seconds
    while time.time() < end:
        value = test()
        if value:
            return value
        time.sleep(.03)
    check('timed out waiting for ' + what, False)


def size(path):
    data = path.read_bytes()
    check('a complete PNG', data[:8] == b'\x89PNG\r\n\x1a\n' and data[-8:-4] == b'IEND')
    return int.from_bytes(data[16:20], 'big'), int.from_bytes(data[20:24], 'big')


try:
    socket = wait('the socket', lambda: next((l.split('=')[1].strip() for l in iter(server.stderr.readline, '')
                                             if l.startswith('WAYLAND_DISPLAY=')), None))
    x, t = ctypes.CDLL('libX11.so.6'), ctypes.CDLL('libXtst.so.6')
    x.XOpenDisplay.restype = ctypes.c_void_p
    d = ctypes.c_void_p(x.XOpenDisplay(None))
    info = wait('the window', lambda: subprocess.run(['xwininfo', '-name', 'Vampire'], capture_output=True, text=True).stdout)
    grab = lambda name: int(info.split(name)[1].split()[0], 0)
    left, top = grab('upper-left X:'), grab('upper-left Y:')
    x.XSetInputFocus(d, grab('Window id:'), 2, 0)

    def key(sym, *held):
        codes = [x.XKeysymToKeycode(d, s) for s in (*held, sym)]
        for c in codes: t.XTestFakeKeyEvent(d, c, 1, 0)
        for c in reversed(codes): t.XTestFakeKeyEvent(d, c, 0, 0)
        x.XSync(d, 0)
        time.sleep(.1)

    def move(px, py):
        t.XTestFakeMotionEvent(d, -1, left + px, top + py, 0)
        x.XSync(d, 0)
        time.sleep(.05)

    def button(down):
        t.XTestFakeButtonEvent(d, 1, down, 0)
        x.XSync(d, 0)
        time.sleep(.05)

    PRINT, SHIFT, ESCAPE, F3, RETURN = 0xff61, 0xffe1, 0xff1b, 0xffc0, 0xff0d
    folder = home / 'Pictures' / 'Screenshots'
    files = lambda: sorted(folder.glob('*.png'))
    time.sleep(.5)

    key(PRINT, SHIFT)
    wait('the whole screen', lambda: len(files()) == 1)
    check('its size', size(files()[0]) == (1040, 660))

    key(PRINT)
    move(100, 100); button(1); move(200, 160); move(300, 250); button(0)
    wait('an area', lambda: len(files()) == 2)
    area = max(files(), key=lambda p: p.stat().st_mtime_ns)
    check('the size dragged', size(area) == (200, 150))

    paste = subprocess.run(['wl-paste', '--type', 'image/png'], env=env | {'WAYLAND_DISPLAY': socket},
                           capture_output=True, timeout=10)
    check('the clipboard has the same picture', paste.stdout == area.read_bytes())
    # A reader that takes the offer and leaves must not hurt the desktop.
    for _ in range(3):
        p = subprocess.Popen(['wl-paste', '--type', 'image/png'], env=env | {'WAYLAND_DISPLAY': socket}, stdout=subprocess.PIPE)
        p.kill()
        p.wait()

    key(PRINT); key(ESCAPE)
    key(F3); key(RETURN)  # locked
    key(PRINT, SHIFT); key(PRINT)
    time.sleep(.6)
    check('cancelled and locked screens are not saved', len(files()) == 2)
    key(RETURN)  # unlock

    folder.chmod(0o500)
    key(PRINT, SHIFT)
    time.sleep(.5)
    folder.chmod(0o700)
    check('nothing left in a read-only folder', len(files()) == 2)
    check('the desktop is still running', server.poll() is None)
    print('PASS: screenshots of the screen and an area are saved and copied; none are taken while locked.')
finally:
    for p in (server, xvfb):
        p.send_signal(signal.SIGTERM)
        p.wait()
    tmp.cleanup()
