#!/usr/bin/env python3
"""A drive in memory that can be made to stall or fail, for tests/files.sh.

usage: files_fuse.py MOUNTPOINT CONTROL_DIR OWNER_PID

Mounts, then serves in the background until OWNER_PID is gone. It needs a user and mount
namespace with root inside. The test steers it with files in CONTROL_DIR:
  hold   lines "op [name-prefix]": such requests are not answered while the line is there
  fail   lines "op errno [name-prefix]": such requests fail
Every request that is held is noted in CONTROL_DIR/held.
"""
import ctypes, errno, os, select, stat, struct, sys, time

OPS = {1: 'lookup', 3: 'getattr', 4: 'setattr', 5: 'readlink', 6: 'symlink', 9: 'mkdir', 10: 'unlink', 11: 'rmdir',
       12: 'rename', 14: 'open', 15: 'read', 16: 'write', 17: 'statfs', 18: 'release', 20: 'fsync', 25: 'flush',
       26: 'init', 27: 'opendir', 28: 'readdir', 29: 'releasedir', 30: 'fsyncdir', 35: 'create', 45: 'rename2'}


class Node:
    last = 0

    def __init__(self, name, mode):
        Node.last += 1
        self.id, self.name, self.mode = Node.last, name, mode
        self.data, self.children = bytearray(), {}
        self.mtime = self.ctime = time.time_ns()

    def attr(self):
        size = len(self.data)
        (ms, mn), (cs, cn) = divmod(self.mtime, 10**9), divmod(self.ctime, 10**9)
        links = 2 if stat.S_ISDIR(self.mode) else 1
        return struct.pack('<6Q10I', self.id, size, (size + 511) // 512, ms, ms, cs, mn, mn, cn,
                           self.mode, links, 0, 0, 0, 4096, 0)

    def entry(self):
        return struct.pack('<4Q2I', self.id, 0, 0, 0, 0, 0) + self.attr()


class Drive:
    def __init__(self, fd, control):
        self.fd, self.control = fd, control
        self.root = Node(b'', stat.S_IFDIR | 0o755)
        self.nodes = {self.root.id: self.root}
        self.held = []

    def rules(self, name):
        try:
            with open(f'{self.control}/{name}', 'rb') as f:
                return [line.split() for line in f.read().splitlines() if line]
        except FileNotFoundError:
            return []

    def reply(self, unique, data=b'', error=0):
        try:
            os.write(self.fd, struct.pack('<IiQ', 16 + len(data), -error, unique) + data)
        except FileNotFoundError:
            pass  # The caller gave up meanwhile.

    def add(self, parent, name, mode):
        if name in parent.children:
            raise OSError(errno.EEXIST, 'there')
        node = Node(name, mode)
        self.nodes[node.id] = parent.children[name] = node
        parent.mtime = parent.ctime = time.time_ns()
        return node

    def child(self, parent, name):
        if name not in parent.children:
            raise OSError(errno.ENOENT, 'not there')
        return parent.children[name]

    def serve(self, op, node, body):
        if op == 'init':
            major, minor, readahead = struct.unpack_from('<3I', body)
            return struct.pack('<4I2H2I2H8I', 7, 31, readahead, 0, 12, 9, 131072, 1, 0, 0, *[0] * 8)
        if op == 'lookup':
            return self.child(node, body[:-1]).entry()
        if op == 'getattr':
            return struct.pack('<QII', 0, 0, 0) + node.attr()
        if op == 'setattr':
            valid, _, _, size, _, _, mtime, _, _, mtime_ns, _, mode = struct.unpack_from('<2I6Q4I', body)
            if valid & 1:
                node.mode = stat.S_IFMT(node.mode) | stat.S_IMODE(mode)
            if valid & 8:
                del node.data[size:]
                node.data.extend(bytes(size - len(node.data)))
                node.mtime = time.time_ns()
            if valid & 32:
                node.mtime = mtime * 10**9 + mtime_ns
            node.ctime = time.time_ns()
            return struct.pack('<QII', 0, 0, 0) + node.attr()
        if op == 'readlink':
            return bytes(node.data)
        if op == 'symlink':
            name, target = body[:-1].split(b'\0')
            link = self.add(node, name, stat.S_IFLNK | 0o777)
            link.data = bytearray(target)
            return link.entry()
        if op == 'mkdir':
            mode, umask = struct.unpack_from('<2I', body)
            return self.add(node, body[8:-1], stat.S_IFDIR | mode & ~umask & 0o7777).entry()
        if op == 'create':
            _, mode, umask, _ = struct.unpack_from('<4I', body)
            made = self.add(node, body[16:-1], stat.S_IFREG | mode & ~umask & 0o7777)
            return made.entry() + struct.pack('<QII', 0, 1, 0)  # direct I/O: every read and write comes here
        if op in ('unlink', 'rmdir'):
            gone = self.child(node, body[:-1])
            if op == 'rmdir' and gone.children:
                raise OSError(errno.ENOTEMPTY, 'full')
            del node.children[gone.name]
            node.mtime = node.ctime = time.time_ns()
            return b''
        if op in ('rename', 'rename2'):
            to = self.nodes[struct.unpack_from('<Q', body)[0]]
            flags, skip = (struct.unpack_from('<I', body, 8)[0], 16) if op == 'rename2' else (0, 8)
            old, new = body[skip:-1].split(b'\0')
            moved = self.child(node, old)
            if flags & 1 and new in to.children:
                raise OSError(errno.EEXIST, 'there')
            del node.children[old]
            moved.name, to.children[new] = new, moved
            moved.ctime = node.mtime = to.mtime = time.time_ns()
            return b''
        if op == 'open':
            return struct.pack('<QII', 0, 1, 0)
        if op == 'opendir':
            return struct.pack('<QII', 0, 0, 0)
        if op == 'read':
            _, offset, size = struct.unpack_from('<QQI', body)
            return bytes(node.data[offset:offset + size])
        if op == 'write':
            _, offset, size = struct.unpack_from('<QQI', body)
            node.data.extend(bytes(max(0, offset - len(node.data))))
            node.data[offset:offset + size] = body[40:40 + size]
            node.mtime = node.ctime = time.time_ns()
            return struct.pack('<II', size, 0)
        if op == 'readdir':
            _, offset, size = struct.unpack_from('<QQI', body)
            out = b''
            for at, child in enumerate(list(node.children.values())[offset:], offset + 1):
                name = child.name
                one = struct.pack('<QQII', child.id, at, len(name), stat.S_IFMT(child.mode) >> 12) + name
                one += bytes(-len(one) % 8)
                if len(out) + len(one) > size:
                    break
                out += one
            return out
        if op == 'statfs':
            return struct.pack('<5Q4I6I', 1 << 20, 1 << 19, 1 << 19, 1 << 20, 1 << 19, 4096, 255, 4096, 0, *[0] * 6)
        if op in ('release', 'releasedir', 'flush', 'fsync', 'fsyncdir'):
            return b''
        raise OSError(errno.ENOSYS, 'unknown')

    def answer(self, unique, op, node, name, body):
        for rule in self.rules('fail'):
            if rule[0].decode() == op and (len(rule) < 3 or name.startswith(rule[2])):
                return self.reply(unique, error=int(rule[1]))
        try:
            self.reply(unique, self.serve(op, node, body))
        except OSError as e:
            self.reply(unique, error=e.errno)

    def holds(self, op, name):
        return any(r[0].decode() == op and (len(r) < 2 or name.startswith(r[1])) for r in self.rules('hold'))

    def take(self, request):
        _, code, unique, nodeid = struct.unpack_from('<IIQQ', request)
        body = request[40:]
        if code in (2, 42):  # forget: no answer
            return
        if code == 36:  # interrupt: the caller is being killed, so let it go
            target = struct.unpack_from('<Q', body)[0]
            for held in [h for h in self.held if h[0] == target]:
                self.held.remove(held)
                self.reply(target, error=errno.EINTR)
            return
        op = OPS.get(code, str(code))
        node = self.nodes.get(nodeid, self.root)
        name = body[:-1] if op in ('lookup', 'unlink', 'rmdir') else node.name
        if self.holds(op, name):
            self.held.append((unique, op, node, name, body))
            with open(f'{self.control}/held', 'ab') as log:
                log.write(op.encode() + b' ' + name + b'\n')
        else:
            self.answer(unique, op, node, name, body)

    def run(self, owner):
        while os.path.exists(f'/proc/{owner}'):
            if select.select([self.fd], [], [], 0.02 if self.held else 0.2)[0]:
                self.take(os.read(self.fd, 1 << 18))
            for held in [h for h in self.held if not self.holds(h[1], h[3])]:
                self.held.remove(held)
                self.answer(*held)


def main():
    where, control, owner = sys.argv[1], sys.argv[2], int(sys.argv[3])
    fd = os.open('/dev/fuse', os.O_RDWR)
    libc = ctypes.CDLL(None, use_errno=True)
    options = f'fd={fd},rootmode=40000,user_id=0,group_id=0'.encode()
    if libc.mount(b'slow', os.fsencode(where), b'fuse', 6, options):  # nosuid, nodev
        sys.exit(f'cannot mount: {os.strerror(ctypes.get_errno())}')
    if os.fork():
        return
    Drive(fd, control).run(owner)


main()
