#!/usr/bin/env python3
"""A throwaway QEMU guest for running Vampire on a real VT, with no root and no disk image.

The guest boots the host's kernel. The host's / is shared read-only under a tmpfs
overlay, so nothing the guest does can reach a host file. /home, /etc, /var and
/root are fresh in the guest, and it has no network.

    vm.py up [greeter]       boot and wait for the guest shell; a text console on
                             tty1, or with "greeter" the packaged greetd greeter
    vm.py shot FILE.png      screenshot
    vm.py type TEXT          type on the guest keyboard (US layout; \\n is Enter)
    vm.py key ctrl-alt-f2    one chord, QEMU key names
    vm.py click X Y          left click at screen pixels (also: move X Y, rel DX DY)
    vm.py sh CMD             run CMD as root in the guest
    vm.py wake               wake a suspended guest (vm.py status says if it is)
    vm.py down               power the guest off

With VM_GPU=1 the guest draws on the host's GPU. Without it, there is none.

Users: vamp / vamp. The project is at /opt/vampire, read-only.

The 9p root does not survive S3: after "wake" the screen and the running
processes carry on, but anything that needs the disk hangs or kills the guest.
To test what follows a wake, run this first: a sleep then lasts five seconds and
keeps the devices on.  vm.py sh "echo freezer > /sys/power/pm_test"
"""
import base64, hashlib, json, os, re, shutil, socket, struct, subprocess, sys, time, urllib.request, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
STATE = ROOT / ".runtime" / "vm"
GUEST = STATE / "guest"
QMP, CMD, PID = STATE / "qmp.sock", STATE / "cmd.sock", STATE / "qemu.pid"
VNC = STATE / "vnc.sock"
KERNEL = f"/usr/lib/modules/{os.uname().release}/vmlinuz"

INIT = r"""#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t devtmpfs dev /dev
mount -t proc proc /proc
mount -t sysfs sys /sys
for m in $(cat /mod/order); do insmod /mod/$m; done
mkdir -p /host /ram /new
share="-t 9p -o trans=virtio,version=9p2000.L,ro,msize=512000,cache=loose"
mount $share host /host
mount -t tmpfs -o size=75% ram /ram
mkdir /ram/up /ram/work
mount -t overlay -o lowerdir=/host,upperdir=/ram/up,workdir=/ram/work root /new
for d in etc var home root tmp mnt; do mount -t tmpfs -o mode=755 $d /new/$d; done
chmod 1777 /new/tmp
mkdir -p /new/opt/vampire
# The project changes under a running guest, so its files are not cached.
mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=512000,cache=mmap src /new/opt/vampire
# The initramfs busybox is too small for setup.sh, so it runs inside the new root.
mount --bind /host /new/mnt
chroot /new /bin/bash /opt/vampire/.runtime/vm/guest/setup.sh /mnt
umount /new/mnt
mkdir /run
mount -t tmpfs -o mode=755 run /run
exec switch_root /new /usr/lib/systemd/systemd
"""

SETUP = r"""set -e
export PATH=/usr/bin
host=$1 etc=/etc new= guest=/opt/vampire/.runtime/vm/guest
for f in pam.d security nsswitch.conf ld.so.conf ld.so.conf.d ld.so.cache fonts shells \
         login.defs profile bash.bashrc dbus-1 services protocols; do
    cp -a $host/etc/$f $etc/ 2>/dev/null || true
done
ln -s ../usr/lib/os-release $etc/os-release
awk -F: '$3 < 1000 || $3 > 60000' $host/etc/passwd | grep -v '^greeter:' > $etc/passwd
awk -F: '$3 < 1000 || $3 > 60000' $host/etc/group | grep -v '^greeter:' > $etc/group
echo 'vamp:x:1500:1500::/home/vamp:/bin/bash' >> $etc/passwd
echo 'vamp:x:1500:' >> $etc/group
echo 'greeter:x:801:801::/var/lib/greetd:/bin/bash' >> $etc/passwd
echo 'greeter:x:801:' >> $etc/group
sed 's/:.*/:*:19000::::::/' $etc/passwd | grep -v '^vamp:' > $etc/shadow
echo "vamp:$(cat $guest/password):19000::::::" >> $etc/shadow
chmod 600 $etc/shadow
tr -d - < /proc/sys/kernel/random/uuid > $etc/machine-id
echo vampvm > $etc/hostname
: > $etc/fstab
echo KEYMAP=us > $etc/vconsole.conf
echo LANG=C.UTF-8 > $etc/locale.conf
: > $etc/environment
mkdir -p $etc/systemd/system/getty.target.wants $etc/systemd/system/multi-user.target.wants
ln -s /usr/lib/systemd/system/getty@.service $etc/systemd/system/getty.target.wants/getty@tty1.service
# logind starts a console on each other VT through this alias.
ln -s /usr/lib/systemd/system/getty@.service $etc/systemd/system/autovt@.service
for u in systemd-firstboot systemd-hwdb-update ldconfig systemd-journal-catalog-update; do
    ln -s /dev/null $etc/systemd/system/$u.service
done
cp $guest/agent.service $etc/systemd/system/
ln -s ../agent.service $etc/systemd/system/multi-user.target.wants/
mkdir -p $new/home/vamp $new/var/lib/greetd $new/var/log $new/var/tmp
ln -s ../run $new/var/run
chmod 1777 $new/var/tmp
chown 1500:1500 $new/home/vamp
chown 801:801 $new/var/lib/greetd
if [ -d $guest/greetd ]; then cp -a $guest/greetd/usr/. $new/usr/; cp -a $guest/greetd/etc/. $etc/; fi
if [ -d /opt/vampire/.runtime/usr ]; then cp -a /opt/vampire/.runtime/usr/. /usr/; fi
if [ -x /opt/vampire/vampire ]; then bash /opt/vampire/packaging/stage.sh ''; fi
if [ -e $guest/greeter ]; then
    ln -s /usr/lib/systemd/system/vampire-greeter.service $etc/systemd/system/display-manager.service
fi
"""

AGENT = r"""#!/bin/bash
# Opened once: closing the port would drop a command already on its way.
exec 3<>/dev/virtio-ports/cmd
while true; do
    while read -r line <&3; do
        echo "$line" | base64 -d | bash >/run/agent.out 2>&1 3>&-
        echo "$? $(base64 -w0 /run/agent.out)" >&3
    done
    sleep 0.2
done
"""

UNIT = """[Unit]
Description=Command channel for tools/vm/vm.py
[Service]
ExecStart=/bin/bash /opt/vampire/.runtime/vm/guest/agent.sh
"""


def run(*argv, **kw):
    return subprocess.run(argv, check=True, **kw)


def fetch(name, wanted, to):
    """Unpack these packages, exactly as pacman would install them, below STATE."""
    if to.exists():
        return
    listing = run("pacman", "-Sp", "--print-format", "%n %l %h", *wanted,
                  capture_output=True, text=True).stdout
    cache, out = STATE / "cache", STATE / f"{name}.tmp"
    cache.mkdir(exist_ok=True)
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir()

    def download(line):
        package, url, sha = line.split()
        file = cache / url.rsplit("/", 1)[1]
        mirror = "https://geo.mirror.pkgbuild.com/extra/os/x86_64/" + file.name
        for source in (url, mirror, url, mirror):
            if file.exists():
                break
            try:
                file.write_bytes(urllib.request.urlopen(source, timeout=8).read())
            except OSError:
                pass
        if not file.exists() or hashlib.sha256(file.read_bytes()).hexdigest() != sha:
            file.unlink(missing_ok=True)
            sys.exit(f"{package}: not downloaded, or not what pacman expects")
        return file

    with ThreadPoolExecutor() as pool:
        for file in pool.map(download, [l for l in listing.splitlines() if l.split()[0] in wanted]):
            run("bsdtar", "-xf", str(file), "-C", str(out))
    for extra in (".PKGINFO", ".BUILDINFO", ".MTREE", ".INSTALL"):
        (out / extra).unlink(missing_ok=True)
    out.rename(to)


# What lets the guest draw on the host's GPU, through its render node.
GL = ("qemu-hw-display-virtio-gpu", "qemu-hw-display-virtio-gpu-gl", "qemu-hw-display-virtio-vga",
      "qemu-hw-display-virtio-vga-gl", "qemu-ui-opengl", "qemu-ui-egl-headless", "virglrenderer")


def initramfs():
    tree = STATE / "initramfs"
    shutil.rmtree(tree, ignore_errors=True)
    for d in ("bin", "mod", "dev", "proc", "sys", "usr/lib", "usr/lib64"):
        (tree / d).mkdir(parents=True)
    (tree / "lib").symlink_to("usr/lib")
    (tree / "lib64").symlink_to("usr/lib")
    # Arch's initramfs busybox has no mount, switch_root or insmod.
    for binary in ("/usr/lib/initcpio/busybox", "/usr/bin/mount", "/usr/bin/switch_root", "/usr/bin/kmod"):
        shutil.copy(binary, tree / "bin" / Path(binary).name)
        for line in run("ldd", binary, capture_output=True, text=True).stdout.splitlines():
            for word in line.split():
                if word.startswith("/"):
                    shutil.copy(word, tree / "usr/lib" / Path(word).name)
    (tree / "bin/insmod").symlink_to("kmod")
    order = []
    for module in ("9pnet_virtio", "9p", "overlay"):
        listing = run("modprobe", "--show-depends", module, capture_output=True, text=True).stdout
        for line in listing.splitlines():
            if not line.startswith("insmod"):
                continue
            path = Path(line.split()[1])
            name = path.name.removesuffix(".zst")
            if name not in order:
                order.append(name)
                with open(tree / "mod" / name, "wb") as f:
                    run("zstd", "-dqc", str(path), stdout=f)
    (tree / "mod/order").write_text(" ".join(order))
    (tree / "init").write_text(INIT)
    (tree / "init").chmod(0o755)
    names = "\n".join(str(p.relative_to(tree)) for p in sorted(tree.rglob("*")))
    with open(STATE / "initramfs.cpio", "wb") as f:
        run("cpio", "-o", "-H", "newc", "--quiet", "-R", "0:0", cwd=tree, input=names.encode(), stdout=f)


def running():
    try:
        pid = int(PID.read_text())
        return pid if b"qemu" in Path(f"/proc/{pid}/cmdline").read_bytes() else None
    except (OSError, ValueError):
        return None


def qmp(command, **arguments):
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(20)
        s.connect(str(QMP))
        f = s.makefile("rw")
        f.readline()
        for request in ({"execute": "qmp_capabilities"}, {"execute": command, "arguments": arguments}):
            f.write(json.dumps(request) + "\n")
            f.flush()
            while True:
                reply = json.loads(f.readline() or sys.exit("QMP closed"))
                if "error" in reply:
                    sys.exit(reply["error"]["desc"])
                if "return" in reply:
                    break
        return reply["return"]


def guest_sh(command, timeout=50):
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(timeout)
        s.connect(str(CMD))
        s.sendall(base64.b64encode(command.encode()) + b"\n")
        reply = s.makefile("rb").readline()
    if not reply.endswith(b"\n"):
        raise OSError("no reply")
    code, _, output = reply.decode().strip().partition(" ")
    return int(code), base64.b64decode(output).decode(errors="replace")


def up(greeter=False):
    if running():
        sys.exit("already up")
    GUEST.mkdir(parents=True, exist_ok=True)
    fetch("greetd", ("greetd",), GUEST / "greetd")
    (GUEST / "setup.sh").write_text(SETUP)
    (GUEST / "agent.sh").write_text(AGENT)
    (GUEST / "agent.service").write_text(UNIT)
    # A fixed test password, only ever valid inside the guest.
    hashed = run("openssl", "passwd", "-6", "vamp", capture_output=True, text=True).stdout.strip()
    (GUEST / "password").write_text(hashed)
    (GUEST / "greeter").unlink(missing_ok=True)
    if greeter:
        (GUEST / "greeter").touch()
    initramfs()
    for stale in (QMP, CMD, PID, VNC):
        stale.unlink(missing_ok=True)
    display, env = ("-vga", os.environ.get("VM_VGA", "std"), "-display", "none"), dict(os.environ)
    if os.environ.get("VM_GPU"):
        lib = STATE / "gl/usr/lib"
        fetch("gl", GL, STATE / "gl")
        display = ("-device", "virtio-vga-gl", "-display", "egl-headless", "-vnc", f"unix:{VNC}")
        env |= {"QEMU_MODULE_DIR": str(lib / "qemu"), "LD_LIBRARY_PATH": str(lib),
                "RENDER_SERVER_EXEC_PATH": str(STATE / "gl/usr/lib/virgl_render_server")}
    share = "local,security_model=none,readonly=on,multidevs=remap"
    run("qemu-system-x86_64", "-enable-kvm", "-cpu", "host", "-smp", "4", "-m", "3G",
        "-machine", "q35", "-global", "ICH9-LPC.disable_s3=0", "-nodefaults",
        *display, "-nic", "none", "-no-reboot",
        "-device", "virtio-keyboard-pci", "-device", "virtio-tablet-pci",
        "-device", "virtio-mouse-pci", "-device", "virtio-serial-pci",
        "-chardev", f"socket,id=cmd,path={CMD},server=on,wait=off",
        "-device", "virtserialport,chardev=cmd,name=cmd",
        "-serial", f"file:{STATE}/serial.log", "-qmp", f"unix:{QMP},server=on,wait=off",
        "-virtfs", f"{share},path=/,mount_tag=host",
        "-virtfs", f"{share},path={ROOT},mount_tag=src",
        "-kernel", KERNEL, "-initrd", str(STATE / "initramfs.cpio"),
        "-append", "console=ttyS0 loglevel=" + os.environ.get("VM_LOGLEVEL", "4") + " no_console_suspend rdinit=/init", "-daemonize", "-pidfile", str(PID), env=env)
    deadline = time.time() + 55
    while time.time() < deadline:
        try:
            if guest_sh("systemctl is-system-running --wait; true", 10)[0] == 0:
                print("up")
                return
        except OSError:
            time.sleep(1)
    sys.exit(f"guest did not answer; see {STATE}/serial.log")


def down():
    pid = running()
    if not pid:
        return
    try:
        qmp("quit")
    except (OSError, SystemExit):
        pass
    for _ in range(50):
        if not running():
            return
        time.sleep(0.1)
    os.kill(pid, 9)


def picture():
    """(width, height, RGB rows) by VNC: QEMU's own screendump cannot read a GPU's picture.
    A pointer on a plane of its own comes apart from the rest and is put in where the guest has it."""
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(20)
        s.connect(str(VNC))
        f = s.makefile("rb")
        s.sendall(f.read(12))                     # the version it offers
        f.read(f.read(1)[0])
        s.sendall(b"\1")                          # no password
        f.read(4)
        s.sendall(b"\1")
        width, height = struct.unpack("!HH16x", f.read(20))
        f.read(struct.unpack("!I", f.read(4))[0])
        s.sendall(struct.pack("!BxxxBBBBHHHBBBxxx", 0, 32, 24, 0, 1, 255, 255, 255, 0, 8, 16))
        s.sendall(struct.pack("!BxHii", 2, 2, 0, -239))
        frame, pointer = bytearray(width * height * 4), None
        for _ in range(2):                       # the pointer is only certain to be in by the second
            s.sendall(struct.pack("!BBHHHH", 3, 0, 0, 0, width, height))
            seen = False
            while not seen:
                kind, count = struct.unpack("!BxH", f.read(4))
                assert kind == 0
                for _ in range(count):
                    x, y, w, h, encoding = struct.unpack("!HHHHi", f.read(12))
                    if encoding == -239:
                        pointer = w, h, f.read(w * h * 4), f.read((w + 7) // 8 * h)
                        continue
                    seen = True
                    for row in range(y, y + h):
                        at = (row * width + x) * 4
                        frame[at:at + w * 4] = f.read(w * 4)
    state = guest_sh("cat /sys/kernel/debug/dri/0/state")[1] if pointer else ""
    at = re.search(r"plane-1\n\tcrtc=crtc-0\n(?:.*\n)*?\tcrtc-pos=\d+x\d+([+-]\d+)([+-]\d+)", state)
    if at:
        w, h, pixels, mask = pointer
        for i in range(w * h):
            x, y = i % w, i // w
            to = (int(at[2]) + y) * width + int(at[1]) + x
            if mask[y * ((w + 7) // 8) + x // 8] >> (7 - x % 8) & 1 and 0 <= int(at[1]) + x < width and 0 <= to < width * height:
                frame[to * 4:to * 4 + 3] = pixels[i * 4:i * 4 + 3]
    del frame[3::4]
    return width, height, frame


def shot(path):
    if not VNC.exists():
        qmp("screendump", filename=str(Path(path).resolve()), format="png")
        return
    width, height, frame = picture()
    rows = b"".join(b"\0" + frame[y * width * 3:(y + 1) * width * 3] for y in range(height))
    chunk = lambda kind, data: (struct.pack("!I", len(data)) + kind + data +
                                struct.pack("!I", zlib.crc32(kind + data)))
    Path(path).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack("!IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
                           chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def screen_size():
    if VNC.exists():
        return picture()[:2]
    probe = STATE / "size.ppm"
    qmp("screendump", filename=str(probe))
    with open(probe, "rb") as f:
        f.readline()
        width, height = map(int, f.readline().split())
    probe.unlink()
    return width, height


def move(x, y):
    width, height = screen_size()
    qmp("input-send-event", events=[
        {"type": "abs", "data": {"axis": axis, "value": int(v * 32767 / max(size - 1, 1))}}
        for axis, v, size in (("x", x, width), ("y", y, height))])


def chord(names):
    qmp("send-key", keys=[{"type": "qcode", "data": n} for n in names], **{"hold-time": 40})
    time.sleep(0.06)


NAMES = {" ": "spc", "\n": "ret", "\t": "tab", "-": "minus", "=": "equal", "[": "bracket_left",
         "]": "bracket_right", ";": "semicolon", "'": "apostrophe", "`": "grave_accent",
         "\\": "backslash", ",": "comma", ".": "dot", "/": "slash"}
SHIFTED = dict(zip('!@#$%^&*()_+{}:"~|<>?', "1234567890-=[];'`\\,./"))


def type_text(text):
    for c in text.replace("\\n", "\n"):
        shift = c in SHIFTED or c.isupper()
        base = SHIFTED.get(c, c.lower())
        chord((["shift"] if shift else []) + [NAMES.get(base, base)])


def main(argv):
    match argv:
        case ["up"]: up()
        case ["up", "greeter"]: up(True)
        case ["down"]: down()
        case ["shot", path]: shot(path)
        case ["type", text]: type_text(text)
        case ["key", name]: chord(name.split("-"))
        case ["move", x, y]: move(int(x), int(y))
        case ["click", x, y]:
            move(int(x), int(y))
            for down_ in (True, False):
                time.sleep(0.1)
                qmp("input-send-event",
                    events=[{"type": "btn", "data": {"down": down_, "button": "left"}}])
        case ["rel", dx, dy]:
            qmp("input-send-event", events=[{"type": "rel", "data": {"axis": a, "value": int(v)}}
                                            for a, v in (("x", dx), ("y", dy))])
        case ["sh", command]:
            code, output = guest_sh(command)
            sys.stdout.write(output)
            sys.exit(code)
        case ["wake"]: qmp("system_wakeup")
        case ["status"]: print(qmp("query-status")["status"])
        case _: sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
