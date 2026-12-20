#!/usr/bin/env python3
"""Tests the X11 shell's ibus input method against a mock ibus service (ibus needs
not be installed).

Usage: dbus-run-session -- python3 tests/x11/ibus-mock.py <apklayer-shell-x11> [--use-display]
Starts Xvfb (or uses $DISPLAY with --use-display), the mock org.freedesktop.IBus
service (PyGObject), the shell and a fake app client. Checks: a focused text field
makes the shell FocusIn; the 'a' key is consumed by the engine and its CommitText
reaches the app as an IME message; 'b' (engine ForwardKeyEvent) and 'c' (not
consumed) reach it as key events; FocusOut when the field goes.
"""
import os, socket, struct, subprocess, sys, tempfile, time
from gi.repository import Gio, GLib

BIN = sys.argv[1] if len(sys.argv) > 1 else ""
if not BIN or not os.access(BIN, os.X_OK):
    sys.exit("usage: ibus-mock.py <built apklayer-shell-x11> [--use-display]")
if not os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
    sys.exit("run under dbus-run-session")
use_display = "--use-display" in sys.argv

IC_PATH = "/org/freedesktop/IBus/InputContext_mock"

BUS_XML = """<node><interface name="org.freedesktop.IBus">
  <method name="CreateInputContext"><arg direction="in" type="s"/><arg direction="out" type="o"/></method>
</interface></node>"""

# the daemon's real signatures: the object path is the sender's, not a signal argument, and
# ContentType is a writable property of the input context (there is no SetContentType)
IC_XML = """<node><interface name="org.freedesktop.IBus.InputContext">
  <method name="ProcessKeyEvent">
    <arg direction="in" type="u"/><arg direction="in" type="u"/><arg direction="in" type="u"/>
    <arg direction="out" type="b"/>
  </method>
  <method name="SetCapabilities"><arg direction="in" type="u"/></method>
  <method name="FocusIn"/><method name="FocusOut"/><method name="Reset"/>
  <method name="SetSurroundingText"><arg direction="in" type="v"/><arg direction="in" type="u"/><arg direction="in" type="u"/></method>
  <signal name="CommitText"><arg type="v"/></signal>
  <signal name="UpdatePreeditText"><arg type="v"/><arg type="u"/><arg type="b"/></signal>
  <signal name="HidePreeditText"/>
  <signal name="DeleteSurroundingText"><arg type="i"/><arg type="u"/></signal>
  <signal name="ForwardKeyEvent"><arg type="u"/><arg type="u"/><arg type="u"/></signal>
</interface><interface name="org.freedesktop.DBus.Properties">
  <method name="Set"><arg direction="in" type="s"/><arg direction="in" type="s"/><arg direction="in" type="v"/></method>
</interface></node>"""

calls = []   # the methods the shell called on the input context

def on_bus_call(conn, sender, path, iface, method, params, inv):
    if method == "CreateInputContext":
        inv.return_value(GLib.Variant("(o)", (IC_PATH,)))
    else:
        inv.return_value(None)

def on_ic_call(conn, sender, path, iface, method, params, inv):
    calls.append(method)
    if iface == "org.freedesktop.DBus.Properties" and method == "Set":
        calls.append("Set:" + params.unpack()[1])
        inv.return_value(None)
    elif method == "ProcessKeyEvent":
        keyval = params.unpack()[0]
        if keyval == ord("a"):
            conn.emit_signal(None, path, iface, "CommitText", GLib.Variant("(v)", (GLib.Variant("s", "IBUS"),)))
            inv.return_value(GLib.Variant("(b)", (True,)))
        elif keyval == ord("b"):
            conn.emit_signal(None, path, iface, "ForwardKeyEvent", GLib.Variant("(uuu)", (ord("b"), 62, 0)))
            inv.return_value(GLib.Variant("(b)", (True,)))
        else:
            inv.return_value(GLib.Variant("(b)", (False,)))
    else:
        inv.return_value(None)

def pump(ms=60):
    """Runs the mock's D-Bus callbacks while the shell works."""
    ctx = GLib.MainContext.default()
    end = time.time() + ms / 1000.0
    while time.time() < end:
        while ctx.pending():
            ctx.iteration(False)
        time.sleep(0.005)

def main():
    conn = Gio.bus_get_sync(Gio.BusType.SESSION)
    for xml, path, handler in ((BUS_XML, "/org/freedesktop/IBus", on_bus_call), (IC_XML, IC_PATH, on_ic_call)):
        info = Gio.DBusNodeInfo.new_for_xml(xml)
        for iface in info.interfaces:
            conn.register_object(path, iface, handler, None, None)
    Gio.bus_own_name_on_connection(conn, "org.freedesktop.IBus", Gio.BusNameOwnerFlags.NONE, None, None)

    tmp = tempfile.mkdtemp(prefix="apklayer-ibus-")
    rt = os.path.join(tmp, "rt")
    os.makedirs(os.path.join(rt, "apklayer"))
    if use_display:
        display = os.environ["DISPLAY"]
        xvfb = None
    else:
        display = ":176"
        xvfb = subprocess.Popen(["Xvfb", display, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(50):
            if os.path.exists("/tmp/.X11-unix/X176"):
                break
            time.sleep(0.05)
    env = dict(os.environ, DISPLAY=display, XDG_RUNTIME_DIR=rt, APKLAYER_TEST_INPUT="1",
               XDG_CONFIG_HOME=os.path.join(tmp, "config"),
               # the mock lives on the session bus; the shell asks IBUS_ADDRESS first
               IBUS_ADDRESS=os.environ["DBUS_SESSION_BUS_ADDRESS"])
    shell_log = open(os.path.join(tmp, "shell.log"), "w+")
    shell = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=shell_log)
    for _ in range(50):
        if os.path.exists(os.path.join(rt, "apklayer/shell.sock")):
            break
        time.sleep(0.05)

    def cleanup():
        shell.terminate()
        shell.wait(timeout=2)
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

        def send(t, payload=b"", fds=()):
            if fds:
                s.sendmsg([struct.pack("<II", t, len(payload)) + payload],
                          [(socket.SOL_SOCKET, socket.SCM_RIGHTS, b"".join(struct.pack("<i", f) for f in fds))])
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
                seen.append(m)

        def app_input(kind, a, b, c):
            start = len(seen)
            send(11, struct.pack("<4i", kind, a, b, c) + b"ibus.app\0")
            pump()
            if not wait_for(115):
                stop("test input %d: no answer" % kind)
            pump()
            return seen[start:]

        send(1, struct.pack("<i", os.getpid()) + b"ibus.app")
        send(15, struct.pack("<iii", 1, 1, 0))
        send(2, struct.pack("<iii", 1, 320, 240) + b"\0IBus Window")
        pump()
        if not wait_for(107):
            stop("no CONFIGURE")
        # a focused text field: the shell creates the ibus context and calls FocusIn
        send(6, struct.pack("<4i", 1, 1, 1, 0))   # TEXT_INPUT {id, 1 (enable), input_type, ime_options}
        pump(150)
        if "FocusIn" not in calls:
            stop("the shell did not FocusIn the ibus context (calls: %s)" % calls)
        if "Set:ContentType" not in calls:
            stop("the shell did not set the ContentType property (calls: %s)" % calls)
        app_input(1, 30, 1, 0)         # 'a' down: consumed by ibus
        m = wait_for(110, 2.0)          # its CommitText signal (async) -> MSG_IME
        if not m or b"IBUS" not in m[1]:
            stop("no IME commit from ibus ('a')")
        msgs = app_input(1, 30, 0, 0)   # its release: swallowed
        if any(t == 105 for t, _ in msgs):
            stop("the release of a consumed key reached the app")
        app_input(1, 48, 1, 0)          # 'b': consumed, the engine forwards it
        if not wait_for(105, 2.0):
            stop("no key event from ForwardKeyEvent ('b')")
        msgs = app_input(1, 46, 1, 0)   # 'c': not consumed -> the app's key
        if not any(t == 105 for t, _ in msgs):
            stop("a key ibus did not consume did not reach the app ('c')")
        send(6, struct.pack("<4i", 1, 0, 0, 0))   # the field goes: FocusOut
        pump(150)
        if "FocusOut" not in calls:
            stop("the shell did not FocusOut (calls: %s)" % calls)
        send(4, struct.pack("<i", 1))
        s.close()
    finally:
        cleanup()
    print("OK: ibus FocusIn/CommitText/ForwardKeyEvent/pass-through/FocusOut")

main()
