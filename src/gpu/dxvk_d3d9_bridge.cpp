#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/user32_win.hpp"
#include "gpu/dxvk_bridge.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#ifndef DXVK_NATIVE
#define DXVK_NATIVE 1
#endif
#include "d3d9.h"

namespace urn::win32 {

namespace {

using FnDirect3DCreate9   = IDirect3D9* (*)(UINT);
using FnDirect3DCreate9Ex = HRESULT (*)(UINT, IDirect3D9Ex**);

struct DxvkD3D9Lib {
  bool loaded = false;
  void* lib_d3d9 = nullptr;
  FnDirect3DCreate9   Direct3DCreate9 = nullptr;
  FnDirect3DCreate9Ex Direct3DCreate9Ex = nullptr;
};

DxvkD3D9Lib g_d3d9;
std::mutex g_d3d9_mtx;

bool ensure_dxvk_d3d9_loaded() {
  std::lock_guard<std::mutex> lock(g_d3d9_mtx);
  if (g_d3d9.loaded) return g_d3d9.Direct3DCreate9 != nullptr;
  g_d3d9.loaded = true;

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path self_dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
  std::vector<fs::path> dirs = {
    self_dir / "../out/dxvk-native/lib",
    fs::current_path(ec) / "out/dxvk-native/lib",
    self_dir,
  };
  setenv("DXVK_WSI_DRIVER", "SDL3", 0);
  for (const auto& d : dirs) {
    fs::path p = d / "libdxvk_d3d9.so";
    if (!fs::exists(p, ec)) continue;
    g_d3d9.lib_d3d9 = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (g_d3d9.lib_d3d9) {
      g_d3d9.Direct3DCreate9   = reinterpret_cast<FnDirect3DCreate9>(dlsym(g_d3d9.lib_d3d9, "Direct3DCreate9"));
      g_d3d9.Direct3DCreate9Ex = reinterpret_cast<FnDirect3DCreate9Ex>(dlsym(g_d3d9.lib_d3d9, "Direct3DCreate9Ex"));
      URN_INFO("d3d9", "Loaded DXVK-Native D3D9 from %s (WSI=SDL3)", p.string().c_str());
      return g_d3d9.Direct3DCreate9 != nullptr;
    }
  }
  // Android APK / system linker fallback (searches app lib/arm64-v8a/ & LD_LIBRARY_PATH)
  g_d3d9.lib_d3d9 = dlopen("libdxvk_d3d9.so", RTLD_NOW | RTLD_GLOBAL);
  if (g_d3d9.lib_d3d9) {
    g_d3d9.Direct3DCreate9   = reinterpret_cast<FnDirect3DCreate9>(dlsym(g_d3d9.lib_d3d9, "Direct3DCreate9"));
    g_d3d9.Direct3DCreate9Ex = reinterpret_cast<FnDirect3DCreate9Ex>(dlsym(g_d3d9.lib_d3d9, "Direct3DCreate9Ex"));
    URN_INFO("d3d9", "Loaded DXVK-Native D3D9 via linker search (WSI=SDL3)");
    return g_d3d9.Direct3DCreate9 != nullptr;
  }
  URN_WARN("d3d9", "libdxvk_d3d9.so not found!");
  return false;
}

// 32-bit Windows D3DPRESENT_PARAMETERS (56 bytes — 4-byte HWND at offset 28)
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

void pp32_to_dxvk(const D3DPRESENT_PARAMETERS32* src, D3DPRESENT_PARAMETERS* dst) {
  std::memset(dst, 0, sizeof(*dst));
  dst->BackBufferWidth            = src->BackBufferWidth;
  dst->BackBufferHeight           = src->BackBufferHeight;
  dst->BackBufferFormat           = static_cast<D3DFORMAT>(src->BackBufferFormat);
  dst->BackBufferCount            = src->BackBufferCount;
  dst->MultiSampleType            = static_cast<D3DMULTISAMPLE_TYPE>(src->MultiSampleType);
  dst->MultiSampleQuality         = src->MultiSampleQuality;
  dst->SwapEffect                 = static_cast<D3DSWAPEFFECT>(src->SwapEffect);
  dst->hDeviceWindow              = reinterpret_cast<HWND>(get_primary_sdl_window32());
  dst->Windowed                   = src->Windowed;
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
  uint32_t rows = full_h;
  if (rect && rect->bottom > rect->top) {
    rows = static_cast<uint32_t>(rect->bottom - rect->top);
  }
  rows = std::max<uint32_t>(1, rows);
  // Block-compressed DXT1..DXT5 formats use 4x4 texel blocks per pitch row
  uint32_t f = static_cast<uint32_t>(fmt);
  if (f == 0x31545844u || f == 0x32545844u || f == 0x33545844u || f == 0x34545844u || f == 0x35545844u) {
    rows = (rows + 3u) / 4u;
  }
  return rows;
}

struct ComProxy32 {
  uint32_t vtbl32 = 0;
  void*    real = nullptr; // native 64-bit DXVK COM object
  // Bounce buffer when 64-bit DXVK LockRect returns a >4GB staging pointer to a 32-bit guest
  void*    lock_real_bits = nullptr;
  void*    lock_low32_bits = nullptr;
  size_t   lock_bytes = 0;
  bool     lock_readonly = false;
};

uint32_t build_d3d9_vtbl(const char* iface, int num_slots,
                         const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(num_slots), sizeof(uint32_t)));
  for (int i = 0; i < num_slots; ++i) {
    std::string nm = std::string("__d3d9_") + iface + "_slot" + std::to_string(i);
    v[i] = to32(resolve_wow32_import("d3d9.dll", nm, 0, false, true));
  }
  for (const auto& [slot, spec] : methods) {
    std::string nm = std::string("__d3d9_") + iface + "_m" + std::to_string(slot);
    reg32_custom("d3d9.dll", nm, spec.first, spec.second);
    v[slot] = to32(resolve_wow32_import("d3d9.dll", nm, 0, false, true));
  }
  return to32(v);
}

uint32_t get_vtbl_d3d9_32();
uint32_t get_vtbl_d3d9_dev32();
uint32_t get_vtbl_d3d9_tex32();
uint32_t get_vtbl_d3d9_surf32();
uint32_t get_vtbl_d3d9_sb32();
uint32_t get_vtbl_d3d9_vb32();
uint32_t get_vtbl_d3d9_ib32();
uint32_t get_vtbl_d3d9_simple32();

uint32_t wrap_d3d9_obj(void* real, uint32_t vtbl32) {
  if (!real) return 0;
  auto* p = static_cast<ComProxy32*>(low32_calloc(1, sizeof(ComProxy32)));
  p->vtbl32 = vtbl32;
  p->real = real;
  return to32(p);
}

uint32_t d3d9_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy32*>(p32(a[0]));
  return static_cast<IUnknown*>(p->real)->AddRef();
}
uint32_t d3d9_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy32*>(p32(a[0]));
  ULONG r = static_cast<IUnknown*>(p->real)->Release();
  if (r == 0) low32_free(p);
  return r;
}
uint32_t d3d9_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* p = static_cast<ComProxy32*>(p32(a[0]));
  static_cast<IUnknown*>(p->real)->AddRef();
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}

// ---------------------------------------------------------------------------
// IDirect3DSurface9 / IDirect3DTexture9
// ---------------------------------------------------------------------------

uint32_t d3d9_surf_LockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* s = static_cast<IDirect3DSurface9*>(px->real);
  const auto* rect = static_cast<const RECT*>(p32(a[2]));
  D3DLOCKED_RECT lr{};
  HRESULT hr = s->LockRect(&lr, rect, a[3]);
  if (hr >= 0 && a[1]) {
    auto* out = static_cast<uint32_t*>(p32(a[1]));
    out[0] = static_cast<uint32_t>(lr.Pitch);
    if (is_low32_ptr(lr.pBits)) {
      out[1] = to32(lr.pBits);
      px->lock_low32_bits = nullptr;
    } else {
      D3DSURFACE_DESC desc{};
      s->GetDesc(&desc);
      size_t sz = static_cast<size_t>(lr.Pitch) * compute_d3d9_lock_rows(desc.Format, desc.Height, rect);
      void* low = low32_malloc(sz);
      if (low && !(a[3] & D3DLOCK_DISCARD)) std::memcpy(low, lr.pBits, sz);
      px->lock_real_bits = lr.pBits;
      px->lock_low32_bits = low;
      px->lock_bytes = sz;
      px->lock_readonly = (a[3] & D3DLOCK_READONLY) != 0;
      out[1] = to32(low);
    }
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_surf_UnlockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* s = static_cast<IDirect3DSurface9*>(px->real);
  if (px->lock_low32_bits) {
    if (!px->lock_readonly && px->lock_real_bits && px->lock_bytes > 0) {
      std::memcpy(px->lock_real_bits, px->lock_low32_bits, px->lock_bytes);
    }
    low32_free(px->lock_low32_bits);
    px->lock_low32_bits = nullptr;
    px->lock_real_bits = nullptr;
    px->lock_bytes = 0;
  }
  return static_cast<uint32_t>(s->UnlockRect());
}
uint32_t d3d9_surf_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(s->GetDesc(static_cast<D3DSURFACE_DESC*>(p32(a[1]))));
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

uint32_t get_vtbl_d3d9_surf32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("surf", 17, {
      {0,  {3, d3d9_QI}},
      {1,  {1, d3d9_AddRef}},
      {2,  {1, d3d9_Release}},
      {3,  {2, d3d9_res_GetDevice}},
      {9,  {1, d3d9_res_PreLoad}},
      {10, {1, d3d9_res_GetType}},
      {12, {2, d3d9_surf_GetDesc}},
      {13, {4, d3d9_surf_LockRect}},
      {14, {1, d3d9_surf_UnlockRect}},
    });
  }
  return s_v;
}

uint32_t d3d9_tex_GetLevelDesc(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<IDirect3DTexture9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(t->GetLevelDesc(a[1], static_cast<D3DSURFACE_DESC*>(p32(a[2]))));
}
uint32_t d3d9_tex_GetSurfaceLevel(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<IDirect3DTexture9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = t->GetSurfaceLevel(a[1], &s);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_tex_LockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* t = static_cast<IDirect3DTexture9*>(px->real);
  const auto* rect = static_cast<const RECT*>(p32(a[3]));
  D3DLOCKED_RECT lr{};
  HRESULT hr = t->LockRect(a[1], &lr, rect, a[4]);
  if (hr >= 0 && a[2]) {
    auto* out = static_cast<uint32_t*>(p32(a[2]));
    out[0] = static_cast<uint32_t>(lr.Pitch);
    if (is_low32_ptr(lr.pBits)) {
      out[1] = to32(lr.pBits);
      px->lock_low32_bits = nullptr;
    } else {
      D3DSURFACE_DESC desc{};
      t->GetLevelDesc(a[1], &desc);
      size_t sz = static_cast<size_t>(lr.Pitch) * compute_d3d9_lock_rows(desc.Format, desc.Height, rect);
      void* low = low32_malloc(sz);
      if (low && !(a[4] & D3DLOCK_DISCARD)) std::memcpy(low, lr.pBits, sz);
      px->lock_real_bits = lr.pBits;
      px->lock_low32_bits = low;
      px->lock_bytes = sz;
      px->lock_readonly = (a[4] & D3DLOCK_READONLY) != 0;
      out[1] = to32(low);
    }
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_tex_UnlockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* t = static_cast<IDirect3DTexture9*>(px->real);
  if (px->lock_low32_bits) {
    if (!px->lock_readonly && px->lock_real_bits && px->lock_bytes > 0) {
      std::memcpy(px->lock_real_bits, px->lock_low32_bits, px->lock_bytes);
    }
    low32_free(px->lock_low32_bits);
    px->lock_low32_bits = nullptr;
    px->lock_real_bits = nullptr;
    px->lock_bytes = 0;
  }
  return static_cast<uint32_t>(t->UnlockRect(a[1]));
}

uint32_t get_vtbl_d3d9_tex32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("tex", 22, {
      {0,  {3, d3d9_QI}},
      {1,  {1, d3d9_AddRef}},
      {2,  {1, d3d9_Release}},
      {3,  {2, d3d9_res_GetDevice}},
      {9,  {1, d3d9_res_PreLoad}},
      {10, {1, d3d9_res_GetType}},
      {13, {1, d3d9_tex_GetLevelCount}},
      {17, {3, d3d9_tex_GetLevelDesc}},
      {18, {3, d3d9_tex_GetSurfaceLevel}},
      {19, {5, d3d9_tex_LockRect}},
      {20, {2, d3d9_tex_UnlockRect}},
      {21, {2, d3d9_tex_AddDirtyRect}},
    });
  }
  return s_v;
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
  return static_cast<uint32_t>(static_cast<IDirect3DStateBlock9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->Apply());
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

// Vertex / Index buffer COM proxies (with low-4GB bounce buffer on Lock/Unlock)
uint32_t d3d9_vb_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* vb = static_cast<IDirect3DVertexBuffer9*>(px->real);
  void* ptr64 = nullptr;
  HRESULT hr = vb->Lock(a[1], a[2], &ptr64, a[4]);
  if (hr >= 0 && a[3]) {
    if (is_low32_ptr(ptr64)) {
      *static_cast<uint32_t*>(p32(a[3])) = to32(ptr64);
      px->lock_low32_bits = nullptr;
    } else {
      D3DVERTEXBUFFER_DESC desc{};
      vb->GetDesc(&desc);
      size_t sz = a[2] ? a[2] : ((desc.Size > a[1]) ? (desc.Size - a[1]) : desc.Size);
      void* low = low32_malloc(std::max<size_t>(16, sz));
      if (low && !(a[4] & D3DLOCK_DISCARD)) std::memcpy(low, ptr64, sz);
      px->lock_real_bits = ptr64; px->lock_low32_bits = low; px->lock_bytes = sz;
      px->lock_readonly = (a[4] & D3DLOCK_READONLY) != 0;
      *static_cast<uint32_t*>(p32(a[3])) = to32(low);
    }
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_vb_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* vb = static_cast<IDirect3DVertexBuffer9*>(px->real);
  if (px->lock_low32_bits) {
    if (!px->lock_readonly && px->lock_real_bits && px->lock_bytes) std::memcpy(px->lock_real_bits, px->lock_low32_bits, px->lock_bytes);
    low32_free(px->lock_low32_bits);
    px->lock_low32_bits = px->lock_real_bits = nullptr; px->lock_bytes = 0;
  }
  return static_cast<uint32_t>(vb->Unlock());
}
uint32_t d3d9_ib_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* ib = static_cast<IDirect3DIndexBuffer9*>(px->real);
  void* ptr64 = nullptr;
  HRESULT hr = ib->Lock(a[1], a[2], &ptr64, a[4]);
  if (hr >= 0 && a[3]) {
    if (is_low32_ptr(ptr64)) {
      *static_cast<uint32_t*>(p32(a[3])) = to32(ptr64);
      px->lock_low32_bits = nullptr;
    } else {
      D3DINDEXBUFFER_DESC desc{};
      ib->GetDesc(&desc);
      size_t sz = a[2] ? a[2] : ((desc.Size > a[1]) ? (desc.Size - a[1]) : desc.Size);
      void* low = low32_malloc(std::max<size_t>(16, sz));
      if (low && !(a[4] & D3DLOCK_DISCARD)) std::memcpy(low, ptr64, sz);
      px->lock_real_bits = ptr64; px->lock_low32_bits = low; px->lock_bytes = sz;
      px->lock_readonly = (a[4] & D3DLOCK_READONLY) != 0;
      *static_cast<uint32_t*>(p32(a[3])) = to32(low);
    }
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_ib_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* ib = static_cast<IDirect3DIndexBuffer9*>(px->real);
  if (px->lock_low32_bits) {
    if (!px->lock_readonly && px->lock_real_bits && px->lock_bytes) std::memcpy(px->lock_real_bits, px->lock_low32_bits, px->lock_bytes);
    low32_free(px->lock_low32_bits);
    px->lock_low32_bits = px->lock_real_bits = nullptr; px->lock_bytes = 0;
  }
  return static_cast<uint32_t>(ib->Unlock());
}
uint32_t get_vtbl_d3d9_vb32() {
  static uint32_t s_v = 0;
  if (!s_v) s_v = build_d3d9_vtbl("vb", 14, {{0,{3,d3d9_QI}},{1,{1,d3d9_AddRef}},{2,{1,d3d9_Release}},{11,{5,d3d9_vb_Lock}},{12,{1,d3d9_vb_Unlock}}});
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

// ---------------------------------------------------------------------------
// IDirect3DDevice9 (core slots)
// ---------------------------------------------------------------------------

uint32_t d3d9_dev_TestCooperativeLevel(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->TestCooperativeLevel());
}
uint32_t d3d9_dev_GetDeviceCaps(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetDeviceCaps(static_cast<D3DCAPS9*>(p32(a[1]))));
}
uint32_t d3d9_dev_Reset(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  D3DPRESENT_PARAMETERS pp{};
  if (a[1]) pp32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS32*>(p32(a[1])), &pp);
  HRESULT hr = dev->Reset(&pp);
  if (hr >= 0 && a[1]) pp_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS32*>(p32(a[1])));
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_Present(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  uint64_t t_p0 = perf::on_present_begin();
  HRESULT hr = dev->Present(
      static_cast<const RECT*>(p32(a[1])), static_cast<const RECT*>(p32(a[2])),
      nullptr, static_cast<const RGNDATA*>(p32(a[4])));
  uint64_t t_p1 = perf::on_present_begin();
  gpu::pace_present_frame(1);
  uint64_t t_p2 = perf::on_present_begin();
  perf::on_present_end(t_p0, t_p1, t_p2, 0, 0);
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetBackBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = dev->GetBackBuffer(a[1], a[2], static_cast<D3DBACKBUFFER_TYPE>(a[3]), &s);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_CreateTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DTexture9* t = nullptr;
  HRESULT hr = dev->CreateTexture(a[1], a[2], a[3], a[4], static_cast<D3DFORMAT>(a[5]),
                                  static_cast<D3DPOOL>(a[6]), &t, nullptr);
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (hr >= 0 && t) ? wrap_d3d9_obj(t, get_vtbl_d3d9_tex32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_BeginScene(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->BeginScene());
}
uint32_t d3d9_dev_EndScene(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->EndScene());
}
uint32_t d3d9_dev_Clear(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  float z = 1.0f;
  std::memcpy(&z, &a[5], 4);
  return static_cast<uint32_t>(dev->Clear(a[1], static_cast<const D3DRECT*>(p32(a[2])), a[3], a[4], z, a[6]));
}
uint32_t d3d9_dev_SetRenderState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetRenderState(static_cast<D3DRENDERSTATETYPE>(a[1]), a[2]));
}
uint32_t d3d9_dev_SetTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* tex = a[2] ? static_cast<IDirect3DBaseTexture9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetTexture(a[1], tex));
}
uint32_t d3d9_dev_SetViewport(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetViewport(static_cast<const D3DVIEWPORT9*>(p32(a[1]))));
}
uint32_t d3d9_dev_SetTextureStageState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetTextureStageState(a[1], static_cast<D3DTEXTURESTAGESTATETYPE>(a[2]), a[3]));
}
uint32_t d3d9_dev_SetSamplerState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetSamplerState(a[1], static_cast<D3DSAMPLERSTATETYPE>(a[2]), a[3]));
}
uint32_t d3d9_dev_SetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]),
                                                 static_cast<const D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d9_dev_SetFVF(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetFVF(a[1]));
}
uint32_t d3d9_dev_DrawPrimitive(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->DrawPrimitive(static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], a[3]));
}
uint32_t d3d9_dev_DrawIndexedPrimitive(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->DrawIndexedPrimitive(
      static_cast<D3DPRIMITIVETYPE>(a[1]), static_cast<INT>(a[2]), a[3], a[4], a[5], a[6]));
}
uint32_t d3d9_dev_DrawPrimitiveUP(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->DrawPrimitiveUP(
      static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], p32(a[3]), a[4]));
}
uint32_t d3d9_dev_DrawIndexedPrimitiveUP(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->DrawIndexedPrimitiveUP(
      static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], a[3], a[4], p32(a[5]),
      static_cast<D3DFORMAT>(a[6]), p32(a[7]), a[8]));
}
uint32_t d3d9_dev_SetRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s = a[2] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetRenderTarget(a[1], s));
}
uint32_t d3d9_dev_GetRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = dev->GetRenderTarget(a[1], &s);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_CreateOffscreenPlainSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = dev->CreateOffscreenPlainSurface(a[1], a[2], static_cast<D3DFORMAT>(a[3]),
                                                static_cast<D3DPOOL>(a[4]), &s, nullptr);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_StretchRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s1 = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* s2 = a[3] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[3]))->real) : nullptr;
  return static_cast<uint32_t>(dev->StretchRect(
      s1, static_cast<const RECT*>(p32(a[2])), s2, static_cast<const RECT*>(p32(a[4])),
      static_cast<D3DTEXTUREFILTERTYPE>(a[5])));
}
uint32_t d3d9_dev_ColorFill(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->ColorFill(s, static_cast<const RECT*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_UpdateSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s1 = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* s2 = a[3] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[3]))->real) : nullptr;
  return static_cast<uint32_t>(dev->UpdateSurface(
      s1, static_cast<const RECT*>(p32(a[2])), s2, static_cast<const POINT*>(p32(a[4]))));
}
uint32_t d3d9_dev_UpdateTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* t1 = a[1] ? static_cast<IDirect3DBaseTexture9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* t2 = a[2] ? static_cast<IDirect3DBaseTexture9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(dev->UpdateTexture(t1, t2));
}
uint32_t d3d9_dev_SetVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* vs = a[1] ? static_cast<IDirect3DVertexShader9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetVertexShader(vs));
}
uint32_t d3d9_dev_SetPixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* ps = a[1] ? static_cast<IDirect3DPixelShader9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetPixelShader(ps));
}
uint32_t d3d9_dev_CreateVertexBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DVertexBuffer9* vb = nullptr;
  HRESULT hr = dev->CreateVertexBuffer(a[1], a[2], a[3], static_cast<D3DPOOL>(a[4]), &vb, nullptr);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && vb) ? wrap_d3d9_obj(vb, get_vtbl_d3d9_vb32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_CreateIndexBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DIndexBuffer9* ib = nullptr;
  HRESULT hr = dev->CreateIndexBuffer(a[1], a[2], static_cast<D3DFORMAT>(a[3]), static_cast<D3DPOOL>(a[4]), &ib, nullptr);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && ib) ? wrap_d3d9_obj(ib, get_vtbl_d3d9_ib32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_CreateRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = dev->CreateRenderTarget(a[1], a[2], static_cast<D3DFORMAT>(a[3]), static_cast<D3DMULTISAMPLE_TYPE>(a[4]), a[5], static_cast<BOOL>(a[6]), &s, nullptr);
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_CreateDepthStencilSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = dev->CreateDepthStencilSurface(a[1], a[2], static_cast<D3DFORMAT>(a[3]), static_cast<D3DMULTISAMPLE_TYPE>(a[4]), a[5], static_cast<BOOL>(a[6]), &s, nullptr);
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_SetDepthStencilSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetDepthStencilSurface(s));
}
uint32_t d3d9_dev_GetDepthStencilSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = dev->GetDepthStencilSurface(&s);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_CreateVertexDeclaration(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DVertexDeclaration9* vd = nullptr;
  HRESULT hr = dev->CreateVertexDeclaration(static_cast<const D3DVERTEXELEMENT9*>(p32(a[1])), &vd);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && vd) ? wrap_d3d9_obj(vd, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_SetVertexDeclaration(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* vd = a[1] ? static_cast<IDirect3DVertexDeclaration9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetVertexDeclaration(vd));
}
uint32_t d3d9_dev_CreateVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DVertexShader9* vs = nullptr;
  HRESULT hr = dev->CreateVertexShader(static_cast<const DWORD*>(p32(a[1])), &vs);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && vs) ? wrap_d3d9_obj(vs, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_SetVertexShaderConstantF(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetVertexShaderConstantF(a[1], static_cast<const float*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_SetStreamSource(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* vb = a[2] ? static_cast<IDirect3DVertexBuffer9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetStreamSource(a[1], vb, a[3], a[4]));
}
uint32_t d3d9_dev_SetIndices(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* ib = a[1] ? static_cast<IDirect3DIndexBuffer9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetIndices(ib));
}
uint32_t d3d9_dev_CreatePixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DPixelShader9* ps = nullptr;
  HRESULT hr = dev->CreatePixelShader(static_cast<const DWORD*>(p32(a[1])), &ps);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && ps) ? wrap_d3d9_obj(ps, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_SetPixelShaderConstantF(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  return static_cast<uint32_t>(dev->SetPixelShaderConstantF(a[1], static_cast<const float*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_GetAvailableTextureMem(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetAvailableTextureMem();
}
uint32_t d3d9_dev_EvictManagedResources(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->EvictManagedResources());
}
uint32_t d3d9_dev_GetDirect3D(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3D9* d3d = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetDirect3D(&d3d);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && d3d) ? wrap_d3d9_obj(d3d, get_vtbl_d3d9_32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetDisplayMode(a[1], static_cast<D3DDISPLAYMODE*>(p32(a[2]))));
}
uint32_t d3d9_dev_GetCreationParameters(const uint32_t* a, cpu::Guest32Regs*) {
  D3DDEVICE_CREATION_PARAMETERS cp{};
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetCreationParameters(&cp);
  if (hr >= 0 && a[1]) {
    auto* out = static_cast<uint32_t*>(p32(a[1]));
    out[0] = cp.AdapterOrdinal;
    out[1] = static_cast<uint32_t>(cp.DeviceType);
    out[2] = 0x00100103u; // 4-byte 32-bit HWND
    out[3] = cp.BehaviorFlags;
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetRenderTargetData(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s1 = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* s2 = a[2] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(dev->GetRenderTargetData(s1, s2));
}
uint32_t d3d9_dev_GetFrontBufferData(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s = a[2] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(dev->GetFrontBufferData(a[1], s));
}
uint32_t d3d9_dev_GetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]), static_cast<D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d9_dev_MultiplyTransform(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->MultiplyTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]), static_cast<const D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d9_dev_GetViewport(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetViewport(static_cast<D3DVIEWPORT9*>(p32(a[1]))));
}
uint32_t d3d9_dev_SetMaterial(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetMaterial(static_cast<const D3DMATERIAL9*>(p32(a[1]))));
}
uint32_t d3d9_dev_GetMaterial(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetMaterial(static_cast<D3DMATERIAL9*>(p32(a[1]))));
}
uint32_t d3d9_dev_SetLight(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetLight(a[1], static_cast<const D3DLIGHT9*>(p32(a[2]))));
}
uint32_t d3d9_dev_GetLight(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetLight(a[1], static_cast<D3DLIGHT9*>(p32(a[2]))));
}
uint32_t d3d9_dev_LightEnable(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->LightEnable(a[1], static_cast<BOOL>(a[2])));
}
uint32_t d3d9_dev_GetLightEnable(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetLightEnable(a[1], static_cast<BOOL*>(p32(a[2]))));
}
uint32_t d3d9_dev_SetClipPlane(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetClipPlane(a[1], static_cast<const float*>(p32(a[2]))));
}
uint32_t d3d9_dev_GetClipPlane(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetClipPlane(a[1], static_cast<float*>(p32(a[2]))));
}
uint32_t d3d9_dev_GetRenderState(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetRenderState(static_cast<D3DRENDERSTATETYPE>(a[1]), static_cast<DWORD*>(p32(a[2]))));
}
uint32_t d3d9_dev_CreateStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DStateBlock9* sb = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(a[1]), &sb);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && sb) ? wrap_d3d9_obj(sb, get_vtbl_d3d9_sb32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_BeginStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->BeginStateBlock());
}
uint32_t d3d9_dev_EndStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DStateBlock9* sb = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->EndStateBlock(&sb);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && sb) ? wrap_d3d9_obj(sb, get_vtbl_d3d9_sb32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetTexture(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DBaseTexture9* t = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetTexture(a[1], &t);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && t) ? wrap_d3d9_obj(t, get_vtbl_d3d9_tex32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetTextureStageState(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetTextureStageState(a[1], static_cast<D3DTEXTURESTAGESTATETYPE>(a[2]), static_cast<DWORD*>(p32(a[3]))));
}
uint32_t d3d9_dev_GetSamplerState(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetSamplerState(a[1], static_cast<D3DSAMPLERSTATETYPE>(a[2]), static_cast<DWORD*>(p32(a[3]))));
}
uint32_t d3d9_dev_ValidateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->ValidateDevice(static_cast<DWORD*>(p32(a[1]))));
}
uint32_t d3d9_dev_SetScissorRect(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetScissorRect(static_cast<const RECT*>(p32(a[1]))));
}
uint32_t d3d9_dev_GetScissorRect(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetScissorRect(static_cast<RECT*>(p32(a[1]))));
}
uint32_t d3d9_dev_GetVertexDeclaration(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DVertexDeclaration9* vd = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetVertexDeclaration(&vd);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && vd) ? wrap_d3d9_obj(vd, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetFVF(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetFVF(static_cast<DWORD*>(p32(a[1]))));
}
uint32_t d3d9_dev_GetVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DVertexShader9* vs = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetVertexShader(&vs);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && vs) ? wrap_d3d9_obj(vs, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetVertexShaderConstantF(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetVertexShaderConstantF(a[1], static_cast<float*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_SetVertexShaderConstantI(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetVertexShaderConstantI(a[1], static_cast<const int*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_GetVertexShaderConstantI(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetVertexShaderConstantI(a[1], static_cast<int*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_SetVertexShaderConstantB(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetVertexShaderConstantB(a[1], static_cast<const BOOL*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_GetVertexShaderConstantB(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetVertexShaderConstantB(a[1], static_cast<BOOL*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_GetStreamSource(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DVertexBuffer9* vb = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetStreamSource(a[1], &vb, static_cast<UINT*>(p32(a[3])), static_cast<UINT*>(p32(a[4])));
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && vb) ? wrap_d3d9_obj(vb, get_vtbl_d3d9_vb32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_SetStreamSourceFreq(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetStreamSourceFreq(a[1], a[2]));
}
uint32_t d3d9_dev_GetStreamSourceFreq(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetStreamSourceFreq(a[1], static_cast<UINT*>(p32(a[2]))));
}
uint32_t d3d9_dev_GetIndices(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DIndexBuffer9* ib = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetIndices(&ib);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && ib) ? wrap_d3d9_obj(ib, get_vtbl_d3d9_ib32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetPixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DPixelShader9* ps = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetPixelShader(&ps);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && ps) ? wrap_d3d9_obj(ps, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetPixelShaderConstantF(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetPixelShaderConstantF(a[1], static_cast<float*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_SetPixelShaderConstantI(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetPixelShaderConstantI(a[1], static_cast<const int*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_GetPixelShaderConstantI(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetPixelShaderConstantI(a[1], static_cast<int*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_SetPixelShaderConstantB(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetPixelShaderConstantB(a[1], static_cast<const BOOL*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_GetPixelShaderConstantB(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetPixelShaderConstantB(a[1], static_cast<BOOL*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_CreateQuery(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DQuery9* q = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->CreateQuery(static_cast<D3DQUERYTYPE>(a[1]), a[2] ? &q : nullptr);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && q) ? wrap_d3d9_obj(q, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}

uint32_t get_vtbl_d3d9_dev32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("dev", 119, {
      {0,   {3, d3d9_QI}},
      {1,   {1, d3d9_AddRef}},
      {2,   {1, d3d9_Release}},
      {3,   {1, d3d9_dev_TestCooperativeLevel}},
      {4,   {1, d3d9_dev_GetAvailableTextureMem}},
      {5,   {1, d3d9_dev_EvictManagedResources}},
      {6,   {2, d3d9_dev_GetDirect3D}},
      {7,   {2, d3d9_dev_GetDeviceCaps}},
      {8,   {3, d3d9_dev_GetDisplayMode}},
      {9,   {2, d3d9_dev_GetCreationParameters}},
      {16,  {2, d3d9_dev_Reset}},
      {17,  {5, d3d9_dev_Present}},
      {18,  {5, d3d9_dev_GetBackBuffer}},
      {23,  {9, d3d9_dev_CreateTexture}},
      {26,  {7, d3d9_dev_CreateVertexBuffer}},
      {27,  {7, d3d9_dev_CreateIndexBuffer}},
      {28,  {9, d3d9_dev_CreateRenderTarget}},
      {29,  {9, d3d9_dev_CreateDepthStencilSurface}},
      {30,  {5, d3d9_dev_UpdateSurface}},
      {31,  {3, d3d9_dev_UpdateTexture}},
      {32,  {3, d3d9_dev_GetRenderTargetData}},
      {33,  {3, d3d9_dev_GetFrontBufferData}},
      {34,  {6, d3d9_dev_StretchRect}},
      {35,  {4, d3d9_dev_ColorFill}},
      {36,  {7, d3d9_dev_CreateOffscreenPlainSurface}},
      {37,  {3, d3d9_dev_SetRenderTarget}},
      {38,  {3, d3d9_dev_GetRenderTarget}},
      {39,  {2, d3d9_dev_SetDepthStencilSurface}},
      {40,  {2, d3d9_dev_GetDepthStencilSurface}},
      {41,  {1, d3d9_dev_BeginScene}},
      {42,  {1, d3d9_dev_EndScene}},
      {43,  {7, d3d9_dev_Clear}},
      {44,  {3, d3d9_dev_SetTransform}},
      {45,  {3, d3d9_dev_GetTransform}},
      {46,  {3, d3d9_dev_MultiplyTransform}},
      {47,  {2, d3d9_dev_SetViewport}},
      {48,  {2, d3d9_dev_GetViewport}},
      {49,  {2, d3d9_dev_SetMaterial}},
      {50,  {2, d3d9_dev_GetMaterial}},
      {51,  {3, d3d9_dev_SetLight}},
      {52,  {3, d3d9_dev_GetLight}},
      {53,  {3, d3d9_dev_LightEnable}},
      {54,  {3, d3d9_dev_GetLightEnable}},
      {55,  {3, d3d9_dev_SetClipPlane}},
      {56,  {3, d3d9_dev_GetClipPlane}},
      {57,  {3, d3d9_dev_SetRenderState}},
      {58,  {3, d3d9_dev_GetRenderState}},
      {59,  {3, d3d9_dev_CreateStateBlock}},
      {60,  {1, d3d9_dev_BeginStateBlock}},
      {61,  {2, d3d9_dev_EndStateBlock}},
      {64,  {3, d3d9_dev_GetTexture}},
      {65,  {3, d3d9_dev_SetTexture}},
      {66,  {4, d3d9_dev_GetTextureStageState}},
      {67,  {4, d3d9_dev_SetTextureStageState}},
      {68,  {4, d3d9_dev_GetSamplerState}},
      {69,  {4, d3d9_dev_SetSamplerState}},
      {70,  {2, d3d9_dev_ValidateDevice}},
      {75,  {2, d3d9_dev_SetScissorRect}},
      {76,  {2, d3d9_dev_GetScissorRect}},
      {81,  {4, d3d9_dev_DrawPrimitive}},
      {82,  {7, d3d9_dev_DrawIndexedPrimitive}},
      {83,  {5, d3d9_dev_DrawPrimitiveUP}},
      {84,  {9, d3d9_dev_DrawIndexedPrimitiveUP}},
      {86,  {3, d3d9_dev_CreateVertexDeclaration}},
      {87,  {2, d3d9_dev_SetVertexDeclaration}},
      {88,  {2, d3d9_dev_GetVertexDeclaration}},
      {89,  {2, d3d9_dev_SetFVF}},
      {90,  {2, d3d9_dev_GetFVF}},
      {91,  {3, d3d9_dev_CreateVertexShader}},
      {92,  {2, d3d9_dev_SetVertexShader}},
      {93,  {2, d3d9_dev_GetVertexShader}},
      {94,  {4, d3d9_dev_SetVertexShaderConstantF}},
      {95,  {4, d3d9_dev_GetVertexShaderConstantF}},
      {96,  {4, d3d9_dev_SetVertexShaderConstantI}},
      {97,  {4, d3d9_dev_GetVertexShaderConstantI}},
      {98,  {4, d3d9_dev_SetVertexShaderConstantB}},
      {99,  {4, d3d9_dev_GetVertexShaderConstantB}},
      {100, {5, d3d9_dev_SetStreamSource}},
      {101, {5, d3d9_dev_GetStreamSource}},
      {102, {3, d3d9_dev_SetStreamSourceFreq}},
      {103, {3, d3d9_dev_GetStreamSourceFreq}},
      {104, {2, d3d9_dev_SetIndices}},
      {105, {2, d3d9_dev_GetIndices}},
      {106, {3, d3d9_dev_CreatePixelShader}},
      {107, {2, d3d9_dev_SetPixelShader}},
      {108, {2, d3d9_dev_GetPixelShader}},
      {109, {4, d3d9_dev_SetPixelShaderConstantF}},
      {110, {4, d3d9_dev_GetPixelShaderConstantF}},
      {111, {4, d3d9_dev_SetPixelShaderConstantI}},
      {112, {4, d3d9_dev_GetPixelShaderConstantI}},
      {113, {4, d3d9_dev_SetPixelShaderConstantB}},
      {114, {4, d3d9_dev_GetPixelShaderConstantB}},
      {118, {3, d3d9_dev_CreateQuery}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirect3D9 (slots 0..16)
// ---------------------------------------------------------------------------

uint32_t d3d9_GetAdapterCount(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetAdapterCount();
}
uint32_t d3d9_GetAdapterIdentifier(const uint32_t* a, cpu::Guest32Regs*) {
  // sizeof(D3DADAPTER_IDENTIFIER9) is 1104 on 64-bit host vs 1100 on 32-bit x86!
  if (!a[3]) return 0x8876086Cu;
  D3DADAPTER_IDENTIFIER9 id64{};
  HRESULT hr = static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetAdapterIdentifier(a[1], a[2], &id64);
  if (hr >= 0) std::memcpy(p32(a[3]), &id64, 1100);
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_GetAdapterModeCount(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetAdapterModeCount(a[1], static_cast<D3DFORMAT>(a[2]));
}
uint32_t d3d9_EnumAdapterModes(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->EnumAdapterModes(a[1], static_cast<D3DFORMAT>(a[2]), a[3], static_cast<D3DDISPLAYMODE*>(p32(a[4]))));
}
uint32_t d3d9_GetAdapterDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetAdapterDisplayMode(a[1], static_cast<D3DDISPLAYMODE*>(p32(a[2]))));
}
uint32_t d3d9_CheckDeviceType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->CheckDeviceType(a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
                        static_cast<D3DFORMAT>(a[4]), static_cast<BOOL>(a[5])));
}
uint32_t d3d9_CheckDeviceFormat(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->CheckDeviceFormat(a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
                          a[4], static_cast<D3DRESOURCETYPE>(a[5]), static_cast<D3DFORMAT>(a[6])));
}
uint32_t d3d9_CheckDeviceMultiSampleType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->CheckDeviceMultiSampleType(a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
                                   static_cast<BOOL>(a[4]), static_cast<D3DMULTISAMPLE_TYPE>(a[5]),
                                   static_cast<DWORD*>(p32(a[6]))));
}
uint32_t d3d9_CheckDepthStencilMatch(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->CheckDepthStencilMatch(a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
                               static_cast<D3DFORMAT>(a[4]), static_cast<D3DFORMAT>(a[5])));
}
uint32_t d3d9_GetDeviceCaps(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetDeviceCaps(a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DCAPS9*>(p32(a[3]))));
}
uint32_t d3d9_GetAdapterMonitor(const uint32_t*, cpu::Guest32Regs*) { return 0x00010001u; }
uint32_t d3d9_CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  auto* d3d = static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  D3DPRESENT_PARAMETERS pp{};
  if (a[5]) pp32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS32*>(p32(a[5])), &pp);
  IDirect3DDevice9* dev = nullptr;
  HRESULT hr = d3d->CreateDevice(a[1], static_cast<D3DDEVTYPE>(a[2]),
                                 reinterpret_cast<HWND>(get_primary_sdl_window32()),
                                 a[4], &pp, &dev);
  if (hr >= 0 && a[5]) pp_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS32*>(p32(a[5])));
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = (hr >= 0 && dev) ? wrap_d3d9_obj(dev, get_vtbl_d3d9_dev32()) : 0;
  URN_INFO("d3d9", "IDirect3D9::CreateDevice(%ux%u) -> hr=0x%x dev=%p",
           pp.BackBufferWidth, pp.BackBufferHeight, static_cast<unsigned>(hr), static_cast<void*>(dev));
  return static_cast<uint32_t>(hr);
}

uint32_t get_vtbl_d3d9_32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("d3d9", 17, {
      {0,  {3, d3d9_QI}},
      {1,  {1, d3d9_AddRef}},
      {2,  {1, d3d9_Release}},
      {4,  {1, d3d9_GetAdapterCount}},
      {5,  {4, d3d9_GetAdapterIdentifier}},
      {6,  {3, d3d9_GetAdapterModeCount}},
      {7,  {5, d3d9_EnumAdapterModes}},
      {8,  {3, d3d9_GetAdapterDisplayMode}},
      {9,  {6, d3d9_CheckDeviceType}},
      {10, {7, d3d9_CheckDeviceFormat}},
      {11, {7, d3d9_CheckDeviceMultiSampleType}},
      {12, {6, d3d9_CheckDepthStencilMatch}},
      {14, {4, d3d9_GetDeviceCaps}},
      {15, {2, d3d9_GetAdapterMonitor}},
      {16, {7, d3d9_CreateDevice}},
    });
  }
  return s_v;
}

uint32_t w32_Direct3DCreate9(const uint32_t* a, cpu::Guest32Regs*) {
  if (!ensure_dxvk_d3d9_loaded()) return 0;
  IDirect3D9* real = nullptr;
  try {
    real = g_d3d9.Direct3DCreate9(a[0]);
  } catch (...) {
    URN_WARN("d3d9", "DXVK-Native Direct3DCreate9(%u) threw an exception", a[0]);
    return 0;
  }
  if (!real) return 0;
  uint32_t p = wrap_d3d9_obj(real, get_vtbl_d3d9_32());
  URN_INFO("d3d9", "Direct3DCreate9(sdk=%u) -> DXVK-Native 0x%08x", a[0], p);
  return p;
}

uint32_t w32_Direct3DCreate9Ex(const uint32_t* a, cpu::Guest32Regs*) {
  if (!ensure_dxvk_d3d9_loaded() || !g_d3d9.Direct3DCreate9Ex || !a[1]) return 0x80004005u;
  IDirect3D9Ex* real = nullptr;
  HRESULT hr = 0x80004005u;
  try {
    hr = g_d3d9.Direct3DCreate9Ex(a[0], &real);
  } catch (...) {
    URN_WARN("d3d9", "DXVK-Native Direct3DCreate9Ex(%u) threw an exception", a[0]);
    *static_cast<uint32_t*>(p32(a[1])) = 0;
    return 0x80004005u;
  }
  *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && real) ? wrap_d3d9_obj(real, get_vtbl_d3d9_32()) : 0;
  return static_cast<uint32_t>(hr);
}

// Safe Win64 MS_ABI IDirect3D9 proxy (never exposes raw Linux SysV vtables to MS_ABI guest code!)
struct ComProxy64D3D9 {
  void** vtbl;
  IDirect3D9* real;
};

URN_MS_ABI HRESULT d3d9_64_QI(ComProxy64D3D9* self, const void*, void** ppv) {
  if (!ppv) return static_cast<HRESULT>(0x80004003u);
  self->real->AddRef();
  *ppv = self;
  return 0;
}
URN_MS_ABI ULONG d3d9_64_AddRef(ComProxy64D3D9* self) { return self->real->AddRef(); }
URN_MS_ABI ULONG d3d9_64_Release(ComProxy64D3D9* self) {
  ULONG r = self->real->Release();
  if (r == 0) delete self;
  return r;
}
URN_MS_ABI HRESULT d3d9_64_RegSwDev(ComProxy64D3D9*, void*) { return 0; }
URN_MS_ABI UINT    d3d9_64_GetAdapterCount(ComProxy64D3D9* s) { return s->real->GetAdapterCount(); }
URN_MS_ABI HRESULT d3d9_64_GetAdapterIdentifier(ComProxy64D3D9* s, UINT a, DWORD f, D3DADAPTER_IDENTIFIER9* id) {
  return s->real->GetAdapterIdentifier(a, f, id);
}
URN_MS_ABI UINT    d3d9_64_GetAdapterModeCount(ComProxy64D3D9* s, UINT a, D3DFORMAT fmt) {
  return s->real->GetAdapterModeCount(a, fmt);
}
URN_MS_ABI HRESULT d3d9_64_EnumAdapterModes(ComProxy64D3D9* s, UINT a, D3DFORMAT fmt, UINT m, D3DDISPLAYMODE* dm) {
  return s->real->EnumAdapterModes(a, fmt, m, dm);
}
URN_MS_ABI HRESULT d3d9_64_GetAdapterDisplayMode(ComProxy64D3D9* s, UINT a, D3DDISPLAYMODE* dm) {
  return s->real->GetAdapterDisplayMode(a, dm);
}
URN_MS_ABI HRESULT d3d9_64_CheckDeviceType(ComProxy64D3D9* s, UINT a, D3DDEVTYPE dt, D3DFORMAT df, D3DFORMAT bf, BOOL w) {
  return s->real->CheckDeviceType(a, dt, df, bf, w);
}
URN_MS_ABI HRESULT d3d9_64_CheckDeviceFormat(ComProxy64D3D9* s, UINT a, D3DDEVTYPE dt, D3DFORMAT af, DWORD u, D3DRESOURCETYPE rt, D3DFORMAT cf) {
  return s->real->CheckDeviceFormat(a, dt, af, u, rt, cf);
}
URN_MS_ABI HRESULT d3d9_64_CheckMultiSample(ComProxy64D3D9* s, UINT a, D3DDEVTYPE dt, D3DFORMAT sf, BOOL w, D3DMULTISAMPLE_TYPE ms, DWORD* q) {
  return s->real->CheckDeviceMultiSampleType(a, dt, sf, w, ms, q);
}
URN_MS_ABI HRESULT d3d9_64_CheckDSMatch(ComProxy64D3D9* s, UINT a, D3DDEVTYPE dt, D3DFORMAT af, D3DFORMAT rf, D3DFORMAT df) {
  return s->real->CheckDepthStencilMatch(a, dt, af, rf, df);
}
URN_MS_ABI HRESULT d3d9_64_CheckFmtConv(ComProxy64D3D9* s, UINT a, D3DDEVTYPE dt, D3DFORMAT sf, D3DFORMAT tf) {
  return s->real->CheckDeviceFormatConversion(a, dt, sf, tf);
}
URN_MS_ABI HRESULT d3d9_64_GetDeviceCaps(ComProxy64D3D9* s, UINT a, D3DDEVTYPE dt, D3DCAPS9* c) {
  return s->real->GetDeviceCaps(a, dt, c);
}
URN_MS_ABI HMONITOR d3d9_64_GetAdapterMonitor(ComProxy64D3D9*, UINT) {
  return reinterpret_cast<HMONITOR>(0x00010001ULL);
}
URN_MS_ABI HRESULT d3d9_64_CreateDevice(ComProxy64D3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, void** out) {
  // 64-bit Unity uses DXVK D3D11; return D3DERR_NOTAVAILABLE cleanly if D3D9 device creation is probed
  if (out) *out = nullptr;
  return static_cast<HRESULT>(0x8876086Au); // D3DERR_NOTAVAILABLE
}

URN_MS_ABI void* guest64_Direct3DCreate9(UINT sdk) {
  if (!ensure_dxvk_d3d9_loaded()) return nullptr;
  IDirect3D9* real = nullptr;
  try {
    real = g_d3d9.Direct3DCreate9(sdk);
  } catch (...) {
    return nullptr;
  }
  if (!real) return nullptr;
  static void* s_vtbl64[17] = {
    ::urn::cpu::wrap_com64_slot(&d3d9_64_QI),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_AddRef),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_Release),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_RegSwDev),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_GetAdapterCount),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_GetAdapterIdentifier),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_GetAdapterModeCount),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_EnumAdapterModes),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_GetAdapterDisplayMode),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_CheckDeviceType),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_CheckDeviceFormat),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_CheckMultiSample),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_CheckDSMatch),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_CheckFmtConv),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_GetDeviceCaps),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_GetAdapterMonitor),
    ::urn::cpu::wrap_com64_slot(&d3d9_64_CreateDevice),
  };
  return new ComProxy64D3D9{s_vtbl64, real};
}

} // namespace

void register_dxvk_d3d9_apis(Runtime& rt) {
  rt.register_api("d3d9.dll", "Direct3DCreate9", &guest64_Direct3DCreate9);
}

void register_wow32_d3d9() {
  reg32_custom("d3d9.dll", "Direct3DCreate9",   1, w32_Direct3DCreate9);
  reg32_custom("d3d9.dll", "Direct3DCreate9Ex", 2, w32_Direct3DCreate9Ex);
}

} // namespace urn::win32
