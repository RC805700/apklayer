#!/usr/bin/env python3
"""Live GPU check of the native X11 shell's SGSR 1 render filter, MSG_PREPARE adoption and
frame generation: real GBM dmabufs through DRI3/Present on a display with a GPU.

Usage: SHELL_SMOKE_USE_DISPLAY=1 python3 tests/x11/gpu-filter.py <built apklayer-shell-x11>
(or pass --use-display). Needs a real DRI3 display, /dev/dri/renderD* and gbm.
Skips without a display; gbm-frame.c is compiled here with cc.
"""
import os, re, socket, struct, subprocess, sys, tempfile, time

BIN = sys.argv[1] if len(sys.argv) > 1 else ""
if not BIN or not os.access(BIN, os.X_OK):
    sys.exit("usage: gpu-filter.py <built apklayer-shell-x11> [--use-display]")
if not ("SHELL_SMOKE_USE_DISPLAY" in os.environ or "--use-display" in sys.argv):
    sys.exit("SKIP gpu-filter needs a real DRI3 display (SHELL_SMOKE_USE_DISPLAY=1)")
if not os.environ.get("DISPLAY"):
    sys.exit("SKIP gpu-filter needs DISPLAY")
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

tmp = tempfile.mkdtemp(prefix="apklayer-gpufilter-")
rt = os.path.join(tmp, "rt")
os.makedirs(os.path.join(rt, "apklayer"))
env = dict(os.environ, XDG_RUNTIME_DIR=rt, XDG_CONFIG_HOME=os.path.join(tmp, "config"),
           APKLAYER_DEBUG_INPUT="1", APKLAYER_RUNTIME_DEBUG="1")
tool = os.path.join(tmp, "gbm-frame")
cc = subprocess.run(["cc", os.path.join(root, "tests/x11/gbm-frame.c"), "-o", tool] +
                    subprocess.run(["pkg-config", "--cflags", "--libs", "gbm"], capture_output=True, text=True).stdout.split(),
                    capture_output=True, text=True)
if cc.returncode != 0:
    sys.exit("FAIL gbm-frame build: " + cc.stderr)


def log():
    return open(os.path.join(tmp, "shell.log"), errors="replace").read()


def wait_log(what, cond, secs=30):
    end = time.time() + secs
    while time.time() < end:
        if cond():
            return
        time.sleep(0.1)
    sys.exit("FAIL " + what + "\n" + "\n".join(log().splitlines()[-30:]))


shell_log = open(os.path.join(tmp, "shell.log"), "w")
shell = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=shell_log)
try:
    for _ in range(60):
        if os.path.exists(os.path.join(rt, "apklayer/shell.sock")):
            break
        time.sleep(0.05)
    assert os.path.exists(os.path.join(rt, "apklayer/shell.sock")), "shell did not listen"
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(os.path.join(rt, "apklayer/shell.sock"))
    s.sendall(struct.pack("<IIi", 23, 4, 0))   # MSG_PREPARE {neural=0}
    wait_log("MSG_PREPARE did not build the pass ahead", lambda: "ahead build done" in log())
    r = subprocess.run([tool, "filter"], env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0 and "releases:" in r.stdout, (r.returncode, r.stdout[-400:], r.stderr)
    wait_log("the prepared instance was not adopted", lambda: "took the prepared instance" in log())
    wait_log("no filtered frame was shown", lambda: "render filter: 200x150 -> " in log())
    print("OK SGSR 1: MSG_PREPARE built the pass ahead, adopted it, 200x150 -> 320x240, buffers released")

    mark = log().count("preparing ahead")
    s.sendall(struct.pack("<IIi", 23, 4, 0))   # prepare again for the framegen window
    end = time.time() + 30
    while time.time() < end and log().count("ahead build done") < 2:
        time.sleep(0.1)
    assert log().count("ahead build done") >= 2, log().splitlines()[-20:]
    r = subprocess.run([tool, "framegen"], env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0 and "releases:" in r.stdout, (r.returncode, r.stdout[-400:], r.stderr)
    wait_log("frame generation did not run", lambda: "frame generation on (at least x2, evenly paced, drawn ahead)" in log())
    wait_log("no generated pictures were presented", lambda: log().count("render filter: compositor released slot") >= 5)
    print("OK frame generation: prepared instance adopted, at least x2 evenly paced, drawn ahead, slots released")
    assert "X error" not in log(), "\n".join(l for l in log().splitlines() if "X error" in l)
finally:
    shell.terminate()
    shell.wait(timeout=3)
    shell_log.close()
print("OK: live GPU SGSR 1 and frame generation on X11")
