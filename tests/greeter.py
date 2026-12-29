#!/usr/bin/env python3
"""The login screen against a fake greetd: a wrong password, then the right one.

Usage: greeter.py VAMPIRE [SCREENSHOT]. Needs Xvfb. Touches no real account.
"""
import ctypes, json, os, socket, struct, subprocess, sys, tempfile, threading, time

binary, shot = os.path.abspath(sys.argv[1]), sys.argv[2] if len(sys.argv) > 2 else None
seen, failures = [], []
tmp = tempfile.TemporaryDirectory()
path = tmp.name + '/greetd.sock'


def exact(conn, n):
    data = b''
    while len(data) < n:
        part = conn.recv(n - len(data))
        if not part:
            raise EOFError
        data += part
    return data


def serve(conn):
    try:
        while True:
            message = json.loads(exact(conn, struct.unpack('=I', exact(conn, 4))[0]))
            seen.append(message)
            kind = message['type']
            reply = {'type': 'success'}
            if kind == 'create_session':
                reply = {'type': 'auth_message', 'auth_message_type': 'info', 'auth_message': 'Welcome'}
            elif kind == 'post_auth_message_response' and 'response' not in message:
                reply = {'type': 'auth_message', 'auth_message_type': 'secret', 'auth_message': 'Password:'}
            elif kind == 'post_auth_message_response' and message['response'] != 'pa"ss\\ 1':
                reply = {'type': 'error', 'error_type': 'auth_error', 'description': 'no'}
            data = json.dumps(reply).encode()
            conn.sendall(struct.pack('=I', len(data)) + data)
    except EOFError:
        pass


listener = socket.socket(socket.AF_UNIX)
listener.bind(path)
listener.listen()


def accept():
    while True:
        threading.Thread(target=serve, args=(listener.accept()[0],), daemon=True).start()


threading.Thread(target=accept, daemon=True).start()
r, w = os.pipe()
xvfb = subprocess.Popen(['Xvfb', '-displayfd', str(w), '-screen', '0', '1040x660x24', '-nolisten', 'tcp'],
                        pass_fds=[w], stderr=subprocess.DEVNULL)
display = ':' + os.read(r, 16).decode().strip()
env = {k: v for k, v in os.environ.items() if k not in ('WAYLAND_DISPLAY', 'WAYLAND_SOCKET')}
env |= {'DISPLAY': display, 'XDG_RUNTIME_DIR': tmp.name, 'GREETD_SOCK': path, 'HOME': tmp.name,
        'SDL_VIDEO_DRIVER': 'x11', 'SDL_RENDER_DRIVER': 'software'}
greeter = subprocess.Popen([binary, '--greeter'], env=env)
try:
    x, t = ctypes.CDLL('libX11.so.6'), ctypes.CDLL('libXtst.so.6')
    x.XOpenDisplay.restype = ctypes.c_void_p
    d = ctypes.c_void_p(x.XOpenDisplay(display.encode()))

    def key(sym, shift=False):
        for down in (1, 0):
            if shift and down:
                t.XTestFakeKeyEvent(d, x.XKeysymToKeycode(d, 0xffe1), 1, 0)
            t.XTestFakeKeyEvent(d, x.XKeysymToKeycode(d, sym), down, 0)
            if shift and not down:
                t.XTestFakeKeyEvent(d, x.XKeysymToKeycode(d, 0xffe1), 0, 0)
        x.XSync(d, 0)
        time.sleep(.02)

    def count(kind):
        return sum(m['type'] == kind for m in seen)

    def until(what, test):
        for _ in range(250):
            if test():
                return
            time.sleep(.02)
        sys.exit(f'FAIL: timed out waiting for {what}; greetd saw {[m["type"] for m in seen]}')

    TAB, RETURN, ESCAPE = 0xff09, 0xff0d, 0xff1b
    time.sleep(1)
    key(TAB)
    key(ESCAPE)
    for c in 'ana':
        key(ord(c))
    key(RETURN)
    for c in 'wrong':
        key(ord(c))
    if shot:
        time.sleep(.3)
        subprocess.run(['import', '-window', 'root', shot], env=env, check=True)
    key(RETURN)
    until('the refusal', lambda: count('cancel_session') == 1)
    time.sleep(.3)
    if greeter.poll() is not None:
        sys.exit('FAIL: the login screen left after a wrong password')
    for c in 'pa"ss\\ 1':
        key(ord(c), c == '"')
    key(RETURN)
    until('the session to start', lambda: count('start_session') == 1)
    if greeter.wait(5) != 0:
        sys.exit('FAIL: the login screen did not leave cleanly')
    assert [m['username'] for m in seen if m['type'] == 'create_session'] == ['ana', 'ana']
    # greetd joins cmd with spaces into its own `sh -c 'exec …'`.
    assert len(seen[-1]['cmd']) == 1 and not seen[-1]['cmd'][0].startswith('exec ')
    print('PASS: a wrong password is refused and the right one starts the session.')
finally:
    greeter.kill()
    xvfb.kill()
