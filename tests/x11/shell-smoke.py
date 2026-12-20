#!/usr/bin/env python3
"""Smoke-test the X11 shell with a fake app client (no apklayer runtime or GPU needed).

Usage: python3 tests/x11/shell-smoke.py <path-to-apklayer-shell-x11>
Starts Xvfb and the shell, checks HELLO -> WINDOW_CREATE -> CONFIGURE, a linear
XRGB8888 DMABUF_FRAME -> DMABUF_RELEASE, and VSYNC_REQUEST -> VSYNC, then stops
both. Needs Xvfb and the XCB libraries; only the X11 backend is exercised.
"""
import os, socket, struct, subprocess, sys, tempfile, time

BIN = sys.argv[1] if len(sys.argv) > 1 else ""
if not BIN or not os.access(BIN, os.X_OK):
    sys.exit("usage: shell-smoke.py <built apklayer-shell-x11>")

display = ":177"
tmp = tempfile.mkdtemp(prefix="apklayer-x11-smoke-")
rt = os.path.join(tmp, "rt")
os.makedirs(os.path.join(rt, "apklayer"))
env = dict(os.environ, DISPLAY=display, XDG_RUNTIME_DIR=rt)
xvfb = subprocess.Popen(["Xvfb", display, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
sock_path = "/tmp/.X11-unix/X177"
for _ in range(50):
    if os.path.exists(sock_path):
        break
    time.sleep(0.05)
shell = subprocess.Popen([BIN], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
for _ in range(50):
    if os.path.exists(os.path.join(rt, "apklayer/shell.sock")):
        break
    time.sleep(0.05)

def fail(msg):
    shell.terminate()
    xvfb.terminate()
    shell.wait(timeout=2)
    xvfb.wait(timeout=2)
    sys.exit("FAIL " + msg)

try:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(os.path.join(rt, "apklayer/shell.sock"))

    def send(t, payload=b"", fds=()):
        if fds:
            s.sendmsg([struct.pack("<II", t, len(payload)) + payload],
                      [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                        b"".join(struct.pack("<i", f) for f in fds))])
        else:
            s.sendall(struct.pack("<II", t, len(payload)) + payload)

    def recv(timeout):
        s.settimeout(timeout)
        h = b""
        while len(h) < 8:
            c = s.recv(8 - len(h))
            if not c:
                return None
            h += c
        t, n = struct.unpack("<II", h)
        d = b""
        while len(d) < n:
            c = s.recv(n - len(d))
            if not c:
                break
            d += c
        return t, d

    def wait_for(want, timeout=2.0):
        while True:
            m = recv(timeout)
            if not m:
                return None
            if m[0] == want:
                return m

    send(1, struct.pack("<i", os.getpid()) + b"smoke.app")
    send(15, struct.pack("<iii", 1, 1, 0))
    send(2, struct.pack("<iii", 1, 320, 240) + b"\0Smoke Window")
    m = wait_for(107)
    if not m or struct.unpack("<10i", m[1][:40])[1:3] != (320, 240):
        fail("no CONFIGURE 320x240")

    fd = os.memfd_create("smoke-dmabuf")
    os.ftruncate(fd, 64 * 64 * 4)
    os.write(fd, b"\x00\x00\xff\x00" * (64 * 64))
    os.lseek(fd, 0, 0)
    v = [0] * 20
    v[0:6] = [1, 0, 0x34325258, 64, 64, 1]
    v[8] = 64 * 4
    v[16:20] = [0, 0, 64, 64]
    send(8, struct.pack("<20i", *v), [fd])
    if not wait_for(114):
        fail("no DMABUF_RELEASE")
    os.close(fd)

    send(7, struct.pack("<i", 1))
    if not wait_for(113):
        fail("no VSYNC")
    send(4, struct.pack("<i", 1))
    s.close()
finally:
    shell.terminate()
    xvfb.terminate()
    shell.wait(timeout=2)
    xvfb.wait(timeout=2)

print("OK: CONFIGURE, DMABUF_FRAME/RELEASE, VSYNC")
