#!/usr/bin/env python3
"""Tests the X11 shell's Halium gralloc path: a GRALLOC_FRAME carrying a real GBM dmabuf
in a native-handle-shaped payload must be imported (DRI3, or the copy fallback), shown
and released, with no android_wlegl involved.

Usage: python3 tests/x11/gralloc-frame.py <apklayer-shell-x11> [--use-display]
Needs gbm, a render node (/dev/dri/renderD128 or $APKLAYER_TEST_RENDER_NODE) and Xvfb
(or a display). gbm-frame.c is compiled here with cc.
"""
import os, re, subprocess, sys, tempfile, time

BIN = sys.argv[1] if len(sys.argv) > 1 else ""
if not BIN or not os.access(BIN, os.X_OK):
    sys.exit("usage: gralloc-frame.py <built apklayer-shell-x11> [--use-display]")
use_display = "--use-display" in sys.argv
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

tmp = tempfile.mkdtemp(prefix="apklayer-gralloc-")
rt = os.path.join(tmp, "rt")
os.makedirs(os.path.join(rt, "apklayer"))
env = dict(os.environ, XDG_RUNTIME_DIR=rt, XDG_CONFIG_HOME=os.path.join(tmp, "config"),
           APKLAYER_DEBUG_INPUT="1")

xvfb = None
if use_display:
    env["DISPLAY"] = os.environ["DISPLAY"]
else:
    env["DISPLAY"] = ":178"
    xvfb = subprocess.Popen(["Xvfb", ":178", "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(50):
        if os.path.exists("/tmp/.X11-unix/X178"):
            break
        time.sleep(0.05)

tool = os.path.join(tmp, "gbm-frame")
cc = subprocess.run(["cc", os.path.join(root, "tests/x11/gbm-frame.c"), "-o", tool] +
                    subprocess.run(["pkg-config", "--cflags", "--libs", "gbm"], capture_output=True, text=True).stdout.split(),
                    capture_output=True, text=True)
if cc.returncode != 0:
    sys.exit("FAIL gbm-frame build: " + cc.stderr)

shell_log = open(os.path.join(tmp, "shell.log"), "w+")
shell = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=shell_log)
for _ in range(50):
    if os.path.exists(os.path.join(rt, "apklayer/shell.sock")):
        break
    time.sleep(0.05)

try:
    run = subprocess.run([tool, "gralloc"], env=env, capture_output=True, text=True)
    time.sleep(0.3)
finally:
    shell.terminate()
    shell.wait(timeout=2)
    if xvfb:
        xvfb.terminate()
        xvfb.wait(timeout=2)

shell_log.seek(0)
log = shell_log.read()
print(run.stdout.strip())
print("--- shell log ---")
print("\n".join(l for l in log.splitlines() if "gralloc" in l or "dmabuf" in l))
if run.returncode != 0:
    sys.exit("FAIL gbm-frame gralloc: no release came back (exit %d)\n%s" % (run.returncode, run.stderr))
m = re.search(r"gralloc 0: 200x150 stride \d+ format 5 -> pixmap (\d+)", log)
if not m or m.group(1) == "0":
    sys.exit("FAIL the shell did not import the gralloc buffer (see its log above)")
print("OK: gralloc native handle imported as pixmap %s, presented and released" % m.group(1))
