#!/usr/bin/env python3
"""Tests the X11 shell's fcitx5 frontend against the real fcitx5 daemon and anthy.

Usage: dbus-run-session -- python3 tests/x11/fcitx-real.py <apklayer-shell-x11> [--use-display]
Needs fcitx5, fcitx5-anthy and Xvfb (or a display). Starts fcitx5, adds anthy to its
input method group and selects it, runs the shell and a fake app client, focuses a
text field and types: anthy's preedit must reach the app as an IME message and Return
must commit the text.
"""
import os, socket, struct, subprocess, sys, tempfile, time
from gi.repository import Gio, GLib

BIN = sys.argv[1] if len(sys.argv) > 1 else ""
if not BIN or not os.access(BIN, os.X_OK):
    sys.exit("usage: fcitx-real.py <built apklayer-shell-x11> [--use-display]")
if not os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
    sys.exit("run under dbus-run-session")
use_display = "--use-display" in sys.argv

# an IME engine activation can apply its own XKB layout to the display; remember the
# current one so cleanup puts the owner's keyboard back exactly as it was
def xkb_args():
    out = subprocess.run(["setxkbmap", "-query"], capture_output=True, text=True).stdout
    vals = dict(l.split(":", 1) for l in out.splitlines() if ":" in l)
    args = []
    for key in ("rules", "model", "layout", "variant", "options"):
        v = vals.get(key, "").strip()
        if v and v != "(null)":
            args += ["-" + key, v]
    return args

saved_xkb = xkb_args() if use_display else None

tmp = tempfile.mkdtemp(prefix="apklayer-fcitx-real-")
rt = os.path.join(tmp, "rt")
os.makedirs(os.path.join(rt, "apklayer"))
env = dict(os.environ, XDG_RUNTIME_DIR=rt, XDG_CONFIG_HOME=os.path.join(tmp, "config"),
           XDG_DATA_HOME=os.path.join(tmp, "data"), APKLAYER_TEST_INPUT="1")
xvfb = None
if use_display:
    env["DISPLAY"] = os.environ["DISPLAY"]
else:
    env["DISPLAY"] = ":176"
    xvfb = subprocess.Popen(["Xvfb", ":176", "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(50):
        if os.path.exists("/tmp/.X11-unix/X176"):
            break
        time.sleep(0.05)

# the real daemon (its own config directory, so the owner's fcitx5 settings stay untouched)
subprocess.run(["fcitx5", "-d"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
bus = Gio.bus_get_sync(Gio.BusType.SESSION)

def pump(sec):
    ctx = GLib.MainContext.default()
    end = time.time() + sec
    while time.time() < end:
        while ctx.pending():
            ctx.iteration(False)
        time.sleep(0.005)

def fcitx_call(obj, iface, method, args=None, reply=None):
    return bus.call_sync("org.fcitx.Fcitx5", obj, iface, method, args, reply, Gio.DBusCallFlags.NONE, 2000, None)

for _ in range(50):
    r = bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                      GLib.Variant("(s)", ("org.fcitx.Fcitx5",)), GLib.VariantType("(b)"),
                      Gio.DBusCallFlags.NONE, 200, None)
    if r.unpack()[0]:
        break
    pump(0.1)

# anthy is not in the default group; the engine is selected once the shell's input
# context exists (fcitx applies SetCurrentIM to the focused context)
CTRL = "org.fcitx.Fcitx.Controller1"
for _ in range(50):   # the daemon loads its profile shortly after it owns the name
    if fcitx_call("/controller", CTRL, "CurrentInputMethod", None, GLib.VariantType("(s)")).unpack()[0]:
        break
    pump(0.1)

shell_log = open(os.path.join(tmp, "shell.log"), "w+")
shell = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=shell_log)
for _ in range(50):
    if os.path.exists(os.path.join(rt, "apklayer/shell.sock")):
        break
    time.sleep(0.05)

def cleanup():
    shell.terminate()
    shell.wait(timeout=2)
    subprocess.run(["fcitx5-remote", "-e"], env=env, capture_output=True)
    if saved_xkb:
        subprocess.run(["setxkbmap"] + saved_xkb, capture_output=True)
    if xvfb:
        xvfb.terminate()
        xvfb.wait(timeout=2)

def stop(msg):
    cleanup()
    shell_log.seek(0)
    sys.exit("FAIL " + msg + "\n--- shell log ---\n" + shell_log.read())

try:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(os.path.join(rt, "apklayer/shell.sock"))
    seen = []

    def send(t, payload=b""):
        s.sendall(struct.pack("<II", t, len(payload)) + payload)

    def recv(timeout):
        s.settimeout(timeout)
        try:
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
        except socket.timeout:
            return None

    def wait_for(want, timeout=2.0):
        while True:
            m = recv(timeout)
            if not m:
                return None
            if m[0] == want:
                return m
            seen.append(m)

    def app_input(kind, a, b, c):
        send(11, struct.pack("<4i", kind, a, b, c) + b"ibus.app\0")
        if not wait_for(115):
            stop("test input %d: no answer" % kind)

    send(1, struct.pack("<i", os.getpid()) + b"ibus.app")
    send(15, struct.pack("<iii", 1, 1, 0))
    send(2, struct.pack("<iii", 1, 320, 240) + b"\0IBus Window")
    if not wait_for(107):
        stop("no CONFIGURE")
    send(6, struct.pack("<4i", 1, 1, 1, 0))   # a focused text field
    time.sleep(0.3)
    # now that the shell's input context exists, put anthy in the current group and select it
    group = fcitx_call("/controller", CTRL, "CurrentInputMethodGroup", None, GLib.VariantType("(s)")).unpack()[0]
    layout, items = fcitx_call("/controller", CTRL, "InputMethodGroupInfo", GLib.Variant("(s)", (group,)),
                               GLib.VariantType("(sa(ss))")).unpack()
    items = [i for i in items if i[0] != "anthy"] + [("anthy", "")]
    fcitx_call("/controller", CTRL, "SetInputMethodGroupInfo", GLib.Variant("(ssa(ss))", (group, layout, items)))
    pump(0.3)
    fcitx_call("/controller", CTRL, "SetCurrentIM", GLib.Variant("(s)", ("anthy",)))
    pump(0.5)
    current = fcitx_call("/controller", CTRL, "CurrentInputMethod", None, GLib.VariantType("(s)")).unpack()[0]
    print("engine:", current)
    if current != "anthy":
        stop("anthy did not become the current fcitx5 engine")
    # 'a': anthy shows あ as preedit (MSG_IME: 12-byte header, commit\0preedit)
    app_input(1, 30, 1, 0)
    m = wait_for(110, 3.0)
    commit, _, preedit = m[1][12:].partition(b"\0") if m else (b"", b"", b"")
    if not preedit:
        stop("no preedit from anthy ('a')")
    print("preedit:", preedit.decode(errors="replace"))
    app_input(1, 30, 0, 0)
    # Return commits it
    app_input(1, 28, 1, 0)
    m = wait_for(110, 3.0)
    commit, _, _ = m[1][12:].partition(b"\0") if m else (b"", b"", b"")
    if not commit:
        stop("no commit from anthy (Return)")
    print("commit:", commit.decode(errors="replace"))
    app_input(1, 28, 0, 0)
    send(6, struct.pack("<4i", 1, 0, 0, 0))
    time.sleep(0.2)
    send(4, struct.pack("<i", 1))
    s.close()
finally:
    cleanup()
print("OK: real fcitx5 + anthy preedit and commit reach the app")
