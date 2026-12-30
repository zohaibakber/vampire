# The body of tests/files_drag.sh: VAMPIRE TMPDIR PART, with DISPLAY naming a private Xvfb.
import os, re, shutil, signal, subprocess, sys, time
from ctypes import CDLL, c_void_p, c_ulong, c_int
binary, tmp, part = sys.argv[1:4]
home = tmp + '/home'
work = home + '/work'

x = CDLL('libX11.so.6')
xt = CDLL('libXtst.so.6')
x.XOpenDisplay.restype = c_void_p
x.XKeysymToKeycode.argtypes = [c_void_p, c_ulong]
display = c_void_p(x.XOpenDisplay(None))
KEYS = {'ctrl': 0xffe3, 'shift': 0xffe1, 'Escape': 0xff1b}

def key(name, down=None):
    code = x.XKeysymToKeycode(display, KEYS.get(name) or ord(name))
    for state in ([1, 0] if down is None else [down]):
        xt.XTestFakeKeyEvent(display, code, state, 0)
    x.XSync(display, 0)
    time.sleep(0.03)

def move(px, py):
    xt.XTestFakeMotionEvent(display, -1, px, py, 0)
    x.XSync(display, 0)

def button(down):
    time.sleep(0.03)
    xt.XTestFakeButtonEvent(display, 1, down, 0)
    x.XSync(display, 0)
    time.sleep(0.03)

children = []

def until(what, check, seconds=10):
    end = time.time() + seconds
    while True:
        found = check()
        if found:
            return found
        assert time.time() < end, 'timed out waiting for ' + what
        time.sleep(0.01)

class Logged:
    def __init__(self, name, argv, env, **more):
        self.log = f'{tmp}/{name}.log'
        with open(self.log, 'wb') as out:
            self.proc = subprocess.Popen(argv, env={**ENV, **env}, stderr=out, stdout=out, **more)
        children.append(self.proc)
        self.seen = 0

    def lines(self):
        return open(self.log, 'rb').read().decode('utf-8', 'replace')

    def wait(self, pattern, seconds=15):
        """The next line matching `pattern` since the last wait."""
        def found():
            match = re.compile(pattern, re.M).search(self.lines(), self.seen)
            assert match or self.proc.poll() is None, f'died waiting for {pattern!r}:\n{self.lines()[-2000:]}'
            return match
        try:
            match = until(pattern, found, seconds)
        except AssertionError:
            print(self.lines()[-3000:], file=sys.stderr)
            raise
        self.seen = match.end()
        return match

    def count(self, pattern):
        return len(re.findall(pattern, self.lines(), re.M))

def window(name, tries=500):
    def found():
        tree = subprocess.run(['xwininfo', '-root', '-tree'], capture_output=True, text=True).stdout
        return re.search(rf'(0x[0-9a-f]+) "{name}"', tree)
    wid = int(until('the window ' + name, found)[1], 16)
    info = subprocess.check_output(['xwininfo', '-id', str(wid)], text=True)
    left, top = (int(v) for v in re.findall(r'Absolute.*?(-?\d+)\n', info))
    return wid, left, top

# Where things are in a Files window, in its own pixels.
def row(k):
    return (300, 94 + 32 * k)
HOME, DOCUMENTS, TRASH = (60, 69), (60, 101), (60, 145)
CRUMB = (146, 24)

class Files(Logged):
    unit = 1  # pixels of the display

    def __init__(self, name, folder, at, env):
        super().__init__(name, [binary, 'files', folder], env, cwd=home)
        self.left, self.top = at
        self.wait(r'at ')
        self.wait(r'places ')

    def point(self, spot):
        return (round(self.left + spot[0] * self.unit), round(self.top + spot[1] * self.unit))

    def click(self, spot):
        move(*self.point(spot))
        button(1)
        button(0)
        time.sleep(0.1)

    def lift(self, spot, count=1):
        """Press on a row and move far enough that it comes along."""
        px, py = self.point(spot)
        # A second press on a row within 400 ms would be a double click.
        time.sleep(0.45)
        move(px, py)
        button(1)
        move(px + 30, py + 4)
        move(px + 32, py + 6)
        self.wait(rf'drag {count}$')

    def over(self, target, spot, expect):
        """Carry the drag over `spot` of window `target` until it says what letting go would do."""
        px, py = target.point(spot)
        move(px - 2, py)
        move(px, py)
        target.wait(rf'onto {expect}$')

    def done(self):
        self.wait(r'done \d+')

    def close(self):
        self.proc.send_signal(signal.SIGTERM)
        assert self.proc.wait(20) == 0, self.lines()[-3000:]

def passed(what):
    print('PASS:', what, flush=True)

def put(path, data=b'x'):
    with open(path, 'wb') as f:
        f.write(data)

def get(path):
    with open(path, 'rb') as f:
        return f.read()

def fresh():
    """work/{dest, other, a.txt, b.txt, c.txt}. Rows: dest, other, then the files."""
    shutil.rmtree(work, ignore_errors=True)
    shutil.rmtree(home + '/.local', ignore_errors=True)
    for d in ['', '/dest', '/other']:
        os.makedirs(work + d)
    for name in ['a', 'b', 'c']:
        put(f'{work}/{name}.txt', name.encode())

for d in [home + '/Documents', home + '/.config', tmp + '/run', tmp + '/etc']:
    os.makedirs(d)
os.chmod(tmp + '/run', 0o700)
put(home + '/.config/user-dirs.dirs', b'XDG_DOCUMENTS_DIR="$HOME/Documents"\n')
# `other` counts as a drive of its own, so that dragging there copies.
put(tmp + '/mounts', f'x / x rw 0 0\nx {work}/other x rw 0 0\n'.encode())

ENV = {k: v for k, v in os.environ.items() if not k.startswith(('XDG_', 'GTK', 'QT_', 'IBUS'))}
ENV.update(HOME=home, XDG_RUNTIME_DIR=tmp + '/run', XDG_CONFIG_DIRS=tmp + '/etc', LC_ALL='C.UTF-8',
           VAMPIRE_FILES_TRACE='1', VAMPIRE_FILES_MOUNTS=tmp + '/mounts', NO_AT_BRIDGE='1', GSK_RENDERER='cairo')
data = home + '/.local/share/Trash'

def inside(app, wayland):
    """Drags that stay in one window, which X11 and Wayland carry differently."""
    how = 'Wayland' if wayland else 'X11'

    # A click that slips a little is still a click.
    px, py = app.point(row(2))
    move(px, py)
    button(1)
    move(px + 6, py + 5)
    button(0)
    time.sleep(0.3)
    assert app.count(r'drag \d') == 0 and os.path.exists(work + '/a.txt')
    passed(f'{how}: a shaky click drags nothing')

    # Clicks are told apart by when they were made, not by when a busy window gets to them.
    # SDL only passes that time on from Wayland.
    if wayland:
        time.sleep(0.5)
        app.proc.send_signal(signal.SIGSTOP)
        app.click(row(0))
        time.sleep(0.5)
        app.click(row(0))
        app.proc.send_signal(signal.SIGCONT)
        time.sleep(1)
        assert app.count(rf'at {work}/dest: ') == 0, 'two slow clicks opened a folder'
        for down in [1, 0, 1, 0]:
            xt.XTestFakeButtonEvent(display, 1, down, 0)
        x.XSync(display, 0)
        app.wait(rf'at {work}/dest: ')
        app.click((101, 24))  # up
        app.wait(rf'at {work}: ')
        passed(f'{how}: two slow clicks are not a double click, however busy the window')

    app.lift(row(2))
    app.over(app, row(0), f'move {work}/dest')
    button(0)
    app.wait(rf'drop move 1 into {work}/dest')
    app.done()
    assert get(work + '/dest/a.txt') == b'a' and not os.path.exists(work + '/a.txt')
    time.sleep(0.3)
    passed(f'{how}: a file dragged onto a folder on the same drive moves')

    # Another drive copies, Shift moves and Ctrl copies.
    app.lift(row(2))
    app.over(app, row(1), f'copy {work}/other')
    button(0)
    app.done()
    assert get(work + '/other/b.txt') == b'b' and get(work + '/b.txt') == b'b'
    time.sleep(0.3)
    app.lift(row(3))
    key('shift', 1)
    app.over(app, row(1), f'move {work}/other')
    button(0)
    key('shift', 0)
    app.done()
    assert get(work + '/other/c.txt') == b'c' and not os.path.exists(work + '/c.txt')
    time.sleep(0.3)
    app.lift(row(2))
    key('ctrl', 1)
    app.over(app, row(0), f'copy {work}/dest')
    button(0)
    key('ctrl', 0)
    app.done()
    assert get(work + '/dest/b.txt') == b'b' and get(work + '/b.txt') == b'b'
    time.sleep(0.3)
    passed(f'{how}: another drive copies, Shift moves, Ctrl copies')

    app.lift(row(2))
    app.over(app, row(0), rf'\w+ {work}/dest')
    key('Escape')
    time.sleep(0.3)
    button(0)
    time.sleep(0.5)
    assert get(work + '/b.txt') == b'b' and app.count(r'drop ') == 4, app.lines()[-2000:]
    passed(f'{how}: Escape calls a drag off')

    # Two picked with Ctrl go together, dragged by either.
    fresh_files = [work + '/d.txt', work + '/e.txt']
    for p in fresh_files:
        put(p)
    time.sleep(0.1)
    app.wait(r'at .*: 5 entries')
    app.click(row(3))
    key('ctrl', 1)
    app.click(row(4))
    key('ctrl', 0)
    app.lift(row(3), 2)
    app.over(app, row(0), f'move {work}/dest')
    button(0)
    app.done()
    assert not any(os.path.exists(p) for p in fresh_files) and os.path.exists(work + '/dest/d.txt')
    assert os.path.exists(work + '/dest/e.txt')
    time.sleep(0.3)
    passed(f'{how}: a whole selection is dragged by one of its rows')

    app.lift(row(2))
    app.over(app, TRASH, 'move trash')
    button(0)
    app.done()
    assert not os.path.exists(work + '/b.txt') and get(data + '/files/b.txt') == b'b'
    time.sleep(0.3)
    passed(f'{how}: the Trash takes what is dropped on it')

    # Resting on a folder opens it, and the path bar leads back out.
    app.lift(row(1))  # the folder `other`
    app.over(app, row(0), f'move {work}/dest')
    app.wait(rf'at {work}/dest: ')
    app.over(app, CRUMB, f'move {home}')
    app.wait(rf'at {home}: ')
    app.over(app, DOCUMENTS, f'move {home}/Documents')
    button(0)
    app.done()
    assert os.path.isdir(home + '/Documents/other') and not os.path.exists(work + '/other')
    shutil.rmtree(home + '/Documents/other')
    passed(f'{how}: folders open under a resting drag; the path bar and sidebar take drops')

# Another real app, where GTK 4 is there to be one: it offers `give`, and prints what it is given.
GTK = r'''
import sys, gi
gi.require_version("Gtk", "4.0")
from gi.repository import Gtk, Gdk, Gio, GLib

def start(app):
    win = Gtk.ApplicationWindow(application=app, title="other-app")
    win.set_default_size(500, 500)
    label = Gtk.Label(label="other app")
    source = Gtk.DragSource(actions=Gdk.DragAction.COPY)
    files = Gdk.FileList.new_from_list([Gio.File.new_for_path(sys.argv[1])])
    source.connect("prepare", lambda *a: Gdk.ContentProvider.new_for_value(files))
    label.add_controller(source)
    target = Gtk.DropTarget.new(Gdk.FileList, Gdk.DragAction.COPY)
    def dropped(t, value, x, y):
        for f in value.get_files():
            print("got " + f.get_path(), flush=True)
        return True
    target.connect("drop", dropped)
    label.add_controller(target)
    win.set_child(label)
    win.present()
    GLib.timeout_add(500, lambda: print("ready", flush=True))

app = Gtk.Application(application_id="org.vampire.filesdrag", flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect("activate", start)
app.run([])
'''
have_gtk = subprocess.run([sys.executable, '-c', 'import gi; gi.require_version("Gtk", "4.0"); from gi.repository import Gtk'],
                          capture_output=True).returncode == 0

def gtk_app(name, give, env):
    put(tmp + '/gtk.py', GTK.encode())
    return Logged(name, [sys.executable, '-I', tmp + '/gtk.py', give], env)

def carry(start, end):
    """Drag another app's own way: several movements, as it needs to see them."""
    move(*start)
    button(1)
    for i in range(1, 9):
        move(start[0] + (end[0] - start[0]) * i // 8, start[1] + (end[1] - start[1]) * i // 8)
        time.sleep(0.05)
    time.sleep(0.3)
    button(0)

gift = tmp + '/gift \u00e9.txt'
put(gift, b'gift')

if part == 'x11':
    fresh()
    app = Files('x11', work, (0, 0), {'SDL_VIDEO_DRIVER': 'x11'})
    wid, app.left, app.top = window('Files')
    x.XSetInputFocus(display, c_ulong(wid), 2, c_ulong(0))
    x.XSync(display, 0)
    time.sleep(0.2)
    inside(app, False)
    if have_gtk:
        fresh()
        app.close()
        app = Files('x11in', work, (0, 0), {'SDL_VIDEO_DRIVER': 'x11'})
        _, app.left, app.top = window('Files')
        other = gtk_app('gtk-x11', gift, {'GDK_BACKEND': 'x11'})
        other.wait('ready')
        gid = window('other-app')[0]
        x.XMoveWindow.argtypes = [c_void_p, c_ulong, c_int, c_int]
        x.XMoveWindow(display, gid, 1100, 0)
        x.XSync(display, 0)
        time.sleep(0.3)
        _, gx, gy = window('other-app')
        carry((gx + 250, gy + 250), app.point(row(0)))
        app.wait(rf'drop copy 1 into {work}/dest')
        app.done()
        assert get(work + '/dest/gift \u00e9.txt') == b'gift' and get(gift) == b'gift'
        passed('X11: SDL\'s drop from a GTK app is copied into the folder under the pointer')
        other.proc.kill()
        other.proc.wait()
    app.close()

# ---- under Vampire's compositor ----

if part != 'x11':
    server = Logged('server', [binary, '--serve'],
                    {'SDL_VIDEO_DRIVER': 'x11', 'LD_PRELOAD': tmp + '/touch_inject.so', 'VAMPIRE_TOUCH_FIFO': tmp + '/touch.fifo'})
    fingers = open(tmp + '/touch.fifo', 'r+b', buffering=0)
    socket = f'vampire-{server.proc.pid}'
    server.wait(rf'WAYLAND_DISPLAY={socket}')
    _, left, top = window('Vampire')
    def focus_server():
        x.XSetInputFocus(display, c_ulong(window('Vampire')[0]), 2, c_ulong(0))
        x.XSync(display, 0)
    focus_server()
    WAY = {'WAYLAND_DISPLAY': socket, 'SDL_VIDEO_DRIVER': 'wayland'}
    LEFT, RIGHT = (left + 12, top + 87), (left + 526, top + 87)

if part == 'inside':
    fresh()
    one = Files('one', work, LEFT, WAY)
    time.sleep(0.5)
    inside(one, True)
    one.close()

    # At 1.5 the drag is told in units of the window, while Files draws in pixels.
    settings = home + '/.config/vampire'
    os.makedirs(settings, exist_ok=True)
    put(settings + '/vampire.toml', b'[theme]\napp_scale = 1.5\n')
    time.sleep(1.5)
    fresh()
    one = Files('scaled', work, LEFT, WAY)
    one.unit = 1.5
    time.sleep(0.5)
    one.lift(row(2))
    one.over(one, (300, 250), 'nothing')
    time.sleep(0.3)
    px, py = one.point((300, 250))
    strip = subprocess.check_output(['import', '-window', 'root', '-crop', f'1x90+{px + 60}+{py + 10}', '-depth', '8', 'txt:-'],
                                    text=True)
    edges = [int(y) for y in re.findall(r'^0,(\d+):.*#FF617B', strip, re.M)]
    # 14 units below the pointer, 32 high.
    assert edges and abs(edges[0] - 11) <= 1 and 46 <= edges[-1] - edges[0] <= 48, strip
    one.over(one, row(0), f'move {work}/dest')
    button(0)
    one.done()
    assert get(work + '/dest/a.txt') == b'a' and not os.path.exists(work + '/a.txt')
    one.close()
    passed('at 1.5, a drag lands where the pointer is and its picture keeps its size')

if part == 'between':
    class Probe(Logged):
        """tests/dnd_probe.c: another app, which offers or takes whatever it is told to."""
        def __init__(self, name, at):
            super().__init__(name, [tmp + '/probe', 'client', name], {'WAYLAND_DISPLAY': socket}, stdin=subprocess.PIPE)
            self.left, self.top = at
            self.wait(r'^ready ')

        unit = 1
        point = Files.point

        def tell(self, line):
            self.proc.stdin.write(line.encode() + b'\n')
            self.proc.stdin.flush()
            self.wait(r'^did ')

    # Out to another app.
    fresh()
    odd = os.fsencode(work) + b'/z z\xff.bin'
    put(odd, b'odd')
    one = Files('out', work, LEFT, WAY)
    app = Probe('taker', RIGHT)
    time.sleep(0.5)

    app.tell('target_mode accept 1 1 text/uri-list')
    one.lift(row(5))
    move(*app.point((200, 200)))
    app.wait(r'dnd_action 1')
    button(0)
    app.wait(rf'dnd_received text/uri-list file://{work}/z%20z%FF.bin\r$')
    one.wait(r'drag ended')
    assert get(odd) == b'odd'
    passed('another app is given the file as a percent-encoded URI')

    app.tell('target_mode accept 1 1 text/plain;charset=utf-8')
    one.lift(row(2))
    move(*app.point((200, 200)))
    time.sleep(0.3)
    button(0)
    app.wait(rf'dnd_received text/plain;charset=utf-8 {work}/a.txt$')
    one.wait(r'drag ended')
    passed('and as plain text')

    # A move into another app: it does the moving, and Files only looks again.
    app.tell('target_mode accept 2 2 text/uri-list')
    one.lift(row(2))
    move(*app.point((200, 200)))
    app.wait(r'dnd_action 2')
    button(0)
    app.wait(rf'dnd_received text/uri-list file://{work}/a.txt')
    one.wait(r'drag ended')
    time.sleep(0.5)
    assert get(work + '/a.txt') == b'a', 'Files removed what another app was to move'
    os.rename(work + '/a.txt', tmp + '/taken')
    one.wait(r'at .*work: 5 entries')
    passed('a move into another app removes nothing itself, and the folder is read again')

    # In from another app.
    def offer(actions, uri, target, expect):
        """The other app drags `uri` to `target` in the Files window."""
        app.tell(f'arm_drag {actions} text/uri-list {uri} 0 0 0 normal')
        move(*app.point((200, 200)))
        button(1)
        app.wait(r'drag_started')
        one.over(one, target, expect)
        button(0)

    outside = tmp + '/outside'
    os.makedirs(outside)
    put(outside + '/in one.txt', b'one')
    uri = f'file://{outside}/in%20one.txt'
    offer(3, uri, (300, 400), f'copy {work}')
    one.done()
    assert get(work + '/in one.txt') == b'one' and get(outside + '/in one.txt') == b'one'
    passed('a file from another app is copied into the open folder')

    offer(3, uri, row(0), f'copy {work}/dest')
    one.done()
    assert get(work + '/dest/in one.txt') == b'one'
    passed('or into the folder it is dropped on')

    jobs = one.count(r'^files: done ')
    for bad in ['http://example.org/x', 'file://elsewhere/etc/hostname', f'file://{outside}/../outside/in%20one.txt',
                f'file://{outside}/x%00y']:
        offer(3, bad, row(1), 'nothing|\\w+ ' + work + '/other')
        time.sleep(0.3)
    # An app that offers only to move would take the file away unasked, so it is turned down.
    offer(2, uri, row(1), 'nothing')
    time.sleep(0.5)
    assert os.listdir(work + '/other') == [] and os.path.exists(outside + '/in one.txt')
    assert one.count(r'^files: done ') == jobs, one.lines()[-2000:]
    passed('URIs that are not plain local files, and offers only to move, are refused')
    one.close()
    app.proc.kill()
    app.proc.wait()

    # Between two Files windows: the one that receives moves.
    fresh()
    os.makedirs(tmp + '/second')
    os.makedirs(tmp + '/second/box')
    one = Files('left', work, LEFT, WAY)
    two = Files('right', tmp + '/second', RIGHT, WAY)
    time.sleep(0.5)
    one.lift(row(2))
    one.over(two, row(0), f'move {tmp}/second/box')
    button(0)
    two.wait(rf'drop move 1 into {tmp}/second/box')
    two.done()
    one.wait(r'drag ended')
    one.wait(r'at .*work: 4 entries')
    assert get(tmp + '/second/box/a.txt') == b'a' and not os.path.exists(work + '/a.txt')
    assert one.count(r'drop ') == 0
    passed('a drag between two Files windows is moved by the one that receives it')

    time.sleep(0.3)
    one.lift(row(2))
    key('ctrl', 1)
    one.over(two, (300, 400), f'copy {tmp}/second')
    button(0)
    key('ctrl', 0)
    two.done()
    assert get(tmp + '/second/b.txt') == b'b' and get(work + '/b.txt') == b'b'
    passed('and copied with Ctrl')

    def finger(what, spot=None):
        """One finger, at a place in Vampire's window."""
        where = '' if spot is None else f' 1 {(spot[0] - left) / width:.4f} {(spot[1] - top) / height:.4f}'
        fingers.write(f'{what}{where}\n'.encode())
        time.sleep(0.1)

    geometry = subprocess.check_output(['xwininfo', '-id', str(window('Vampire')[0])], text=True)
    width, height = (int(re.search(rf'{side}: (\d+)', geometry)[1]) for side in ['Width', 'Height'])
    finger('attach')
    time.sleep(0.5)
    px, py = one.point(row(3))  # c.txt
    finger('down', (px, py))
    time.sleep(0.2)
    finger('motion', (px + 30, py + 4))
    finger('motion', (px + 32, py + 8))
    one.wait(r'drag 1$')
    finger('motion', two.point(row(0)))
    two.wait(rf'onto move {tmp}/second/box$')
    finger('up', two.point(row(0)))
    two.wait(rf'drop move 1 into {tmp}/second/box')
    two.done()
    assert get(tmp + '/second/box/c.txt') == b'c' and not os.path.exists(work + '/c.txt')
    finger('detach')
    passed('a finger drags between windows too')

    # The window a drag came from goes away in the middle of it.
    time.sleep(0.3)
    one.lift(row(2))
    one.over(two, row(0), rf'\w+ {tmp}/second/box')
    one.proc.kill()
    one.proc.wait()
    time.sleep(0.3)
    button(0)
    time.sleep(0.5)
    assert two.proc.poll() is None and server.proc.poll() is None
    assert not os.path.exists(tmp + '/second/box/b.txt')
    two.close()
    passed('a source that dies mid-drag leaves nothing behind')

    apps = {'gtk-wayland': {'GDK_BACKEND': 'wayland', 'WAYLAND_DISPLAY': socket}}
    nested = re.search(r'^DISPLAY=(:\d+)$', server.lines(), re.M)
    if nested:
        apps['gtk-xwayland'] = {'GDK_BACKEND': 'x11', 'DISPLAY': nested[1]}
    for name, env in apps.items() if have_gtk else []:
        focus_server()
        fresh()
        one = Files('with-' + name, work, LEFT, WAY)
        other = gtk_app(name, gift, env)
        other.wait('ready')
        time.sleep(0.5)
        carry((RIGHT[0] + 250, RIGHT[1] + 250), one.point(row(0)))
        one.wait(rf'drop copy 1 into {work}/dest')
        one.done()
        assert get(work + '/dest/gift \u00e9.txt') == b'gift'
        time.sleep(0.3)
        one.lift(row(2))
        for step in range(4):
            move(RIGHT[0] + 240 + step * 8, RIGHT[1] + 250)
            time.sleep(0.1)
        button(0)
        other.wait(rf'got {work}/a.txt$')
        one.wait(r'drag ended')
        assert get(work + '/a.txt') == b'a'
        passed(f'{name}: the app drags files into Files and takes them from it')
        other.proc.kill()
        other.proc.wait()
        one.close()
        time.sleep(0.3)

if part != 'x11':
    server.proc.terminate()
    server.proc.wait(20)
    assert not re.search(r'ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:', server.lines()), server.lines()[-3000:]

for child in children:
    if child.poll() is None:
        child.kill()
