#pragma once

#include "ashes/gpu/dxvk_d3d_common.hpp"
#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"

#ifndef DXVK_NATIVE
#define DXVK_NATIVE 1
#endif
#include "d3d9.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace urn::win32::d3d9_impl {

struct D3DPRESENT_PARAMETERS32 {
  uint32_t BackBufferWidth;
  uint32_t BackBufferHeight;
  uint32_t BackBufferFormat;
  uint32_t BackBufferCount;
  uint32_t MultiSampleType;
  uint32_t MultiSampleQuality;
  uint32_t SwapEffect;
  uint32_t hDeviceWindow;
  int32_t  Windowed;
  int32_t  EnableAutoDepthStencil;
  uint32_t AutoDepthStencilFormat;
  uint32_t Flags;
  uint32_t FullScreen_RefreshRateInHz;
  uint32_t PresentationInterval;
};
static_assert(sizeof(D3DPRESENT_PARAMETERS32) == 56);

struct ComProxy32 {
  uint32_t vtbl32 = 0;
  void*    real = nullptr;
  d3d_common::LockBounce32 lock_bounce;
  uint32_t surf_hdc = 0;
  uint32_t surf_hbmp = 0;
  uint8_t* surf_dib_bits = nullptr;
  void*    surf_lr_bits = nullptr;
  int32_t  surf_lr_pitch = 0;
  uint32_t surf_w = 0;
  uint32_t surf_h = 0;
  bool     tex_desc_cached = false;
  D3DFORMAT tex_fmt = D3DFMT_UNKNOWN;
  uint32_t tex_h = 0;
  uint32_t tex_usage = 0;
  // Fast CPU-backed shadow VertexBuffer pool (Length <= 4096) & device state cache
  bool     is_shadow_vb = false;
  uint32_t shadow_refs = 0;
  uint32_t vb_len = 0;
  uint32_t vb_usage = 0;
  uint32_t vb_fvf = 0;
  uint32_t vb_pool = 0;
  IDirect3DDevice9* vb_dev = nullptr;
  uint8_t* vb_data = nullptr;
  void*    dev_cache = nullptr;
};

static constexpr uint32_t kShadowVbMaxBytes = 4096u;
uint32_t alloc_shadow_vb32(IDirect3DDevice9* dev, uint32_t len, uint32_t usage, uint32_t fvf, uint32_t pool);
IDirect3DVertexBuffer9* materialize_shadow_vb32(ComProxy32* px);
void flush_active_d3d9_batch();
void invalidate_active_d3d9_state_cache();

void   pp32_to_dxvk(const D3DPRESENT_PARAMETERS32* src, D3DPRESENT_PARAMETERS* dst);
void   pp_dxvk_to_32(const D3DPRESENT_PARAMETERS* src, D3DPRESENT_PARAMETERS32* dst);
size_t compute_d3d9_lock_rows(D3DFORMAT fmt, uint32_t full_h, const RECT* rect);

uint32_t build_d3d9_vtbl(const char* iface, int num_slots,
                         const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods);
uint32_t wrap_d3d9_obj(void* real, uint32_t vtbl32);

uint32_t d3d9_QI(const uint32_t* a, cpu::Guest32Regs*);
uint32_t d3d9_AddRef(const uint32_t* a, cpu::Guest32Regs*);
uint32_t d3d9_Release(const uint32_t* a, cpu::Guest32Regs*);

uint32_t get_vtbl_d3d9_dev32();
uint32_t get_vtbl_d3d9_tex32();
uint32_t get_vtbl_d3d9_surf32();
uint32_t get_vtbl_d3d9_sb32();
uint32_t get_vtbl_d3d9_vb32();
uint32_t get_vtbl_d3d9_ib32();
uint32_t get_vtbl_d3d9_simple32();

} // namespace urn::win32::d3d9_impl
