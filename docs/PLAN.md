# apklayer: open work

Short lines only (rule: `CLAUDE.md`). Old details: `docs/history/`.
Parked: `docs/NOTPLAN.md`, `docs/ART-DEFERRED.md`.

## Rules
- Releases only on GitHub.
- No per-app hacks.
- Hardware only through Android's own interfaces.
- Replace a mapped library with a temp file and `mv`, never `cp`.
- No cached app processes. Always-on only for push.
- A background start (boot receiver, job) at the moment an app's window starts gives the app a second main process.

## Performance backlog (2026-12-27)
- X11 CPU presentation: `present.c:copy_dmabuf` and `shm_show` malloc a full frame and send it over the X11 socket with `xcb_image_put` (`have_shm` is probed, `w->shm_seg` unused); upstream Mesa WSI/Pixelflow reuse one MIT-SHM `memfd` + `xcb_shm_put_image` segment (~2-2.5x faster, no per-frame malloc).
- X11 damage: `present.c:140` drops damage and passes `XCB_NONE` for Present's valid/update areas; picom passes an XFixes region so the compositor only recomposes damaged rects.
- `sharpen.c`: `LOCKED` unbinds/rebinds the EGL context on every public call even on one thread; `glGetUniformLocation` is called 4x per frame instead of cached at program build.
- `bridge/shell-x11/input.c`: no pointer coalescing (`MotionNotify` sends `MSG_INPUT` each); `bridge/shell/pointer.c` already has `APKLAYER_POINTER_COALESCE` for Wayland.
- `ShellClient.java`: `readLoop` allocates a `ByteBuffer` per shell message and `send` per vsync/input; reuse direct buffers.
- `readback.c:553`, `map.c:153`: full-frame `malloc` per CPU lock; reuse cached scratch buffers (uploads already do).

## Droidian
- Vendor codec service can deadlock and needs a reboot.
- `APKLAYER_AOT=off` crashed in libjvm once; not reproduced since.
- First response to a touch is about 85 ms (UBports 31 ms).

## Bugs
- `apklayer setup --bundle <file>` without `--update` silently keeps the installed runtime.
- Ubuntu Touch WhatsApp (#26): media download, logged-out screen and first-sync hang not explained; OMX allocator and microphone grant fixes not checked on a phone.
- Ubuntu Touch: apklayer's window can stay frozen after switching away during setup, until Lomiri restarts (#18).
- Ubuntu Touch: Lomiri has no window raise; Back to the caller's window is untested there.
- Droidian: no real sensors when sensorfwd does not answer (seen beside Waydroid's sensor service); apklayer uses the fake ones.
- X11: PRIMARY not bridged (no middle-click paste into or out of apps).
- UT: slow cold start, F-Droid stalls, a few late scroll frames.
- UT: SurfaceFlinger composites every frame; no HWUI frame metrics.
- Video encoding is software only (needs an Android-side build; the server is in the owner's use).
- AIDA64 aborts at render scale 200 (NVIDIA PC).
- Minecraft: crashes in PairIP check.
- Bilibili: MediaFormat crash (needs a real key).
- Scoped storage: a later run follows a link to `Android/data` itself made in the app's own data.
- Frame generation: about 3 ms of latency at 60 Hz on top of the one frame it holds (12 ms on a shared GPU).
- Frame generation: with an empty shader cache, a new window has none for its first 3 s or more (the render filter alone works; that part is NVIDIA only).
- Frame generation: fast-turning swords, thin and small things still double or vanish at times; a menu without a border can tear.
- Frame generation on NVIDIA: no in-between pictures behind a game whose frame is one long draw, or one long pass without ANGLE; the 32-bit ANGLE 0009 to be run in an app.
- Frame generation: a game of about 40 fps that fills the GPU in one submission a frame on 60 Hz often stays about 100 ms old.
- Frame generation: on a full GPU a 144 or 180 Hz display misses part of its pictures behind a slow or Vulkan game (check with a real game).
- Frame generation on integrated GPUs: a translucent HUD still smears in part; cost not measured on one.
- GPU reset, hang or lost device: noticing and recovery never seen with a real one.
- AMD integrated, full GPU: frame generation in an app is old and makes no pictures in between; `APKLAYER_FRAME_PACE=1` does not help there (SurfaceFlinger's copy waits behind the game); a full load can reset the compute ring.
- GLES apps without ANGLE (AMD, Intel): a game that fills the GPU kept its window empty; fixed, to be run on Intel and arm64.
- cage: it ignores window geometry, so our title bar is off the screen (workaround: fullscreen).
- Video with ANGLE on NVIDIA: fixed, to be run on arm64.
- arm32 on x86_64: gamepads, large video.
- Clipboard: no paste in manager on Lomiri; UT copies HTML/images as text.
- Android Auto: wired rerun, usb-moded handover, fastboot resets, wireless.
- Build server: stale `vendor/apklayer/.find-ignore`; builds use the partial copy `vendor/apklayer-wgpu` (owner's to remove).

## Checks still to run
- AV1 through VA; Intel Arc/Xe buffers and VP8.
- Game A/B for berberis 0304 and 0306.
- CPU-drawn tiled windows (NVIDIA PC).
- 3DMark through its UI; frame generation in a real game, over 60 Hz, on GNOME and wlroots, on AMD and Intel.
- Scaled single layer; fp16 filter speed on a phone.
- videoview: assert which GPU ran.
- X23 recheck (codec list too); Lipstick with the new vsync source.
- MacBook: 25 stale dbus sessions (owner's).
- Input: real stylus; RTL and layouts; text-input-v3 and mouse capture on KWin, Phosh.
- Packaging: Flatpak portal, deb via pkexec, NVIDIA sandbox, a day with the sandbox, JDK 25 speed on phones, system-app reinstall.
- Hardware: NFC, Bluetooth pairing, USB serial, push.
- Phones: Sailfish (keyboard, Bluetooth, location, tests), UT (rotation, dialogs), Halium HALs, notifications.
- By a person: file chooser, pkexec, Google sign-in, audio by ear, keyboard look, window raise on KWin.

## Upstream sync (2026-12-27)
- Merged upstream main 2584caec into X11 while keeping `bridge/shell-x11`; runtime/host/dex2jvm/CLI/manager fixes, shared client/framegen/render-filter and native X11 CLI selection adapted; x11-native, shell-smoke and live UiBench launch pass. Done after the merge: app->desktop drag and `MSG_DRAG` hover (native X11 XDND source + destination, `MSG_DRAG_ICON`), window-open `WO_*` behaviour (EWMH state before map, `keep_fullscreen`, game mode, `_NET_WM_STATE` tracking), `MSG_PREPARE` (ahead render-filter build and adoption on X11), live GPU check of SGSR 1 and frame generation on X11, and the local prebuilts updated to 48590d32 (runtime 0.5.28). Upstream sync complete.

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
- Native shell (`bridge/shell-x11`): the 2026-12-22 review gaps are implemented (CHANGELOG 2026-12-22): window identity (label title, WM_CLASS package, `_NET_WM_ICON`), splash logo before the first frame, rich clipboard desktop->app (TARGETS, text/html, image/png, text/uri-list, `MSG_CLIPBOARD_RICH`) and PRIMARY fallback, XDND drops -> `MSG_DROP`, per-window monitor output/density and per-monitor scale (RandR 1.5 monitors; `~/.config/apklayer/x11-monitors.conf` `<name>=<percent>`, `*` default, or `APKLAYER_X11_MONITOR_SCALE`; else `Xft.dpi`), mobile auto style and orientation turn, rebuffer in place, work-area initial fit, and `TEST_LAYOUT/WHEEL/PEN/SCALE/OUTPUT/SUSPEND`.
- Drag across the desktop on X11 (2026-12-27): desktop XDND drags over app windows send `MSG_DRAG` hover positions/MIME and `MSG_DROP`; an app's `MSG_DRAG_ICON`/`MSG_DRAG_OUT` becomes an XDND source to desktop targets (Enter/Position/Status/Drop/Finished, XdndSelection text/HTML/image/uri-list with correct INCR, drag shadow as an input-transparent override-redirect window following the pointer); leaving a target cancels with XdndLeave. Checked by tests/x11/native.py with tests/x11/xdnddest.c (files, inline text, image/HTML rich, leave-cancel, icon position, INCR 300 KB image); shell-smoke and gralloc-frame pass.
- Window-open `WO_*` on X11 (2026-12-27): `MSG_WINDOW_MODE`'s fourth word sets EWMH `_NET_WM_STATE` before the map and again right after (`WO_NORMAL`, `WO_MAXIMIZED`, `WO_FULLSCREEN`, `WO_AUTO`: maximized on x86 or a touchscreen, dialogs keep their own size; game mode overrides). The post-map request is for WMs that only manage mapped windows (mwm); mwm is a tiling WM and has no maximized state, but does honour fullscreen. `_NET_WM_STATE` is watched, so a desktop leaving fullscreen (or F11) clears `keep_fullscreen` and restores the app's own fullscreen control. Checked by tests/x11/native.py with tests/x11/wmspy.c and on the live mwm session (fullscreen).
- `MSG_PREPARE` on X11 (2026-12-27): `sharpen_win_ahead` prepares the render filter and frame generation on the shared worker (`sharpen_ahead.c`) using the compositor's render node (`APKLAYER_COMPOSITOR_GPU`, else the first `/dev/dri/renderD*`), wakes the main loop for the first GL context, and the first filtered window adopts the prepared instance instead of rebuilding it. Checked by tests/x11/native.py (neural on/off) and live on the owner's Xorg/mwm session (GBM frame: prepared instance adopted, SGSR 1 filtered output through DRI3).
- Live GPU check (2026-12-27): `tests/x11/gpu-filter.py --use-display` (3 runs on Xorg/mwm, renderD128 / AMD Vangoogh): MSG_PREPARE builds the pass ahead, the window adopts it, SGSR 1 filters a 200x150 GBM buffer to 320x240 with buffers released, and frame generation runs at least x2 evenly paced and drawn ahead with slots released; `tests/x11/gralloc-frame.py --use-display` also passes. `gbm-frame.c` now rotates four buffer indices so frame generation has distinct frames to hold and release.

## x86_64 (2026-12-15)
- arm32 apps on x86_64 (docs/ARM32.md): JNI, GL, Vulkan, sound, codec, camera, touch, keyboard and Back work (group arm32-input, Intel and AMD), NativeActivity and host name lookup too (runtime 0.5.19, in the prebuilts, not released yet: 0.5.18 lacks them); open: gamepads, large video.
- Two builds on one machine delete each other's AOT cache, and it is not made again (CHANGELOG 2026-12-15).
- Manager: phone click and screenshot of the paged manager (screen locked); cards taller than a landscape phone still scroll; 3840x2160 not shot.
