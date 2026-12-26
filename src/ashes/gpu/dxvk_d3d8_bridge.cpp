#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "ashes/wm/wm_core.hpp"
#include "cpu/x86_fast_stubs.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "tools/tas_driver.hpp"

#ifndef DXVK_NATIVE
#define DXVK_NATIVE 1
#endif
#include "d3d8.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace urn::win32 {

namespace {

struct D3DPRESENT_PARAMETERS8_32 {
  uint32_t BackBufferWidth;
  uint32_t BackBufferHeight;
  uint32_t BackBufferFormat;
  uint32_t BackBufferCount;
  uint32_t MultiSampleType;
  uint32_t SwapEffect;
  uint32_t hDeviceWindow;
  int32_t  Windowed;
  int32_t  EnableAutoDepthStencil;
  uint32_t AutoDepthStencilFormat;
  uint32_t Flags;
  uint32_t FullScreen_RefreshRateInHz;
  uint32_t FullScreen_PresentationInterval;
};
static_assert(sizeof(D3DPRESENT_PARAMETERS8_32) == 52);

struct D3DCREATION_PARAMS8_32 {
  uint32_t AdapterOrdinal;
  uint32_t DeviceType;
  uint32_t hFocusWindow;
  uint32_t BehaviorFlags;
};
static_assert(sizeof(D3DCREATION_PARAMS8_32) == 16);

struct D3D8DevCache {
  bool     recording_sb = false;
  bool     rs_valid[256]{};
  uint32_t rs_val[256]{};
  bool     tss_valid[8][32]{};
  uint32_t tss_val[8][32]{};
  bool     tex_valid[8]{};
  void*    tex_ptr[8]{};

  void invalidate() {
    std::memset(rs_valid, 0, sizeof(rs_valid));
    std::memset(tss_valid, 0, sizeof(tss_valid));
    std::memset(tex_valid, 0, sizeof(tex_valid));
  }
};

struct ComProxy8 {
  uint32_t vtbl32 = 0;
  void*    real = nullptr;
  void*    lock_real_bits = nullptr;
  void*    lock_low32_bits = nullptr;
  size_t   lock_bytes = 0;
  bool     lock_readonly = false;
  uint32_t lock_pitch = 0;
  uint32_t lock_rows = 0;
  uint32_t lock_row_bytes = 0;
  uint32_t focus_hwnd = 0;
  D3D8DevCache* dev_cache = nullptr;
};

using FnDirect3DCreate8 = IDirect3D8* (*)(UINT);

struct DxvkD3D8Lib {
  bool loaded = false;
  void* lib = nullptr;
  FnDirect3DCreate8 Direct3DCreate8 = nullptr;
};

DxvkD3D8Lib g_d3d8;
std::mutex g_d3d8_mtx;

bool ensure_dxvk_d3d8_loaded() {
  std::lock_guard<std::mutex> lock(g_d3d8_mtx);
  if (g_d3d8.loaded) return g_d3d8.Direct3DCreate8 != nullptr;
  g_d3d8.loaded = true;

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path exe_dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
  std::vector<fs::path> search_dirs;
  if (const char* env_dir = std::getenv("URN_DXVK_DIR"); env_dir && env_dir[0]) search_dirs.emplace_back(env_dir);
  search_dirs.push_back(exe_dir / ".." / "out" / "dxvk-native" / "lib");
  search_dirs.push_back(exe_dir / "lib");
  search_dirs.push_back(exe_dir);
  search_dirs.push_back(fs::current_path() / "out" / "dxvk-native" / "lib");

  setenv("DXVK_WSI_DRIVER", "SDL3", 0);
  for (const auto& d : search_dirs) {
    fs::path p = d / "libdxvk_d3d8.so";
    if (!fs::is_regular_file(p, ec)) continue;
    // Ensure libdxvk_d3d9.so is loaded globally first (d3d8 links against it).
    fs::path p9 = d / "libdxvk_d3d9.so";
    if (fs::is_regular_file(p9, ec)) (void)dlopen(p9.c_str(), RTLD_NOW | RTLD_GLOBAL);
    g_d3d8.lib = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (g_d3d8.lib) {
      g_d3d8.Direct3DCreate8 = reinterpret_cast<FnDirect3DCreate8>(dlsym(g_d3d8.lib, "Direct3DCreate8"));
      URN_INFO("d3d8", "Loaded DXVK-Native D3D8 from %s (WSI=SDL3)", p.string().c_str());
      return g_d3d8.Direct3DCreate8 != nullptr;
    }
  }
  (void)dlopen("libdxvk_d3d9.so", RTLD_NOW | RTLD_GLOBAL);
  g_d3d8.lib = dlopen("libdxvk_d3d8.so", RTLD_NOW | RTLD_GLOBAL);
  if (g_d3d8.lib) {
    g_d3d8.Direct3DCreate8 = reinterpret_cast<FnDirect3DCreate8>(dlsym(g_d3d8.lib, "Direct3DCreate8"));
    URN_INFO("d3d8", "Loaded DXVK-Native D3D8 via linker search (WSI=SDL3)");
    return g_d3d8.Direct3DCreate8 != nullptr;
  }
  URN_WARN("d3d8", "libdxvk_d3d8.so not found: %s", dlerror() ? dlerror() : "(unknown)");
  return false;
}

uint32_t build_d3d8_vtbl(const char* iface, int num_slots,
                         const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(num_slots), sizeof(uint32_t)));
  for (int i = 0; i < num_slots; ++i) {
    std::string nm = std::string("__d3d8_") + iface + "_slot" + std::to_string(i);
    v[i] = to32(resolve_wow32_import("d3d8.dll", nm, 0, false, true));
  }
  for (const auto& [slot, spec] : methods) {
    std::string nm = std::string("__d3d8_") + iface + "_m" + std::to_string(slot);
    reg32_custom("d3d8.dll", nm, spec.first, spec.second);
    v[slot] = to32(resolve_wow32_import("d3d8.dll", nm, 0, false, true));
  }
  return to32(v);
}

uint32_t wrap_d3d8_obj(void* real, uint32_t vtbl32, uint32_t focus_hwnd = 0) {
  if (!real) return 0;
  auto* p = static_cast<ComProxy8*>(low32_calloc(1, sizeof(ComProxy8)));
  p->vtbl32 = vtbl32;
  p->real = real;
  p->focus_hwnd = focus_hwnd;
  return to32(p);
}

void pp8_32_to_dxvk(const D3DPRESENT_PARAMETERS8_32* src, D3DPRESENT_PARAMETERS* dst, uint32_t focus_hw) {
  std::memset(dst, 0, sizeof(*dst));
  dst->BackBufferWidth                 = src->BackBufferWidth;
  dst->BackBufferHeight                = src->BackBufferHeight;
  dst->BackBufferFormat                = static_cast<D3DFORMAT>(src->BackBufferFormat);
  dst->BackBufferCount                 = src->BackBufferCount;
  dst->MultiSampleType                 = static_cast<D3DMULTISAMPLE_TYPE>(src->MultiSampleType);
  dst->SwapEffect                      = static_cast<D3DSWAPEFFECT>(src->SwapEffect);
  uint32_t hw = src->hDeviceWindow ? src->hDeviceWindow : focus_hw;
  if (!hw) hw = wm::primary_hwnd();
  SDL_Window* sdl_win = hw ? wm::sdl_window_for_hwnd(hw) : wm::primary_sdl_window();
  if (!sdl_win) sdl_win = wm::primary_sdl_window();
  dst->hDeviceWindow                   = reinterpret_cast<HWND>(sdl_win);
  dst->Windowed                        = src->Windowed;
  if (dst->Windowed && (dst->BackBufferWidth == 0 || dst->BackBufferHeight == 0)) {
    int32_t cw = 0, ch = 0;
    if (hw && wm::get_client_rect(hw, &cw, &ch) && cw >= 160 && ch >= 120) {
      if (dst->BackBufferWidth == 0)  dst->BackBufferWidth  = static_cast<UINT>(cw);
      if (dst->BackBufferHeight == 0) dst->BackBufferHeight = static_cast<UINT>(ch);
    }
  }
  dst->EnableAutoDepthStencil          = src->EnableAutoDepthStencil;
  dst->AutoDepthStencilFormat          = static_cast<D3DFORMAT>(src->AutoDepthStencilFormat);
  dst->Flags                           = src->Flags;
  dst->FullScreen_RefreshRateInHz      = src->FullScreen_RefreshRateInHz;
  dst->FullScreen_PresentationInterval = src->FullScreen_PresentationInterval;
}

void pp8_dxvk_to_32(const D3DPRESENT_PARAMETERS* src, D3DPRESENT_PARAMETERS8_32* dst) {
  dst->BackBufferWidth  = src->BackBufferWidth;
  dst->BackBufferHeight = src->BackBufferHeight;
  dst->BackBufferFormat = static_cast<uint32_t>(src->BackBufferFormat);
  dst->BackBufferCount  = src->BackBufferCount;
}

size_t compute_d3d8_lock_rows(D3DFORMAT fmt, uint32_t full_h, const RECT* rect) {
  uint32_t rows = full_h;
  if (rect && rect->bottom > rect->top) rows = static_cast<uint32_t>(rect->bottom - rect->top);
  rows = std::max<uint32_t>(1u, rows);
  uint32_t f = static_cast<uint32_t>(fmt);
  if (f == 0x31545844u || f == 0x32545844u || f == 0x33545844u || f == 0x34545844u || f == 0x35545844u) {
    rows = (rows + 3u) / 4u;
  }
  return rows;
}

uint32_t get_vtbl_d3d8_32();
uint32_t get_vtbl_d3d8_dev32();
uint32_t get_vtbl_d3d8_sc32();
uint32_t get_vtbl_d3d8_tex32();
uint32_t get_vtbl_d3d8_surf32();
uint32_t get_vtbl_d3d8_vb32();
uint32_t get_vtbl_d3d8_ib32();

uint32_t d3d8_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<IUnknown*>(static_cast<ComProxy8*>(p32(a[0]))->real)->AddRef();
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t d3d8_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IUnknown*>(static_cast<ComProxy8*>(p32(a[0]))->real)->AddRef();
}
uint32_t d3d8_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  ULONG r = static_cast<IUnknown*>(p->real)->Release();
  if (r == 0) {
    if (p->dev_cache) delete p->dev_cache;
    if (p->lock_low32_bits) low32_free(p->lock_low32_bits);
    low32_free(p);
  }
  return r;
}

void save_d3d8_backbuffer_png(IDirect3DDevice8* dev, const char* path, const RECT* src_rc = nullptr) {
  if (!dev || !path) return;
  IDirect3DSurface8* bb = nullptr;
  if (dev->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb) < 0 || !bb) return;
  D3DSURFACE_DESC desc{};
  bb->GetDesc(&desc);
  IDirect3DSurface8* sys = nullptr;
  if (dev->CreateImageSurface(desc.Width, desc.Height, desc.Format, &sys) >= 0 && sys) {
    if (dev->CopyRects(bb, nullptr, 0, sys, nullptr) >= 0) {
      D3DLOCKED_RECT lr{};
      if (sys->LockRect(&lr, nullptr, D3DLOCK_READONLY) >= 0 && lr.pBits) {
        int x0 = 0, y0 = 0, w = static_cast<int>(desc.Width), h = static_cast<int>(desc.Height);
        if (src_rc && src_rc->right > src_rc->left && src_rc->bottom > src_rc->top) {
          x0 = std::clamp<int>(src_rc->left, 0, w);
          y0 = std::clamp<int>(src_rc->top, 0, h);
          w  = std::clamp<int>(src_rc->right, x0, w) - x0;
          h  = std::clamp<int>(src_rc->bottom, y0, h) - y0;
        }
        auto* base = static_cast<uint8_t*>(lr.pBits) + static_cast<size_t>(y0) * lr.Pitch + static_cast<size_t>(x0) * 4u;
        if (SDL_Surface* surf = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_XRGB8888, base, lr.Pitch)) {
          SDL_SavePNG(surf, path);
          SDL_DestroySurface(surf);
        }
        sys->UnlockRect();
      }
    }
    sys->Release();
  }
  bb->Release();
}

// ---------------------------------------------------------------------------
// Surface8 & Texture8 LockRect / UnlockRect (<2 GB bounce buffer)
// ---------------------------------------------------------------------------
uint32_t d3d8_lock_rect_common(ComProxy8* p, const D3DSURFACE_DESC& desc,
                               const D3DLOCKED_RECT& lr, const RECT* rect,
                               uint32_t flags, uint32_t out_lr32) {
  size_t rows = compute_d3d8_lock_rows(desc.Format, desc.Height, rect);
  uint32_t pitch = static_cast<uint32_t>(std::max<int>(0, lr.Pitch));
  size_t bytes = std::max<size_t>(64, static_cast<size_t>(pitch) * rows);
  bool readonly = (flags & D3DLOCK_READONLY) != 0;

  if (p->lock_low32_bits && p->lock_bytes < bytes) {
    low32_free(p->lock_low32_bits);
    p->lock_low32_bits = nullptr;
    p->lock_bytes = 0;
  }
  if (!p->lock_low32_bits) {
    p->lock_low32_bits = low32_malloc(bytes);
    p->lock_bytes = p->lock_low32_bits ? bytes : 0;
  }
  p->lock_real_bits = lr.pBits;
  p->lock_readonly = readonly;
  p->lock_pitch = pitch;
  p->lock_rows = static_cast<uint32_t>(rows);
  p->lock_row_bytes = pitch;

  if (p->lock_low32_bits && lr.pBits && !(flags & D3DLOCK_DISCARD)) {
    std::memcpy(p->lock_low32_bits, lr.pBits, bytes);
  }
  if (out_lr32) {
    auto* out = static_cast<uint32_t*>(p32(out_lr32));
    out[0] = pitch;
    out[1] = to32(p->lock_low32_bits);
  }
  return 0;
}

void d3d8_unlock_rect_copyback(ComProxy8* p) {
  if (!p->lock_readonly && p->lock_real_bits && p->lock_low32_bits && p->lock_rows > 0 && p->lock_pitch > 0) {
    std::memcpy(p->lock_real_bits, p->lock_low32_bits,
                static_cast<size_t>(p->lock_pitch) * static_cast<size_t>(p->lock_rows));
  }
  p->lock_real_bits = nullptr;
}

// ---------------------------------------------------------------------------
// IDirect3DSurface8 (slots 0..10)
// ---------------------------------------------------------------------------
uint32_t d3d8_surf_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DDevice8* d = nullptr;
  HRESULT hr = static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetDevice(&d);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && d) ? wrap_d3d8_obj(d, get_vtbl_d3d8_dev32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_surf_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[0]))->real)
      ->GetDesc(static_cast<D3DSURFACE_DESC*>(p32(a[1]))));
}
uint32_t d3d8_surf_LockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  auto* s = static_cast<IDirect3DSurface8*>(p->real);
  D3DSURFACE_DESC desc{};
  s->GetDesc(&desc);
  D3DLOCKED_RECT lr{};
  const auto* rect = static_cast<const RECT*>(p32(a[2]));
  HRESULT hr = s->LockRect(&lr, rect, a[3]);
  if (hr < 0) return static_cast<uint32_t>(hr);
  return d3d8_lock_rect_common(p, desc, lr, rect, a[3], a[1]);
}
uint32_t d3d8_surf_UnlockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  d3d8_unlock_rect_copyback(p);
  return static_cast<uint32_t>(static_cast<IDirect3DSurface8*>(p->real)->UnlockRect());
}

uint32_t get_vtbl_d3d8_surf32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("surf", 11, {
      {0,  {3, d3d8_QI}},
      {1,  {1, d3d8_AddRef}},
      {2,  {1, d3d8_Release}},
      {3,  {2, d3d8_surf_GetDevice}},
      {8,  {2, d3d8_surf_GetDesc}},
      {9,  {4, d3d8_surf_LockRect}},
      {10, {1, d3d8_surf_UnlockRect}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirect3DTexture8 (slots 0..18)
// ---------------------------------------------------------------------------
uint32_t d3d8_tex_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DDevice8* d = nullptr;
  HRESULT hr = static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetDevice(&d);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && d) ? wrap_d3d8_obj(d, get_vtbl_d3d8_dev32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_tex_SetPriority(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->SetPriority(a[1]);
}
uint32_t d3d8_tex_GetPriority(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetPriority();
}
uint32_t d3d8_tex_PreLoad(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->PreLoad();
  return 0;
}
uint32_t d3d8_tex_GetType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetType());
}
uint32_t d3d8_tex_SetLOD(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->SetLOD(a[1]);
}
uint32_t d3d8_tex_GetLOD(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetLOD();
}
uint32_t d3d8_tex_GetLevelCount(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetLevelCount();
}
uint32_t d3d8_tex_GetLevelDesc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)
      ->GetLevelDesc(a[1], static_cast<D3DSURFACE_DESC*>(p32(a[2]))));
}
uint32_t d3d8_tex_GetSurfaceLevel(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)->GetSurfaceLevel(a[1], &s);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_tex_LockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  auto* t = static_cast<IDirect3DTexture8*>(p->real);
  D3DSURFACE_DESC desc{};
  t->GetLevelDesc(a[1], &desc);
  D3DLOCKED_RECT lr{};
  const auto* rect = static_cast<const RECT*>(p32(a[3]));
  HRESULT hr = t->LockRect(a[1], &lr, rect, a[4]);
  if (hr < 0) return static_cast<uint32_t>(hr);
  return d3d8_lock_rect_common(p, desc, lr, rect, a[4], a[2]);
}
uint32_t d3d8_tex_UnlockRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  d3d8_unlock_rect_copyback(p);
  return static_cast<uint32_t>(static_cast<IDirect3DTexture8*>(p->real)->UnlockRect(a[1]));
}
uint32_t d3d8_tex_AddDirtyRect(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DTexture8*>(static_cast<ComProxy8*>(p32(a[0]))->real)
      ->AddDirtyRect(static_cast<const RECT*>(p32(a[1]))));
}

uint32_t get_vtbl_d3d8_tex32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("tex", 19, {
      {0,  {3, d3d8_QI}},
      {1,  {1, d3d8_AddRef}},
      {2,  {1, d3d8_Release}},
      {3,  {2, d3d8_tex_GetDevice}},
      {7,  {2, d3d8_tex_SetPriority}},
      {8,  {1, d3d8_tex_GetPriority}},
      {9,  {1, d3d8_tex_PreLoad}},
      {10, {1, d3d8_tex_GetType}},
      {11, {2, d3d8_tex_SetLOD}},
      {12, {1, d3d8_tex_GetLOD}},
      {13, {1, d3d8_tex_GetLevelCount}},
      {14, {3, d3d8_tex_GetLevelDesc}},
      {15, {3, d3d8_tex_GetSurfaceLevel}},
      {16, {5, d3d8_tex_LockRect}},
      {17, {2, d3d8_tex_UnlockRect}},
      {18, {2, d3d8_tex_AddDirtyRect}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirect3DVertexBuffer8 & IDirect3DIndexBuffer8 (slots 0..13)
// ---------------------------------------------------------------------------
uint32_t d3d8_vb_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  auto* vb = static_cast<IDirect3DVertexBuffer8*>(p->real);
  D3DVERTEXBUFFER_DESC desc{};
  vb->GetDesc(&desc);
  uint32_t off = a[1], sz = a[2] ? a[2] : (desc.Size > off ? desc.Size - off : 0);
  BYTE* real_ptr = nullptr;
  HRESULT hr = vb->Lock(off, a[2], &real_ptr, a[4]);
  if (hr < 0) return static_cast<uint32_t>(hr);
  size_t bytes = std::max<size_t>(16, sz);
  if (p->lock_low32_bits && p->lock_bytes < bytes) {
    low32_free(p->lock_low32_bits);
    p->lock_low32_bits = nullptr;
    p->lock_bytes = 0;
  }
  if (!p->lock_low32_bits) {
    p->lock_low32_bits = low32_malloc(bytes);
    p->lock_bytes = p->lock_low32_bits ? bytes : 0;
  }
  p->lock_real_bits = real_ptr;
  p->lock_readonly = (a[4] & D3DLOCK_READONLY) != 0;
  p->lock_rows = 1;
  p->lock_pitch = static_cast<uint32_t>(sz);
  if (p->lock_low32_bits && real_ptr && sz > 0 && !(a[4] & D3DLOCK_DISCARD)) {
    std::memcpy(p->lock_low32_bits, real_ptr, sz);
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(p->lock_low32_bits);
  return 0;
}
uint32_t d3d8_vb_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  if (!p->lock_readonly && p->lock_real_bits && p->lock_low32_bits && p->lock_pitch > 0) {
    std::memcpy(p->lock_real_bits, p->lock_low32_bits, p->lock_pitch);
  }
  p->lock_real_bits = nullptr;
  return static_cast<uint32_t>(static_cast<IDirect3DVertexBuffer8*>(p->real)->Unlock());
}
uint32_t d3d8_vb_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DVertexBuffer8*>(static_cast<ComProxy8*>(p32(a[0]))->real)
      ->GetDesc(static_cast<D3DVERTEXBUFFER_DESC*>(p32(a[1]))));
}

uint32_t get_vtbl_d3d8_vb32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("vb", 14, {
      {0,  {3, d3d8_QI}},
      {1,  {1, d3d8_AddRef}},
      {2,  {1, d3d8_Release}},
      {3,  {2, d3d8_tex_GetDevice}},
      {11, {5, d3d8_vb_Lock}},
      {12, {1, d3d8_vb_Unlock}},
      {13, {2, d3d8_vb_GetDesc}},
    });
  }
  return s_v;
}

uint32_t d3d8_ib_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  auto* ib = static_cast<IDirect3DIndexBuffer8*>(p->real);
  D3DINDEXBUFFER_DESC desc{};
  ib->GetDesc(&desc);
  uint32_t off = a[1], sz = a[2] ? a[2] : (desc.Size > off ? desc.Size - off : 0);
  BYTE* real_ptr = nullptr;
  HRESULT hr = ib->Lock(off, a[2], &real_ptr, a[4]);
  if (hr < 0) return static_cast<uint32_t>(hr);
  size_t bytes = std::max<size_t>(16, sz);
  if (p->lock_low32_bits && p->lock_bytes < bytes) {
    low32_free(p->lock_low32_bits);
    p->lock_low32_bits = nullptr;
    p->lock_bytes = 0;
  }
  if (!p->lock_low32_bits) {
    p->lock_low32_bits = low32_malloc(bytes);
    p->lock_bytes = p->lock_low32_bits ? bytes : 0;
  }
  p->lock_real_bits = real_ptr;
  p->lock_readonly = (a[4] & D3DLOCK_READONLY) != 0;
  p->lock_rows = 1;
  p->lock_pitch = static_cast<uint32_t>(sz);
  if (p->lock_low32_bits && real_ptr && sz > 0 && !(a[4] & D3DLOCK_DISCARD)) {
    std::memcpy(p->lock_low32_bits, real_ptr, sz);
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = to32(p->lock_low32_bits);
  return 0;
}
uint32_t d3d8_ib_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy8*>(p32(a[0]));
  if (!p->lock_readonly && p->lock_real_bits && p->lock_low32_bits && p->lock_pitch > 0) {
    std::memcpy(p->lock_real_bits, p->lock_low32_bits, p->lock_pitch);
  }
  p->lock_real_bits = nullptr;
  return static_cast<uint32_t>(static_cast<IDirect3DIndexBuffer8*>(p->real)->Unlock());
}
uint32_t d3d8_ib_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DIndexBuffer8*>(static_cast<ComProxy8*>(p32(a[0]))->real)
      ->GetDesc(static_cast<D3DINDEXBUFFER_DESC*>(p32(a[1]))));
}

uint32_t get_vtbl_d3d8_ib32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("ib", 14, {
      {0,  {3, d3d8_QI}},
      {1,  {1, d3d8_AddRef}},
      {2,  {1, d3d8_Release}},
      {3,  {2, d3d8_tex_GetDevice}},
      {11, {5, d3d8_ib_Lock}},
      {12, {1, d3d8_ib_Unlock}},
      {13, {2, d3d8_ib_GetDesc}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirect3DSwapChain8 (slots 0..4)
// ---------------------------------------------------------------------------
uint32_t d3d8_sc_Present(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<IDirect3DSwapChain8*>(static_cast<ComProxy8*>(p32(a[0]))->real);
  return static_cast<uint32_t>(sc->Present(
      static_cast<const RECT*>(p32(a[1])), static_cast<const RECT*>(p32(a[2])),
      nullptr, static_cast<const RGNDATA*>(p32(a[4]))));
}
uint32_t d3d8_sc_GetBackBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<IDirect3DSwapChain8*>(static_cast<ComProxy8*>(p32(a[0]))->real);
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = sc->GetBackBuffer(a[1], static_cast<D3DBACKBUFFER_TYPE>(a[2]), &s);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}

uint32_t get_vtbl_d3d8_sc32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("sc", 5, {
      {0, {3, d3d8_QI}},
      {1, {1, d3d8_AddRef}},
      {2, {1, d3d8_Release}},
      {3, {5, d3d8_sc_Present}},
      {4, {4, d3d8_sc_GetBackBuffer}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirect3DDevice8 (slots 0..96)
// ---------------------------------------------------------------------------
#define D8DEV(a) static_cast<IDirect3DDevice8*>(static_cast<ComProxy8*>(p32((a)[0]))->real)

uint32_t d3d8_dev_TestCooperativeLevel(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->TestCooperativeLevel());
}
uint32_t d3d8_dev_GetAvailableTextureMem(const uint32_t* a, cpu::Guest32Regs*) {
  return D8DEV(a)->GetAvailableTextureMem();
}
uint32_t d3d8_dev_ResourceManagerDiscardBytes(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->ResourceManagerDiscardBytes(a[1]));
}
uint32_t d3d8_dev_GetDirect3D(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3D8* d = nullptr;
  HRESULT hr = D8DEV(a)->GetDirect3D(&d);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && d) ? wrap_d3d8_obj(d, get_vtbl_d3d8_32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_GetDeviceCaps(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetDeviceCaps(static_cast<D3DCAPS8*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetDisplayMode(static_cast<D3DDISPLAYMODE*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetCreationParameters(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  D3DDEVICE_CREATION_PARAMETERS cp{};
  HRESULT hr = static_cast<IDirect3DDevice8*>(px->real)->GetCreationParameters(&cp);
  if (hr >= 0 && a[1]) {
    auto* out = static_cast<D3DCREATION_PARAMS8_32*>(p32(a[1]));
    out->AdapterOrdinal = cp.AdapterOrdinal;
    out->DeviceType = static_cast<uint32_t>(cp.DeviceType);
    out->hFocusWindow = px->focus_hwnd;
    out->BehaviorFlags = cp.BehaviorFlags;
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CursorNoop4(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d3d8_dev_ShowCursor(const uint32_t*, cpu::Guest32Regs*)  { return 1; }
uint32_t d3d8_dev_CreateAdditionalSwapChain(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  D3DPRESENT_PARAMETERS pp{};
  if (a[1]) pp8_32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS8_32*>(p32(a[1])), &pp, px->focus_hwnd);
  IDirect3DSwapChain8* sc = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice8*>(px->real)->CreateAdditionalSwapChain(&pp, &sc);
  if (hr >= 0 && a[1]) pp8_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS8_32*>(p32(a[1])));
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && sc) ? wrap_d3d8_obj(sc, get_vtbl_d3d8_sc32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_Reset(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  if (px->dev_cache) px->dev_cache->invalidate();
  D3DPRESENT_PARAMETERS pp{};
  if (a[1]) pp8_32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS8_32*>(p32(a[1])), &pp, px->focus_hwnd);
  HRESULT hr = static_cast<IDirect3DDevice8*>(px->real)->Reset(&pp);
  if (hr >= 0 && a[1]) pp8_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS8_32*>(p32(a[1])));
  if (hr >= 0 && pp.BackBufferWidth >= 160 && pp.BackBufferHeight >= 120) {
    wm::notify_swapchain_size(static_cast<int32_t>(pp.BackBufferWidth), static_cast<int32_t>(pp.BackBufferHeight));
  }
  URN_INFO("d3d8", "IDirect3DDevice8::Reset(%ux%u fmt=%u win=%d) -> hr=0x%x",
           pp.BackBufferWidth, pp.BackBufferHeight, static_cast<unsigned>(pp.BackBufferFormat),
           static_cast<int>(pp.Windowed), static_cast<unsigned>(hr));
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_Present(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  auto* dev = static_cast<IDirect3DDevice8*>(px->real);
  static uint64_t s_d3d8_frames = 0;
  ++s_d3d8_frames;
  uint64_t t_p0 = perf::on_present_begin();
  const auto* src_rc = static_cast<const RECT*>(p32(a[1]));
  const auto* raw_dst_rc = static_cast<const RECT*>(p32(a[2]));
  RECT scaled_dst{};
  const RECT* dst_rc = raw_dst_rc;
  if (raw_dst_rc) {
    uint32_t hw = px->focus_hwnd ? px->focus_hwnd : wm::primary_hwnd();
    SDL_Window* swin = hw ? wm::sdl_window_for_hwnd(hw) : wm::primary_sdl_window();
    int32_t cw = 0, ch = 0;
    int sw = 0, sh = 0;
    if (swin && hw && wm::get_client_rect(hw, &cw, &ch) && cw > 0 && ch > 0) {
      SDL_GetWindowSizeInPixels(swin, &sw, &sh);
      if (sw > 0 && sh > 0 && (sw != cw || sh != ch)) {
        if (raw_dst_rc->left <= 0 && raw_dst_rc->top <= 0 &&
            raw_dst_rc->right >= cw && raw_dst_rc->bottom >= ch) {
          dst_rc = nullptr;
        } else {
          scaled_dst.left   = static_cast<LONG>((static_cast<int64_t>(raw_dst_rc->left)   * sw) / cw);
          scaled_dst.top    = static_cast<LONG>((static_cast<int64_t>(raw_dst_rc->top)    * sh) / ch);
          scaled_dst.right  = static_cast<LONG>((static_cast<int64_t>(raw_dst_rc->right)  * sw) / cw);
          scaled_dst.bottom = static_cast<LONG>((static_cast<int64_t>(raw_dst_rc->bottom) * sh) / ch);
          dst_rc = &scaled_dst;
        }
      }
    }
  }
  if (tas::is_active()) {
    struct ShotCtx { IDirect3DDevice8* dev; const RECT* src; };
    ShotCtx sctx{dev, src_rc};
    auto cb = [](void* ctx, const char* path) {
      auto* sc = static_cast<ShotCtx*>(ctx);
      save_d3d8_backbuffer_png(sc->dev, path, sc->src);
    };
    tas::on_frame_presented_sdl(s_d3d8_frames, cb, &sctx);
  }
  HRESULT hr = dev->Present(src_rc, dst_rc, nullptr, static_cast<const RGNDATA*>(p32(a[4])));
  uint64_t t_p1 = perf::on_present_begin();
  perf::on_present_end(t_p0, t_p1, t_p1, s_d3d8_frames, 0);
  if (s_d3d8_frames <= 5 || (s_d3d8_frames % 60) == 0) {
    URN_INFO("d3d8", "IDirect3DDevice8::Present frame #%llu (hr=0x%x)",
             static_cast<unsigned long long>(s_d3d8_frames), static_cast<unsigned>(hr));
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_GetBackBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = D8DEV(a)->GetBackBuffer(a[1], static_cast<D3DBACKBUFFER_TYPE>(a[2]), &s);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_GetRasterStatus(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetRasterStatus(static_cast<D3DRASTER_STATUS*>(p32(a[1]))));
}
uint32_t d3d8_dev_SetGammaRamp(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) D8DEV(a)->SetGammaRamp(a[1], static_cast<const D3DGAMMARAMP*>(p32(a[2])));
  return 0;
}
uint32_t d3d8_dev_GetGammaRamp(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) D8DEV(a)->GetGammaRamp(static_cast<D3DGAMMARAMP*>(p32(a[1])));
  return 0;
}
uint32_t d3d8_dev_CreateTexture(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DTexture8* t = nullptr;
  HRESULT hr = D8DEV(a)->CreateTexture(a[1], a[2], a[3], a[4],
      static_cast<D3DFORMAT>(a[5]), static_cast<D3DPOOL>(a[6]), &t);
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (hr >= 0 && t) ? wrap_d3d8_obj(t, get_vtbl_d3d8_tex32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CreateVertexBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DVertexBuffer8* vb = nullptr;
  HRESULT hr = D8DEV(a)->CreateVertexBuffer(a[1], a[2], a[3], static_cast<D3DPOOL>(a[4]), &vb);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && vb) ? wrap_d3d8_obj(vb, get_vtbl_d3d8_vb32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CreateIndexBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DIndexBuffer8* ib = nullptr;
  HRESULT hr = D8DEV(a)->CreateIndexBuffer(a[1], a[2], static_cast<D3DFORMAT>(a[3]), static_cast<D3DPOOL>(a[4]), &ib);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && ib) ? wrap_d3d8_obj(ib, get_vtbl_d3d8_ib32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CreateRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = D8DEV(a)->CreateRenderTarget(a[1], a[2], static_cast<D3DFORMAT>(a[3]),
      static_cast<D3DMULTISAMPLE_TYPE>(a[4]), static_cast<WINBOOL>(a[5]), &s);
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CreateDepthStencilSurface(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = D8DEV(a)->CreateDepthStencilSurface(a[1], a[2], static_cast<D3DFORMAT>(a[3]),
      static_cast<D3DMULTISAMPLE_TYPE>(a[4]), &s);
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CreateImageSurface(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = D8DEV(a)->CreateImageSurface(a[1], a[2], static_cast<D3DFORMAT>(a[3]), &s);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CopyRects(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s1 = a[1] ? static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[1]))->real) : nullptr;
  auto* s2 = a[4] ? static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[4]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->CopyRects(
      s1, static_cast<const RECT*>(p32(a[2])), a[3], s2, static_cast<const POINT*>(p32(a[5]))));
}
uint32_t d3d8_dev_UpdateTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t1 = a[1] ? static_cast<IDirect3DBaseTexture8*>(static_cast<ComProxy8*>(p32(a[1]))->real) : nullptr;
  auto* t2 = a[2] ? static_cast<IDirect3DBaseTexture8*>(static_cast<ComProxy8*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->UpdateTexture(t1, t2));
}
uint32_t d3d8_dev_GetFrontBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = a[1] ? static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->GetFrontBuffer(s));
}
uint32_t d3d8_dev_SetRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* rt = a[1] ? static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[1]))->real) : nullptr;
  auto* ds = a[2] ? static_cast<IDirect3DSurface8*>(static_cast<ComProxy8*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->SetRenderTarget(rt, ds));
}
uint32_t d3d8_dev_GetRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = D8DEV(a)->GetRenderTarget(&s);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_GetDepthStencilSurface(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSurface8* s = nullptr;
  HRESULT hr = D8DEV(a)->GetDepthStencilSurface(&s);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && s) ? wrap_d3d8_obj(s, get_vtbl_d3d8_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_BeginScene(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<uint32_t>(D8DEV(a)->BeginScene()); }
uint32_t d3d8_dev_EndScene(const uint32_t* a, cpu::Guest32Regs*)   { return static_cast<uint32_t>(D8DEV(a)->EndScene()); }
uint32_t d3d8_dev_Clear(const uint32_t* a, cpu::Guest32Regs*) {
  float z = 1.0f;
  std::memcpy(&z, &a[5], 4);
  return static_cast<uint32_t>(D8DEV(a)->Clear(a[1], static_cast<const D3DRECT*>(p32(a[2])), a[3], a[4], z, a[6]));
}
uint32_t d3d8_dev_SetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]), static_cast<const D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d8_dev_GetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]), static_cast<D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d8_dev_MultiplyTransform(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->MultiplyTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]), static_cast<const D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d8_dev_SetViewport(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetViewport(static_cast<const D3DVIEWPORT8*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetViewport(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetViewport(static_cast<D3DVIEWPORT8*>(p32(a[1]))));
}
uint32_t d3d8_dev_SetMaterial(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetMaterial(static_cast<const D3DMATERIAL8*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetMaterial(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetMaterial(static_cast<D3DMATERIAL8*>(p32(a[1]))));
}
uint32_t d3d8_dev_SetLight(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetLight(a[1], static_cast<const D3DLIGHT8*>(p32(a[2]))));
}
uint32_t d3d8_dev_GetLight(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetLight(a[1], static_cast<D3DLIGHT8*>(p32(a[2]))));
}
uint32_t d3d8_dev_LightEnable(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->LightEnable(a[1], static_cast<WINBOOL>(a[2])));
}
uint32_t d3d8_dev_GetLightEnable(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetLightEnable(a[1], static_cast<WINBOOL*>(p32(a[2]))));
}
uint32_t d3d8_dev_SetClipPlane(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetClipPlane(a[1], static_cast<const float*>(p32(a[2]))));
}
uint32_t d3d8_dev_GetClipPlane(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetClipPlane(a[1], static_cast<float*>(p32(a[2]))));
}
inline D3D8DevCache* d3d8_cache_for(ComProxy8* px) {
  if (!px->dev_cache) px->dev_cache = new D3D8DevCache{};
  return px->dev_cache;
}

uint32_t d3d8_dev_SetRenderState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  auto* c = d3d8_cache_for(px);
  if (!c->recording_sb && a[1] < 256u) {
    if (c->rs_valid[a[1]] && c->rs_val[a[1]] == a[2]) return 0;
    c->rs_valid[a[1]] = true;
    c->rs_val[a[1]] = a[2];
  }
  return static_cast<uint32_t>(static_cast<IDirect3DDevice8*>(px->real)->SetRenderState(
      static_cast<D3DRENDERSTATETYPE>(a[1]), a[2]));
}
uint32_t d3d8_dev_GetRenderState(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetRenderState(static_cast<D3DRENDERSTATETYPE>(a[1]), static_cast<DWORD*>(p32(a[2]))));
}
uint32_t d3d8_dev_BeginStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  d3d8_cache_for(px)->recording_sb = true;
  return static_cast<uint32_t>(static_cast<IDirect3DDevice8*>(px->real)->BeginStateBlock());
}
uint32_t d3d8_dev_EndStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  auto* c = d3d8_cache_for(px);
  c->recording_sb = false;
  c->invalidate();
  return static_cast<uint32_t>(static_cast<IDirect3DDevice8*>(px->real)->EndStateBlock(static_cast<DWORD*>(p32(a[1]))));
}
uint32_t d3d8_dev_ApplyStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  if (px->dev_cache) px->dev_cache->invalidate();
  return static_cast<uint32_t>(static_cast<IDirect3DDevice8*>(px->real)->ApplyStateBlock(a[1]));
}
uint32_t d3d8_dev_CaptureStateBlock(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<uint32_t>(D8DEV(a)->CaptureStateBlock(a[1])); }
uint32_t d3d8_dev_DeleteStateBlock(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<uint32_t>(D8DEV(a)->DeleteStateBlock(a[1])); }
uint32_t d3d8_dev_CreateStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(a[1]), static_cast<DWORD*>(p32(a[2]))));
}
uint32_t d3d8_dev_SetClipStatus(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetClipStatus(static_cast<const D3DCLIPSTATUS8*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetClipStatus(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetClipStatus(static_cast<D3DCLIPSTATUS8*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetTexture(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DBaseTexture8* t = nullptr;
  HRESULT hr = D8DEV(a)->GetTexture(a[1], &t);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && t) ? wrap_d3d8_obj(t, get_vtbl_d3d8_tex32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_SetTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  auto* t = a[2] ? static_cast<IDirect3DBaseTexture8*>(static_cast<ComProxy8*>(p32(a[2]))->real) : nullptr;
  auto* c = d3d8_cache_for(px);
  if (!c->recording_sb && a[1] < 8u) {
    if (c->tex_valid[a[1]] && c->tex_ptr[a[1]] == t) return 0;
    c->tex_valid[a[1]] = true;
    c->tex_ptr[a[1]] = t;
  }
  return static_cast<uint32_t>(static_cast<IDirect3DDevice8*>(px->real)->SetTexture(a[1], t));
}
uint32_t d3d8_dev_GetTextureStageState(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetTextureStageState(
      a[1], static_cast<D3DTEXTURESTAGESTATETYPE>(a[2]), static_cast<DWORD*>(p32(a[3]))));
}
uint32_t d3d8_dev_SetTextureStageState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy8*>(p32(a[0]));
  auto* c = d3d8_cache_for(px);
  if (!c->recording_sb && a[1] < 8u && a[2] < 32u) {
    if (c->tss_valid[a[1]][a[2]] && c->tss_val[a[1]][a[2]] == a[3]) return 0;
    c->tss_valid[a[1]][a[2]] = true;
    c->tss_val[a[1]][a[2]] = a[3];
  }
  return static_cast<uint32_t>(static_cast<IDirect3DDevice8*>(px->real)->SetTextureStageState(
      a[1], static_cast<D3DTEXTURESTAGESTATETYPE>(a[2]), a[3]));
}
uint32_t d3d8_dev_ValidateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->ValidateDevice(static_cast<DWORD*>(p32(a[1]))));
}
uint32_t d3d8_dev_GetInfo(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetInfo(a[1], p32(a[2]), a[3]));
}
uint32_t d3d8_dev_SetPaletteEntries(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetPaletteEntries(a[1], static_cast<const PALETTEENTRY*>(p32(a[2]))));
}
uint32_t d3d8_dev_GetPaletteEntries(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetPaletteEntries(a[1], static_cast<PALETTEENTRY*>(p32(a[2]))));
}
uint32_t d3d8_dev_SetCurrentTexturePalette(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetCurrentTexturePalette(a[1]));
}
uint32_t d3d8_dev_GetCurrentTexturePalette(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetCurrentTexturePalette(static_cast<UINT*>(p32(a[1]))));
}
uint32_t d3d8_dev_DrawPrimitive(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->DrawPrimitive(static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], a[3]));
}
uint32_t d3d8_dev_DrawIndexedPrimitive(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->DrawIndexedPrimitive(static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], a[3], a[4], a[5]));
}
uint32_t d3d8_dev_DrawPrimitiveUP(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->DrawPrimitiveUP(static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], p32(a[3]), a[4]));
}
uint32_t d3d8_dev_DrawIndexedPrimitiveUP(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->DrawIndexedPrimitiveUP(
      static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], a[3], a[4],
      p32(a[5]), static_cast<D3DFORMAT>(a[6]), p32(a[7]), a[8]));
}
uint32_t d3d8_dev_ProcessVertices(const uint32_t* a, cpu::Guest32Regs*) {
  auto* vb = a[4] ? static_cast<IDirect3DVertexBuffer8*>(static_cast<ComProxy8*>(p32(a[4]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->ProcessVertices(a[1], a[2], a[3], vb, a[5]));
}
uint32_t d3d8_dev_CreateVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->CreateVertexShader(
      static_cast<const DWORD*>(p32(a[1])), static_cast<const DWORD*>(p32(a[2])),
      static_cast<DWORD*>(p32(a[3])), a[4]));
}
uint32_t d3d8_dev_SetVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetVertexShader(a[1]));
}
uint32_t d3d8_dev_GetVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetVertexShader(static_cast<DWORD*>(p32(a[1]))));
}
uint32_t d3d8_dev_DeleteVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->DeleteVertexShader(a[1]));
}
uint32_t d3d8_dev_SetVertexShaderConstant(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetVertexShaderConstant(a[1], p32(a[2]), a[3]));
}
uint32_t d3d8_dev_GetVertexShaderConstant(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetVertexShaderConstant(a[1], p32(a[2]), a[3]));
}
uint32_t d3d8_dev_SetStreamSource(const uint32_t* a, cpu::Guest32Regs*) {
  auto* vb = a[2] ? static_cast<IDirect3DVertexBuffer8*>(static_cast<ComProxy8*>(p32(a[2]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->SetStreamSource(a[1], vb, a[3]));
}
uint32_t d3d8_dev_GetStreamSource(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DVertexBuffer8* vb = nullptr;
  HRESULT hr = D8DEV(a)->GetStreamSource(a[1], &vb, static_cast<UINT*>(p32(a[3])));
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && vb) ? wrap_d3d8_obj(vb, get_vtbl_d3d8_vb32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_SetIndices(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ib = a[1] ? static_cast<IDirect3DIndexBuffer8*>(static_cast<ComProxy8*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(D8DEV(a)->SetIndices(ib, a[2]));
}
uint32_t d3d8_dev_GetIndices(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DIndexBuffer8* ib = nullptr;
  HRESULT hr = D8DEV(a)->GetIndices(&ib, static_cast<UINT*>(p32(a[2])));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && ib) ? wrap_d3d8_obj(ib, get_vtbl_d3d8_ib32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_dev_CreatePixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->CreatePixelShader(
      static_cast<const DWORD*>(p32(a[1])), static_cast<DWORD*>(p32(a[2]))));
}
uint32_t d3d8_dev_SetPixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetPixelShader(a[1]));
}
uint32_t d3d8_dev_GetPixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetPixelShader(static_cast<DWORD*>(p32(a[1]))));
}
uint32_t d3d8_dev_DeletePixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->DeletePixelShader(a[1]));
}
uint32_t d3d8_dev_SetPixelShaderConstant(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->SetPixelShaderConstant(a[1], p32(a[2]), a[3]));
}
uint32_t d3d8_dev_GetPixelShaderConstant(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8DEV(a)->GetPixelShaderConstant(a[1], p32(a[2]), a[3]));
}

#undef D8DEV

uint32_t get_vtbl_d3d8_dev32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("dev", 97, {
      {0,  {3, d3d8_QI}},
      {1,  {1, d3d8_AddRef}},
      {2,  {1, d3d8_Release}},
      {3,  {1, d3d8_dev_TestCooperativeLevel}},
      {4,  {1, d3d8_dev_GetAvailableTextureMem}},
      {5,  {2, d3d8_dev_ResourceManagerDiscardBytes}},
      {6,  {2, d3d8_dev_GetDirect3D}},
      {7,  {2, d3d8_dev_GetDeviceCaps}},
      {8,  {2, d3d8_dev_GetDisplayMode}},
      {9,  {2, d3d8_dev_GetCreationParameters}},
      {10, {4, d3d8_dev_CursorNoop4}},
      {11, {4, d3d8_dev_CursorNoop4}},
      {12, {2, d3d8_dev_ShowCursor}},
      {13, {3, d3d8_dev_CreateAdditionalSwapChain}},
      {14, {2, d3d8_dev_Reset}},
      {15, {5, d3d8_dev_Present}},
      {16, {4, d3d8_dev_GetBackBuffer}},
      {17, {2, d3d8_dev_GetRasterStatus}},
      {18, {3, d3d8_dev_SetGammaRamp}},
      {19, {2, d3d8_dev_GetGammaRamp}},
      {20, {8, d3d8_dev_CreateTexture}},
      {23, {6, d3d8_dev_CreateVertexBuffer}},
      {24, {6, d3d8_dev_CreateIndexBuffer}},
      {25, {7, d3d8_dev_CreateRenderTarget}},
      {26, {6, d3d8_dev_CreateDepthStencilSurface}},
      {27, {5, d3d8_dev_CreateImageSurface}},
      {28, {6, d3d8_dev_CopyRects}},
      {29, {3, d3d8_dev_UpdateTexture}},
      {30, {2, d3d8_dev_GetFrontBuffer}},
      {31, {3, d3d8_dev_SetRenderTarget}},
      {32, {2, d3d8_dev_GetRenderTarget}},
      {33, {2, d3d8_dev_GetDepthStencilSurface}},
      {34, {1, d3d8_dev_BeginScene}},
      {35, {1, d3d8_dev_EndScene}},
      {36, {7, d3d8_dev_Clear}},
      {37, {3, d3d8_dev_SetTransform}},
      {38, {3, d3d8_dev_GetTransform}},
      {39, {3, d3d8_dev_MultiplyTransform}},
      {40, {2, d3d8_dev_SetViewport}},
      {41, {2, d3d8_dev_GetViewport}},
      {42, {2, d3d8_dev_SetMaterial}},
      {43, {2, d3d8_dev_GetMaterial}},
      {44, {3, d3d8_dev_SetLight}},
      {45, {3, d3d8_dev_GetLight}},
      {46, {3, d3d8_dev_LightEnable}},
      {47, {3, d3d8_dev_GetLightEnable}},
      {48, {3, d3d8_dev_SetClipPlane}},
      {49, {3, d3d8_dev_GetClipPlane}},
      {50, {3, d3d8_dev_SetRenderState}},
      {51, {3, d3d8_dev_GetRenderState}},
      {52, {1, d3d8_dev_BeginStateBlock}},
      {53, {2, d3d8_dev_EndStateBlock}},
      {54, {2, d3d8_dev_ApplyStateBlock}},
      {55, {2, d3d8_dev_CaptureStateBlock}},
      {56, {2, d3d8_dev_DeleteStateBlock}},
      {57, {3, d3d8_dev_CreateStateBlock}},
      {58, {2, d3d8_dev_SetClipStatus}},
      {59, {2, d3d8_dev_GetClipStatus}},
      {60, {3, d3d8_dev_GetTexture}},
      {61, {3, d3d8_dev_SetTexture}},
      {62, {4, d3d8_dev_GetTextureStageState}},
      {63, {4, d3d8_dev_SetTextureStageState}},
      {64, {2, d3d8_dev_ValidateDevice}},
      {65, {4, d3d8_dev_GetInfo}},
      {66, {3, d3d8_dev_SetPaletteEntries}},
      {67, {3, d3d8_dev_GetPaletteEntries}},
      {68, {2, d3d8_dev_SetCurrentTexturePalette}},
      {69, {2, d3d8_dev_GetCurrentTexturePalette}},
      {70, {4, d3d8_dev_DrawPrimitive}},
      {71, {6, d3d8_dev_DrawIndexedPrimitive}},
      {72, {5, d3d8_dev_DrawPrimitiveUP}},
      {73, {9, d3d8_dev_DrawIndexedPrimitiveUP}},
      {74, {6, d3d8_dev_ProcessVertices}},
      {75, {5, d3d8_dev_CreateVertexShader}},
      {76, {2, d3d8_dev_SetVertexShader}},
      {77, {2, d3d8_dev_GetVertexShader}},
      {78, {2, d3d8_dev_DeleteVertexShader}},
      {79, {4, d3d8_dev_SetVertexShaderConstant}},
      {80, {4, d3d8_dev_GetVertexShaderConstant}},
      {83, {4, d3d8_dev_SetStreamSource}},
      {84, {4, d3d8_dev_GetStreamSource}},
      {85, {3, d3d8_dev_SetIndices}},
      {86, {3, d3d8_dev_GetIndices}},
      {87, {3, d3d8_dev_CreatePixelShader}},
      {88, {2, d3d8_dev_SetPixelShader}},
      {89, {2, d3d8_dev_GetPixelShader}},
      {90, {2, d3d8_dev_DeletePixelShader}},
      {91, {4, d3d8_dev_SetPixelShaderConstant}},
      {92, {4, d3d8_dev_GetPixelShaderConstant}},
    });
    // Fast-path TestCooperativeLevel (slot 3): pure x86-32 `xor eax, eax; ret 4` (eliminates 85k+/s FEX exits).
    if (uint32_t fast_tcl = cpu::emit_x86_32_stdcall_ret_const(0u, 1u)) {
      static_cast<uint32_t*>(p32(s_v))[3] = fast_tcl;
    }
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirect3D8 (slots 0..15)
// ---------------------------------------------------------------------------
#define D8IF(a) static_cast<IDirect3D8*>(static_cast<ComProxy8*>(p32((a)[0]))->real)

uint32_t d3d8_GetAdapterCount(const uint32_t* a, cpu::Guest32Regs*) {
  return D8IF(a)->GetAdapterCount();
}
uint32_t d3d8_GetAdapterIdentifier(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x8876086Cu;
  D3DADAPTER_IDENTIFIER8 id64{};
  HRESULT hr = D8IF(a)->GetAdapterIdentifier(a[1], a[2], &id64);
  if (hr >= 0) std::memcpy(p32(a[3]), &id64, 1068);
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_GetAdapterModeCount(const uint32_t* a, cpu::Guest32Regs*) {
  return D8IF(a)->GetAdapterModeCount(a[1]);
}
uint32_t d3d8_EnumAdapterModes(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8IF(a)->EnumAdapterModes(a[1], a[2], static_cast<D3DDISPLAYMODE*>(p32(a[3]))));
}
uint32_t d3d8_GetAdapterDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dm = static_cast<D3DDISPLAYMODE*>(p32(a[2]));
  HRESULT hr = D8IF(a)->GetAdapterDisplayMode(a[1], dm);
  if (hr >= 0 && dm) {
    int32_t vw = static_cast<int32_t>(dm->Width), vh = static_cast<int32_t>(dm->Height);
    wm::clamp_virtual_display_size(vw, vh, &vw, &vh);
    dm->Width = static_cast<UINT>(vw);
    dm->Height = static_cast<UINT>(vh);
  }
  return static_cast<uint32_t>(hr);
}
uint32_t d3d8_CheckDeviceType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8IF(a)->CheckDeviceType(
      a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
      static_cast<D3DFORMAT>(a[4]), static_cast<WINBOOL>(a[5])));
}
uint32_t d3d8_CheckDeviceFormat(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8IF(a)->CheckDeviceFormat(
      a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
      a[4], static_cast<D3DRESOURCETYPE>(a[5]), static_cast<D3DFORMAT>(a[6])));
}
uint32_t d3d8_CheckDeviceMultiSampleType(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8IF(a)->CheckDeviceMultiSampleType(
      a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
      static_cast<WINBOOL>(a[4]), static_cast<D3DMULTISAMPLE_TYPE>(a[5])));
}
uint32_t d3d8_CheckDepthStencilMatch(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8IF(a)->CheckDepthStencilMatch(
      a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DFORMAT>(a[3]),
      static_cast<D3DFORMAT>(a[4]), static_cast<D3DFORMAT>(a[5])));
}
uint32_t d3d8_GetDeviceCaps(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(D8IF(a)->GetDeviceCaps(
      a[1], static_cast<D3DDEVTYPE>(a[2]), static_cast<D3DCAPS8*>(p32(a[3]))));
}
uint32_t d3d8_GetAdapterMonitor(const uint32_t*, cpu::Guest32Regs*) { return 0x00010001u; }
uint32_t d3d8_CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t focus_hw = a[3];
  D3DPRESENT_PARAMETERS pp{};
  if (a[5]) pp8_32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS8_32*>(p32(a[5])), &pp, focus_hw);
  SDL_Window* sdl_win = reinterpret_cast<SDL_Window*>(pp.hDeviceWindow);
  if (!sdl_win && focus_hw) sdl_win = wm::sdl_window_for_hwnd(focus_hw);
  if (!sdl_win) sdl_win = wm::primary_sdl_window();
  pp.hDeviceWindow = reinterpret_cast<HWND>(sdl_win);
#ifndef __ANDROID__
  if (sdl_win && pp.Windowed && pp.BackBufferWidth >= 160 && pp.BackBufferHeight >= 120) {
    int cw = 0, ch = 0;
    SDL_GetWindowSize(sdl_win, &cw, &ch);
    if (cw < 160 || ch < 120) {
      SDL_SetWindowSize(sdl_win, static_cast<int>(pp.BackBufferWidth), static_cast<int>(pp.BackBufferHeight));
    }
  }
#endif
  IDirect3DDevice8* dev = nullptr;
  HRESULT hr = D8IF(a)->CreateDevice(a[1], static_cast<D3DDEVTYPE>(a[2]),
                                     reinterpret_cast<HWND>(sdl_win), a[4], &pp, &dev);
  if (hr >= 0 && a[5]) pp8_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS8_32*>(p32(a[5])));
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = (hr >= 0 && dev) ? wrap_d3d8_obj(dev, get_vtbl_d3d8_dev32(), focus_hw) : 0;
  if (hr >= 0 && dev && pp.BackBufferWidth >= 160 && pp.BackBufferHeight >= 120) {
    wm::notify_swapchain_size(static_cast<int32_t>(pp.BackBufferWidth), static_cast<int32_t>(pp.BackBufferHeight));
  }
  URN_INFO("d3d8", "IDirect3D8::CreateDevice(%ux%u fmt=%u win=%d) -> hr=0x%x dev=%p",
           pp.BackBufferWidth, pp.BackBufferHeight, static_cast<unsigned>(pp.BackBufferFormat),
           static_cast<int>(pp.Windowed), static_cast<unsigned>(hr), static_cast<void*>(dev));
  return static_cast<uint32_t>(hr);
}

#undef D8IF

uint32_t get_vtbl_d3d8_32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d8_vtbl("d3d8", 16, {
      {0,  {3, d3d8_QI}},
      {1,  {1, d3d8_AddRef}},
      {2,  {1, d3d8_Release}},
      {4,  {1, d3d8_GetAdapterCount}},
      {5,  {4, d3d8_GetAdapterIdentifier}},
      {6,  {2, d3d8_GetAdapterModeCount}},
      {7,  {4, d3d8_EnumAdapterModes}},
      {8,  {3, d3d8_GetAdapterDisplayMode}},
      {9,  {6, d3d8_CheckDeviceType}},
      {10, {7, d3d8_CheckDeviceFormat}},
      {11, {6, d3d8_CheckDeviceMultiSampleType}},
      {12, {6, d3d8_CheckDepthStencilMatch}},
      {13, {4, d3d8_GetDeviceCaps}},
      {14, {2, d3d8_GetAdapterMonitor}},
      {15, {7, d3d8_CreateDevice}},
    });
  }
  return s_v;
}

uint32_t w32_Direct3DCreate8(const uint32_t* a, cpu::Guest32Regs*) {
  if (!ensure_dxvk_d3d8_loaded() || !g_d3d8.Direct3DCreate8) return 0;
  IDirect3D8* d3d = g_d3d8.Direct3DCreate8(a[0]);
  if (!d3d) return 0;
  uint32_t p = wrap_d3d8_obj(d3d, get_vtbl_d3d8_32());
  URN_INFO("d3d8", "Direct3DCreate8(sdk=%u) -> DXVK-Native 0x%x", a[0], p);
  return p;
}

} // namespace

void register_wow32_d3d8() {
  reg32_custom("d3d8.dll", "Direct3DCreate8", 1, w32_Direct3DCreate8);
  reg32_custom("d3d8.dll", "DebugSetMute",    0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0u; });
}

} // namespace urn::win32
