# X11 backend for apklayer-shell. It speaks the same app<->shell socket protocol as
# bridge/shell, but drives X windows (XCB/DRI3/Present) instead of Wayland. Built
# alongside the Wayland shell; the CLI picks one by XDG_SESSION_TYPE.
x11_deps = [
  dependency('xcb'),
  dependency('xcb-image'),
  dependency('xcb-icccm'),
  dependency('xcb-keysyms'),
  dependency('xcb-dri3'),
  dependency('xcb-present'),
  dependency('xcb-randr'),
  dependency('xcb-shm'),
  dependency('xcb-xfixes'),
  dependency('xcb-xinput'),
  dependency('xcb-cursor', required: false),
  dependency('xkbcommon'),
  dependency('gio-2.0'),
]
x11_deps += [dependency('threads'), meson.get_compiler('c').find_library('m')]
if x11_deps[0].found() and x11_deps[1].found() and x11_deps[2].found() and x11_deps[3].found()
  x11_args = ['-DAPKLAYER_SHELL_X11', '-Werror=implicit-function-declaration']
  if dependency('xcb-cursor', required: false).found()
    x11_args += '-DHAVE_XCB_CURSOR'
  endif
  executable('apklayer-shell-x11',
    ['main.c', 'window.c', 'present.c', 'input.c', 'xi2.c', 'ime.c', 'vsync.c', 'clipboard.c', 'cursor.c',
     'keymap_overlay_x11.c', 'testinput.c', 'stubs.c',
     '../shell/client.c', '../shell/gamepad.c', '../shell/keymap.c', '../shell/keymap_edit.c'],
    include_directories: include_directories('.', '../shell'),
    dependencies: x11_deps,
    c_args: x11_args,
    install: true, install_dir: pkg_lib / 'bridge/shell')
endif
