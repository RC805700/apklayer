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

# SHELL_SMOKE_USE_DISPLAY=1 runs against the desktop in $DISPLAY instead of starting Xvfb
# (a real server: DRI3, Present with CompleteNotify, Xft.dpi; a short window shows there).
use_display = os.environ.get("SHELL_SMOKE_USE_DISPLAY") == "1"
display = os.environ.get("DISPLAY", "") if use_display else ":177"
if not display:
    sys.exit("SHELL_SMOKE_USE_DISPLAY=1 needs DISPLAY")
tmp = tempfile.mkdtemp(prefix="apklayer-x11-smoke-")
rt = os.path.join(tmp, "rt")
os.makedirs(os.path.join(rt, "apklayer"))
env = dict(os.environ, DISPLAY=display, XDG_RUNTIME_DIR=rt, APKLAYER_TEST_INPUT="1", APKLAYER_DEBUG_INPUT="1",
           XDG_CONFIG_HOME=os.path.join(tmp, "config"))   # the key mapping's profile files
xvfb = None
if not use_display:
    xvfb = subprocess.Popen(["Xvfb", display, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    sock_path = "/tmp/.X11-unix/X177"
    for _ in range(50):
        if os.path.exists(sock_path):
            break
        time.sleep(0.05)
shell_log = open(os.path.join(tmp, "shell.log"), "w+")
shell = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=shell_log)
for _ in range(50):
    if os.path.exists(os.path.join(rt, "apklayer/shell.sock")):
        break
    time.sleep(0.05)

def fail(msg):
    shell.terminate()
    if xvfb: xvfb.terminate()
    shell.wait(timeout=2)
    if xvfb: xvfb.wait(timeout=2)
    shell_log.seek(0)
    err = shell_log.read() if os.environ.get("SHELL_SMOKE_VERBOSE") else ""
    sys.exit("FAIL " + msg + ("\n--- shell log ---\n" + err if err else ""))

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

    received_fds = []

    def recv(timeout):
        s.settimeout(timeout)
        h = b""
        while len(h) < 8:
            # recvmsg even for the header: an fd travels with the first byte of its message
            c, anc, _, _ = s.recvmsg(8 - len(h), socket.CMSG_SPACE(16 * 4))
            if not c:
                return None
            h += c
            for level, kind, data in anc:
                if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                    received_fds.extend(struct.unpack("<%di" % (len(data) // 4), data))
        t, n = struct.unpack("<II", h)
        d = b""
        while len(d) < n:
            # the shell passes fds (a buffer, the navigation bar's pixels): take them
            # with the payload so the kernel does not have to close them
            c, anc, _, _ = s.recvmsg(n - len(d), socket.CMSG_SPACE(16 * 4))
            if not c:
                break
            d += c
            for level, kind, data in anc:
                if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                    received_fds.extend(struct.unpack("<%di" % (len(data) // 4), data))
        return t, d

    seen = []

    def wait_for(want, timeout=2.0):
        while True:
            m = recv(timeout)
            if not m:
                return None
            if m[0] == want:
                return m
            seen.append(m)

    send(1, struct.pack("<i", os.getpid()) + b"smoke.app")
    send(15, struct.pack("<iii", 1, 1, 0))
    send(2, struct.pack("<iii", 1, 320, 240) + b"\0Smoke Window")
    m = wait_for(107)
    if not m or struct.unpack("<10i", m[1][:40])[1:3] != (320, 240):
        fail("no CONFIGURE 320x240")

    fd = os.memfd_create("smoke-dmabuf")
    os.ftruncate(fd, 320 * 240 * 4)
    os.write(fd, b"\x00\x00\xff\x00" * (320 * 240))
    os.lseek(fd, 0, 0)
    v = [0] * 20
    v[0:6] = [1, 0, 0x34325258, 320, 240, 1]
    v[8] = 320 * 4
    v[16:20] = [0, 0, 320, 240]
    send(8, struct.pack("<20i", *v), [fd])
    if not wait_for(114):
        fail("no DMABUF_RELEASE")
    # The same frame with the render-filter flag (bit 0 of the flags word) and with a
    # frame-generation multiplier (bits 14-16, 2x): under Xvfb there is no DRI3, so neither
    # the filter nor framegen can engage and the app's own buffer must be shown and released.
    for flags, what in ((1, "filter-flagged"), (2 << 14, "framegen-flagged")):
        send(8, struct.pack("<21i", *(v + [flags])), [fd])
        if not wait_for(114):
            fail("no DMABUF_RELEASE from a %s frame's fallback" % what)
    os.close(fd)

    # A frame of another size than the window (drawn before the app took a resize) is
    # shown unscaled and clipped by the window, not stretched, and its buffer goes back.
    stale = os.memfd_create("smoke-stale")
    os.ftruncate(stale, 64 * 64 * 4)
    os.lseek(stale, 0, 0)
    v2 = [0] * 20
    v2[0:6] = [1, 1, 0x34325258, 64, 64, 1]
    v2[8] = 64 * 4
    v2[16:20] = [0, 0, 64, 64]
    send(8, struct.pack("<20i", *v2), [stale])
    if not wait_for(114):
        fail("no DMABUF_RELEASE for a stale-size frame")
    os.close(stale)

    send(7, struct.pack("<i", 1))
    if not wait_for(113):
        fail("no VSYNC")

    def test_input(kind, a, b, c, text=b""):
        """Sends one TEST_INPUT and returns the messages the shell sent before TEST_DONE
        (seen keeps everything, so messages that arrived between calls are not lost)."""
        start = len(seen)
        payload = struct.pack("<4i", kind, a, b, c) + b"smoke.app\0" + text
        send(11, payload)
        m = wait_for(115)
        rc = struct.unpack("<i", m[1][:4])[0] if m else None
        if rc != 0:
            fail("test input %d refused (%s)" % (kind, rc))
        return seen[start:]

    def touch(msgs, action, finger=None):
        for t, d in msgs:
            if t != 111:
                continue
            got = struct.unpack("<5i", d[:20])
            if got[1] == action and (finger is None or got[2] == finger):
                return True
        return False

    first = test_input(0, 0, 0, 0)    # TEST_FOCUS; the navigation bar's pixels came with the window
    test_input(1, 30, 1, 0)           # TEST_KEY: evdev 30 = 'a' down
    test_input(1, 30, 0, 0)           # 'a' up
    if not touch(test_input(3, 0, 5, 5), 0):   # TEST_TOUCH {action, x, y}: down at 5,5
        fail("touch down not forwarded")
    if not touch(test_input(3, 2, 5, 5), 2):
        fail("touch move not forwarded")
    if not touch(test_input(3, 1, 5, 5), 1):
        fail("touch up not forwarded")

    # The key mapping (keymap.c): 'a' as a tap at the middle of the app's area -> a finger, id 1000.
    kmdir = os.path.join(rt, "..", "config", "apklayer", "keymap")
    os.makedirs(kmdir, exist_ok=True)
    with open(os.path.join(kmdir, "smoke.app.conf"), "w") as f:
        f.write("tap a 0.5 0.5\n")
    test_input(1, 66, 1, 0)           # F8 (the default toggle) turns the mapping on
    test_input(1, 66, 0, 0)
    msgs = test_input(1, 30, 1, 0)    # 'a' down: no key goes to the app, a tap is a finger down + up
    if not touch(msgs, 0, finger=1000) or not touch(msgs, 1, finger=1000):
        fail("a mapped key did not become a finger")
    test_input(1, 30, 0, 0)           # 'a' up: nothing left over

    # The navigation bar: the display owner composes it, the shell draws it and sends
    # the pixels (116) with a memfd; a press in its strip redraws with the ripple, the
    # release over it is Android's Back (105 down and up).
    if 116 not in [t for t, _ in seen]:   # cumulative: they came right after the window's CONFIGURE
        fail("no navigation bar pixels after CONFIGURE")
    # the strip's y follows the window's size (a tiling WM resizes it): the last CONFIGURE
    cfgs = [struct.unpack("<10i", d[:40]) for t, d in seen if t == 107]
    win_w, win_h = (cfgs[-1][1], cfgs[-1][2]) if cfgs else (320, 240)
    bar_y = win_h - 10
    if 116 not in [t for t, _ in test_input(2, 10, bar_y, 1)]:    # TEST_POINTER press in the strip
        fail("no navigation bar redraw on press")
    rel = [t for t, _ in test_input(2, 10, bar_y, -1)]           # release: Back
    if 116 not in rel or rel.count(105) < 2:
        fail("the navigation bar release did not send Back (%s)" % rel)
    if not received_fds:
        fail("no navigation bar memfd received")

    # A second window of the same package is a dialog over the first: WM_TRANSIENT_FOR
    # points at it and the type is DIALOG, so a tiling WM floats it over the app instead
    # of making it a second tile (Android's permission prompt does this in a real app).
    send(2, struct.pack("<iii", 2, 200, 150) + b"\0Smoke Dialog")
    if not wait_for(107):
        fail("no CONFIGURE for the dialog window")
    tree = subprocess.run(["xwininfo", "-display", display, "-root", "-tree"],
                          capture_output=True, text=True).stdout
    ids = [line.split()[0] for line in tree.splitlines() if "Smoke Dialog" in line]
    if not ids:
        fail("the dialog window is not in the window tree")
    props = subprocess.run(["xprop", "-display", display, "-id", ids[0], "WM_TRANSIENT_FOR", "_NET_WM_WINDOW_TYPE"],
                           capture_output=True, text=True).stdout
    if "WM_TRANSIENT_FOR(WINDOW)" not in props:
        fail("the dialog window has no WM_TRANSIENT_FOR (%s)" % props)
    if "_NET_WM_WINDOW_TYPE_DIALOG" not in props:
        fail("the dialog window is not of type DIALOG (%s)" % props)

    # A platform dialog (the installer's permission prompt) is a client of its own package,
    # shown over the focused app window: it gets that window as its transient parent too.
    s2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s2.connect(os.path.join(rt, "apklayer/shell.sock"))
    hello = b"apklayer.installer"
    s2.sendall(struct.pack("<II", 1, 4 + len(hello)) + struct.pack("<i", os.getpid()) + hello)
    t = b"Smoke Prompt"
    s2.sendall(struct.pack("<II", 2, 12 + 1 + len(t)) + struct.pack("<iii", 1, 180, 120) + b"\0" + t)
    time.sleep(0.3)
    tree = subprocess.run(["xwininfo", "-display", display, "-root", "-tree"],
                          capture_output=True, text=True).stdout
    ids = [line.split()[0] for line in tree.splitlines() if "Smoke Prompt" in line]
    if not ids:
        fail("the installer dialog is not in the window tree")
    props = subprocess.run(["xprop", "-display", display, "-id", ids[0], "WM_TRANSIENT_FOR", "_NET_WM_WINDOW_TYPE"],
                           capture_output=True, text=True).stdout
    # the first window is the only one of its kind: the dialog's parent is it
    tree1 = [line.split()[0] for line in tree.splitlines() if '"Smoke Window":' in line]
    if "WM_TRANSIENT_FOR(WINDOW)" not in props or (tree1 and tree1[0] not in props):
        fail("the installer dialog has no WM_TRANSIENT_FOR to the app window (%s)" % props)
    if "_NET_WM_WINDOW_TYPE_DIALOG" not in props:
        fail("the installer dialog is not of type DIALOG (%s)" % props)
    s2.close()

    # The keymap editor's overlay: Ctrl+F8 opens the editor, which maps an override-redirect
    # X window (named apklayer-keymap) over the app window; TEST_OVERLAY writes its PNG;
    # Ctrl+F8 again closes it and the window goes.
    def overlays():
        out = subprocess.run(["xwininfo", "-display", display, "-root", "-tree"],
                             capture_output=True, text=True).stdout
        if os.environ.get("SHELL_SMOKE_VERBOSE"):
            print("--- xwininfo ---\n" + out)
        return sum(1 for line in out.splitlines() if "apklayer-keymap" in line)

    before = overlays()
    test_input(1, 66, 1, 0x1000)          # Ctrl+F8 down: the editor opens
    test_input(1, 66, 0, 0x1000)
    if overlays() != before + 1:
        fail("the editor's overlay window was not mapped")
    png = os.path.join(tmp, "overlay.png")
    test_input(15, 0, 0, 0, text=png.encode())   # TEST_OVERLAY: the editor's PNG
    if not os.path.exists(png) or os.path.getsize(png) == 0:
        fail("TEST_OVERLAY wrote no PNG")
    test_input(1, 66, 1, 0x1000)          # Ctrl+F8 again: the editor closes
    test_input(1, 66, 0, 0x1000)
    if overlays() != before:
        fail("the editor's overlay window stayed after the editor closed")

    if 103 not in [t for t, _ in test_input(8, 0, 0, 0)]:   # TEST_CLOSE: CLOSE (103) goes to the app, then TEST_DONE
        fail("no CLOSE after TEST_CLOSE")

    send(4, struct.pack("<i", 1))
    s.close()
except Exception as e:
    fail("%s: %s (messages seen: %s)" % (type(e).__name__, e, seen))
finally:
    shell.terminate()
    if xvfb: xvfb.terminate()
    shell.wait(timeout=2)
    if xvfb: xvfb.wait(timeout=2)

print("OK: CONFIGURE, DMABUF_FRAME/RELEASE (plain, filter- and framegen-flagged), VSYNC, touch/mapped key/close, navbar pixels+press/Back, editor overlay")
if os.environ.get("SHELL_SMOKE_VERBOSE"):
    shell_log.seek(0)
    print("--- shell log ---\n" + shell_log.read())
