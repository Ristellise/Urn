#pragma once

#include "cpu/win64_ctx.hpp"
#include "runtime/runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace urn::gpu {

constexpr uint32_t kComProxyMagic = 0x434F4D50u; // 'COMP'

// Per-ID3D11DeviceContext shadow table for zero-VM-exit pure-guest redundant state elision
// on FEX-Core ARM64 (offsets verified by static_assert and matched by fex_arm64_backend.cpp).
struct alignas(64) D3D11CtxShadow {
  static constexpr uint64_t kUnknown = ~0ULL;
  uint64_t ps_srv[16]; // +0x000
  uint64_t vs_srv[16]; // +0x080
  uint64_t ps_smp[16]; // +0x100
  uint64_t vs_smp[16]; // +0x180
  uint64_t ps_cb[14];  // +0x200
  uint64_t vs_cb[14];  // +0x270
  uint64_t ps_shader;  // +0x2E0
  uint64_t vs_shader;  // +0x2E8
  uint64_t ia_layout;  // +0x2F0
  uint64_t ia_topo;    // +0x2F8

  D3D11CtxShadow() { invalidate_all(); }
  void invalidate_all()  { std::memset(this, 0xFF, sizeof(*this)); }
  void invalidate_srvs() { std::memset(ps_srv, 0xFF, sizeof(ps_srv)); std::memset(vs_srv, 0xFF, sizeof(vs_srv)); }
  void invalidate_cbs()  { std::memset(ps_cb,  0xFF, sizeof(ps_cb));  std::memset(vs_cb,  0xFF, sizeof(vs_cb)); }
  void invalidate_ptr(uint64_t v) {
    for (auto& x : ps_srv) if (x == v) x = kUnknown;
    for (auto& x : vs_srv) if (x == v) x = kUnknown;
    for (auto& x : ps_smp) if (x == v) x = kUnknown;
    for (auto& x : vs_smp) if (x == v) x = kUnknown;
    for (auto& x : ps_cb)  if (x == v) x = kUnknown;
    for (auto& x : vs_cb)  if (x == v) x = kUnknown;
    if (ps_shader == v) ps_shader = kUnknown;
    if (vs_shader == v) vs_shader = kUnknown;
    if (ia_layout == v) ia_layout = kUnknown;
  }
};
static_assert(offsetof(D3D11CtxShadow, ps_srv)    == 0x000);
static_assert(offsetof(D3D11CtxShadow, vs_srv)    == 0x080);
static_assert(offsetof(D3D11CtxShadow, ps_smp)    == 0x100);
static_assert(offsetof(D3D11CtxShadow, vs_smp)    == 0x180);
static_assert(offsetof(D3D11CtxShadow, ps_cb)     == 0x200);
static_assert(offsetof(D3D11CtxShadow, vs_cb)     == 0x270);
static_assert(offsetof(D3D11CtxShadow, ps_shader) == 0x2E0);
static_assert(offsetof(D3D11CtxShadow, vs_shader) == 0x2E8);
static_assert(offsetof(D3D11CtxShadow, ia_layout) == 0x2F0);
static_assert(offsetof(D3D11CtxShadow, ia_topo)   == 0x2F8);

struct GuestComProxy {
  const void*     vtbl;       // +0x00
  void*           real;       // +0x08
  uint32_t        magic;      // +0x10
  uint32_t        iface_id;   // +0x14
  D3D11CtxShadow* ctx_shadow; // +0x18 (non-null only on ID3D11DeviceContext* proxies)
};
static_assert(offsetof(GuestComProxy, ctx_shadow) == 0x18);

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
void  wait_for_vblank_tick();
void  log_d3d11_tex2d_diag(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bind_flags,
                           uint32_t sample_cnt, uint32_t misc_flags);

} // namespace urn::gpu
