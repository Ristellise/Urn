#include "runtime/win32_types.hpp"
#include "ashes/audio/xaudio2_sdl.hpp"
#include "cpu/win64_seh.hpp"
#include "ashes/steam/steam_condenser.hpp"
#include "ashes/wm/user32_win.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "ashes/input/input_sdl.hpp"
#include "ashes/video/mf_internal.hpp"

namespace urn::win32 {

void register_kernel32_apis(Runtime& rt) {
  register_k32_mem(rt);
  register_k32_tls(rt);
  register_k32_sync(rt);
  register_k32_proc(rt);
  register_k32_str(rt);
  register_k32_file(rt);
  register_k32_fs_extra(rt);
  register_k32_gc_ctx(rt);
  register_k32_timer_toolhelp(rt);
  register_k32_atom_ini_io(rt);
  register_k32_threadpool(rt);
  register_k32_sys(rt);
  cpu::register_seh_apis(rt);
}

void register_misc_apis(Runtime& rt) {
  register_ntdll_fs_apis(rt);
  register_advapi_ntdll_apis(rt);
  register_crypt32_apis(rt);
  register_user32_apis(rt);
  register_user32_input_apis(rt);
  register_user32_extra(rt);
  register_gdi32_apis(rt);
  register_gdiplus_apis(rt);
  register_wic64_apis(rt);
  register_wgl_opengl(rt);
  register_shell_ole_apis(rt);
  register_oleaut_com(rt);
  register_dinput8_apis(rt);
  register_xinput_apis(rt);
  register_hid_setupapi(rt);
  register_winmm_sdl(rt);
  register_msacm64_apis(rt);
  audio::register_xaudio2_apis(rt);
  video::register_mf_apis(rt);
  gpu::register_dxvk_apis(rt);
  register_dxvk_d3d9_apis(rt);
  register_ws2_apis(rt);
  register_iphlpapi_apis(rt);
  register_net_extra(rt);
  register_version_dbghelp_apis(rt);
  register_vcomp_apis(rt);
  register_msvcrt64_apis(rt);
  register_dwrite64_apis(rt);
  register_d3dcompiler_apis(rt);
  register_steam_condenser(rt);
}

} // namespace urn::win32
