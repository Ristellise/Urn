#pragma once

#include "cpu/win64_ctx.hpp"
#include "runtime/runtime.hpp"

#include <cstdint>

namespace urn::gpu {

constexpr uint32_t kComProxyMagic = 0x434F4D50u; // 'COMP'

struct GuestComProxy {
  const void* vtbl;
  void*       real;
  uint32_t    magic;
  uint32_t    iface_id;
};

// Registers d3d11.dll and dxgi.dll into the Win32 runtime backed by DXVK-Native.
void register_dxvk_apis(win32::Runtime& rt);

// Proxy management used by generated COM vtable thunks.
void* wrap_com_ptr(void* real_obj, uint32_t iface_id);
void* wrap_com_by_iid(const void* riid_guid, void* real_obj);
inline void* unwrap_com_ptr(void* guest_obj) {
  if (!guest_obj) return nullptr;
  auto* p = static_cast<GuestComProxy*>(guest_obj);
  return (p->magic == kComProxyMagic) ? p->real : guest_obj;
}
void  notify_com_released(GuestComProxy* proxy, uint32_t remaining_refs);

// Generated IID -> iface_id + vtable lookup (defined in dxvk_vtables_gen.cpp).
const void* get_vtable_for_iface(uint32_t iface_id);
uint32_t    lookup_iface_id_by_guid(const void* guid_ptr);

// Special-case marshalers for HWND & WCHAR DXGI structs.
void* win_hwnd_to_dxvk_hwnd(void* guest_hwnd);
void* dxvk_hwnd_to_win_hwnd(void* dxvk_hwnd);
bool  apply_wayland_borderless_fullscreen(void* sdl_win_raw, bool want_fullscreen);
bool  query_wayland_fullscreen_state(bool* out_fullscreen);
void* get_frame_latency_waitable_event();
void  pace_present_frame(uint32_t sync_interval);
void  log_d3d11_tex2d_diag(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bind_flags,
                           uint32_t sample_cnt, uint32_t misc_flags);

} // namespace urn::gpu
