project('urn', ['c', 'cpp'],
  version : '0.1.0',
  license : 'MIT',
  default_options : [
    'c_std=c17',
    'cpp_std=c++20',
    'warning_level=2',
    'b_ndebug=if-release',
  ]
)

cpp = meson.get_compiler('cpp')
host_cpu = host_machine.cpu_family()

add_project_arguments(
  '-Wno-unused-parameter',
  language : ['c', 'cpp']
)

if host_cpu == 'x86_64'
  add_project_arguments('-DURN_HOST_X86_64=1', language : ['c', 'cpp'])
elif host_cpu == 'aarch64'
  add_project_arguments('-DURN_HOST_ARM64=1', language : ['c', 'cpp'])
endif

cpu_backend_opt = get_option('cpu_backend')
use_fex_backend = (cpu_backend_opt == 'fex') or (cpu_backend_opt == 'auto' and host_cpu == 'aarch64')
is_android = host_machine.system() == 'android'
fex_deps = []
fex_inc = []
android_deps = []
if use_fex_backend
  add_project_arguments('-DURN_WITH_FEX=1', '-DURN_FORCE_FEX_BACKEND=1', '-DFEX_DISABLE_TELEMETRY=1', language : ['c', 'cpp'])
  fex_inc = include_directories(
    get_option('fex_prefix') + '/include',
    'third_party/FEX/FEXCore/include',
    'third_party/FEX/External/fmt/include',
    'third_party/FEX/External/unordered_dense/include',
  )
  fex_lib_dir = join_paths(meson.project_source_root(), get_option('fex_prefix'), 'lib')
  fex_deps += [
    cpp.find_library('FEXCore',       dirs : [fex_lib_dir], required : true),
    cpp.find_library('FEXCore_Base',  dirs : [fex_lib_dir], required : true),
    cpp.find_library('fmt',           dirs : [fex_lib_dir], required : true),
    cpp.find_library('xxhash',        dirs : [fex_lib_dir], required : true),
    cpp.find_library('softfloat_3e',  dirs : [fex_lib_dir], required : true),
    cpp.find_library('cephes_128bit', dirs : [fex_lib_dir], required : true),
  ]
endif
if is_android
  android_deps += [
    cpp.find_library('log', required : true),
    cpp.find_library('z',   required : true),
    cpp.find_library('m',   required : true),
  ]
endif

redist_deps = []
if not is_android
  curl_dep = dependency('libcurl', required : false)
  zip_dep  = dependency('libzip',  required : false)
  if curl_dep.found() and zip_dep.found()
    add_project_arguments('-DURN_WITH_REDIST_DOWNLOAD=1', language : ['c', 'cpp'])
    redist_deps += [curl_dep, zip_dep]
  endif
endif

threads_dep = dependency('threads')
dl_dep = cpp.find_library('dl', required : false)
vulkan_dep = dependency('vulkan', required : false)
crypto_dep = dependency('libcrypto', required : true)
freetype_dep = dependency('freetype2', required : true)
cairo_dep = dependency('cairo', required : true)
avformat_dep   = dependency('libavformat',   required : true)
avcodec_dep    = dependency('libavcodec',    required : true)
swscale_dep    = dependency('libswscale',    required : true)
swresample_dep = dependency('libswresample', required : true)
avutil_dep     = dependency('libavutil',     required : true)
ffmpeg_deps = [avformat_dep, avcodec_dep, swscale_dep, swresample_dep, avutil_dep]

sdl3_dep = dependency('', required : false)
if get_option('use_system_sdl3')
  sdl3_dep = dependency('sdl3', required : false)
endif
if not sdl3_dep.found()
  cmake = import('cmake')
  sdl_opts = cmake.subproject_options()
  sdl_opts.add_cmake_defines({
    'SDL_SHARED': true,
    'SDL_STATIC': false,
    'SDL_TEST_LIBRARY': false,
  })
  sdl_sub = cmake.subproject('SDL', options : sdl_opts)
  sdl3_dep = sdl_sub.dependency('SDL3-shared')
endif

if is_android
  urn_inc = include_directories('src', 'out/android-arm64/include/dxvk')
else
  urn_inc = include_directories('src', 'out/dxvk-native/include/dxvk')
endif

urn_core_sources = files(
  # Host Core: Common, CPU Backend, PE Loader, Runtime, Kernel, WM, Input, VFS
  'src/common/crash_report.cpp',
  'src/common/log.cpp',
  'src/common/perf_stats.cpp',
  'src/common/utf.cpp',
  'src/cpu/native_x86_64_backend.cpp',
  'src/cpu/fex_arm64_backend.cpp',
  'src/cpu/win32_ctx.cpp',
  'src/cpu/win32_thunk.cpp',
  'src/cpu/win32_seh.cpp',
  'src/cpu/win64_ctx.cpp',
  'src/cpu/win64_seh.cpp',
  'src/pe/pe_image.cpp',
  'src/pe/pe_loader.cpp',
  'src/runtime/runtime.cpp',
  'src/runtime/lowmem32.cpp',
  'src/runtime/wow32_bridge.cpp',
  'src/kernel/object_table.cpp',
  'src/kernel/thread_mgr.cpp',
  'src/wm/window_mgr.cpp',
  'src/wm/msg_queue.cpp',
  'src/wm/sdl_pump.cpp',
  'src/wm/display_clip_dlg.cpp',
  'src/wm/sdl_icon_cursor.cpp',
  'src/input/input_core.cpp',
  'src/input/touch_input.cpp',
  'src/vfs/vfs.cpp',
  'src/vfs/font_alias.cpp',

  # Host Media & GPU Engines (+ Auto-Generated COM Vtables)
  'src/audio/wasapi_sdl.cpp',
  'src/audio/dsound_sdl.cpp',
  'src/audio/xaudio2_sdl.cpp',
  'src/audio/winmm_sdl.cpp',
  'src/audio/msacm_ffmpeg.cpp',
  'src/video/mf_attrs.cpp',
  'src/video/mf_reader.cpp',
  'src/video/dshow_ffmpeg.cpp',
  'src/video/wow32_mf.cpp',
  'src/gpu/dxvk_bridge.cpp',
  'src/gpu/dxvk_capture.cpp',
  'src/gpu/wow32_d2d1.cpp',
  'src/gpu/wow32_d2d1_dxgi.cpp',
  'src/gpu/wow32_ddraw7.cpp',
  'src/gpu/dxvk_d3d9_bridge.cpp',
  'src/gpu/dxvk_d3d9_resources.cpp',
  'src/gpu/d3dx9_math.cpp',
  'src/generated/dxvk_vtables_gen.cpp',

  # Thin PE64 & PE32 Windows DLL / COM Surfaces (grouped by DLL domain)
  'src/dlls/register_all.cpp',
  'src/dlls/ntdll/ntdll_fs.cpp',
  'src/dlls/ntdll/wow32_ntdll.cpp',
  'src/dlls/kernel32/k32_mem.cpp',
  'src/dlls/kernel32/k32_tls.cpp',
  'src/dlls/kernel32/k32_cs_srw.cpp',
  'src/dlls/kernel32/k32_sync.cpp',
  'src/dlls/kernel32/k32_proc.cpp',
  'src/dlls/kernel32/k32_str.cpp',
  'src/dlls/kernel32/k32_file.cpp',
  'src/dlls/kernel32/k32_fs_extra.cpp',
  'src/dlls/kernel32/k32_gc_ctx.cpp',
  'src/dlls/kernel32/k32_sys.cpp',
  'src/dlls/kernel32/k32_extra.cpp',
  'src/dlls/kernel32/wow32_k32.cpp',
  'src/dlls/kernel32/wow32_k32_fs.cpp',
  'src/dlls/kernel32/wow32_k32_proc_env.cpp',
  'src/dlls/kernel32/wow32_k32_str_nls.cpp',
  'src/dlls/advapi_crypt/advapi32_reg.cpp',
  'src/dlls/advapi_crypt/wow32_advapi32.cpp',
  'src/dlls/advapi_crypt/crypt32_openssl.cpp',
  'src/dlls/user32/user32_win.cpp',
  'src/dlls/user32/user32_input.cpp',
  'src/dlls/user32/user32_extra.cpp',
  'src/dlls/user32/wow32_user32.cpp',
  'src/dlls/user32/wow32_user32_rect_menu.cpp',
  'src/dlls/user32/wow32_user32_ansi.cpp',
  'src/dlls/user32/wow32_user32_extra.cpp',
  'src/dlls/gdi32/wgl_opengl.cpp',
  'src/dlls/gdi32/wow32_gdi32.cpp',
  'src/dlls/gdi32/wow32_gdi32_font.cpp',
  'src/dlls/gdi32/wow32_gdi32_draw.cpp',
  'src/dlls/gdiplus/wow32_gdiplus.cpp',
  'src/dlls/gdiplus/wow32_gdiplus_paths.cpp',
  'src/dlls/gdiplus/wow32_gdiplus_brushes.cpp',
  'src/dlls/gdiplus/wow32_gdiplus_text_img.cpp',
  'src/dlls/input/dinput8.cpp',
  'src/dlls/input/xinput_sdl.cpp',
  'src/dlls/input/hid_setupapi.cpp',
  'src/dlls/shell_ole/shell_ole.cpp',
  'src/dlls/shell_ole/oleaut_com.cpp',
  'src/dlls/shell_ole/wow32_ole.cpp',
  'src/dlls/shell_ole/wow32_shell_comdlg.cpp',
  'src/dlls/net/ws2_net.cpp',
  'src/dlls/net/wow32_ws2.cpp',
  'src/dlls/net/iphlpapi_posix.cpp',
  'src/dlls/net/net_extra.cpp',
  'src/dlls/sys/version_dbghelp.cpp',
  'src/dlls/sys/wow32_msvcrt.cpp',
  'src/dlls/steam/steam_condenser.cpp',
  'src/dlls/steam/steam_interfaces.cpp',

  # App, Redist & Self-Test Suites
  'src/redist/redist_manager.cpp',
  'src/tools/self_test.cpp',
  'src/tools/selftest_pe64.cpp',
  'src/tools/selftest_pe32.cpp',
  'src/tools/tas_driver.cpp',
)

urn_core_lib = static_library('urn_core',
  urn_core_sources,
  include_directories : [urn_inc, fex_inc],
  dependencies : [threads_dep, dl_dep, crypto_dep, freetype_dep, cairo_dep, sdl3_dep] + ffmpeg_deps + fex_deps + android_deps + redist_deps,
)

urn_core_dep = declare_dependency(
  link_with : urn_core_lib,
  include_directories : [urn_inc, fex_inc],
  dependencies : [threads_dep, dl_dep, crypto_dep, freetype_dep, cairo_dep, sdl3_dep] + ffmpeg_deps + fex_deps + android_deps + redist_deps,
)

if is_android
  shared_library('urn_android',
    'src/android/urn_android_jni.cpp',
    'src/scanner/game_scanner.cpp',
    dependencies : [urn_core_dep],
    link_args : ['-Wl,-Bsymbolic'],
    install : false,
  )
endif

if get_option('build_tools')
  executable('urn-inspect',
    'src/tools/urn_inspect.cpp',
    'src/scanner/game_scanner.cpp',
    dependencies : [urn_core_dep],
    install : true,
  )
  executable('urn-run',
    'src/tools/urn_run.cpp',
    dependencies : [urn_core_dep],
    install : true,
  )
endif
