#!/usr/bin/env python3
"""Native X11 shell test (bridge/shell-x11), protocol level: no apklayer runtime or app JVM.
Private Xvfb servers and fake shell clients (the X11 shell's socket protocol).

Covers: window identity (app label title, WM_CLASS, _NET_WM_ICON) and the splash shown before the
first frame; CONFIGURE (logical size, scale, density, per-window scale, monitor output); orientation
lock (desktop resize, mobile style turn with MSG_CONFIGURE turn and input rotation); per-monitor
output size and density (RandR 1.5 virtual monitors); rebuffer in place; initial size fitted to
the work area; TEST_LAYOUT/WHEEL/PEN/SCALE/OUTPUT/SUSPEND; rich
clipboard (HTML, image, copied files) and PRIMARY fallback; XDND drops, hover (MSG_DRAG) and
app -> desktop drags (MSG_DRAG_ICON/MSG_DRAG_OUT -> XDND source with files, text and the drag icon);
window-open WO_* (normal, auto, maximized, fullscreen, dialogs, game mode, keep_fullscreen); minimized state.

Usage: tests/x11/native.py [path-to-apklayer-shell-x11]
Needs Xvfb, xprop, xwininfo; the clipboard/XDND/WM_STATE helpers need cc and pkg-config (xcb);
the app drag test also needs xdotool.
"""
import os, shutil, socket, struct, subprocess, sys, tempfile, threading, time, zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BIN = sys.argv[1] if len(sys.argv) > 1 else next((str(p) for p in (
    ROOT / "inst/lib/apklayer/bridge/shell/apklayer-shell-x11", ROOT / "b/bridge/shell-x11/apklayer-shell-x11") if p.exists()), "")
if not BIN or not os.access(BIN, os.X_OK):
    sys.exit("SKIP no apklayer-shell-x11 binary (build b/ or inst/ first, or pass its path)")
MISSING = [t for t in ("Xvfb", "xprop", "xwininfo") if not shutil.which(t)]
if MISSING:
    sys.exit("SKIP needs " + " ".join(MISSING))

TMP = tempfile.mkdtemp(prefix="apklayer-x11-native-")


def helper(name):
    """Compile tests/x11/<name>.c (xcb) into TMP; None when cc/pkg-config are unavailable."""
    if not (shutil.which("cc") and shutil.which("pkg-config")):
        return None
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "xcb"], capture_output=True, text=True)
    if flags.returncode != 0:
        return None
    out = os.path.join(TMP, name)
    r = subprocess.run(["cc", "-o", out, str(ROOT / "tests/x11" / (name + ".c"))] + flags.stdout.split(), capture_output=True, text=True)
    return out if r.returncode == 0 else None


def free_display(start=120):
    for n in range(start, start + 80):
        if not os.path.exists("/tmp/.X11-unix/X%d" % n) and not os.path.exists("/tmp/.X%d-lock" % n):
            return ":%d" % n
    raise RuntimeError("no free X display number")


def wait_path(p, secs=5):
    end = time.time() + secs
    while time.time() < end:
        if os.path.exists(p):
            return True
        time.sleep(0.05)
    return False


def write_png(path, w, h, rgb):
    """A solid-colour RGB PNG (no external tools)."""
    raw = b"".join(b"\0" + bytes(rgb) * w for _ in range(h))
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


class Shell:
    def __init__(self, display, size="1280x800", env_extra=None, data_home=None, pre_shell=None):
        self.display = display
        self.tmp = tempfile.mkdtemp(prefix="x11n-")
        self.rt = os.path.join(self.tmp, "rt")
        os.makedirs(os.path.join(self.rt, "apklayer"))
        self.env = dict(os.environ, DISPLAY=display, XDG_RUNTIME_DIR=self.rt, APKLAYER_TEST_INPUT="1", APKLAYER_DEBUG_INPUT="1",
                        XDG_CONFIG_HOME=os.path.join(self.tmp, "config"))
        if data_home:
            self.env["XDG_DATA_HOME"] = data_home
        if env_extra:
            self.env.update(env_extra)
        self.xvfb = subprocess.Popen(["Xvfb", display, "-screen", "0", size + "x24", "-nolisten", "tcp", "-noreset"],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=self.env)
        assert wait_path("/tmp/.X11-unix/X" + display.lstrip(":")), "Xvfb did not start on " + display
        time.sleep(0.15)
        if pre_shell: pre_shell(self.env)
        self.log = open(os.path.join(self.tmp, "shell.log"), "w")
        self.proc = subprocess.Popen([BIN], env=self.env, stdout=subprocess.DEVNULL, stderr=self.log)
        assert wait_path(os.path.join(self.rt, "apklayer/shell.sock")), "shell did not listen"
    def client(self, pkg):
        return Cli(self.rt, pkg)
    def tree(self):
        return subprocess.run(["xwininfo", "-display", self.display, "-root", "-tree"], capture_output=True, text=True).stdout
    def xprop(self, xid, *names):
        return subprocess.run(["xprop", "-display", self.display, "-id", xid] + list(names), capture_output=True, text=True).stdout
    def stop(self):
        self.proc.terminate(); self.xvfb.terminate()
        try: self.proc.wait(timeout=3)
        except Exception: self.proc.kill()
        try: self.xvfb.wait(timeout=3)
        except Exception: self.xvfb.kill()
        self.log.close()


class Cli:
    def __init__(self, rt, pkg):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(os.path.join(rt, "apklayer/shell.sock"))
        self.s.settimeout(0.1)
        self.buf = b""
        self.seen = []
        self.send(1, struct.pack("<i", os.getpid()) + pkg.encode())
    def close(self):
        self.s.close()
    def send(self, t, d=b""):
        self.s.sendall(struct.pack("<II", t, len(d)) + d)
    def pump(self, secs=0.05):
        end = time.time() + secs
        while time.time() < end:
            try:
                while len(self.buf) < 8:
                    c = self.s.recv(65536)
                    if not c: return
                    self.buf += c
                t, n = struct.unpack("<II", self.buf[:8])
                while len(self.buf) < 8 + n: self.buf += self.s.recv(65536)
                self.seen.append((t, self.buf[8:8+n])); self.buf = self.buf[8+n:]
            except socket.timeout:
                pass
    def wait(self, want, secs=3, pred=None):
        end = time.time() + secs
        while time.time() < end:
            for i, (t, d) in enumerate(self.seen):
                if t == want and (pred is None or pred(d)):
                    return self.seen.pop(i)
            self.pump(0.05)
        return None
    def clear(self):
        self.pump(0.05); self.seen.clear()
    def test_input(self, kind, a=0, b=0, c=0, text=b"", window=b"t.app"):
        before = len(self.seen)
        self.send(11, struct.pack("<4i", kind, a, b, c) + window + b"\0" + text)
        end = time.time() + 3
        rc = None
        while time.time() < end:
            for i, (t, d) in enumerate(self.seen):
                if t == 115:
                    rc = struct.unpack("<i", d[:4])[0]; self.seen.pop(i); break
            if rc is not None: break
            self.pump(0.05)
        return rc, self.seen[before:]


def cfg10(m): return struct.unpack("<10i", m[1][:40])
def cfg11(m): return struct.unpack("<11i", m[1][:44])


def test_identity_splash():
    data = tempfile.mkdtemp(prefix="x11data-")
    appdir = os.path.join(data, "apklayer/apps/com.example.splash")
    os.makedirs(appdir)
    open(os.path.join(appdir, "info.properties"), "w").write("label=Test Splash\n")
    write_png(os.path.join(appdir, "icon.png"), 64, 64, (200, 50, 30))
    sh = Shell(free_display(), data_home=data)
    try:
        raw = "apklayer:999:default:com.example.splash"
        c1 = sh.client(raw)
        c1.send(15, struct.pack("<iii", 1, 1, 0))   # desktop style
        c1.send(2, struct.pack("<iii", 1, 400, 300) + (b"\0" + raw.encode()))
        assert c1.wait(107), "CONFIGURE on creation"
        c1.pump(0.25)
        lines = [l for l in sh.tree().splitlines() if '"Test Splash":' in l]
        assert lines, "the window title is the app label (Test Splash):\n" + sh.tree()
        xid = lines[0].split()[0]
        info = subprocess.run(["xwininfo", "-display", sh.display, "-id", xid], capture_output=True, text=True).stdout
        assert "IsViewable" in info, "the window is mapped at creation (splash):\n" + info
        props = sh.xprop(xid, "_NET_WM_NAME", "WM_NAME", "WM_CLASS", "_NET_WM_ICON")
        assert '"Test Splash"' in props, props
        assert '"com.example.splash", "com.example.splash"' in props, "WM_CLASS is the package (StartupWMClass):\n" + props
        assert "_NET_WM_ICON(CARDINAL)" in props and "Icon (64 x 64)" in props, "the app icon as _NET_WM_ICON:\n" + props
        if shutil.which("import") and shutil.which("identify"):
            cap = os.path.join(sh.tmp, "splash.png")
            subprocess.run(["import", "-display", sh.display, "-window", xid, cap], check=True)
            mean = float(subprocess.run(["identify", "-format", "%[fx:mean]", cap], capture_output=True, text=True).stdout)
            assert mean > 0.05, "the splash is drawn, not black (mean %.3f)" % mean
        print("  identity + splash OK")
    finally:
        sh.stop()
        shutil.rmtree(data, ignore_errors=True)


def test_tools_and_geometry():
    sh = Shell(free_display())
    try:
        c = sh.client("t.app")
        c.send(15, struct.pack("<iii", 1, 1, 0))
        c.send(2, struct.pack("<iii", 1, 320, 240) + b"\0ToolsWin")
        assert cfg10(c.wait(107))[1:3] == (320, 240)
        # TEST_WHEEL: dx=1 dy=-2 (flags 0) -> +vscroll 20000 (up), hscroll 10000, at the window centre
        rc, msgs = c.test_input(12, 1, -2, 0)
        sc = [struct.unpack("<6i", d[:24]) for t, d in msgs if t == 106]
        assert rc == 0 and sc and sc[0][1:5] == (160, 120, 20000, 10000), sc
        rc, msgs = c.test_input(12, 0, 1, 4)   # Shift held
        sc = [struct.unpack("<6i", d[:24]) for t, d in msgs if t == 106]
        assert sc and sc[0][3] == -10000 and sc[0][5] == 1, sc
        # TEST_PEN: hover enter, touch down, hover exit
        rc, msgs = c.test_input(13, text=b"10 20 0.5 1 2 30 0.25 1 0 0 0")
        tab = [struct.unpack("<13i", d[:52]) for t, d in msgs if t == 117]
        assert rc == 0 and [x[1] for x in tab] == [9, 0], tab
        assert tab[-1][2:12] == (10, 20, 2, 32, 5000, 2500, 100, 200, 3000, 0), tab
        rc, msgs = c.test_input(13, text=b"10 20 0 0 0 0 0 0 0 0 0")
        assert [struct.unpack("<13i", d[:52])[1] for t, d in msgs if t == 117] == [1]
        rc, msgs = c.test_input(13, text=b"out")
        assert [struct.unpack("<13i", d[:52])[1] for t, d in msgs if t == 117] == [10]
        # TEST_SCALE 200: logical size halves, density and nav bar follow
        rc, msgs = c.test_input(6, 200)
        cf = [cfg10((t, d)) for t, d in msgs if t == 107 and len(d) >= 40 and struct.unpack("<10i", d[:40])[3] == 200]
        assert rc == 0 and cf and cf[0][1:9] == (160, 120, 200, 320, 96, 0, 1280, 800), cf
        rc, msgs = c.test_input(6, 100)
        assert rc == 0 and any(cfg10((t, d))[3] == 100 and cfg10((t, d))[1:3] == (320, 240) for t, d in msgs if t == 107 and len(d) >= 40)
        rc, _ = c.test_input(6, 500); assert rc == -3
        # TEST_OUTPUT
        rc, _ = c.test_input(10, 0); assert rc == 0
        rc, _ = c.test_input(10, 5); assert rc == -2
        rc, _ = c.test_input(10, -1); assert rc == 0
        # TEST_SUSPEND: STATE bit 1 (minimized)
        rc, msgs = c.test_input(14, 1)
        st = [struct.unpack("<2i", d[:8]) for t, d in msgs if t == 108]
        assert st and st[-1][1] & 2, st
        rc, msgs = c.test_input(14, 0)
        st = [struct.unpack("<2i", d[:8]) for t, d in msgs if t == 108]
        assert st and not (st[-1][1] & 2), st
        # TEST_LAYOUT: inject us,ru; Alt+Shift toggles to ru; the key is Cyrillic with the US keycode
        c.test_input(0, 0, 0, 0)   # focus
        rc, _ = c.test_input(11, text=b"us,ru:,:grp:alt_shift_toggle")
        assert rc == 0
        c.test_input(1, 56, 1, 0); c.test_input(1, 42, 1, 0)
        c.test_input(1, 42, 0, 0); c.test_input(1, 56, 0, 0)
        rc, msgs = c.test_input(1, 30, 1, 0)
        keys = [struct.unpack("<5i", d[:20]) for t, d in msgs if t == 105 and struct.unpack("<5i", d[:20])[1] == 0]
        lays = [d[4:] for t, d in c.seen if t == 118]
        assert any(k[2] == 29 and k[3] == 1092 for k in keys), keys
        assert b"ru" in lays, lays
        c.test_input(11, text=b"us")
        print("  test input (wheel, pen, scale, output, suspend, layout) OK")

        # rebuffer in place: same id again keeps the X window
        cr = sh.client("r.app")
        cr.send(15, struct.pack("<iii", 1, 1, 0))
        pa = os.path.join(sh.tmp, "a.shm"); pb = os.path.join(sh.tmp, "b.shm")
        for p, w, h in ((pa, 160, 120), (pb, 200, 150)):
            with open(p, "wb") as f:
                f.truncate(w * h * 4 * 2); f.seek(0); f.write(struct.pack("<I", 0x00FF00FF) * (w * h))
        cr.send(2, struct.pack("<iii", 1, 160, 120) + (pa + "\0RebufWin").encode())
        assert cfg10(cr.wait(107))[1:3] == (160, 120)
        cr.send(3, struct.pack("<6i", 1, 0, 0, 0, 160, 120)); cr.pump(0.3)
        xid1 = [l.split()[0] for l in sh.tree().splitlines() if '"RebufWin":' in l][0]
        cr.send(2, struct.pack("<iii", 1, 200, 150) + (pb + "\0RebufWin").encode())
        cf = None; end = time.time() + 3
        while time.time() < end:
            m = cr.wait(107, 0.5)
            if m and cfg10(m)[1:3] == (200, 150): cf = cfg10(m); break
        assert cf, "rebuffered configure 200x150"
        xid2 = [l.split()[0] for l in sh.tree().splitlines() if '"RebufWin":' in l][0]
        assert xid1 == xid2, "same X window after WINDOW_CREATE with the same id"
        cr.send(3, struct.pack("<6i", 1, 0, 0, 0, 200, 150))
        assert cr.wait(104, 2), "shm frame released"
        # initial floating size fitted to 85% of the work area (1280x800): 366x652
        cfit = sh.client("f.app")
        cfit.send(15, struct.pack("<iii", 1, 1, 0))
        cfit.send(2, struct.pack("<iii", 1, 720, 1280) + b"\0FitWin")
        v = cfg10(cfit.wait(107))
        assert v[1:3] == (366, 652), v
        print("  rebuffer in place + initial fit OK")
    finally:
        sh.stop()


def test_mobile_turn():
    sh = Shell(free_display(), size="720x1280", env_extra={"APKLAYER_OUTPUT_MM": "68x120", "APKLAYER_OUTPUT_PX": "720x1280"})
    try:
        raw = "apklayer:111:default:com.example.mobile"
        owner = sh.client(raw)
        owner.send(15, struct.pack("<iii", 1, 0, 0))   # WM_AUTO on a handheld -> mobile
        owner.send(2, struct.pack("<iii", 1, 720, 1280) + (b"\0" + raw.encode()))
        v = cfg10(owner.wait(107))
        assert v[6] == 1 and v[4] == 280 and v[5] == 84, v
        proxy = sh.client("com.example.mobile")
        proxy.send(9, struct.pack("<i", 1) + raw.encode())
        assert proxy.wait(107), "proxy configure"
        owner.clear(); proxy.clear()
        proxy.send(10, struct.pack("<iii", 1, 1280, 720))   # paint in landscape on the portrait window
        pv = ov = None
        end = time.time() + 3
        while time.time() < end and (pv is None or ov is None):
            if pv is None:
                m = proxy.wait(107, 0.3)
                if m: pv = cfg10(m)
            if ov is None:
                m = owner.wait(107, 0.3)
                if m and len(m[1]) >= 44: ov = cfg11(m)
        assert pv and pv[1:6] == (1196, 720, 100, 280, 0), pv
        assert ov and ov[1:3] == (720, 1280) and ov[10] == 90, ov
        rc, msgs = proxy.test_input(2, 10, 20, 1, window=b"com.example.mobile")
        inp = [struct.unpack("<4i", d[:16]) for t, d in msgs if t == 101]
        assert inp and inp[0][1:] == (0, 20, 710), inp   # window (10,20) -> app (20, 720-10)
        proxy.send(10, struct.pack("<iii", 1, 0, 0))
        pv = ov = None
        end = time.time() + 3
        while time.time() < end and (pv is None or ov is None):
            if pv is None:
                m = proxy.wait(107, 0.3)
                if m: pv = cfg10(m)
            if ov is None:
                m = owner.wait(107, 0.3)
                if m and len(m[1]) >= 44: ov = cfg11(m)
        assert pv and pv[1:6] == (720, 1280, 100, 280, 84), pv
        assert ov and ov[10] == 0, ov
        print("  mobile auto style + orientation turn OK")
    finally:
        sh.stop()


def test_monitors():
    if not shutil.which("xrandr"):
        print("  (monitor test skipped: no xrandr)")
        return
    def setup(env):
        for args in (["--setmonitor", "M1", "640/80x800/100+0+0", "none"], ["--setmonitor", "M2", "960/80x800/100+640+0", "none"]):
            subprocess.run(["xrandr", "-display", env["DISPLAY"]] + args, env=env, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # per-monitor scale, the user-facing source (xrandr --listmonitors names): M1 150 %, M2 100 %
        cfg = os.path.join(env["XDG_CONFIG_HOME"], "apklayer")
        os.makedirs(cfg, exist_ok=True)
        with open(os.path.join(cfg, "x11-monitors.conf"), "w") as f:
            f.write("# virtual monitors\nM1=150\nM2=100\n")
    sh = Shell(free_display(), size="1600x800", pre_shell=setup)
    try:
        c = sh.client("m.app")
        c.send(15, struct.pack("<iii", 1, 1, 0))
        c.send(2, struct.pack("<iii", 1, 200, 200) + b"\0MonWin")
        v = cfg10(c.wait(107))
        assert v[7:9] == (640, 800) and v[1:6] == (133, 133, 150, 200, 60), ("M1: 640x800 handheld panel ~200 dpi, at 150% scale: logical 133x133, dpi 200, nav 60 px", v)
        rc, msgs = c.test_input(10, 1, window=b"m.app")
        cf = [cfg10((t, d)) for t, d in msgs if t == 107 and len(d) >= 40]
        assert rc == 0 and cf and cf[-1][7:9] == (960, 800) and cf[-1][1:6] == (200, 200, 100, 240, 72), ("TEST_OUTPUT 1: M2 960x800 at 100% scale (density 240 from its mm), logical 200x200, nav 72 px", rc, cf)
        print("  per-monitor output size, density and scale (x11-monitors.conf) OK")
    finally:
        sh.stop()


def test_clipboard_dnd_state():
    selowner, dndsource, winstate = helper("selowner"), helper("dndsource"), helper("winstate")
    if not (selowner and dndsource and winstate):
        print("  (clipboard/XDND/WM_STATE helpers skipped: no cc/pkg-config xcb)")
        return
    sh = Shell(free_display())
    try:
        c = sh.client("clip.app")
        c.send(15, struct.pack("<iii", 1, 1, 0))
        shm = os.path.join(sh.tmp, "w.shm")
        with open(shm, "wb") as f: f.truncate(320 * 240 * 4 * 2)
        c.send(2, struct.pack("<iii", 1, 320, 240) + (shm + "\0ClipWin").encode())
        c.send(3, struct.pack("<6i", 1, 0, 0, 0, 320, 240))
        assert c.wait(107, 3); c.pump(0.3)
        xid = [l.split()[0] for l in sh.tree().splitlines() if '"ClipWin":' in l][0]
        note = os.path.join(sh.tmp, "note.txt"); open(note, "w").write("attachment contents")
        focus = lambda: (c.test_input(0, 0, 0, 0, window=b"clip.app"), c.wait(115, 2))
        unfocus = lambda: (c.test_input(0, 1, 0, 0, window=b"clip.app"), c.wait(115, 2))
        # rich CLIPBOARD
        owner = subprocess.Popen([selowner, sh.display, "rich", note], env=sh.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.3)
        c.clear(); focus()
        m = c.wait(130, 4); assert m, "no MSG_CLIPBOARD_RICH"
        d = m[1]; tl = struct.unpack("<I", d[:4])[0]; text = d[4:4+tl]
        htmlp, mime, imgp, txtp, fdir = (d[4+tl:].split(b"\0") + [b""]*5)[:5]
        assert text == b"hello rich", text
        assert open(htmlp.decode()).read() == "<b>hi</b>"
        assert mime == b"image/png" and open(imgp.decode(), "rb").read().startswith(b"\x89PNG")
        assert open(os.path.join(fdir.decode(), "note.txt")).read() == "attachment contents"
        owner.terminate(); owner.wait(); time.sleep(0.2); unfocus(); c.clear()
        # PRIMARY fallback when there is no CLIPBOARD owner
        owner = subprocess.Popen([selowner, sh.display, "primary-text"], env=sh.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.3); focus()
        m = c.wait(109, 4); assert m and m[1] == b"hello rich", m
        owner.terminate(); owner.wait(); time.sleep(0.2); unfocus(); c.clear()
        # plain text CLIPBOARD
        owner = subprocess.Popen([selowner, sh.display, "text"], env=sh.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.3); focus()
        m = c.wait(109, 4); assert m and m[1] == b"hello rich", m
        owner.terminate(); owner.wait()
        print("  rich clipboard + PRIMARY fallback OK")
        # XDND drops: copied files, text, image
        aware = sh.xprop(xid, "XdndAware")
        assert "XdndAware" in aware, aware
        c.clear()
        r = subprocess.run([dndsource, sh.display, xid, "uri", note], env=sh.env, capture_output=True)
        m = c.wait(131, 4); assert r.returncode == 0 and m, "no MSG_DROP for uri-list"
        d = m[1]; wid, x, y = struct.unpack("<3i", d[:12]); tl = struct.unpack("<I", d[12:16])[0]
        _, _, _, _, fdir = (d[16+tl:].split(b"\0") + [b""]*5)[:5]
        assert fdir and open(os.path.join(fdir.decode(), "note.txt")).read() == "attachment contents"
        r = subprocess.run([dndsource, sh.display, xid, "text", "dragged text"], env=sh.env, capture_output=True)
        m = c.wait(131, 4); assert m, "no MSG_DROP for text"
        tl = struct.unpack("<I", m[1][12:16])[0]; assert m[1][16:16+tl] == b"dragged text"
        r = subprocess.run([dndsource, sh.display, xid, "image"], env=sh.env, capture_output=True)
        m = c.wait(131, 4); assert m, "no MSG_DROP for image"
        tl = struct.unpack("<I", m[1][12:16])[0]; rest = m[1][16+tl:].split(b"\0")
        assert rest[1] == b"image/png" and open(rest[2].decode(), "rb").read().startswith(b"\x89PNG")
        print("  XDND drops (files, text, image) OK")
        # hover feedback while a desktop drag is over the window: two positions, then leave
        c.clear()
        r = subprocess.run([dndsource, sh.display, xid, "hover", "hover text"], env=sh.env, capture_output=True)
        assert r.returncode == 0, r.stderr
        drags = []
        end = time.time() + 2
        while time.time() < end and not any(struct.unpack("<4i", d[:16])[1] == 0 for t, d in c.seen if t == 132):
            c.pump(0.05)
        for t, d in c.seen:
            if t != 132 or len(d) < 16: continue
            wid, over, x, y = struct.unpack("<4i", d[:16])
            drags.append((wid, over, x, y, d[16:].decode()))
        assert len(drags) >= 3, drags
        assert drags[0] == (1, 1, 650, 420, "text/plain;charset=utf-8"), drags
        assert any(x[1] == 1 and (x[2], x[3]) == (665, 430) for x in drags), drags
        assert drags[-1][:4] == (1, 0, 665, 430) and drags[-1][4] == "text/plain;charset=utf-8", drags
        print("  XDND hover (MSG_DRAG positions, MIME, over=0 on leave) OK")
        # minimized state via WM_STATE IconicState -> MSG_STATE bit 1
        c.clear()
        subprocess.run([winstate, sh.display, xid, "3"], check=True)
        m = c.wait(108, 3); flags = struct.unpack("<2i", m[1][:8])[1] if m else None
        assert flags is not None and flags & 2, flags
        subprocess.run([winstate, sh.display, xid, "1"], check=True)
        m = c.wait(108, 3); flags = struct.unpack("<2i", m[1][:8])[1] if m else None
        assert flags is not None and not (flags & 2), flags
        print("  minimized state (WM_STATE) OK")
    finally:
        sh.stop()


def test_app_drag_out():
    dest = helper("xdnddest")
    if not dest or not shutil.which("xdotool"):
        print("  (app drag out test skipped: needs cc/pkg-config xcb and xdotool)")
        return
    sh = Shell(free_display())
    procs = []
    try:
        c = sh.client("drag.app")
        c.send(15, struct.pack("<iii", 1, 1, 0))
        shm = os.path.join(sh.tmp, "drag.shm")
        with open(shm, "wb") as f: f.truncate(320 * 240 * 4 * 2)
        c.send(2, struct.pack("<iii", 1, 320, 240) + (shm + "\0DragWin").encode())
        c.send(3, struct.pack("<6i", 1, 0, 0, 0, 320, 240))
        assert cfg10(c.wait(107))[1:3] == (320, 240)
        c.pump(0.3)
        clip = os.path.join(sh.rt, "apklayer-clip-%d" % os.getuid())
        os.makedirs(clip, mode=0o700, exist_ok=True)
        def clipfile(name, data):
            p = os.path.join(clip, name)
            with open(p, "wb") as f: f.write(data)
            os.chmod(p, 0o600)
            return p
        def xdo(*args):
            subprocess.run(["xdotool"] + [str(a) for a in args], env=sh.env, check=True, capture_output=True)
        def start_dest(kind):
            p = subprocess.Popen([dest, sh.display, "600", "100", "300", "200", kind], env=sh.env,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            procs.append(p)
            lines = []
            threading.Thread(target=lambda: [lines.append(l.rstrip()) for l in p.stdout], daemon=True).start()
            end = time.time() + 3
            while time.time() < end and not any(l.startswith("READY") for l in lines):
                time.sleep(0.02)
            assert any(l.startswith("READY") for l in lines), "xdnddest did not start"
            return p, lines
        def until(what, cond, timeout=4):
            end = time.time() + timeout
            while time.time() < end:
                c.pump(0.03)
                if cond(): return
            assert cond(), what
        def shell_log():
            return open(os.path.join(sh.tmp, "shell.log"), errors="replace").read()
        def accepted(lines, mark):
            until("XDND target accepted", lambda: any("accept=1" in l for l in lines) and shell_log().count("xdnd status from") > mark)
        def data_hex(lines):
            line = [l for l in lines if l.startswith("DATA ")]
            assert line, lines
            return bytes.fromhex(line[-1].split("hex=", 1)[1])
        def app_down_move_out():
            c.clear()
            xdo("mousemove", 100, 100)
            xdo("mousedown", 1)
            until("pointer down in the app window",
                  lambda: any(t == 101 and struct.unpack("<4i", d[:16])[1:] == (0, 100, 100) for t, d in c.seen))
            xdo("mousemove", 360, 60)
            until("pointer motion outside the app window",
                  lambda: any(t == 101 and struct.unpack("<4i", d[:16])[1:] == (2, 360, 60) for t, d in c.seen))

        # 1. app drag with the icon, text, HTML, an image and a copied file -> URI list on the desktop
        p, lines = start_dest("uri")
        icon = clipfile("out-test.icon", bytes([255, 0, 255, 255]) * 16)
        html = clipfile("out-test.html", b"<b>drag</b>")
        img = clipfile("out-test.img", b"\x89PNG\r\n\x1a\nfake-drag")
        fdir = os.path.join(clip, "files-drag-1")
        os.mkdir(fdir, 0o700)
        fpath = os.path.join(fdir, "a note.txt")
        with open(fpath, "w") as f: f.write("dragged file")
        app_down_move_out()
        c.send(62, struct.pack("<4i", 4, 4, 1, 1) + icon.encode() + b"\0")
        text = b"drag text"
        c.send(61, struct.pack("<I", len(text)) + text + html.encode() + b"\0" + b"image/png\0" + img.encode() + b"\0" + b"\0" + fdir.encode() + b"\0")
        until("drag icon prepared and drag started",
              lambda: "drag icon 4x4" in shell_log() and "drag from app" in shell_log())
        tree = sh.tree()
        icon_lines = [l for l in tree.splitlines() if "apklayer-dragicon" in l]
        assert icon_lines and "4x4" in icon_lines[0], icon_lines or tree
        mark = shell_log().count("xdnd status from")
        xdo("mousemove", 700, 200)
        accepted(lines, mark)
        icon_lines = [l for l in sh.tree().splitlines() if "apklayer-dragicon" in l]
        assert icon_lines and "4x4+699+199" in icon_lines[0], "drag icon follows the pointer: %r" % (icon_lines,)
        xdo("mouseup", 1)
        until("desktop target received and finished the drop", lambda: any(l == "FINISHED" for l in lines))
        assert any(l.startswith("ENTER version=5") and "want=1" in l for l in lines), lines
        got = data_hex(lines)
        want = ("file://" + os.path.realpath(fpath).replace(" ", "%20") + "\r\n").encode()
        assert got == want, (got, want)
        until("the drag's files directory removed after XdndFinished", lambda: not os.path.exists(fdir))
        until("drag icon gone after the drop", lambda: "apklayer-dragicon" not in sh.tree())
        assert "drag from app finished (accepted)" in shell_log()
        p.wait(timeout=3)
        print("  app drag -> desktop XDND: files URI list, icon follows pointer, Finished OK")

        # 2. inline text only (no icon): text/plain;charset=utf-8 reaches the desktop target
        p, lines = start_dest("text")
        app_down_move_out()
        started = shell_log().count("drag from app (")
        text = b"hello drag"
        c.send(61, struct.pack("<I", len(text)) + text + b"\0" * 5)
        until("text drag started", lambda: shell_log().count("drag from app (") > started)
        mark = shell_log().count("xdnd status from")
        xdo("mousemove", 700, 200)
        accepted(lines, mark)
        assert not any("apklayer-dragicon" in l for l in sh.tree().splitlines())
        xdo("mouseup", 1)
        until("text drop finished", lambda: any(l == "FINISHED" for l in lines))
        assert any(l.startswith("ENTER version=5") and "want=1" in l for l in lines), lines
        assert data_hex(lines) == text, data_hex(lines)
        p.wait(timeout=3)
        print("  app drag -> desktop XDND: inline text OK")

        # 3. a rich drag's image and HTML are offered and served by their desktop target types
        for kind, payload in (("image", b"\x89PNG\r\n\x1a\nimage-drag"), ("html", b"<i>html drag</i>")):
            p, lines = start_dest(kind)
            app_down_move_out()
            started = shell_log().count("drag from app (")
            html = clipfile("out-test-%s.html" % kind, payload if kind == "html" else b"<b>x</b>")
            img = clipfile("out-test-%s.img" % kind, payload if kind == "image" else b"\x89PNG\r\n\x1a\nx")
            c.send(61, struct.pack("<I", 4) + b"rich" + html.encode() + b"\0" + b"image/png\0" + img.encode() + b"\0" + b"\0" + b"\0")
            until("rich drag started", lambda: shell_log().count("drag from app (") > started)
            mark = shell_log().count("xdnd status from")
            xdo("mousemove", 700, 200)
            accepted(lines, mark)
            xdo("mouseup", 1)
            until("%s drop finished" % kind, lambda: any(l == "FINISHED" for l in lines))
            assert any("want=1" in l for l in lines), lines
            assert any(l.startswith("ENTER version=5 more=1") for l in lines), lines
            assert data_hex(lines) == payload, (kind, data_hex(lines), payload)
            p.wait(timeout=3)
            print("  app drag -> desktop XDND: rich %s OK" % kind)

        # 4. leaving an accepted target cancels without a drop
        p, lines = start_dest("text")
        app_down_move_out()
        started = shell_log().count("drag from app (")
        c.send(61, struct.pack("<I", 3) + b"abc" + b"\0" * 5)
        until("cancel drag started", lambda: shell_log().count("drag from app (") > started)
        mark = shell_log().count("xdnd status from")
        xdo("mousemove", 700, 200)
        accepted(lines, mark)
        xdo("mousemove", 400, 600)   # back over the bare root: Leave, no drop
        until("target got Leave", lambda: any(l == "LEAVE" for l in lines))
        xdo("mouseup", 1)
        until("cancelled drag ended", lambda: "drag from app cancelled" in shell_log())
        time.sleep(0.2)
        assert not any(l.startswith("DROP") for l in lines), lines
        print("  app drag -> desktop: leaving a target sends XdndLeave and no drop OK")
    finally:
        subprocess.run(["xdotool", "mouseup", "1"], env=sh.env, capture_output=True)
        sh.stop()
        for p in procs:
            if p.poll() is None: p.terminate()
            try: p.wait(timeout=2)
            except Exception: p.kill()


def test_window_open():
    spybin = helper("wmspy")
    if not spybin:
        print("  (window-open test skipped: no cc/pkg-config xcb)")
        return
    sh = Shell(free_display())
    spy = subprocess.Popen([spybin, sh.display], env=sh.env, stdin=subprocess.PIPE,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    lines = []
    threading.Thread(target=lambda: [lines.append(l.rstrip()) for l in spy.stdout], daemon=True).start()
    try:
        end = time.time() + 3
        while time.time() < end and not any(l == "READY" for l in lines): time.sleep(0.02)
        assert "READY" in lines, "wmspy did not start"
        def until(what, cond, timeout=3):
            end = time.time() + timeout
            while time.time() < end:
                c.pump(0.03)
                if cond(): return
            assert cond(), what
        def open_win(pkg, open_state, title, width=480, height=640, nb=0):
            c = sh.client(pkg)
            c.send(15, struct.pack("<4i", 1, 1, nb, open_state))   # desktop style, how it opens
            shm = os.path.join(sh.tmp, "wo-%s.shm" % pkg.replace(".", "_"))
            with open(shm, "wb") as f: f.truncate(width * height * 4 * 2)
            c.send(2, struct.pack("<iii", 1, width, height) + (shm + "\0" + title).encode())
            first = c.wait(107, 3)
            assert first, "CONFIGURE for " + title
            c.seen.insert(0, first)   # keep it in order for the tests that check the latest CONFIGURE
            c.pump(0.25)
            ids = [l.split()[0] for l in sh.tree().splitlines() if ('"%s":' % title) in l]
            assert ids, "X window for " + title
            return c, ids[0]
        def states(xid):
            return [l for l in lines if l.startswith("STATE 0x%x " % int(xid, 0))]
        def cfgs(c):
            c.pump(0.03)
            return [cfg10((t, d)) for t, d in c.seen if t == 107 and len(d) >= 40]
        def has(state_lines, op, atom):
            return any((" " + op + " ") in l and atom in l for l in state_lines)
        def set_state(xid, name, w=0, h=0):
            mark = len(lines)
            spy.stdin.write("SET 0x%x %s%s\n" % (int(xid, 0), name, " %d %d" % (w, h) if w and h else ""))
            spy.stdin.flush()
            end = time.time() + 3
            while time.time() < end and not any(l.startswith("SET 0x%x " % int(xid, 0)) for l in lines[mark:]):
                time.sleep(0.02)
            assert any(l.startswith("SET 0x%x " % int(xid, 0)) for l in lines[mark:]), "wmspy did not apply SET"

        # normal: no maximize or fullscreen request; the app's floating size, with the desktop nav bar
        c, xid = open_win("open.normal", 0, "Open Normal")
        assert not has(states(xid), "ADD", "_NET_WM_STATE_"), states(xid)
        assert cfgs(c)[-1][1:3] == (480, 640) and cfgs(c)[-1][5] > 0, cfgs(c)[-1]
        print("  WO_NORMAL: floating size and nav bar OK")

        # auto: maximized on x86 PCs and touch devices, dialogs keep their own size
        c, xid = open_win("open.auto", 3, "Open Auto")
        if os.uname().machine in ("x86_64", "i386"):
            until("WO_AUTO max request", lambda: has(states(xid), "ADD", "_NET_WM_STATE_MAXIMIZED_VERT") and
                  has(states(xid), "ADD", "_NET_WM_STATE_MAXIMIZED_HORZ"))
            until("WO_AUTO configured to the output", lambda: cfgs(c) and cfgs(c)[-1][1:3] == (1280, 800))
        c, xid = open_win("apklayer.installer", 3, "Open Auto Dialog")
        c.pump(0.2)
        assert not has(states(xid), "ADD", "_NET_WM_STATE_MAXIMIZED_") and not has(states(xid), "ADD", "_NET_WM_STATE_FULLSCREEN"), states(xid)
        print("  WO_AUTO (x86 maximized, dialog floating) OK")

        # maximized: WM removal restores the floating size
        c, xid = open_win("open.max", 1, "Open Max")
        until("WO_MAXIMIZED request", lambda: has(states(xid), "ADD", "_NET_WM_STATE_MAXIMIZED_VERT") and
              has(states(xid), "ADD", "_NET_WM_STATE_MAXIMIZED_HORZ"))
        until("maximized configured to the output", lambda: cfgs(c) and cfgs(c)[-1][1:3] == (1280, 800))
        set_state(xid, "NONE", 480, 640)
        until("restored floating size", lambda: cfgs(c) and cfgs(c)[-1][1:3] == (480, 640))
        print("  WO_MAXIMIZED (opens maximized, restored floating size) OK")

        # fullscreen: the app's immersive off cannot leave it, the desktop can (F11 or a state change)
        c, xid = open_win("open.full", 2, "Open Full")
        until("WO_FULLSCREEN request", lambda: has(states(xid), "ADD", "_NET_WM_STATE_FULLSCREEN"))
        until("fullscreen configured with no nav bar", lambda: cfgs(c) and cfgs(c)[-1][1:3] == (1280, 800) and cfgs(c)[-1][5] == 0)
        mark = len(states(xid))
        c.send(18, struct.pack("<2i", 1, 0)); c.send(18, struct.pack("<2i", 1, 1))
        c.pump(0.3)
        assert len(states(xid)) == mark, states(xid)[mark:]
        set_state(xid, "NONE", 480, 640)
        until("desktop leaving fullscreen restores the nav bar", lambda: cfgs(c) and cfgs(c)[-1][1:3] == (480, 640) and cfgs(c)[-1][5] > 0)
        mark = len(states(xid))
        c.send(18, struct.pack("<2i", 1, 1)); c.send(18, struct.pack("<2i", 1, 0))
        until("app's own fullscreen works after desktop leave", lambda: has(states(xid)[mark:], "ADD", "_NET_WM_STATE_FULLSCREEN") and
              has(states(xid)[mark:], "REMOVE", "_NET_WM_STATE_FULLSCREEN"))
        print("  WO_FULLSCREEN (keep_fullscreen, desktop leave, app fullscreen after) OK")

        # F11 leaves the setting's fullscreen too
        c, xid = open_win("open.f11", 2, "Open F11")
        until("F11 window fullscreen", lambda: has(states(xid), "ADD", "_NET_WM_STATE_FULLSCREEN"))
        c.test_input(1, 87, 1, 0, window=b"Open F11")   # KEY_F11 down
        until("F11 leaves fullscreen", lambda: has(states(xid), "REMOVE", "_NET_WM_STATE_FULLSCREEN"))
        mark = len(states(xid))
        c.send(18, struct.pack("<2i", 1, 1)); c.send(18, struct.pack("<2i", 1, 0))
        until("app fullscreen works after F11", lambda: has(states(xid)[mark:], "ADD", "_NET_WM_STATE_FULLSCREEN") and
              has(states(xid)[mark:], "REMOVE", "_NET_WM_STATE_FULLSCREEN"))
        print("  WO_FULLSCREEN (F11 clears keep_fullscreen) OK")

        # game mode overrides the opening state, as on Wayland
        gm = sh.client("gm.app")
        gm.send(22, struct.pack("<i", 1))   # MSG_GAMEMODE on
        gm.pump(0.1)
        c, xid = open_win("gm.win", 0, "Open Gamemode")
        until("game mode fullscreen", lambda: has(states(xid), "ADD", "_NET_WM_STATE_FULLSCREEN"))
        print("  game mode opens fullscreen OK")
    finally:
        spy.stdin.close()
        spy.terminate()
        try: spy.wait(timeout=2)
        except Exception: spy.kill()
        sh.stop()


def test_prepare():
    sh = Shell(free_display())
    try:
        c = sh.client("prep.app")
        log = lambda: open(os.path.join(sh.tmp, "shell.log"), errors="replace").read()
        for neural in (0, 1):
            mark = log().count("ahead build done")
            c.send(23, struct.pack("<i", neural))   # MSG_PREPARE
            end = time.time() + 15
            while time.time() < end and log().count("ahead build done") <= mark:
                time.sleep(0.05)
            assert "preparing ahead (neural %d" % neural in log(), log()
            assert log().count("ahead build done") > mark, log()
        print("  MSG_PREPARE (ahead build, neural on/off) OK")
    finally:
        sh.stop()


def main():
    print("x11 native shell tests:", BIN)
    test_identity_splash()
    test_tools_and_geometry()
    test_mobile_turn()
    test_monitors()
    test_clipboard_dnd_state()
    test_app_drag_out()
    test_window_open()
    test_prepare()
    print("OK: x11 native shell (identity/splash, configure/scale/turn, test input, rebuffer, fit, rich clipboard, XDND hover/drop, app drag out, window-open, prepare-ahead, state)")


if __name__ == "__main__":
    try:
        main()
    finally:
        shutil.rmtree(TMP, ignore_errors=True)
