#include "ashes/gpu/d3d9_internal.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include "runtime/runtime.hpp"
#include "ashes/wm/wm_core.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <string>

namespace urn::win32 {

namespace d3d9_impl {

void pp32_to_dxvk(const D3DPRESENT_PARAMETERS32* src, D3DPRESENT_PARAMETERS* dst) {
  std::memset(dst, 0, sizeof(*dst));
  dst->BackBufferWidth            = src->BackBufferWidth;
  dst->BackBufferHeight           = src->BackBufferHeight;
  dst->BackBufferFormat           = static_cast<D3DFORMAT>(src->BackBufferFormat);
  dst->BackBufferCount            = src->BackBufferCount;
  dst->MultiSampleType            = static_cast<D3DMULTISAMPLE_TYPE>(src->MultiSampleType);
  dst->MultiSampleQuality         = src->MultiSampleQuality;
  dst->SwapEffect                 = static_cast<D3DSWAPEFFECT>(src->SwapEffect);
  uint32_t dev_hw = src->hDeviceWindow ? src->hDeviceWindow : wm::primary_hwnd();
  SDL_Window* sdl_win = dev_hw ? wm::sdl_window_for_hwnd(dev_hw) : wm::primary_sdl_window();
  if (!sdl_win) sdl_win = wm::primary_sdl_window();
  dst->hDeviceWindow              = reinterpret_cast<HWND>(sdl_win);
  dst->Windowed                   = src->Windowed;
  d3d_common::resolve_windowed_backbuffer_size(dev_hw, dst->Windowed != 0,
                                               &dst->BackBufferWidth, &dst->BackBufferHeight);
  dst->EnableAutoDepthStencil     = src->EnableAutoDepthStencil;
  dst->AutoDepthStencilFormat     = static_cast<D3DFORMAT>(src->AutoDepthStencilFormat);
  dst->Flags                      = src->Flags;
  dst->FullScreen_RefreshRateInHz = src->FullScreen_RefreshRateInHz;
  dst->PresentationInterval       = src->PresentationInterval;
}

void pp_dxvk_to_32(const D3DPRESENT_PARAMETERS* src, D3DPRESENT_PARAMETERS32* dst) {
  dst->BackBufferWidth  = src->BackBufferWidth;
  dst->BackBufferHeight = src->BackBufferHeight;
  dst->BackBufferFormat = static_cast<uint32_t>(src->BackBufferFormat);
  dst->BackBufferCount  = src->BackBufferCount;
}

size_t compute_d3d9_lock_rows(D3DFORMAT fmt, uint32_t full_h, const RECT* rect) {
  return d3d_common::compute_d3d_lock_rows(static_cast<uint32_t>(fmt), full_h, rect);
}

uint32_t build_d3d9_vtbl(const char* iface, int num_slots,
                         const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  return d3d_common::build_d3d_vtbl32("d3d9.dll", "__d3d9_", iface, num_slots, methods);
}

uint32_t wrap_d3d9_obj(void* real, uint32_t vtbl32) {
  if (!real) return 0;
  auto* p = static_cast<ComProxy32*>(low32_calloc(1, sizeof(ComProxy32)));
  p->vtbl32 = vtbl32;
  p->real = real;
  return to32(p);
}

uint32_t d3d9_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IUnknown*>(static_cast<ComProxy32*>(p32(a[0]))->real)->AddRef();
}
uint32_t d3d9_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy32*>(p32(a[0]));
  flush_active_d3d9_batch();
  ULONG r = static_cast<IUnknown*>(p->real)->Release();
  if (r == 0) {
    p->lock_bounce.release();
    low32_free(p);
  }
  return r;
}
uint32_t d3d9_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<IUnknown*>(static_cast<ComProxy32*>(p32(a[0]))->real)->AddRef();
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}

namespace {

uint32_t d3d9_surf_LockRect(const uint32_t* a, cpu::Guest32Regs*) {
  flush_active_d3d9_batch();
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* s = static_cast<IDirect3DSurface9*>(px->real);
  const auto* rect = static_cast<const RECT*>(p32(a[2]));
  D3DLOCKED_RECT lr{};
  HRESULT hr = s->LockRect(&lr, rect, a[3]);
  if (hr >= 0 && a[1]) {
    auto* out = static_cast<uint32_t*>(p32(a[1]));
    out[0] = static_cast<uint32_t>(lr.Pitch);
    D3DSURFACE_DESC desc{};
    s->GetDesc(&desc);
    size_t sz = static_cast<size_t>(lr.Pitch) * compute_d3d9_lock_rows(desc.Format, desc.Height, rect);
    out[1] = px->lock_bounce.map(lr.pBits, sz, a[3]);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_surf_UnlockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  px->lock_bounce.unmap_copyback();
  return static_cast<uint32_t>(static_cast<IDirect3DSurface9*>(px->real)->UnlockRect());
}
uint32_t d3d9_surf_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetDesc(static_cast<D3DSURFACE_DESC*>(p32(a[1]))));
}
uint32_t d3d9_surf_GetDC(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x8876086Cu;
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* s = static_cast<IDirect3DSurface9*>(px->real);
  D3DSURFACE_DESC desc{};
  s->GetDesc(&desc);
  D3DLOCKED_RECT lr{};
  HRESULT hr = s->LockRect(&lr, nullptr, 0);
  if (hr < 0 || !lr.pBits) return static_cast<uint32_t>(hr);
  uint32_t bmi[10]{};
  bmi[0] = 40;
  bmi[1] = desc.Width;
  bmi[2] = static_cast<uint32_t>(-static_cast<int32_t>(desc.Height));
  bmi[3] = (32u << 16) | 1u;
  uint8_t* dib_bits = nullptr;
  uint32_t hbmp = gdi32_impl::gdi_create_dib_section_core(bmi, &dib_bits);
  uint32_t hdc  = gdi32_impl::gdi_create_compatible_dc_core();
  if (!hbmp || !hdc || !dib_bits) {
    s->UnlockRect();
    return 0x8876086Cu;
  }
  gdi32_impl::gdi_select_object_core(hdc, hbmp);
  for (uint32_t y = 0; y < desc.Height; ++y) {
    std::memcpy(dib_bits + y * desc.Width * 4,
                static_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch,
                desc.Width * 4);
  }
  px->surf_hdc = hdc; px->surf_hbmp = hbmp; px->surf_dib_bits = dib_bits;
  px->surf_lr_bits = lr.pBits; px->surf_lr_pitch = lr.Pitch;
  px->surf_w = desc.Width; px->surf_h = desc.Height;
  *static_cast<uint32_t*>(p32(a[1])) = hdc;
  return 0;
}
uint32_t d3d9_surf_ReleaseDC(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* s = static_cast<IDirect3DSurface9*>(px->real);
  if (px->surf_dib_bits && px->surf_lr_bits) {
    for (uint32_t y = 0; y < px->surf_h; ++y) {
      std::memcpy(static_cast<uint8_t*>(px->surf_lr_bits) + y * px->surf_lr_pitch,
                  px->surf_dib_bits + y * px->surf_w * 4,
                  px->surf_w * 4);
    }
    s->UnlockRect();
  }
  if (px->surf_hdc) gdi32_impl::gdi_delete_dc_core(px->surf_hdc);
  if (px->surf_hbmp) gdi32_impl::gdi_delete_object_core(px->surf_hbmp);
  px->surf_hdc = px->surf_hbmp = 0;
  px->surf_dib_bits = nullptr; px->surf_lr_bits = nullptr;
  return 0;
}

uint32_t d3d9_res_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<IDirect3DResource9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DDevice9* dev = nullptr;
  HRESULT hr = r->GetDevice(&dev);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && dev) ? wrap_d3d9_obj(dev, get_vtbl_d3d9_dev32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_res_GetType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DResource9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetType());
}
uint32_t d3d9_res_PreLoad(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<IDirect3DResource9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->PreLoad();
  return 0;
}
uint32_t d3d9_tex_GetLevelCount(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DTexture9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetLevelCount();
}
uint32_t d3d9_tex_AddDirtyRect(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DTexture9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->AddDirtyRect(static_cast<const RECT*>(p32(a[1]))));
}
uint32_t d3d9_tex_GetLevelDesc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DTexture9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetLevelDesc(a[1], static_cast<D3DSURFACE_DESC*>(p32(a[2]))));
}
uint32_t d3d9_tex_GetSurfaceLevel(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<IDirect3DTexture9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = t->GetSurfaceLevel(a[1], &s);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_tex_LockRect(const uint32_t* a, cpu::Guest32Regs*) {
  flush_active_d3d9_batch();
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* t = static_cast<IDirect3DTexture9*>(px->real);
  const auto* rect = static_cast<const RECT*>(p32(a[3]));
  D3DLOCKED_RECT lr{};
  HRESULT hr = t->LockRect(a[1], &lr, rect, a[4]);
  if (hr >= 0 && a[2]) {
    auto* out = static_cast<uint32_t*>(p32(a[2]));
    out[0] = static_cast<uint32_t>(lr.Pitch);
    D3DFORMAT fmt = D3DFMT_UNKNOWN;
    uint32_t full_h = 0;
    uint32_t usage = 0;
    if (a[1] == 0 && px->tex_desc_cached) {
      fmt = px->tex_fmt;
      full_h = px->tex_h;
      usage = px->tex_usage;
    } else {
      D3DSURFACE_DESC desc{};
      if (t->GetLevelDesc(a[1], &desc) >= 0) {
        fmt = desc.Format;
        full_h = desc.Height;
        usage = desc.Usage;
        if (a[1] == 0) {
          px->tex_desc_cached = true;
          px->tex_fmt = fmt;
          px->tex_h = full_h;
          px->tex_usage = usage;
        }
      }
    }
    const size_t rows = compute_d3d9_lock_rows(fmt, full_h, rect);
    const size_t pitch = static_cast<size_t>(std::max<int32_t>(0, lr.Pitch));
    const size_t sz = pitch * rows;
    size_t row_bytes = 0;
    if (rect && rect->right > rect->left) {
      if (size_t bpp = d3d_common::d3d_uncompressed_bpp(static_cast<uint32_t>(fmt)); bpp > 0) {
        row_bytes = std::min(pitch, static_cast<size_t>(rect->right - rect->left) * bpp);
      }
    }
    const bool can_reuse = (a[1] == 0 && !rect &&
                            !(usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) &&
                            !(a[4] & D3DLOCK_READONLY));
    out[1] = px->lock_bounce.map(lr.pBits, sz, a[4], can_reuse, pitch, row_bytes, rows);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_tex_UnlockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  px->lock_bounce.unmap_copyback();
  return static_cast<uint32_t>(static_cast<IDirect3DTexture9*>(px->real)->UnlockRect(a[1]));
}

uint32_t d3d9_sb_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sb = static_cast<IDirect3DStateBlock9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DDevice9* dev = nullptr;
  HRESULT hr = sb->GetDevice(&dev);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && dev) ? wrap_d3d9_obj(dev, get_vtbl_d3d9_dev32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_sb_Capture(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DStateBlock9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->Capture());
}
uint32_t d3d9_sb_Apply(const uint32_t* a, cpu::Guest32Regs*) {
  flush_active_d3d9_batch();
  uint32_t hr = static_cast<uint32_t>(static_cast<IDirect3DStateBlock9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->Apply());
  invalidate_active_d3d9_state_cache();
  return hr;
}

// Fast CPU-backed shadow VertexBuffer pool (Length <= 4096)
static constexpr size_t kShadowVbPoolCap = 64;
std::mutex g_svb_pool_mtx;
ComProxy32* g_svb_pool[kShadowVbPoolCap]{};
size_t g_svb_pool_cnt = 0;

uint32_t d3d9_vb_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  if (px->is_shadow_vb) ++px->shadow_refs;
  else static_cast<IUnknown*>(px->real)->AddRef();
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t d3d9_vb_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  if (px->is_shadow_vb) return ++px->shadow_refs;
  return static_cast<IUnknown*>(px->real)->AddRef();
}
uint32_t d3d9_vb_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  if (px->is_shadow_vb) {
    if (px->shadow_refs > 0 && --px->shadow_refs > 0) return px->shadow_refs;
    if (px->real) {
      flush_active_d3d9_batch();
      static_cast<IUnknown*>(px->real)->Release();
      px->real = nullptr;
    }
    std::lock_guard<std::mutex> lk(g_svb_pool_mtx);
    if (g_svb_pool_cnt < kShadowVbPoolCap) {
      g_svb_pool[g_svb_pool_cnt++] = px;
    } else {
      if (px->vb_data) low32_free(px->vb_data);
      low32_free(px);
    }
    return 0;
  }
  flush_active_d3d9_batch();
  ULONG r = static_cast<IUnknown*>(px->real)->Release();
  if (r == 0) {
    px->lock_bounce.release();
    low32_free(px);
  }
  return r;
}
uint32_t d3d9_vb_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* desc = static_cast<D3DVERTEXBUFFER_DESC*>(p32(a[1]));
  if (!desc) return 0x80070057u;
  if (px->is_shadow_vb) {
    desc->Format = D3DFMT_VERTEXDATA;
    desc->Type   = D3DRTYPE_VERTEXBUFFER;
    desc->Usage  = px->vb_usage;
    desc->Pool   = static_cast<D3DPOOL>(px->vb_pool);
    desc->Size   = px->vb_len;
    desc->FVF    = px->vb_fvf;
    return 0;
  }
  return static_cast<uint32_t>(static_cast<IDirect3DVertexBuffer9*>(px->real)->GetDesc(desc));
}

uint32_t d3d9_vb_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  if (px->is_shadow_vb) {
    uint32_t off = std::min<uint32_t>(a[1], px->vb_len);
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(px->vb_data + off);
    return 0;
  }
  auto* vb = static_cast<IDirect3DVertexBuffer9*>(px->real);
  void* ptr64 = nullptr;
  HRESULT hr = vb->Lock(a[1], a[2], &ptr64, a[4]);
  if (hr >= 0 && a[3]) {
    D3DVERTEXBUFFER_DESC desc{};
    vb->GetDesc(&desc);
    size_t sz = a[2] ? a[2] : ((desc.Size > a[1]) ? (desc.Size - a[1]) : desc.Size);
    *static_cast<uint32_t*>(p32(a[3])) = px->lock_bounce.map(ptr64, std::max<size_t>(16, sz), a[4]);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_vb_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  if (px->is_shadow_vb) {
    if (px->real) {
      auto* vb = static_cast<IDirect3DVertexBuffer9*>(px->real);
      void* dst = nullptr;
      if (vb->Lock(0, px->vb_len, &dst, 0) >= 0 && dst) {
        std::memcpy(dst, px->vb_data, px->vb_len);
        vb->Unlock();
      }
    }
    return 0;
  }
  px->lock_bounce.unmap_copyback();
  return static_cast<uint32_t>(static_cast<IDirect3DVertexBuffer9*>(px->real)->Unlock());
}
uint32_t d3d9_ib_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* ib = static_cast<IDirect3DIndexBuffer9*>(px->real);
  void* ptr64 = nullptr;
  HRESULT hr = ib->Lock(a[1], a[2], &ptr64, a[4]);
  if (hr >= 0 && a[3]) {
    D3DINDEXBUFFER_DESC desc{};
    ib->GetDesc(&desc);
    size_t sz = a[2] ? a[2] : ((desc.Size > a[1]) ? (desc.Size - a[1]) : desc.Size);
    *static_cast<uint32_t*>(p32(a[3])) = px->lock_bounce.map(ptr64, std::max<size_t>(16, sz), a[4]);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_ib_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  px->lock_bounce.unmap_copyback();
  return static_cast<uint32_t>(static_cast<IDirect3DIndexBuffer9*>(px->real)->Unlock());
}

} // namespace

uint32_t get_vtbl_d3d9_surf32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("surf", 17, {
      {0,  {3, d3d9_QI}}, {1,  {1, d3d9_AddRef}}, {2,  {1, d3d9_Release}},
      {3,  {2, d3d9_res_GetDevice}}, {9,  {1, d3d9_res_PreLoad}}, {10, {1, d3d9_res_GetType}},
      {12, {2, d3d9_surf_GetDesc}}, {13, {4, d3d9_surf_LockRect}}, {14, {1, d3d9_surf_UnlockRect}},
      {15, {2, d3d9_surf_GetDC}},   {16, {2, d3d9_surf_ReleaseDC}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_d3d9_tex32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("tex", 22, {
      {0,  {3, d3d9_QI}}, {1,  {1, d3d9_AddRef}}, {2,  {1, d3d9_Release}},
      {3,  {2, d3d9_res_GetDevice}}, {9,  {1, d3d9_res_PreLoad}}, {10, {1, d3d9_res_GetType}},
      {13, {1, d3d9_tex_GetLevelCount}}, {17, {3, d3d9_tex_GetLevelDesc}}, {18, {3, d3d9_tex_GetSurfaceLevel}},
      {19, {5, d3d9_tex_LockRect}}, {20, {2, d3d9_tex_UnlockRect}}, {21, {2, d3d9_tex_AddDirtyRect}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_d3d9_sb32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("sb", 6, {
      {0,{3,d3d9_QI}}, {1,{1,d3d9_AddRef}}, {2,{1,d3d9_Release}},
      {3,{2,d3d9_sb_GetDevice}}, {4,{1,d3d9_sb_Capture}}, {5,{1,d3d9_sb_Apply}},
    });
  }
  return s_v;
}

uint32_t alloc_shadow_vb32(IDirect3DDevice9* dev, uint32_t len, uint32_t usage, uint32_t fvf, uint32_t pool) {
  ComProxy32* px = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_svb_pool_mtx);
    if (g_svb_pool_cnt > 0) px = g_svb_pool[--g_svb_pool_cnt];
  }
  if (!px) {
    px = static_cast<ComProxy32*>(low32_calloc(1, sizeof(ComProxy32)));
    px->vtbl32 = get_vtbl_d3d9_vb32();
    px->vb_data = static_cast<uint8_t*>(low32_malloc(kShadowVbMaxBytes));
  }
  px->real = nullptr;
  px->is_shadow_vb = true;
  px->shadow_refs = 1;
  px->vb_len = len;
  px->vb_usage = usage;
  px->vb_fvf = fvf;
  px->vb_pool = pool;
  px->vb_dev = dev;
  return to32(px);
}

IDirect3DVertexBuffer9* materialize_shadow_vb32(ComProxy32* px) {
  if (!px) return nullptr;
  if (!px->is_shadow_vb) return static_cast<IDirect3DVertexBuffer9*>(px->real);
  if (!px->real && px->vb_dev) {
    IDirect3DVertexBuffer9* vb = nullptr;
    if (px->vb_dev->CreateVertexBuffer(px->vb_len, px->vb_usage, px->vb_fvf,
                                       static_cast<D3DPOOL>(px->vb_pool), &vb, nullptr) >= 0 && vb) {
      void* dst = nullptr;
      if (vb->Lock(0, px->vb_len, &dst, 0) >= 0 && dst) {
        std::memcpy(dst, px->vb_data, px->vb_len);
        vb->Unlock();
      }
      px->real = vb;
    }
  }
  return static_cast<IDirect3DVertexBuffer9*>(px->real);
}

uint32_t get_vtbl_d3d9_vb32() {
  static uint32_t s_v = 0;
  if (!s_v) s_v = build_d3d9_vtbl("vb", 14, {
    {0,{3,d3d9_vb_QI}}, {1,{1,d3d9_vb_AddRef}}, {2,{1,d3d9_vb_Release}},
    {11,{5,d3d9_vb_Lock}}, {12,{1,d3d9_vb_Unlock}}, {13,{2,d3d9_vb_GetDesc}},
  });
  return s_v;
}
uint32_t get_vtbl_d3d9_ib32() {
  static uint32_t s_v = 0;
  if (!s_v) s_v = build_d3d9_vtbl("ib", 14, {{0,{3,d3d9_QI}},{1,{1,d3d9_AddRef}},{2,{1,d3d9_Release}},{11,{5,d3d9_ib_Lock}},{12,{1,d3d9_ib_Unlock}}});
  return s_v;
}
uint32_t get_vtbl_d3d9_simple32() {
  static uint32_t s_v = 0;
  if (!s_v) s_v = build_d3d9_vtbl("obj", 6, {{0,{3,d3d9_QI}},{1,{1,d3d9_AddRef}},{2,{1,d3d9_Release}}});
  return s_v;
}

} // namespace d3d9_impl
} // namespace urn::win32
