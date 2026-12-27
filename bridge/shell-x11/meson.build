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
  dependency('xcb-shape'),
  dependency('xcb-xkb'),
  dependency('xkbcommon'),
  dependency('xkbcommon-x11'),
  dependency('gio-2.0'),
]
x11_deps += [dependency('threads'), meson.get_compiler('c').find_library('m')]
if x11_deps[0].found() and x11_deps[1].found() and x11_deps[2].found() and x11_deps[3].found()
  x11_args = ['-DAPKLAYER_SHELL_X11', '-Werror=implicit-function-declaration']
  xcb_cursor_dep = dependency('xcb-cursor', required: false)
  if xcb_cursor_dep.found()
    x11_args += '-DHAVE_XCB_CURSOR'
    x11_deps += xcb_cursor_dep
  endif
  x11_src = ['main.c', 'window.c', 'present.c', 'input.c', 'keyboard.c', 'xi2.c', 'ime.c', 'ibus.c', 'fcitx.c', 'vsync.c', 'clipboard.c', 'clipboard_in.c', 'cursor.c', 'nav.c',
             'keymap_overlay_x11.c', 'testinput.c', 'stubs.c', 'dnd.c', 'dragicon_x11.c', 'splash_x11.c', 'monitors.c', 'identity.c',
             '../shell/client.c', '../shell/gamepad.c', '../shell/keymap.c', '../shell/keymap_edit.c', '../shell/perf.c', '../shell/appinfo.c',
             '../shell/navbar_draw.c']
  x11_deps += [dependency('cairo')]
  # The render filter, as bridge/shell builds it: EGL, GBM and GLES for the pass; Vulkan headers for ZeroFG (frame
  # generation's engine, which the pass shares through HAVE_SHARPEN_ZFG). Without the first three, the shell falls
  # back to showing the app's buffers (sharpen_win_x11.c's #else stubs).
  egl_dep = dependency('egl', required: false)
  gbm_dep = dependency('gbm', required: false)
  gles_dep = dependency('glesv2', required: false)
  if egl_dep.found() and gbm_dep.found() and gles_dep.found()
    x11_src += ['sharpen_win_x11.c', 'framecb_x11.c', '../shell/sharpen.c', '../shell/sharpen_fg.c', '../shell/sharpen_smaa.c',
                '../shell/sharpen_cmaa.c', '../shell/sharpen_temporal.c', '../shell/sharpen_nn.c', '../shell/sharpen_flow.c',
                '../shell/sharpen_obj.c', '../shell/sharpen_gputime.c', '../shell/sharpen_still.c', '../shell/sharpen_ahead.c',
                '../shell/sharpen_stand.c', '../shell/sharpen_reset.c', '../shell/framegen.c', '../shell/framegen_clock.c']
    x11_deps += [egl_dep, gbm_dep, gles_dep]
    x11_args += '-DHAVE_SHARPEN'
    vk_inc = []
    vk_dep = dependency('vulkan', required: false)
    if vk_dep.found()
      vk_inc = [vk_dep.partial_dependency(includes: true, compile_args: true)]
    elif prebuilts != '' and fs.exists(prebuilts / 'common/gfxstream/third_party/vulkan/include/vulkan/vulkan.h')
      vk_inc = [declare_dependency(include_directories: include_directories(prebuilts / 'common/gfxstream/third_party/vulkan/include', is_system: true))]
    endif
    if vk_inc.length() > 0
      x11_deps += vk_inc + [meson.get_compiler('c').find_library('dl', required: false)]
      x11_src += ['../shell/sharpen_zfg.cc', '../shell/zerofg/src/zerofg.cc', '../shell/zerofg/src/df/df_context.cc',
                  '../shell/zerofg/src/rc7/rc7_context.cc', '../shell/zerofg/src/hud/hud_layer.cc']
      x11_deps += [declare_dependency(include_directories: include_directories('../shell/zerofg/include', '../shell/zerofg/src', '../shell/zerofg/shaders/prebuilt/rc3'))]
      x11_args += '-DHAVE_SHARPEN_ZFG'
    endif
  endif
  executable('apklayer-shell-x11', x11_src,
    include_directories: include_directories('.', '../shell'),
    dependencies: x11_deps,
    c_args: x11_args,
    override_options: ['cpp_std=c++20'],
    install: true, install_dir: pkg_lib / 'bridge/shell')
endif
