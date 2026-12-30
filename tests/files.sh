#!/usr/bin/env bash
# `vampire files` end to end: XTest -> private Xvfb -> Files, then look at the disk.
# Run after `make build`. VAMPIRE=path overrides the binary under test.
# SHOTS=dir keeps screenshots. Needs user namespaces, for drives of its own without root.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
binary=${VAMPIRE:-$root/vampire}

# Four parts, each with a display and folders of its own, side by side.
if [[ -z ${FILES_TEST_PART:-} ]]; then
    pids=()
    for part in items drives many previews; do
        FILES_TEST_PART=$part bash "${BASH_SOURCE[0]}" &
        pids+=($!)
    done
    failed=0
    for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
    exit "$failed"
fi

if [[ -z ${FILES_TEST_DIR:-} ]]; then
    tmp=$(mktemp -d)
    xvfb=
    cleanup() {
        if [[ -n $xvfb ]]; then
            kill "$xvfb" 2>/dev/null || true
            wait "$xvfb" 2>/dev/null || true
        fi
        chmod -R u+w "$tmp" 2>/dev/null || true
        rm -rf -- "$tmp"
    }
    trap cleanup EXIT
    # Nothing below may reach the host session.
    unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS XMODIFIERS
    Xvfb -displayfd 3 -screen 0 1600x1000x24 -nolisten tcp 3>"$tmp/display" 2>"$tmp/xvfb.log" &
    xvfb=$!
    for _ in {1..250}; do
        [[ -s $tmp/display ]] && break
        sleep 0.02
    done
    DISPLAY=:$(<"$tmp/display")
    export DISPLAY
    FILES_TEST_DIR=$tmp FILES_TEST_ROOT=$root unshare --user --map-root-user --mount bash "${BASH_SOURCE[0]}"
    exit
fi

# Inside the namespace: a second drive, a full one and a read-only one.
tmp=$FILES_TEST_DIR
mkdir "$tmp/drive" "$tmp/full" "$tmp/frozen"
mount -t tmpfs -o size=64m tmpfs "$tmp/drive"
mount -t tmpfs -o size=1m tmpfs "$tmp/full"
mount -t tmpfs -o ro,size=1m tmpfs "$tmp/frozen"
printf 'tmpfs %s tmpfs rw 0 0\n' "$tmp/drive" >"$tmp/mounts"
# A drive that can be made to stall or fail.
if [[ $FILES_TEST_PART == drives || $FILES_TEST_PART == previews ]]; then
    mkdir "$tmp/slow" "$tmp/slowctl"
    # $$ becomes the test below, and the drive goes when it does.
    python3 -I "$FILES_TEST_ROOT/tests/files_fuse.py" "$tmp/slow" "$tmp/slowctl" $$ >"$tmp/fuse.log" 2>&1
    printf 'fuse %s fuse rw 0 0\n' "$tmp/slow" >>"$tmp/mounts"
fi
# For the drives part: a folder and a file from elsewhere mounted inside a tree. Only the mount
# table tells those apart from the tree's own.
if [[ $FILES_TEST_PART == drives ]]; then
    bound=$tmp/home/work/bound/tree
    mkdir -p "$tmp/precious" "$bound/sub"
    echo keep >"$tmp/precious/keep"
    echo keep >"$tmp/precious-file"
    : >"$bound/file"
    mount --bind "$tmp/precious" "$bound/sub"
    mount --bind "$tmp/precious-file" "$bound/file"
fi
# Drop every privilege again, so that permissions count.
exec unshare --user --map-user=1000 --map-group=1000 python3 -I - "$binary" "$tmp" <<'PY'
import atexit, base64, hashlib, os, re, shutil, signal, stat, struct, subprocess, sys, time, zlib
from ctypes import CDLL, c_void_p, c_ulong, c_int
binary, tmp = sys.argv[1], sys.argv[2]
home = tmp + '/home'
work = home + '/work'
shots = os.environ.get('SHOTS')

x = CDLL('libX11.so.6')
xt = CDLL('libXtst.so.6')
x.XOpenDisplay.restype = c_void_p
x.XKeycodeToKeysym.restype = c_ulong
x.XKeycodeToKeysym.argtypes = [c_void_p, c_int, c_int]
x.XKeysymToKeycode.argtypes = [c_void_p, c_ulong]
display = c_void_p(x.XOpenDisplay(None))

KEYS = {'ctrl': 0xffe3, 'shift': 0xffe1, 'alt': 0xffe9, 'Return': 0xff0d, 'Escape': 0xff1b,
        'BackSpace': 0xff08, 'Delete': 0xffff, 'F2': 0xffbf, 'F4': 0xffc1, 'F5': 0xffc2,
        'Tab': 0xff09, 'Up': 0xff52, 'Down': 0xff54, 'Left': 0xff51, 'Page_Down': 0xff56,
        'End': 0xff57, 'Home': 0xff50, 'Menu': 0xff67, 'space': 0x20}

def press(sym, down):
    code = x.XKeysymToKeycode(display, sym)
    assert code, hex(sym)
    xt.XTestFakeKeyEvent(display, code, down, 0)

def key(chord, pause=0.05):
    *mods, last = chord.split('+') if chord != '+' else ['+']
    sym = KEYS.get(last) or ord(last)
    for m in mods:
        press(KEYS[m], 1)
    press(sym, 1)
    press(sym, 0)
    for m in reversed(mods):
        press(KEYS[m], 0)
    x.XSync(display, 0)
    time.sleep(pause)

def text(s):
    for ch in s:
        sym = ord(ch)
        shifted = x.XKeycodeToKeysym(display, x.XKeysymToKeycode(display, sym), 0) != sym
        if shifted:
            press(KEYS['shift'], 1)
        press(sym, 1)
        press(sym, 0)
        if shifted:
            press(KEYS['shift'], 0)
        x.XSync(display, 0)
        if shifted:
            # A release and press of Shift within a millisecond reads as key repeat.
            time.sleep(0.004)
    time.sleep(0.05)

class Files:
    def __init__(self, *args, env={}):
        self.log = f'{tmp}/files-{len(os.listdir(tmp))}.log'
        open(self.log, 'wb').close()
        with open(self.log, 'ab') as out:
            self.proc = subprocess.Popen([binary, 'files', *args], env={**ENV, **env}, stderr=out, stdout=out, cwd=home)
        self.seen = 0
        self.wait(r'at ')
        time.sleep(0.3)
        self.window = None
        for _ in range(500):
            tree = subprocess.run(['xwininfo', '-root', '-tree'], capture_output=True, text=True).stdout
            found = re.search(r'(0x[0-9a-f]+) "Files"', tree)
            if found:
                self.window = int(found[1], 16)
                break
            time.sleep(0.02)
        assert self.window, 'no window'
        x.XSetInputFocus(display, c_ulong(self.window), 2, c_ulong(0))
        x.XSync(display, 0)
        self.place()
        time.sleep(0.2)

    def place(self):
        info = subprocess.check_output(['xwininfo', '-id', str(self.window)], text=True)
        self.x, self.y = (int(v) for v in re.findall(r'Absolute.*?(-?\d+)\n', info))
        self.w = int(re.search(r'Width: (\d+)', info)[1])
        self.h = int(re.search(r'Height: (\d+)', info)[1])

    def lines(self):
        return open(self.log, 'rb').read().decode('utf-8', 'replace')

    def wait(self, pattern, seconds=15):
        """The next line matching `pattern` since the last wait."""
        end = time.time() + seconds
        while True:
            body = self.lines()
            found = re.compile(pattern, re.M).search(body, self.seen)
            if found:
                self.seen = found.end()
                return found
            assert time.time() < end, f'timed out waiting for {pattern!r}:\n{body[-3000:]}'
            assert self.proc.poll() is None, f'Files died waiting for {pattern!r}:\n{body[-3000:]}'
            time.sleep(0.01)

    def move(self, px, py):
        xt.XTestFakeMotionEvent(display, -1, self.x + px, self.y + py, 0)

    def click(self, px, py, button=1):
        self.move(px, py)
        xt.XTestFakeButtonEvent(display, button, 1, 0)
        xt.XTestFakeButtonEvent(display, button, 0, 0)
        x.XSync(display, 0)
        time.sleep(0.15)

    def shot(self, name):
        if shots:
            time.sleep(0.4)
            subprocess.run(['import', '-window', str(self.window), f'{shots}/{name}.png'], check=True)

    def goto(self, path):
        self.type_path(path)
        self.wait(rf'at {re.escape(path)}: \d+ entries')

    def select(self, name):
        """Filter to the name, which selects it, then leave the filter."""
        text(name)
        key('Escape')

    def job(self, *keys):
        for k in keys:
            key(k)
        self.wait(r'done \d+')
        done = self.seen
        self.wait(r'at ')  # the folder, read again
        self.seen = done  # what was said meanwhile can still be waited for

    def confirm(self):
        """Shift+Delete on the selection, up to the question."""
        key('shift+Delete')
        self.wait('ask confirm')
        time.sleep(0.3)

    def type_path(self, path):
        key('ctrl+l')
        # Every character typed is a redraw, so say it the short way, from home.
        text('~' + path[len(home):] if path.startswith(home) else '~/..' + path[len(tmp):])
        key('Return')

    def dismiss(self):
        """Close the list of failures."""
        self.wait('ask failures')
        time.sleep(0.2)
        key('Return')
        time.sleep(0.2)

    def ticks(self):
        total = 0
        for task in os.listdir(f'/proc/{self.proc.pid}/task'):
            fields = open(f'/proc/{self.proc.pid}/task/{task}/stat').read().rsplit(')', 1)[1].split()
            total += int(fields[11]) + int(fields[12])
        return total

    def close(self):
        self.proc.send_signal(signal.SIGTERM)
        try:
            status = self.proc.wait(20)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            raise AssertionError('Files did not close')
        assert status == 0, f'Files exited with {status}:\n{self.lines()[-3000:]}'

def put(path, data=b'x', mode=None):
    with open(path, 'wb') as f:
        f.write(data)
    if mode is not None:
        os.chmod(path, mode)

def get(path):
    with open(path, 'rb') as f:
        return f.read()

def parts(under):
    return [os.path.join(d, n) for d, ds, fs in os.walk(under) for n in ds + fs if n.startswith('.vampire-part')]

def until(what, check, seconds=10):
    end = time.time() + seconds
    while not check():
        assert time.time() < end, 'timed out waiting for ' + what
        time.sleep(0.01)

def passed(what):
    print('PASS:', what, flush=True)

def steer(name, *lines):
    """Tell the slow drive which requests to hold or fail."""
    put(f'{tmp}/slowctl/{name}.new', b''.join(line.encode() + b'\n' for line in lines))
    os.rename(f'{tmp}/slowctl/{name}.new', f'{tmp}/slowctl/{name}')

def held(what):
    control = tmp + '/slowctl'
    until('a held ' + what, lambda: os.path.exists(control + '/held') and what.encode() in get(control + '/held'))
    os.remove(control + '/held')

for d in [home, tmp + '/run', tmp + '/etc', tmp + '/bin', work, work + '/src', work + '/dst',
          work + '/outside', home + '/.config', home + '/.config/vampire', home + '/Documents']:
    os.makedirs(d, exist_ok=True)
os.chmod(tmp + '/run', 0o700)
put(home + '/.config/user-dirs.dirs', b'XDG_DOCUMENTS_DIR="$HOME/Documents"\nXDG_MUSIC_DIR="$HOME"\n')
put(home + '/.config/vampire/vampire.toml', f'[apps]\nterminal = "{tmp}/bin/fake-term"\n'.encode())
# Stand-ins that write down what they were asked to do.
put(tmp + '/bin/gio', f'#!/bin/sh\nprintf "%s\\0" "$@" >>{tmp}/opened\n'.encode(), 0o755)
put(tmp + '/bin/fake-term', f'#!/bin/sh\npwd -P >{tmp}/terminal\n'.encode(), 0o755)

ENV = {k: v for k, v in os.environ.items() if not k.startswith(('XDG_', 'WAYLAND', 'DBUS', 'GTK', 'QT_', 'IBUS'))}
ENV.update(HOME=home, XDG_RUNTIME_DIR=tmp + '/run', XDG_CONFIG_DIRS=tmp + '/etc', PATH=tmp + '/bin:' + os.environ['PATH'],
           SDL_VIDEO_DRIVER='x11', LC_ALL='C.UTF-8', VAMPIRE_FILES_TRACE='1', VAMPIRE_FILES_MOUNTS=tmp + '/mounts')

def items():
    # ---- copy a tree with links and odd names, then paste it elsewhere ----
    tree = work + '/src/tree'
    os.makedirs(tree + '/sub')
    odd = os.fsencode(tree) + b'/bad\xff\xfename'
    put(tree + '/-rf', b'dash')
    put(tree + '/two\nlines', b'newline')
    put(odd, b'raw')
    put(tree + '/sub/run', b'#!/bin/sh\n', 0o750)
    os.utime(tree + '/sub/run', ns=(1_000_000_000_123_456_789, 1_111_111_111_123_456_789))
    put(work + '/outside/keep', b'outside')
    os.symlink('../../outside', tree + '/away')
    os.symlink('/does/not/exist', tree + '/nowhere')
    os.chmod(tree + '/sub', 0o555)

    app = Files(work)
    app.shot('folder')
    app.goto(work + '/src')
    app.select('tree')
    key('ctrl+c')
    app.goto(work + '/dst')
    app.job('ctrl+v')
    copy = work + '/dst/tree'
    assert sorted(os.listdir(os.fsencode(copy))) == sorted(os.listdir(os.fsencode(tree)))
    assert get(copy + '/-rf') == b'dash' and get(copy + '/two\nlines') == b'newline'
    assert get(os.fsencode(copy) + b'/bad\xff\xfename') == b'raw'
    assert os.readlink(copy + '/away') == '../../outside' and os.readlink(copy + '/nowhere') == '/does/not/exist'
    assert stat.S_IMODE(os.stat(copy + '/sub/run').st_mode) == 0o750
    assert os.stat(copy + '/sub/run').st_mtime_ns == 1_111_111_111_123_456_789
    assert stat.S_IMODE(os.stat(copy + '/sub').st_mode) == 0o555
    assert os.listdir(work + '/outside') == ['keep'] and not parts(work)
    passed('a copy keeps links, odd names, modes and times')

    # ---- cut and paste ----
    put(work + '/src/moved.txt', b'moving')
    key('alt+Left')
    app.wait(rf'at {re.escape(work)}/src: ')
    app.select('moved')
    key('ctrl+x')
    app.goto(work + '/dst')
    app.job('ctrl+v')
    assert get(work + '/dst/moved.txt') == b'moving' and not os.path.exists(work + '/src/moved.txt')
    passed('cut and paste moves the item')

    # ---- conflicts ----
    put(work + '/src/moved.txt', b'newer')
    app.goto(work + '/src')
    app.select('moved')
    key('ctrl+c')
    app.goto(work + '/dst')
    key('ctrl+v')
    app.wait('ask conflict')
    time.sleep(0.3)
    app.shot('conflict')
    app.job('Return')  # Skip has the keyboard
    assert get(work + '/dst/moved.txt') == b'moving'
    key('ctrl+v')
    app.wait('ask conflict')
    time.sleep(0.3)
    app.job('shift+Tab', 'Return')  # Keep both
    assert get(work + '/dst/moved.txt') == b'moving' and get(work + '/dst/moved (2).txt') == b'newer'
    key('ctrl+v')
    app.wait('ask conflict')
    time.sleep(0.3)
    app.job('shift+Tab', 'shift+Tab', 'Return')  # Replace
    assert get(work + '/dst/moved.txt') == b'newer' and not parts(work)
    passed('a conflict can be skipped, kept beside or replaced')

    # ---- two folders of one name can be merged ----
    os.makedirs(work + '/src/pack')
    os.makedirs(work + '/dst/pack')
    put(work + '/src/pack/new', b'new')
    put(work + '/dst/pack/old', b'old')
    app.goto(work + '/src')
    app.select('pack')
    key('ctrl+c')
    app.goto(work + '/dst')
    key('ctrl+v')
    app.wait('ask conflict')
    time.sleep(0.3)
    app.shot('merge')
    app.job('shift+Tab', 'shift+Tab', 'Return')  # Merge
    assert sorted(os.listdir(work + '/dst/pack')) == ['new', 'old'] and not parts(work)
    passed('a folder can be merged into the one of its name')

    # ---- duplicate, rename, new folder and new file ----
    app.select('moved.txt')
    app.job('ctrl+d')
    assert get(work + '/dst/moved (copy).txt') == b'newer'
    app.select('moved (copy)')
    key('F2')
    app.wait('ask name')
    time.sleep(0.2)
    text('renamed')
    app.shot('rename')
    key('Return')
    app.wait(r'at .*dst: ')
    assert not os.path.exists(work + '/dst/moved (copy).txt')
    key('ctrl+shift+n')
    app.wait('ask name')
    time.sleep(0.2)
    text('-made here')
    key('Return')
    app.wait(r'at .*dst: ')
    assert os.path.isdir(work + '/dst/-made here')
    key('ctrl+n')
    app.wait('ask name')
    time.sleep(0.2)
    key('Return')
    app.wait(r'at .*dst: ')
    assert os.path.isfile(work + '/dst/New file')
    # Renaming onto another name changes neither.
    app.select('renamed')
    key('F2')
    app.wait('ask name')
    time.sleep(0.2)
    key('ctrl+a')
    text('moved.txt')
    key('Return')
    time.sleep(0.4)
    assert get(work + '/dst/renamed.txt') == b'newer' and get(work + '/dst/moved.txt') == b'newer'
    key('Escape')
    time.sleep(0.2)
    passed('duplicate, rename, new folder and new file')

    # ---- open and terminal ----
    app.goto(work + '/src/tree')
    app.select('two')
    key('Return')
    until('the opener', lambda: os.path.exists(tmp + '/opened') and get(tmp + '/opened').endswith(b'\0'))
    assert get(tmp + '/opened') == b'open\0' + os.fsencode(tree) + b'/two\nlines\0'
    key('F4')
    until('the terminal', lambda: os.path.exists(tmp + '/terminal') and get(tmp + '/terminal').endswith(b'\n'))
    assert get(tmp + '/terminal') == os.fsencode(os.path.realpath(tree)) + b'\n'
    passed('files open with their exact name, and a terminal opens in the folder')

    # ---- trash and restore ----
    data = home + '/.local/share/Trash'
    victim = work + '/dst/renamed.txt'
    app.goto(work + '/dst')
    app.select('renamed')
    app.job('Delete')
    assert not os.path.exists(victim)
    assert get(data + '/files/renamed.txt') == b'newer'
    info = get(data + '/info/renamed.txt.trashinfo').decode()
    assert info.startswith(f'[Trash Info]\nPath={victim}\nDeletionDate=2'), info
    # A name that is not text goes to the trash exactly.
    app.goto(work + '/dst/tree')
    # A folder without write permission cannot change its parent, so it is reported and stays.
    key('ctrl+a')
    app.job('Delete')
    app.wait('ask failures')
    time.sleep(0.2)
    key('Return')
    time.sleep(0.2)
    assert os.listdir(work + '/dst/tree') == ['sub']
    assert b'bad\xff\xfename' in os.listdir(os.fsencode(data + '/files'))
    assert os.listdir(work + '/outside') == ['keep'], 'trashing a link touched its target'
    # Trash is the third place in the sidebar: Home, Documents, Trash.
    app.click(60, 48 + 6 + 2 * 32 + 12 + 15)
    app.wait(r'at trash: ')
    app.shot('trash')
    app.select('renamed')
    app.job('Menu', 'Return')  # Restore
    assert get(victim) == b'newer'
    assert not os.path.exists(data + '/files/renamed.txt') and not os.path.exists(data + '/info/renamed.txt.trashinfo')
    passed('trash follows the specification and restores')

    # ---- permanent delete and empty trash ----
    os.makedirs(work + '/dst/doomed')
    os.symlink('../../outside', work + '/dst/doomed/link')
    app.goto(work + '/dst')
    app.select('doomed')
    app.click(400, 63)  # a heading; the keys must still reach the list
    key('shift+Delete')
    app.wait('ask confirm')
    time.sleep(0.3)
    app.shot('confirm')
    key('Return')  # Cancel has the keyboard
    time.sleep(0.5)
    assert os.path.isdir(work + '/dst/doomed')
    key('shift+Delete')
    app.wait('ask confirm')
    time.sleep(0.3)
    app.job('Tab', 'Return')
    assert not os.path.lexists(work + '/dst/doomed')
    assert os.listdir(work + '/outside') == ['keep'] and get(work + '/outside/keep') == b'outside'
    app.click(60, 48 + 6 + 2 * 32 + 12 + 15)
    app.wait(r'at trash: ')
    assert os.listdir(data + '/files')
    key('Menu')
    time.sleep(0.2)
    key('Return')  # Empty Trash
    app.wait('ask confirm')
    time.sleep(0.3)
    app.job('Tab', 'Return')
    assert os.listdir(data + '/files') == [] and os.listdir(data + '/info') == []
    assert os.listdir(work + '/outside') == ['keep']
    passed('permanent delete and Empty Trash ask first and never follow links')
    app.close()

def drives():
    # ---- another drive: move there and back, and its own trash ----
    app = Files(work)
    drive = tmp + '/drive'
    os.makedirs(work + '/src/travel/inner')
    put(work + '/src/travel/inner/f', b'far', 0o640)
    os.symlink('inner/f', work + '/src/travel/link')
    app.goto(work + '/src')
    app.select('travel')
    key('ctrl+x')
    app.goto(drive)
    app.job('ctrl+v')
    assert not os.path.lexists(work + '/src/travel')
    assert get(drive + '/travel/inner/f') == b'far' and os.readlink(drive + '/travel/link') == 'inner/f'
    assert stat.S_IMODE(os.stat(drive + '/travel/inner/f').st_mode) == 0o640 and not parts(drive)
    app.select('travel')
    app.job('Delete')
    assert os.listdir(drive) == ['.Trash-1000']
    record = get(drive + '/.Trash-1000/info/travel.trashinfo').decode()
    assert '\nPath=travel\n' in record, record
    app.click(60, 48 + 6 + 2 * 32 + 12 + 15)
    app.wait(r'at trash: ')
    app.select('travel')
    app.job('Menu', 'Return')
    assert get(drive + '/travel/inner/f') == b'far' and os.listdir(drive + '/.Trash-1000/files') == []
    # The same folder reached through a link still uses the trash at the top of its drive.
    os.symlink(drive + '/travel', work + '/shortcut')
    app.goto(work)
    app.select('shortcut')
    key('Return')
    app.wait(r'at .*shortcut: \d+ entries')
    app.goto(work + '/shortcut/inner')
    app.select('f')
    app.job('Delete')
    assert os.listdir(drive + '/travel/inner') == [], os.listdir(drive + '/travel/inner')
    record = get(drive + '/.Trash-1000/info/f.trashinfo').decode()
    assert '\nPath=travel/inner/f\n' in record, record
    passed('moving between drives, and the trash of a drive')

    # ---- a full drive, a read-only drive and a locked folder ----
    big = work + '/src/big.bin'
    put(big, os.urandom(3 * 1024 * 1024))
    put(work + '/src/small.txt', b'small')
    app.goto(work + '/src')
    app.select('big.bin')
    key('ctrl+x')
    app.goto(tmp + '/full')
    key('ctrl+v')
    app.wait(r'failed \S*/big\.bin: the drive is full')
    app.wait('ask failures')
    time.sleep(0.3)
    app.shot('failures')
    key('Return')
    time.sleep(0.2)
    assert os.listdir(tmp + '/full') == [] and os.path.getsize(big) == 3 * 1024 * 1024
    passed('a full drive is reported, and the original stays')

    app.goto(work + '/src')
    app.select('small')
    key('ctrl+x')
    app.goto(tmp + '/frozen')
    key('ctrl+v')
    app.wait(r'failed \S*/small\.txt: the drive is read-only')
    app.wait('ask failures')
    time.sleep(0.2)
    key('Return')
    time.sleep(0.2)
    assert get(work + '/src/small.txt') == b'small'
    os.makedirs(work + '/locked', mode=0o500)
    app.goto(work + '/src')
    app.select('small')
    key('ctrl+c')
    app.goto(work + '/locked')
    key('ctrl+v')
    app.wait(r'failed \S*/small\.txt: you do not have permission')
    app.wait('ask failures')
    time.sleep(0.2)
    key('Return')
    time.sleep(0.2)
    assert os.listdir(work + '/locked') == []
    passed('read-only places are reported, and nothing is lost')

    # ---- holes stay holes, so a sparse file fits where its length would not ----
    with open(work + '/src/sparse.img', 'wb') as f:
        f.write(b'head')
        f.seek(200 * 1024 * 1024)
        f.write(b'tail')
        f.truncate(300 * 1024 * 1024)
    app.goto(work + '/src')
    app.select('sparse')
    key('ctrl+c')
    app.goto(drive)
    app.job('ctrl+v')
    with open(drive + '/sparse.img', 'rb') as f:
        assert f.read(4) == b'head' and f.seek(200 * 1024 * 1024) and f.read(4) == b'tail'
    assert os.stat(drive + '/sparse.img').st_size == 300 * 1024 * 1024 and os.stat(drive + '/sparse.img').st_blocks < 2048
    passed('a sparse file keeps its holes')

    # ---- delete and move stop at what is mounted inside ----
    bound = work + '/bound'
    put(bound + '/tree/ordinary', b'ordinary')
    app.goto(bound)
    app.select('tree')
    app.confirm()
    app.job('Tab', 'Return')
    app.wait('ask failures')
    assert get(tmp + '/precious/keep') == b'keep\n' and get(tmp + '/precious-file') == b'keep\n'
    assert sorted(os.listdir(bound + '/tree')) == ['file', 'sub'], os.listdir(bound + '/tree')
    time.sleep(0.2)
    key('Return')
    time.sleep(0.2)
    put(bound + '/tree/ordinary', b'ordinary')
    app.select('tree')
    key('ctrl+x')
    app.goto(drive)
    app.job('ctrl+v')
    app.dismiss()
    assert get(tmp + '/precious/keep') == b'keep\n' and get(tmp + '/precious-file') == b'keep\n'
    assert os.listdir(drive + '/tree') == ['ordinary'] and sorted(os.listdir(bound + '/tree')) == ['file', 'sub']
    passed('delete and move leave mounted folders and files alone')

    # ---- what was asked about is what is deleted ----
    for d in ['asked', 'other']:
        os.makedirs(f'{work}/{d}')
        put(f'{work}/{d}/a', d.encode())
    app.goto(work + '/asked')
    app.select('a')
    app.confirm()
    os.rename(work + '/asked', work + '/aside')
    os.symlink('other', work + '/asked')
    key('Tab')
    key('Return')
    app.wait(r'failed \S*/asked/a: it changed after you were asked')
    app.dismiss()
    assert get(work + '/other/a') == b'other' and get(work + '/aside/a') == b'asked'
    passed('a folder swapped for a link behind the question deletes nothing')

    # ---- a drive that stalls ----
    slow = tmp + '/slow'

    def cut_to(name, folder):
        """Cut `name` from src and paste it into `folder`."""
        app.goto(work + '/src')
        app.select(name)
        key('ctrl+x')
        app.goto(folder)

    os.makedirs(slow + '/in')
    os.makedirs(slow + '/stuck')

    # Saved by rename while it is being moved: the new content must not be what gets removed.
    put(work + '/src/note.txt', b'first')
    cut_to('note', slow + '/in')
    steer('hold', 'flush .vampire-part')
    key('ctrl+v')
    held('flush')
    put(work + '/src/note.new', b'saved meanwhile')
    os.rename(work + '/src/note.new', work + '/src/note.txt')
    steer('hold')
    app.wait(r'failed \S*/note\.txt: it changed while it was being moved')
    app.dismiss()
    assert get(work + '/src/note.txt') == b'saved meanwhile' and get(slow + '/in/note.txt') == b'first'
    passed('a source that changed during a move is kept')

    # Something else under the hidden name is neither published nor removed.
    put(work + '/src/plan.txt', b'plan')
    cut_to('plan', slow + '/in')
    steer('hold', 'flush .vampire-part')
    key('ctrl+v')
    held('flush')
    (stage,) = [n for n in os.listdir(slow + '/in') if n.startswith('.vampire-part')]
    os.rename(f'{slow}/in/{stage}', slow + '/in/aside')
    os.symlink('intruder', f'{slow}/in/{stage}')
    steer('hold')
    app.wait(r'failed \S*/plan\.txt: something else took the place')
    app.dismiss()
    assert os.readlink(f'{slow}/in/{stage}') == 'intruder' and not os.path.exists(slow + '/in/plan.txt')
    assert get(work + '/src/plan.txt') == b'plan'
    os.remove(f'{slow}/in/{stage}')
    passed('only the copy that was made is given its name')

    # A drive that cannot confirm a new folder keeps the originals. One that cannot flush a
    # folder at all has the whole drive flushed instead, and the move goes on.
    os.makedirs(work + '/src/papers')
    put(work + '/src/papers/a', b'a')
    cut_to('papers', slow + '/in')
    steer('fail', 'fsyncdir 5 in')
    app.job('ctrl+v')
    app.dismiss()
    assert get(work + '/src/papers/a') == b'a' and not os.path.exists(slow + '/in/papers')
    steer('fail', 'fsyncdir 22')
    cut_to('papers', slow + '/in')
    app.job('ctrl+v')
    assert get(slow + '/in/papers/a') == b'a' and not os.path.exists(work + '/src/papers')
    steer('fail')
    passed('originals go only once the drive has confirmed the copy')

    # Cancel removes the folder it made, not whatever has its name by then.
    os.makedirs(work + '/src/batch')
    put(work + '/src/batch/big', b'big')
    app.goto(work + '/src')
    app.select('batch')
    key('ctrl+c')
    app.goto(slow + '/in')
    steer('hold', 'write .vampire-part')
    key('ctrl+v')
    held('write')
    (stage,) = [n for n in os.listdir(slow + '/in') if n.startswith('.vampire-part')]
    os.rename(f'{slow}/in/{stage}', slow + '/in/half')
    os.makedirs(f'{slow}/in/{stage}')
    put(f'{slow}/in/{stage}/precious', b'precious')
    app.click(app.w - 48, app.h - 17)  # Cancel
    steer('hold')
    app.wait(r'done \d+')
    assert get(f'{slow}/in/{stage}/precious') == b'precious' and not os.path.exists(slow + '/in/batch')
    app.dismiss()
    shutil.rmtree(f'{slow}/in/{stage}')
    shutil.rmtree(slow + '/in/half')
    passed('Cancel leaves what took the place of its copy')

    steer('hold', 'write .vampire-part')
    key('ctrl+v')
    held('write')
    app.click(app.w - 48, app.h - 17)
    steer('hold')
    app.wait(r'done \d+')
    assert not os.path.exists(slow + '/in/batch') and not parts(slow)
    passed('Cancel stops a copy and leaves no half of it')

    def closing():
        """Ask the window to close and see it go, whatever the drive is doing."""
        app.proc.send_signal(signal.SIGTERM)
        until('the window to close', lambda: subprocess.run(
            ['xwininfo', '-id', str(app.window)], capture_output=True).returncode != 0, 3)

    app.wait(r'at ')
    steer('hold', 'write .vampire-part')
    key('ctrl+v')
    held('write')
    closing()
    steer('hold')
    assert app.proc.wait(10) == 0 and not os.path.exists(slow + '/in/batch') and not parts(slow)
    passed('closing the window stops the copy and tidies up')

    # ---- a folder that never answers ----
    app = Files(work, env={'BLOOD_THREADS': '1'})
    steer('hold', 'opendir stuck')
    app.type_path(slow + '/stuck')
    held('opendir')
    app.wait('opening')
    app.shot('opening')
    key('Escape')
    app.goto(work + '/src')
    app.type_path(slow + '/stuck')  # asked once already: no second task is tied up
    app.wait('opening')
    key('alt+Left')
    app.goto(work + '/dst')
    seen = app.seen
    steer('hold')
    time.sleep(0.3)
    assert '/stuck:' not in app.lines()[seen:], 'a folder given up on was shown'
    # The Trash looks on every drive, so it can stall the same way.
    steer('hold', 'lookup .Trash')
    app.click(60, 48 + 6 + 2 * 32 + 12 + 15)
    held('lookup')
    app.wait('opening')
    app.goto(work + '/src')
    closing()
    assert app.proc.wait(10) == 0
    steer('hold')
    passed('a stalled folder never holds up the window or its closing')

def many():
    # ---- many files: speed and idleness ----
    crowd = work + '/many'
    os.makedirs(crowd)
    for n in range(50000):
        os.close(os.open(f'{crowd}/file{n}.txt', os.O_CREAT, 0o644))
    app = Files(crowd)
    found = re.search(r'50000 entries in (\d+) ms', app.lines())
    assert found, app.lines()
    listing = int(found[1])
    for _ in range(20):
        key('Page_Down')
    key('End')
    key('Home')
    for _ in range(20):
        app.click(400, 300, 5)
    app.click(500, 63)  # sort by size
    app.click(500, 63)
    app.shot('many')
    time.sleep(0.5)
    frames = sorted(int(v) for v in re.findall(r'frame (\d+) us, 50000 rows', app.lines()))
    assert len(frames) > 20
    before = app.ticks()
    time.sleep(10)
    idle = app.ticks() - before
    print(f'50000 entries: listed in {listing} ms; frame median {frames[len(frames) // 2] / 1000:.1f} ms, '
          f'slowest {frames[-1] / 1000:.1f} ms; idle CPU ticks in 10 s: {idle}', flush=True)
    assert listing < 3000 and idle <= 2
    # Another program changes the folder.
    os.rename(crowd + '/file1.txt', crowd + '/renamed-elsewhere')
    app.wait(r'at .*many: 50000 entries', 6)
    app.close()
    passed('50,000 files stay quick, idle costs nothing, outside changes appear')

def chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))

def png(width, height, rgb, texts=()):
    head = chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
    words = b''.join(chunk(b'tEXt', k + b'\0' + v) for k, v in texts)
    row = b'\0' + bytes(rgb) * width
    return b'\x89PNG\r\n\x1a\n' + head + words + chunk(b'IDAT', zlib.compress(row * height, 1)) + chunk(b'IEND', b'')

def vast_png(side):
    """A real picture of side by side black pixels, small on disk."""
    head = chunk(b'IHDR', struct.pack('>IIBBBBB', side, side, 1, 0, 0, 0, 0))
    packer = zlib.compressobj(1)
    row = bytes(1 + side // 8)
    body = b''.join(packer.compress(row) for _ in range(side)) + packer.flush()
    return b'\x89PNG\r\n\x1a\n' + head + chunk(b'IDAT', body) + chunk(b'IEND', b'')

def bmp(width, height, rgb):
    row = bytes(reversed(rgb)) * width
    row += bytes(-len(row) % 4)
    info = struct.pack('<IiiHHIIiiII', 40, width, height, 1, 24, 0, len(row) * height, 2835, 2835, 0, 0)
    return struct.pack('<2sIHHI', b'BM', 54 + len(row) * height, 0, 0, 54) + info + row * height

# 48x32, red above blue.
JPEG = base64.b64decode(
    '/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYIDAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8X'
    'GBYUGBIUFRT/2wBDAQMEBAUEBQkFBQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBT/wAAR'
    'CAAgADADAREAAhEBAxEB/8QAFgABAQEAAAAAAAAAAAAAAAAAAAcI/8QAFBABAAAAAAAAAAAAAAAAAAAAAP/EABYBAQEBAAAAAAAAAAAAAAAA'
    'AAAJB//EABQRAQAAAAAAAAAAAAAAAAAAAAD/2gAMAwEAAhEDEQA/AM/skULAAAAAAAAAAATxVNLEAAAAAAAAAAB//9k=')
# 64x48, all green.
WEBP = base64.b64decode('UklGRiQAAABXRUJQVlA4TBcAAAAvP8ALAAdQ5FIUpf8BICH8Xy9G9D/1AwA=')
# 16x16, all green, in the four inks of print.
INKS = base64.b64decode(
    '/9j/7gAOQWRvYmUAZAAAAAAC/9sAQwANCQoLCggNCwoLDg4NDxMgFRMSEhMnHB4XIC4pMTAuKS0sMzpKPjM2RjcsLUBXQUZMTlJTUjI+WmFa'
    'UGBKUVJP/9sAQwEODg4TERMmFRUmTzUtNU9PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09PT09P/8AAFAgA'
    'EAAQBAEiAAIRAQMRAQQiAP/EABYAAQEBAAAAAAAAAAAAAAAAAAAFBv/EABQQAQAAAAAAAAAAAAAAAAAAAAD/xAAUAQEAAAAAAAAAAAAAAAAA'
    'AAAG/8QAFBEBAAAAAAAAAAAAAAAAAAAAAP/aAA4EAQACEQMRBAAAPwCSASHDWAP/2Q==')
# 16x16, moving, blue in its first frame.
MOVING = base64.b64decode(
    'UklGRroAAABXRUJQVlA4WAoAAAASAAAADwAADwAAQU5JTQYAAAD/////AABBTk1GKgAAAAAAAAAAAA8AAA8AAGQAAAJWUDhMEQAAAC8PwAMA'
    'B1CUUpS7/4GI6H8AAEFOTUYqAAAAAAAAAAAADwAABwAAZAAAAlZQOEwRAAAALw/AARAH0L4GNbGqgYjofwAAQU5NRioAAAAAAAAAAAAPAAAH'
    'AABkAAAAVlA4TBEAAAAvD8ABAAdQlFKUu/+BiOh/AAA=')

def turned(jpeg, turn):
    """The same photo from a camera held another way."""
    tiff = struct.pack('<2sHIHHHIHHI', b'II', 42, 8, 1, 0x0112, 3, 1, turn, 0, 0)
    exif = b'Exif\0\0' + tiff
    return jpeg[:2] + b'\xff\xe1' + struct.pack('>H', len(exif) + 2) + exif + jpeg[2:]

def thumbnail(path, rgb, age=0):
    """What another file manager would have left in the shared cache."""
    uri = 'file://' + path
    name = hashlib.md5(uri.encode()).hexdigest() + '.png'
    os.makedirs(home + '/.cache/thumbnails/normal', exist_ok=True)
    made = [(b'Thumb::URI', uri.encode()), (b'Thumb::MTime', str(int(os.stat(path).st_mtime) - age).encode())]
    put(f'{home}/.cache/thumbnails/normal/{name}', png(128, 96, rgb, made))

RED, BLUE, GREEN = (220, 20, 20), (20, 40, 220), (20, 200, 40)
# The middle of the picture in row k of the list, and the middle of the preview.
def row(k):
    return 195, 94 + 32 * k
MIDDLE = 538, 309

def previews():
    pics = work + '/pics'
    os.makedirs(pics + '/album')
    for name in ['one', 'two', 'three', '.four']:
        put(f'{pics}/album/{name}', b'')
    put(pics + '/a-red.png', png(640, 480, RED))
    put(pics + '/b-blue.bmp', bmp(300, 200, BLUE))
    put(pics + '/big.png', vast_png(40000))
    put(pics + '/broken.png', png(64, 64, RED)[:40] + b'not a picture any more')
    put(pics + '/data.bin', b'\0\1\2\3' * 100)
    put(pics + '/empty', b'')
    put(pics + '/notes', ''.join(f'line {n}\twith a tab, ünicode and {"a very long tail " * (n % 7 == 3) * 8}\n' for n in range(400)).encode())
    os.mkfifo(pics + '/pipe.png')
    put(pics + '/shared.jpg', b'\xff\xd8\xff\xe0 a picture only others can read')
    put(pics + '/stale.jpg', b'\xff\xd8\xff\xe0 changed since its thumbnail was made')
    os.symlink('/dev/zero', pics + '/zero.png')
    put(pics + '/zz-photo.jpg', turned(JPEG, 6))
    put(pics + '/zz-web.webp', WEBP)
    put(pics + '/zzz-inks.jpg', INKS)
    put(pics + '/zzz-moving.webp', MOVING)
    put(pics + '/zzz-words', b'BMW maintenance log, 2026: oil and filters\n' * 200)
    thumbnail(pics + '/shared.jpg', GREEN)
    thumbnail(pics + '/stale.jpg', GREEN, age=60)
    # Waits until somebody opens the pipe to read it, which nobody should.
    writer = subprocess.Popen(['sh', '-c', 'exec echo x >"$1"', 'sh', pics + '/pipe.png'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    atexit.register(writer.kill)

    # One thread for tasks, so that a reader stuck on a drive cannot count on there being others.
    app = Files(pics, env={'BLOOD_THREADS': '1'})

    def said(*lines):
        until(', '.join(lines), lambda: all(f'files: {line}\n' in app.lines() for line in lines))

    def pixel(at):
        out = subprocess.check_output(['import', '-window', str(app.window), '-crop', f'1x1+{at[0]}+{at[1]}', '-depth', '8', 'txt:-'], text=True)
        return tuple(int(v) for v in re.search(r'\((\d+),(\d+),(\d+)', out).groups())

    def shows(at, rgb):
        until(f'{rgb} at {at}', lambda: max(abs(a - b) for a, b in zip(pixel(at), rgb)) <= 8)

    def peak_mb():
        return int(re.search(r'VmHWM:\s+(\d+)', open(f'/proc/{app.proc.pid}/status').read())[1]) // 1024

    said('thumbnail of a-red.png', 'thumbnail of b-blue.bmp', 'thumbnail of shared.jpg', 'thumbnail none for stale.jpg',
         'thumbnail none for big.png', 'thumbnail none for broken.png')
    shows(row(1), RED)
    shows(row(2), BLUE)
    shows(row(9), GREEN)
    assert 'pipe.png\n' not in app.lines() and 'zero.png\n' not in app.lines()
    app.shot('thumbnails')
    passed('pictures show in their rows, with thumbnails that other programs made')

    def step(chord, expect):
        key(chord)
        return app.wait(rf'preview {expect}$')

    key('space')
    app.wait('preview album: folder of 3 items, 1 hidden$')
    app.shot('preview-folder')
    step('Down', r'a-red\.png: picture 640x480')
    shows(MIDDLE, RED)
    app.shot('preview-picture')
    step('Down', r'b-blue\.bmp: picture 300x200')
    shows(MIDDLE, BLUE)
    step('Down', r'big\.png: nothing: Too large to show\.')
    app.shot('preview-large')
    step('Down', r'broken\.png: nothing: This picture is damaged\.')
    step('Down', r'data\.bin: nothing: ')
    step('Down', r'empty: nothing: This file is empty\.')
    step('Down', r'notes: text of 400 lines')
    time.sleep(0.3)
    app.shot('preview-text')
    top = subprocess.check_output(['import', '-window', str(app.window), '-depth', '8', 'rgb:-'])
    for scroll in ['Page_Down', 'End', 'Home']:
        key(scroll, 0.4)
        now = subprocess.check_output(['import', '-window', str(app.window), '-depth', '8', 'rgb:-'])
        assert (now == top) == (scroll == 'Home'), scroll
    app.click(*MIDDLE, button=5)
    assert subprocess.check_output(['import', '-window', str(app.window), '-depth', '8', 'rgb:-']) != top
    step('Down', r'pipe\.png: nothing: Not shown: it is not an ordinary file\.')
    step('Down', r'shared\.jpg: picture from a thumbnail')
    shows(MIDDLE, GREEN)
    step('Down', r'stale\.jpg: nothing: Vampire cannot read this picture\.')
    step('Down', r'zero\.png: nothing: Not shown: it is not an ordinary file\.')
    # On its side: what was at the top is now on the right.
    step('Down', r'zz-photo\.jpg: picture 32x48')
    shows((MIDDLE[0] + 10, MIDDLE[1]), RED)
    shows((MIDDLE[0] - 10, MIDDLE[1]), BLUE)
    app.shot('preview-photo')
    step('Down', r'zz-web\.webp: picture 64x48')
    shows(MIDDLE, GREEN)
    step('Down', r'zzz-inks\.jpg: picture 16x16')
    shows(MIDDLE, GREEN)
    step('Down', r'zzz-moving\.webp: picture 16x16')
    shows(MIDDLE, BLUE)
    step('Down', r'zzz-words: text of 200 lines')
    # Another size of window wraps the text anew without reading it again, down to no room at all.
    read = app.lines().count('preview zzz-words')
    for width, height in [(700, 400), (480, 120), (app.w, app.h)]:
        x.XResizeWindow(display, c_ulong(app.window), width, height)
        x.XSync(display, 0)
        time.sleep(0.2)
        assert app.proc.poll() is None, f'Files died at {width}x{height}: {app.lines()[-300:]}'
        key('Page_Down')
    assert app.lines().count('preview zzz-words') == read
    step('Up', r'zzz-moving\.webp: .*')
    assert writer.poll() is None, 'the pipe was opened'
    assert peak_mb() < 700, f'{peak_mb()} MB'
    key('Escape')
    app.wait('preview closed')
    passed('the preview shows each kind, scrolls text, and opens only ordinary files')

    key('space')
    app.wait('ask preview')
    time.sleep(0.2)
    key('space')
    app.wait('preview closed')
    key('space')
    app.wait('ask preview')
    time.sleep(0.2)
    app.click(60, 48 + 6 + 15)  # Home in the sidebar
    app.wait('preview closed')
    time.sleep(0.5)
    assert f'at {home}: ' not in app.lines(), 'the click that closed it went through'
    # With a filter typed, a space belongs to it.
    seen = app.lines().count('ask preview')
    text('b')
    key('space')
    time.sleep(0.3)
    assert app.lines().count('ask preview') == seen
    key('Escape')
    passed('Space, Escape and a click beside it close the preview')

    # A changed file is read again.
    app.seen = len(app.lines())
    put(pics + '/new', png(640, 480, BLUE))
    os.rename(pics + '/new', pics + '/a-red.png')
    app.wait(r'thumbnail of a-red\.png')
    shows(row(1), BLUE)
    passed('a changed picture gets a new thumbnail')

    # Only the rows on screen are read.
    crowd = work + '/crowd'
    os.makedirs(crowd)
    small = png(200, 150, RED)
    for n in range(600):
        put(f'{crowd}/p{n:03}.png', small)
    app.goto(crowd)
    said('thumbnail of p000.png', 'thumbnail of p014.png')
    time.sleep(0.5)
    assert app.lines().count('thumbnail of p') <= 17, app.lines().count('thumbnail of p')
    for _ in range(10):
        key('Page_Down', 0)
    key('End')
    said('thumbnail of p599.png')
    time.sleep(0.5)
    assert app.lines().count('thumbnail of p') < 200, app.lines().count('thumbnail of p')
    before = app.ticks()
    time.sleep(3)
    assert app.ticks() - before <= 2, 'busy while idle'
    passed('only the rows on screen get thumbnails, and then nothing runs')

    # A drive that stops answering in the middle of reading.
    slow = tmp + '/slow'
    for name in ['s1.png', 's2.png', 's3.png', 's4.png']:
        put(f'{slow}/{name}', png(64, 64, RED))
    steer('hold', 'read s')
    app.goto(slow)
    held('read')
    app.goto(pics)
    app.select('b-blue')
    key('space')
    app.wait('preview b-blue.bmp: picture 300x200$')
    key('Escape')
    # The readers that are stuck make room for others.
    put(pics + '/c-later.png', png(64, 64, GREEN))
    app.wait(r'thumbnail of c-later\.png', 8)
    app.goto(slow)
    key('space')
    app.wait('ask preview')
    time.sleep(0.5)
    app.shot('preview-stuck')
    key('Down')
    key('Escape')
    app.wait('preview closed')
    app.proc.send_signal(signal.SIGTERM)
    until('the window to close', lambda: subprocess.run(
        ['xwininfo', '-id', str(app.window)], capture_output=True).returncode != 0, 3)
    steer('hold')
    assert app.proc.wait(10) == 0, app.lines()[-3000:]
    passed('a drive that stalls under a thumbnail holds up neither the window, previews nor closing')

{'items': items, 'drives': drives, 'many': many, 'previews': previews}[os.environ['FILES_TEST_PART']]()
PY
