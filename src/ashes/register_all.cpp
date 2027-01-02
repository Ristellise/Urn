#include "runtime/win32_types.hpp"
#include "omg64/bridge.hpp"
#include "ashes/audio/xaudio2_sdl.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "ashes/input/input_sdl.hpp"
#include "ashes/steam/steam_condenser.hpp"
#include "ashes/video/mf_internal.hpp"
#include "ashes/wm/user32_win.hpp"
#include "cpu/win64_seh.hpp"

namespace urn::win32 {

// 64-bit & dual-ABI subsystem registrars (implemented under src/ashes/<domain>/)
void register_k32_mem(Runtime& rt);
void register_k32_tls(Runtime& rt);
void register_k32_sync(Runtime& rt);
void register_k32_proc(Runtime& rt);
void register_k32_str(Runtime& rt);
void register_k32_file(Runtime& rt);
void register_k32_fs_extra(Runtime& rt);
void register_k32_gc_ctx(Runtime& rt);
void register_k32_timer_toolhelp(Runtime& rt);
void register_k32_atom_ini_io(Runtime& rt);
void register_k32_threadpool(Runtime& rt);
void register_k32_jobs_fibers(Runtime& rt);
void register_k32_ntdll_dual_apis(Runtime& rt);
void register_k32_pipes_comm(Runtime& rt);
void register_k32_sys(Runtime& rt);

void register_ntdll_fs_apis(Runtime& rt);
void register_advapi_ntdll_apis(Runtime& rt);
void register_advapi_security_apis(Runtime& rt);
void register_crypt32_apis(Runtime& rt);
void register_crypt32_secur32_apis(Runtime& rt);
void register_user32_extra(Runtime& rt);
void register_user32_dual_apis(Runtime& rt);
void register_gdi32_apis(Runtime& rt);
void register_gdiplus_apis(Runtime& rt);
void register_wic64_apis(Runtime& rt);
void register_dwrite64_apis(Runtime& rt);
void register_d2d1_apis(Runtime& rt);
void register_ddraw7_apis(Runtime& rt);
void register_d3dx9_apis(Runtime& rt);
void register_wgl_opengl(Runtime& rt);
void register_shell_ole_apis(Runtime& rt);
void register_oleaut_com(Runtime& rt);
void register_winmm_sdl(Runtime& rt);
void register_dsound_apis(Runtime& rt);
void register_msacm_apis(Runtime& rt);
void register_dshow_apis(Runtime& rt);
void register_dxvk_d3d9_apis(Runtime& rt);
void register_ws2_apis(Runtime& rt);
void register_iphlpapi_apis(Runtime& rt);
void register_net_extra(Runtime& rt);
void register_version_dbghelp_apis(Runtime& rt);
void register_vcomp_apis(Runtime& rt);
void register_msvcrt64_apis(Runtime& rt);
void register_winspool_uia_userenv_apis(Runtime& rt);
void register_d3dcompiler_apis(Runtime& rt);

// 32-bit custom struct/COM subsystem registrars (implemented under src/ashes/<domain>/ & src/cpu/)
void register_wow32_ntdll();
void register_wow32_k32_extra();
void register_wow32_advapi32();
void register_wow32_user32();
void register_wow32_user32_extra();
void register_wow32_gdi32();
void register_wow32_gdiplus();
void register_wow32_shell_comdlg();
void register_wow32_ole();
void register_wow32_dinput();
void register_wow32_dsound();
void register_wow32_msacm();
void register_wow32_ddraw7();
void register_wow32_d2d1();
void register_wow32_d3d8();
void register_wow32_d3d9();
void register_wow32_d3dx9();
void register_wow32_dshow();
void register_wow32_mf();
void register_wow32_ws2();
void register_wow32_version_dbghelp();
void register_wow32_msvcrt();
void register_wow32_seh();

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
  register_k32_jobs_fibers(rt);
  register_k32_ntdll_dual_apis(rt);
  register_k32_pipes_comm(rt);
  register_k32_sys(rt);
  cpu::register_seh_apis(rt);
}

void register_misc_apis(Runtime& rt) {
  register_ntdll_fs_apis(rt);
  register_advapi_ntdll_apis(rt);
  register_advapi_security_apis(rt);
  register_crypt32_apis(rt);
  register_crypt32_secur32_apis(rt);
  register_user32_apis(rt);
  register_user32_input_apis(rt);
  register_user32_extra(rt);
  register_user32_dual_apis(rt);
  register_gdi32_apis(rt);
  register_gdiplus_apis(rt);
  register_wic64_apis(rt);
  register_dwrite64_apis(rt);
  register_d2d1_apis(rt);
  register_ddraw7_apis(rt);
  register_d3dx9_apis(rt);
  register_wgl_opengl(rt);
  register_shell_ole_apis(rt);
  register_oleaut_com(rt);
  register_dinput8_apis(rt);
  register_xinput_apis(rt);
  register_hid_setupapi(rt);
  register_winmm_sdl(rt);
  register_dsound_apis(rt);
  register_msacm_apis(rt);
  audio::register_xaudio2_apis(rt);
  register_dshow_apis(rt);
  video::register_mf_apis(rt);
  gpu::register_dxvk_apis(rt);
  register_dxvk_d3d9_apis(rt);
  register_ws2_apis(rt);
  register_iphlpapi_apis(rt);
  register_net_extra(rt);
  register_version_dbghelp_apis(rt);
  register_vcomp_apis(rt);
  register_msvcrt64_apis(rt);
  register_winspool_uia_userenv_apis(rt);
  register_d3dcompiler_apis(rt);
  register_steam_condenser(rt);
}

void register_all_wow32_apis() {
  register_wow32_ntdll();
  register_wow32_k32_extra();
  register_wow32_advapi32();
  register_wow32_user32();
  register_wow32_user32_extra();
  register_wow32_gdi32();
  register_wow32_gdiplus();
  register_wow32_shell_comdlg();
  register_wow32_ole();
  register_wow32_dinput();
  register_wow32_dsound();
  audio::register_wow32_x3daudio();
  register_wow32_msacm();
  register_wow32_ddraw7();
  register_wow32_d2d1();
  register_wow32_d3d8();
  register_wow32_d3d9();
  register_wow32_d3dx9();
  register_wow32_dshow();
  register_wow32_mf();
  register_wow32_ws2();
  register_wow32_version_dbghelp();
  register_wow32_msvcrt();
  register_wow32_seh();
  register_wow32_steam();
}

} // namespace urn::win32
