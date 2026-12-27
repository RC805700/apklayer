# apklayer: open work

Fix an item, then remove it. Do not remove an unfixed item.
Long text of each item: `docs/history/PLAN-2026-12-15.md`.
Parked: `docs/NOTPLAN.md`, `docs/ART-DEFERRED.md`.

## Rules
- Releases only on GitHub.
- No per-app hacks.
- Hardware only through Android's own interfaces.
- Replace a mapped library with a temp file and `mv`, never `cp`.
- No cached app processes. Always-on only for push.

## Bugs
- App startup speed: a heavy arm64 app (Ajax PRO, 2026-12-21) takes ~29 s to its first window. `-Dapklayer.perf` marks on the owner's x86_64 desktop: app class loader 3.3 s, hub registration 2.1 s, the app's own Application.onCreate 16.2 s (its native libraries through the translator - libajax-uclw-lib.so alone 7 s - WebRTC, Realm, Crashlytics), activity resumed 3.4 s, first frame draw 4.5 s (HWUI "Davey! 4516 ms"). Lite translation is no win (onCreate 14.5 s but loader 4.3 s); the spare JVM was taken (target received 0 ms). Investigate what our side can make faster: the class loader build, the hub registration, the first frame. Ajax PRO is maybe the heaviest case; measure a mid-size app too.
- Drag and drop: desktop -> app works; hover feedback (DRAG_LOCATION before the drop) and app -> desktop drags are not done.
- X11: 150 % untried on a real 150 % desktop; a hub dialog's owner app is guessed (HubInstallDialog should name it), untried in mobile style.
- Ubuntu Touch haydn: release the camera/codec libs (av 0001-0009); X23 recheck (also its codec list with the CLI's `ro.media.xml_variant.` copy).
- videoview passes on the MacBook with APKLAYER_GPU=renderD129 (AMD LINEAR path, 2026-12-16); the test does not assert which GPU ran.
- Frame generation: first picture of a pair 13-15 ms at 1080p is GPU work (ZeroFG 6 + GL passes 3-4 + CPU 2 ms); only a cheaper flow would shrink it.
- 25 stale dbus-daemon sessions on the MacBook (owner's).
- Scoped storage: old links in the app's own data.
- Frame generation: margin fixed (late 265 to 70 per 10 s).
  UHD 630 checked: late 345 to 22 at 720p, 140 to 60 at 1080p.
  Check 120 Hz (mp100).
  First picture 13-15 ms: GPU work, see the Bugs line.
  +20 ms latency at 30 fps; APKLAYER_FRAMEGEN_LATMARGIN=0 turns it off.
- AIDA64 aborts at render scale 200 (needs the NVIDIA PC; 2026-12-16: not reproducible on UTM (aarch64, no berberis) or on the MacBook x86_64 (hello-arm64 / hello-vulkan-arm64 through berberis at render scale 200, fullscreen 6880x2880 px, 4 reopens, 2 instances in parallel, 0 ENOMEM; plain memfd RW+RX mmap pair fine with 100000 GiB reserved); open: take `strace -f -e trace=mmap,memfd_create` and /proc/<pid>/{status,limits} of AIDA64 on the NVIDIA PC at the failure).
- Minecraft crashes in Google's PairIP check.
- VP9 async decoder: open point after perf5.
- Bilibili: ijkplayer MediaFormat.getInteger NPE.
  Not reproduced: VP8/VP9/H.264 output formats have crop-*,
  stride, slice-height, color-format. Needs the app's real key.
- native-surface: one IllegalArgumentException seen, not
  reproduced in 11 + 8 sequential + 8 four-way parallel runs; the
  per-tree APKLAYER_NATIVE is not shared (tests/lib/vm.py), alone
  groups run serially. Next time: keep the app log at once.

## Checks still to run
- AV1 through VA (needs a GPU with AV1 decode: Intel Arc/Xe, RDNA2+; the MacBook UHD 630 and Navi 14 have none) or the dav1ddec GStreamer element (Ubuntu 26.04 ships none: not in plugins-bad/good/libav; only gst-plugins-rs gst-plugin-dav1d, unpackaged, needs cargo build; only aom av1dec exists, not accepted by codec.c; unverified).
- Game A/B for berberis 0304 and 0306.
- Intel Arc/Xe: LINEAR buffers, VP8 through VA.
- Scaled single layer in a real app (setFixedSize).
- fp16 filter speed on a phone GPU.
- CPU-drawn tiled windows: needs AOSP build + NVIDIA PC.
- ANGLE on an arm64 desktop with a real Vulkan driver.
- 3DMark full run through its UI.
- Frame generation fast motion in a real game.

## Input
- Wheel and stylus on real hardware.
- Non-Latin input: RTL cursor, bidi, layout hotkeys.
- text-input-v3 on GNOME, KWin, Phosh.
- Mouse capture with a real mouse.

## Packaging
- Double-click of .apk/.apks/.xapk in GNOME Files and Dolphin.
- Flatpak launcher portal dialog.
- Deb through PackageKit/pkexec: only with a polkit agent in a desktop session (headless gives "Failed to obtain authentication").
- NVIDIA sandbox broker on a real NVIDIA box.
- Release-candidate deb with the sandbox on for a day.
- JDK 25 on the phones: speed not measured.
- System-app reinstall on a runtime change (phone).

## Hardware
- NFC: PC/SC reader, neard, permission check, chooser.
- Bluetooth: pairing on real devices, PIN dialog.
- USB serial adapter.
- Push: work-runtime test app (needs the AAR), resume after suspend.
- Push: real Telegram/WhatsApp message through microG.
- Sailfish: landscape keyboard, manager text field, Bluetooth.
- Sailfish: location fix outdoors, sensors with screen off.
- Sailfish: re-run phone-test groups (phone must be unlocked).
- Ubuntu Touch: rotation, compact Install dialog, update banner.
- Halium: vendor HALs, media = device.
- Lomiri notifications: popup tap and actions.
- Lipstick notifications: swipe-away, actions, stacking.

## By eye
- Needs a person: portal file chooser and pkexec (a logged-in desktop session), Google Sign-In (a Google account), audio by ear, Maliit/Lomiri keyboard look (phones), window raise of a relaunched app (KWin without a launcher's XDG_ACTIVATION_TOKEN keeps the other window on top; click-raise needs a pointer).
- Godot 4 game (Pomodorot, arm64 on the x86_64 MacBook, 2026-12-16): Godot's runtime GLSL compile fails ("ERROR: 0:93: 'return' : type does not match" in libgodot, variant_stages empty), then a null-shader SIGSEGV in berberis (fault_addr 0x60). Not on UTM (no Vulkan presentation there). No x86_64 Godot 4 game APK on the hosts.
- NewPipe fullscreen: host side fixed (synchronous hide, CHANGELOG 2026-12-16); the player itself is untested on a fresh data home (media.ccc.de link opens no player). Probe: tests/vm/newpipe-fullscreen.sh.
- IME look: on the desktop the Android keyboard (FlorisBoard enabled) shows no window; typing reaches the field.

## Upstream sync (2026-12-27)
- Merge upstream main 2584caec (549 commits) into X11 while keeping `bridge/shell-x11`: take the runtime/host/dex2jvm/CLI/manager fixes; adapt the shared shell protocol (`HELLO` dialog package, `WINDOW_MODE` open field, `DRAG`/`PREPARE`) and shared `client.c`/`framegen` code; port render filter/frame generation afterwards; test x11-native, shell-smoke and live apps.

## X11 backend (2026-12-20)
- `bridge/shell-x11/` reuses the app<->shell socket protocol and `../shell/client.c`; XCB replaces the compositor side. Done: X windows with EWMH state (maximize/fullscreen/minimize/activate), DRI3 pixmaps + an XImage copy fallback, Present completion for buffer release and vsync (clock fallback), core keyboard (xkbcommon keysym -> Android key) and mouse, wheel, XI2 multi-touch, pen valuators, raw-motion pointer capture (X grab + XFixes cursor hide), themed cursors (xcb-cursor), text and rich clipboard (ICCCM selections with INCR, text/html, image/png, text/uri-list), Maliit IME over D-Bus (content type/hints/surrounding text, keyboard area inset), Xft.dpi scale/density, the display-composed navigation bar (inset + Back), EWMH move/resize edges, gamepads (`../shell/gamepad.c` compiled in: evdev is display-server independent), the key mapping (`../shell/keymap.c`/`keymap_edit.c` compiled in: mapped keys/buttons/sticks become fingers, mouse look, the editor's state; its overlay is not shown live on X11 since a window has no subsurface, but `keymap_dump`'s PNG export works), `--display-info`, `--compositor-gpu`, and test input (`APKLAYER_TEST_INPUT=1`).
- The render filter: `sharpen_win_x11.c` (the Wayland window glue with its wl_buffers replaced by DRI3 pixmaps presented through Present; the slot goes back on CompleteNotify), the same `sharpen*.c` set as the Wayland shell, and `sharpen_accept(NULL, 0)` (no compositor feedback: LINEAR output buffers, which DRI3 always imports).
- Frame generation: `framegen.c`/`framegen_clock.c` are shared, with the refresh callback abstracted (`fgc_cb_request`/`fgc_cb_cancel`/`fgc_commit`: a wl_callback on Wayland in `framecb.c`, a timer on the refresh grid on X11 in `framecb_x11.c`, run by the main loop).
- Checked on the owner's real XLibre Xorg + i3 session (2026-12-20): the shell opens with DRI3, Present (its CompleteNotify arrives as an XGE event, Present's events have no core event base: `present complete serial N` in the log), SHM and RandR; `Xft.dpi: 192` read as `UI scale 200%`, density 320; `tests/x11/shell-smoke.py` with `SHELL_SMOKE_USE_DISPLAY=1` passes, and found a real bug: libxcb closes the fds a DRI3 request sends, so the caller's fds must be duped (`import_dri3`) or the copy fallback and the render filter's import got dead descriptors. A memfd is not a GPU buffer, so DRI3 itself refused it there (the copy fallback showed the frame).
- The navigation bar: `nav.c` draws it (navbar_draw.c, shared with navbar.c) into a memfd and sends MSG_NAVBAR_PIXELS to the display owner; a press in the strip redraws with the ripple and a release over it is Back. Checked by the smoke test (pixels received with the fd, redraw on press, Back on release).
- A real GPU dmabuf through DRI3 (tests/x11/gbm-frame.c: a GBM buffer from renderD128): checked on the owner's session with the plain path (DRI3 import, Present completion, buffer release), the filter (EGL on renderD128, FSR 200x150 -> 629x735, output presented through DRI3) and frame generation ("frame generation on (at least x2, evenly paced, drawn ahead)").
- The keymap editor's live overlay: an override-redirect X window over the app window (`keymap_overlay_x11.c`), its input shape empty (XShape) so input reaches the app, its bounding shape from the drawing's alpha (visible with or without a compositor), an ARGB visual where the server takes one, drawn by the editor's cairo code and followed on configure events. The smoke test checks it maps with Ctrl+F8, TEST_OVERLAY writes the PNG, and Ctrl+F8 again unmaps it.
- The IME: Maliit's D-Bus protocol, ibus (`ibus.c`) and fcitx5 (`fcitx.c`): the desktop's input methods on X11 as text-input-v3 is on Wayland, tried in that order with Maliit as the fallback. ibus: the org.freedesktop.IBus input context - FocusIn/Out, content type, surrounding text, sync ProcessKeyEvent, CommitText/UpdatePreeditText/DeleteSurroundingText/ForwardKeyEvent back to the app; the daemon is reached at its own address ($IBUS_ADDRESS, else the registry file under the config dir), not the session bus. fcitx5: org.fcitx.Fcitx5 over the session bus, its `InputMethod1`/`InputContext1` D-Bus frontend (/org/freedesktop/portal/inputmethod, /org/freedesktop/portal/inputcontext/N) - FocusIn/Out, capability flags, surrounding text, sync ProcessKeyEvent, CommitString/UpdateFormattedPreedit/DeleteSurroundingText/ForwardKey back to the app. Checked against a mock ibus service (tests/x11/ibus-mock.py), ibus-daemon + anthy (tests/x11/ibus-real.py) and fcitx5 + anthy (tests/x11/fcitx-real.py): preedit あ and Return's commit あ reach the app, under dbus-run-session on Xvfb.
- Halium gralloc without android_wlegl: `present.c`'s `window_gralloc_frame` takes the app's native-handle frames (GRALLOC_FRAME: fds plus w/h/pixel stride/Android format) and imports them like dmabufs - Android format to DRM fourcc, pixel stride to bytes, the first fd as the plane - through DRI3 (or the mmap/XImage copy where DRI3 is absent), with the same slots, render filter and MSG_DMABUF_RELEASE as dmabuf frames. Checked with tests/x11/gralloc-frame.py (a real GBM dmabuf sent as a native handle): imported, presented and released on Xvfb (copy fallback, pixmap 2097192) and on the owner's session (DRI3, pixmap 25165864).
- Remaining: multi-plane YUV gralloc handles. Their plane strides/offsets live in the handle's vendor-private ints; the Wayland compositor decodes them with the device's gralloc HAL (`android_wlegl` forwards the same ints+fds). On X11 they must come from the app side (the graphics HAL's gralloc mapper, e.g. lock_ycbcr, sent as the existing DMABUF_FRAME planes: fourcc, modifier, 4 strides/offsets) or from libhybris gralloc linked into the shell. Needs a Halium device (the Volla X23/Quintus); a stock Android phone (e.g. the Moto G06) cannot run apklayer at all. Owner accepted leaving this hardware-blocked item as is without a Halium device (2026-12-22).
- The manager needs nothing (Slint's winit backend is an X11 client; `wlshell.cpp` is Sailfish-only). Flatpak: `--socket=x11` added.
- Native shell (`bridge/shell-x11`): the 2026-12-22 review gaps are implemented (CHANGELOG 2026-12-22): window identity (label title, WM_CLASS package, `_NET_WM_ICON`), splash logo before the first frame, rich clipboard desktop->app (TARGETS, text/html, image/png, text/uri-list, `MSG_CLIPBOARD_RICH`) and PRIMARY fallback, XDND drops -> `MSG_DROP`, per-window monitor output/density and per-monitor scale (RandR 1.5 monitors; `~/.config/apklayer/x11-monitors.conf` `<name>=<percent>`, `*` default, or `APKLAYER_X11_MONITOR_SCALE`; else `Xft.dpi`), mobile auto style and orientation turn, rebuffer in place, work-area initial fit, and `TEST_LAYOUT/WHEEL/PEN/SCALE/OUTPUT/SUSPEND`; group `x11-native` runs tests/x11/native.py.

## x86_64 (2026-12-15)
- arm32 apps on x86_64 (docs/ARM32.md): JNI, GL, Vulkan, sound, codec, camera, touch, keyboard and Back work (group arm32-input, Intel and AMD), NativeActivity and host name lookup too (runtime 0.5.19, in the prebuilts, not released yet: 0.5.18 lacks them); open: gamepads, large video.
- Two builds on one machine delete each other's AOT cache, and it is not made again (CHANGELOG 2026-12-15).
- Manager: phone click and screenshot of the paged manager (screen locked); cards taller than a landscape phone still scroll; 3840x2160 not shot.
