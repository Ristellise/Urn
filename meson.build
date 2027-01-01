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
add_project_arguments(
  '-Wno-extern-c-compat',
  language : ['cpp']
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
    cpp.find_library('log',    required : true),
    cpp.find_library('z',      required : true),
    cpp.find_library('m',      required : true),
    cpp.find_library('GLESv3', required : true),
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

fs = import('fs')
threads_dep = dependency('threads')
dl_dep = cpp.find_library('dl', required : false)
vulkan_dep = dependency('vulkan', required : false)
crypto_dep = dependency('libcrypto', required : true)
freetype_dep = dependency('freetype2', required : true)
qjs_inc = []
if not is_android
  qjs_dep = dependency('quickjs-ng', required : false)
  if not qjs_dep.found()
    qjs_dep = cpp.find_library('qjs', required : false)
  endif
  if qjs_dep.found()
    if cpp.has_header('quickjs.h')
      add_project_arguments('-DURN_WITH_QUICKJS=1', language : ['c', 'cpp'])
      redist_deps += [qjs_dep]
    elif fs.is_dir('/usr/include/qjs') and cpp.has_header('quickjs.h', args : ['-I/usr/include/qjs'])
      add_project_arguments('-DURN_WITH_QUICKJS=1', language : ['c', 'cpp'])
      qjs_inc = include_directories('/usr/include/qjs')
      redist_deps += [qjs_dep]
    elif fs.is_dir('/usr/include/quickjs') and cpp.has_header('quickjs.h', args : ['-I/usr/include/quickjs'])
      add_project_arguments('-DURN_WITH_QUICKJS=1', language : ['c', 'cpp'])
      qjs_inc = include_directories('/usr/include/quickjs')
      redist_deps += [qjs_dep]
    endif
  endif
endif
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

faudio_sources = files(
  'third_party/FAudio/src/F3DAudio.c',
  'third_party/FAudio/src/FACT.c',
  'third_party/FAudio/src/FACT3D.c',
  'third_party/FAudio/src/FACT_internal.c',
  'third_party/FAudio/src/FAPOBase.c',
  'third_party/FAudio/src/FAPOFX.c',
  'third_party/FAudio/src/FAPOFX_echo.c',
  'third_party/FAudio/src/FAPOFX_eq.c',
  'third_party/FAudio/src/FAPOFX_masteringlimiter.c',
  'third_party/FAudio/src/FAPOFX_reverb.c',
  'third_party/FAudio/src/FAudio.c',
  'third_party/FAudio/src/FAudioFX_collector.c',
  'third_party/FAudio/src/FAudioFX_reverb.c',
  'third_party/FAudio/src/FAudioFX_volumemeter.c',
  'third_party/FAudio/src/FAudio_internal.c',
  'third_party/FAudio/src/FAudio_internal_simd.c',
  'third_party/FAudio/src/FAudio_operationset.c',
  'third_party/FAudio/src/FAudio_platform_sdl3.c',
)
faudio_inc = include_directories('third_party/FAudio/include', 'third_party/FAudio/src')
faudio_lib = static_library('faudio',
  faudio_sources,
  include_directories : faudio_inc,
  c_args : ['-std=c99', '-DFAUDIO_SDL3_PLATFORM=1', '-DFAUDIO_DISABLE_DEBUGCONFIGURATION=1',
            '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-unused-function',
            '-Wno-unused-variable', '-Wno-unused-but-set-variable', '-Wno-pointer-sign'],
  dependencies : [sdl3_dep, threads_dep],
)
faudio_dep = declare_dependency(
  link_with : faudio_lib,
  include_directories : include_directories('third_party/FAudio/include'),
)

if is_android
  if host_cpu == 'x86_64'
    urn_inc = include_directories('src', 'out/android-x86_64/include/dxvk')
  else
    urn_inc = include_directories('src', 'out/android-arm64/include/dxvk')
  endif
else
  urn_inc = include_directories('src', 'out/dxvk-native/include/dxvk')
endif

urn_core_sources = files(
  # Host Core: Common, CPU Backend, PE Loader, Runtime, Kernel, WM, Input, VFS
  'src/common/crash_report.cpp',
  'src/common/log.cpp',
  'src/common/mem_debug.cpp',
  'src/common/perf_stats.cpp',
  'src/common/utf.cpp',
  'src/cpu/native_x86_64_backend.cpp',
  'src/cpu/fex_arm64_backend.cpp',
  'src/cpu/win32_ctx.cpp',
  'src/cpu/win32_thunk.cpp',
  'src/cpu/win32_seh.cpp',
  'src/cpu/win64_ctx.cpp',
  'src/cpu/win64_seh.cpp',
  'src/cpu/x86_fast_stubs.cpp',
  'src/pe/pe_image.cpp',
  'src/pe/pe_loader.cpp',
  'src/runtime/runtime.cpp',
  'src/runtime/lowmem32.cpp',
  'src/runtime/wow32_bridge.cpp',
  'src/ashes/kernel/object_table.cpp',
  'src/ashes/kernel/thread_mgr.cpp',
  'src/ashes/kernel/vm_heap.cpp',
  'src/ashes/kernel/tls_fls.cpp',
  'src/ashes/kernel/sync_cs_srw.cpp',
  'src/ashes/kernel/sync_wait.cpp',
  'src/ashes/kernel/proc_mod.cpp',
  'src/ashes/kernel/str_nls.cpp',
  'src/ashes/kernel/gc_ctx.cpp',
  'src/ashes/kernel/sys_time.cpp',
  'src/ashes/kernel/timer_toolhelp.cpp',
  'src/ashes/kernel/atom_ini_io.cpp',
  'src/ashes/kernel/threadpool.cpp',
  'src/ashes/kernel/k32_jobs_fibers.cpp',
  'src/ashes/kernel/k32_ntdll_dual.cpp',
  'src/ashes/wm/window_mgr.cpp',
  'src/ashes/wm/window_geom.cpp',
  'src/ashes/wm/msg_queue.cpp',
  'src/ashes/wm/sdl_pump.cpp',
  'src/ashes/wm/display_clip_dlg.cpp',
  'src/ashes/wm/sdl_icon_cursor.cpp',
  'src/ashes/input/input_core.cpp',
  'src/ashes/input/touch_input.cpp',
  'src/ashes/vfs/vfs.cpp',
  'src/ashes/vfs/font_alias.cpp',
  'src/ashes/vfs/file_io.cpp',
  'src/ashes/vfs/fs_ops.cpp',
  'src/ashes/vfs/k32_pipes_comm.cpp',
  'src/ashes/vfs/nt_file.cpp',
  'src/ashes/vfs/registry.cpp',
  'src/ashes/crypto/openssl_crypto.cpp',
  'src/ashes/crypto/advapi_security.cpp',
  'src/ashes/crypto/crypt32_secur32.cpp',
  'src/ashes/net/winsock_posix.cpp',
  'src/ashes/net/iphlpapi_posix.cpp',
  'src/ashes/net/winhttp_inet.cpp',
  'src/ashes/shell/shell_folders.cpp',
  'src/ashes/shell/ole_com.cpp',
  'src/ashes/script/jscript_qjs.cpp',
  'src/ashes/script/typelib_msft.cpp',

  # Host Media & GPU Engines (+ Auto-Generated COM Vtables)
  'src/ashes/audio/wasapi_sdl.cpp',
  'src/ashes/audio/dsound_sdl.cpp',
  'src/ashes/audio/xaudio2_sdl.cpp',
  'src/ashes/audio/winmm_sdl.cpp',
  'src/ashes/audio/msacm_ffmpeg.cpp',
  'src/ashes/video/mf_attrs.cpp',
  'src/ashes/video/mf_reader.cpp',
  'src/ashes/video/dshow_ffmpeg.cpp',
  'src/ashes/video/wow32_mf.cpp',
  'src/ashes/gpu/dxvk_bridge.cpp',
  'src/ashes/gpu/dxvk_capture.cpp',
  'src/ashes/gpu/wow32_d2d1.cpp',
  'src/ashes/gpu/wow32_wic.cpp',
  'src/ashes/gpu/wow32_dwrite.cpp',
  'src/ashes/gpu/dwrite64.cpp',
  'src/ashes/gpu/wow32_d2d1_dxgi.cpp',
  'src/ashes/gpu/dxvk_d3d11_32.cpp',
  'src/ashes/gpu/wow32_ddraw7.cpp',
  'src/ashes/gpu/dxvk_d3d8_bridge.cpp',
  'src/ashes/gpu/dxvk_d3d9_bridge.cpp',
  'src/ashes/gpu/dxvk_d3d9_resources.cpp',
  'src/ashes/gpu/d3dcompiler_reflect.cpp',
  'src/ashes/gpu/d3d9_gles3.cpp',
  'src/ashes/gpu/d3d9_gles3_res.cpp',
  'src/ashes/gpu/d3dx9_math.cpp',
  'src/ashes/gpu/gdi_core.cpp',
  'src/ashes/gpu/gdi_font.cpp',
  'src/ashes/gpu/gdi_draw.cpp',
  'src/ashes/gpu/gdiplus_core.cpp',
  'src/ashes/gpu/gdiplus_paths.cpp',
  'src/ashes/gpu/gdiplus_brushes.cpp',
  'src/ashes/gpu/gdiplus_text_img.cpp',
  'src/ashes/generated/dxvk_vtables_gen.cpp',
  'src/ashes/generated/opengl_bridge_gen.cpp',

  # Thin PE64 & PE32 Windows DLL / COM Surfaces (grouped by DLL domain)
  'src/ashes/register_all.cpp',
  'src/ashes/kernel/wow32_ntdll.cpp',
  'src/ashes/kernel/wow32_k32.cpp',
  'src/ashes/kernel/wow32_k32_fs.cpp',
  'src/ashes/kernel/wow32_k32_proc_env.cpp',
  'src/ashes/kernel/wow32_k32_str_nls.cpp',
  'src/ashes/crypto/wow32_advapi32.cpp',
  'src/ashes/wm/user32_win.cpp',
  'src/ashes/wm/user32_input.cpp',
  'src/ashes/wm/user32_extra.cpp',
  'src/ashes/wm/user32_dual.cpp',
  'src/ashes/wm/wow32_user32.cpp',
  'src/ashes/wm/wow32_user32_rect_menu.cpp',
  'src/ashes/wm/wow32_user32_ansi.cpp',
  'src/ashes/wm/wow32_user32_extra.cpp',
  'src/ashes/gpu/gdi32_api.cpp',
  'src/ashes/gpu/wgl_opengl.cpp',
  'src/ashes/gpu/gdiplus_api.cpp',
  'src/ashes/input/dinput8.cpp',
  'src/ashes/input/xinput_sdl.cpp',
  'src/ashes/input/hid_setupapi.cpp',
  'src/ashes/shell/wow32_ole.cpp',
  'src/ashes/shell/wow32_shell_comdlg.cpp',
  'src/ashes/net/wow32_ws2.cpp',
  'src/ashes/sys/version_dbghelp.cpp',
  'src/ashes/sys/vcomp140.cpp',
  'src/ashes/sys/wow32_msvcrt.cpp',
  'src/ashes/sys/msvcrt64.cpp',
  'src/ashes/sys/winspool_uia_userenv.cpp',
  'src/ashes/steam/steam_condenser.cpp',
  'src/ashes/steam/steam_interfaces.cpp',
  'src/ashes/steam/wow32_steam.cpp',

  # App, Redist & Self-Test Suites
  'src/redist/redist_manager.cpp',
  'src/tools/self_test.cpp',
  'src/tools/selftest_mem.cpp',
  'src/tools/selftest_pe64.cpp',
  'src/tools/selftest_pe32.cpp',
  'src/tools/tas_driver.cpp',
)

urn_core_lib = static_library('urn_core',
  urn_core_sources,
  include_directories : [urn_inc, fex_inc, qjs_inc],
  dependencies : [threads_dep, dl_dep, crypto_dep, freetype_dep, cairo_dep, sdl3_dep, faudio_dep] + ffmpeg_deps + fex_deps + android_deps + redist_deps,
)

urn_core_dep = declare_dependency(
  link_with : urn_core_lib,
  include_directories : [urn_inc, fex_inc, qjs_inc],
  dependencies : [threads_dep, dl_dep, crypto_dep, freetype_dep, cairo_dep, sdl3_dep, faudio_dep] + ffmpeg_deps + fex_deps + android_deps + redist_deps,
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
  argparse_inc = include_directories('third_party/argparse/include', is_system : true)
  tool_rpath = is_android ? '' : '$ORIGIN/lib:$ORIGIN/../lib'
  executable('urn-inspect',
    'src/tools/urn_inspect.cpp',
    'src/scanner/game_scanner.cpp',
    include_directories : [argparse_inc],
    dependencies : [urn_core_dep],
    build_rpath : tool_rpath,
    install_rpath : tool_rpath,
    install : true,
  )
  executable('urn-bootstrap',
    'src/tools/urn_bootstrap.cpp',
    include_directories : [argparse_inc],
    dependencies : [urn_core_dep],
    build_rpath : tool_rpath,
    install_rpath : tool_rpath,
    install : true,
  )
  executable('urn-run',
    'src/tools/urn_run.cpp',
    include_directories : [argparse_inc],
    dependencies : [urn_core_dep],
    build_rpath : tool_rpath,
    install_rpath : tool_rpath,
    install : true,
  )
  install_man(
    'docs/man/urn-run.1',
    'docs/man/urn-inspect.1',
    'docs/man/urn-bootstrap.1',
  )
endif
