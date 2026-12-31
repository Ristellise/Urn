#include "ashes/gpu/d3d9_internal.hpp"
#include "ashes/gpu/d3d9_gles3.hpp"
#include <algorithm>
#include "runtime/runtime.hpp"
#include "ashes/wm/wm_core.hpp"
#include "ashes/wm/user32_win.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "tools/tas_driver.hpp"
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

namespace urn::win32 {

namespace {

using namespace d3d9_impl;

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
  std::vector<fs::path> dirs;
  if (const char* env_dir = std::getenv("URN_DXVK_DIR"); env_dir && env_dir[0]) dirs.emplace_back(env_dir);
  if (!self_dir.empty()) {
    dirs.push_back(self_dir / "lib");
    dirs.push_back(self_dir / "../lib");
    dirs.push_back(self_dir / "../out/dxvk-native/lib");
    dirs.push_back(self_dir);
  }
  dirs.push_back(fs::current_path(ec) / "out/dxvk-native/lib");
  setenv("DXVK_WSI_DRIVER", "SDL3", 0);
  setenv("DXVK_LOG_PATH", "none", 0);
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

uint32_t get_vtbl_d3d9_32();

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
struct D3D9DevCache {
  static constexpr uint32_t kMaxBatchQuads = 512u;
  static constexpr uint32_t kMaxStride     = 64u;

  IDirect3DDevice9* dev = nullptr;
  // Redundant state filter (eliminates ~99% of per-quad DXVK mutex locks!)
  uint32_t rs_val[256]{};
  uint8_t  rs_valid[256]{};
  uint32_t tss_val[8][33]{};
  uint8_t  tss_valid[8][33]{};
  uint32_t samp_val[16][14]{};
  uint8_t  samp_valid[16][14]{};
  void*    tex_val[8]{};
  uint8_t  tex_valid[8]{};
  uint32_t fvf_val = 0;
  bool     fvf_valid = false;
  bool     recording_sb = false;

  // Shadow stream0 tracking & Quad Strip Auto-Batcher (`D3DPT_TRIANGLESTRIP`, primCount=2 -> `TRIANGLELIST`)
  ComProxy32* stream0_vb = nullptr;
  uint32_t    stream0_off = 0;
  uint32_t    stream0_stride = 0;
  uint32_t    batch_quads = 0;
  uint32_t    batch_stride = 0;
  uint8_t     batch_verts[kMaxBatchQuads * 6u * kMaxStride]{};

  void invalidate_state() {
    std::memset(rs_valid, 0, sizeof(rs_valid));
    std::memset(tss_valid, 0, sizeof(tss_valid));
    std::memset(samp_valid, 0, sizeof(samp_valid));
    std::memset(tex_valid, 0, sizeof(tex_valid));
    fvf_valid = false;
  }

  void flush() {
    if (batch_quads == 0 || !dev) return;
    uint32_t q = batch_quads;
    uint32_t st = batch_stride;
    batch_quads = 0;
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, q * 2u, batch_verts, st);
  }
};

std::mutex g_d3d9_dev_mtx;
IDirect3DDevice9* g_active_d3d9_dev = nullptr;
D3D9DevCache* g_active_d3d9_cache = nullptr;

inline D3D9DevCache* dev_cache_for(ComProxy32* px) {
  auto* c = static_cast<D3D9DevCache*>(px->dev_cache);
  if (!c) {
    c = new D3D9DevCache{};
    c->dev = static_cast<IDirect3DDevice9*>(px->real);
    px->dev_cache = c;
    g_active_d3d9_cache = c;
  }
  return c;
}

uint32_t d3d9_dev_Reset(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* c = dev_cache_for(px);
  c->flush();
  c->invalidate_state();
  c->stream0_vb = nullptr;
  D3DPRESENT_PARAMETERS pp{};
  if (a[1]) pp32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS32*>(p32(a[1])), &pp);
  HRESULT hr = dev->Reset(&pp);
  if (hr >= 0 && a[1]) pp_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS32*>(p32(a[1])));
  if (hr >= 0 && pp.BackBufferWidth >= 160 && pp.BackBufferHeight >= 120) {
    wm::notify_swapchain_size(static_cast<int32_t>(pp.BackBufferWidth),
                              static_cast<int32_t>(pp.BackBufferHeight));
  }
  URN_INFO("d3d9", "IDirect3DDevice9::Reset(%ux%u fmt=%u win=%d) -> hr=0x%x",
           pp.BackBufferWidth, pp.BackBufferHeight, static_cast<unsigned>(pp.BackBufferFormat),
           static_cast<int>(pp.Windowed), static_cast<unsigned>(hr));
  return static_cast<uint32_t>(hr);
}
void save_d3d9_backbuffer_png(IDirect3DDevice9* dev, const char* path, const RECT* src_rc = nullptr) {
  if (!dev || !path) return;
  IDirect3DSurface9* bb = nullptr;
  HRESULT hr = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
  if (hr < 0 || !bb) {
    URN_WARN("d3d9", "save_d3d9_backbuffer_png: GetBackBuffer hr=0x%x", static_cast<unsigned>(hr));
    return;
  }
  D3DSURFACE_DESC desc{};
  bb->GetDesc(&desc);
  IDirect3DSurface9* src_surf = bb;
  IDirect3DSurface9* resolved = nullptr;
  if (desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
    if (dev->CreateRenderTarget(desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr) >= 0 && resolved) {
      if (dev->StretchRect(bb, nullptr, resolved, nullptr, D3DTEXF_NONE) >= 0) {
        src_surf = resolved;
      }
    }
  }
  IDirect3DSurface9* sys = nullptr;
  hr = dev->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr);
  if (hr >= 0 && sys) {
    hr = dev->GetRenderTargetData(src_surf, sys);
    if (hr >= 0) {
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
    } else {
      URN_WARN("d3d9", "save_d3d9_backbuffer_png: GetRenderTargetData hr=0x%x fmt=%u ms=%u %ux%u",
               static_cast<unsigned>(hr), static_cast<unsigned>(desc.Format),
               static_cast<unsigned>(desc.MultiSampleType), desc.Width, desc.Height);
    }
    sys->Release();
  } else {
    URN_WARN("d3d9", "save_d3d9_backbuffer_png: CreateOffscreenPlainSurface hr=0x%x fmt=%u %ux%u",
             static_cast<unsigned>(hr), static_cast<unsigned>(desc.Format), desc.Width, desc.Height);
  }
  if (resolved) resolved->Release();
  bb->Release();
}

uint32_t d3d9_dev_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<ComProxy32*>(p32(a[0]));
  void* real = p->real;
  if (auto* c = static_cast<D3D9DevCache*>(p->dev_cache)) c->flush();
  ULONG r = static_cast<IUnknown*>(real)->Release();
  if (r == 0) {
    auto* c = static_cast<D3D9DevCache*>(p->dev_cache);
    {
      std::lock_guard<std::mutex> lk(g_d3d9_dev_mtx);
      if (g_active_d3d9_dev == real) g_active_d3d9_dev = nullptr;
      if (g_active_d3d9_cache == c) g_active_d3d9_cache = nullptr;
    }
    delete c;
    low32_free(p);
  }
  return r;
}

uint32_t d3d9_dev_Present(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  dev_cache_for(px)->flush();
  static uint64_t s_d3d9_frames = 0;
  ++s_d3d9_frames;
  HRESULT hr = 0;
  uint64_t t_p0 = perf::on_present_begin();
  {
    std::lock_guard<std::mutex> lk(g_d3d9_dev_mtx);
    g_active_d3d9_dev = dev;
    const auto* src_rc = static_cast<const RECT*>(p32(a[1]));
    RECT scaled_dst{};
    const RECT* dst_rc = d3d_common::scale_present_dst_rect(
        wm::primary_hwnd(), static_cast<const RECT*>(p32(a[2])), &scaled_dst);
    if (tas::is_active()) {
      struct ShotCtx { IDirect3DDevice9* dev; const RECT* src; };
      ShotCtx sctx{dev, src_rc};
      auto cb = [](void* ctx, const char* path) {
        auto* sc = static_cast<ShotCtx*>(ctx);
        save_d3d9_backbuffer_png(sc->dev, path, sc->src);
      };
      tas::on_frame_presented_sdl(s_d3d9_frames, cb, &sctx);
    }
    hr = dev->Present(src_rc, dst_rc, nullptr, static_cast<const RGNDATA*>(p32(a[4])));
  }
  uint64_t t_p1 = perf::on_present_begin();
  perf::on_present_end(t_p0, t_p1, t_p1, s_d3d9_frames, 0);
  if (s_d3d9_frames <= 5 || (s_d3d9_frames % 60) == 0) {
    URN_INFO("d3d9", "IDirect3DDevice9::Present frame #%llu (hr=0x%x)",
             static_cast<unsigned long long>(s_d3d9_frames), static_cast<unsigned>(hr));
  }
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(px->real)->EndScene());
}
uint32_t d3d9_dev_Clear(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  float z = 1.0f;
  std::memcpy(&z, &a[5], 4);
  return static_cast<uint32_t>(dev->Clear(a[1], static_cast<const D3DRECT*>(p32(a[2])), a[3], a[4], z, a[6]));
}
uint32_t d3d9_dev_SetRenderState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  uint32_t st = a[1], val = a[2];
  if (!c->recording_sb && st < 256u) {
    if (c->rs_valid[st] && c->rs_val[st] == val) return 0;
    c->flush();
    c->rs_valid[st] = 1;
    c->rs_val[st] = val;
  } else {
    c->flush();
  }
  return static_cast<uint32_t>(c->dev->SetRenderState(static_cast<D3DRENDERSTATETYPE>(st), val));
}
uint32_t d3d9_dev_SetTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  uint32_t stage = a[1];
  auto* tex = a[2] ? static_cast<IDirect3DBaseTexture9*>(static_cast<ComProxy32*>(p32(a[2]))->real) : nullptr;
  if (!c->recording_sb && stage < 8u) {
    if (c->tex_valid[stage] && c->tex_val[stage] == tex) return 0;
    c->flush();
    c->tex_valid[stage] = 1;
    c->tex_val[stage] = tex;
  } else {
    c->flush();
  }
  return static_cast<uint32_t>(c->dev->SetTexture(stage, tex));
}
uint32_t d3d9_dev_SetViewport(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  return static_cast<uint32_t>(dev->SetViewport(static_cast<const D3DVIEWPORT9*>(p32(a[1]))));
}
uint32_t d3d9_dev_SetTextureStageState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  uint32_t stage = a[1], type = a[2], val = a[3];
  if (!c->recording_sb && stage < 8u && type < 33u) {
    if (c->tss_valid[stage][type] && c->tss_val[stage][type] == val) return 0;
    c->flush();
    c->tss_valid[stage][type] = 1;
    c->tss_val[stage][type] = val;
  } else {
    c->flush();
  }
  return static_cast<uint32_t>(c->dev->SetTextureStageState(stage, static_cast<D3DTEXTURESTAGESTATETYPE>(type), val));
}
uint32_t d3d9_dev_SetSamplerState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  uint32_t samp = a[1], type = a[2], val = a[3];
  if (!c->recording_sb && samp < 16u && type < 14u) {
    if (c->samp_valid[samp][type] && c->samp_val[samp][type] == val) return 0;
    c->flush();
    c->samp_valid[samp][type] = 1;
    c->samp_val[samp][type] = val;
  } else {
    c->flush();
  }
  return static_cast<uint32_t>(c->dev->SetSamplerState(samp, static_cast<D3DSAMPLERSTATETYPE>(type), val));
}
uint32_t d3d9_dev_SetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  return static_cast<uint32_t>(dev->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(a[1]),
                                                 static_cast<const D3DMATRIX*>(p32(a[2]))));
}
uint32_t d3d9_dev_SetFVF(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  if (!c->recording_sb) {
    if (c->fvf_valid && c->fvf_val == a[1]) return 0;
    c->flush();
    c->fvf_valid = true;
    c->fvf_val = a[1];
  } else {
    c->flush();
  }
  return static_cast<uint32_t>(c->dev->SetFVF(a[1]));
}
uint32_t d3d9_dev_DrawPrimitive(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  D3DPRIMITIVETYPE pt = static_cast<D3DPRIMITIVETYPE>(a[1]);
  uint32_t start = a[2], count = a[3];
  if (c->stream0_vb && c->stream0_vb->is_shadow_vb) {
    uint32_t stride = c->stream0_stride;
    uint32_t base_off = c->stream0_off + start * stride;
    if (pt == D3DPT_TRIANGLESTRIP && count == 2u &&
        stride >= 12u && stride <= D3D9DevCache::kMaxStride &&
        base_off + 4u * stride <= c->stream0_vb->vb_len) {
      if (c->batch_quads > 0 && (c->batch_stride != stride || c->batch_quads >= D3D9DevCache::kMaxBatchQuads)) {
        c->flush();
      }
      c->batch_stride = stride;
      const uint8_t* src = c->stream0_vb->vb_data + base_off;
      uint8_t* dst = c->batch_verts + static_cast<size_t>(c->batch_quads) * 6u * stride;
      // Expand 4-vertex D3D9 triangle strip (v0,v1,v2,v3) into 6-vertex triangle list preserving winding
      std::memcpy(dst + 0u * stride, src + 0u * stride, stride);
      std::memcpy(dst + 1u * stride, src + 1u * stride, stride);
      std::memcpy(dst + 2u * stride, src + 2u * stride, stride);
      std::memcpy(dst + 3u * stride, src + 2u * stride, stride);
      std::memcpy(dst + 4u * stride, src + 1u * stride, stride);
      std::memcpy(dst + 5u * stride, src + 3u * stride, stride);
      ++c->batch_quads;
      return 0;
    }
    c->flush();
    return static_cast<uint32_t>(c->dev->DrawPrimitiveUP(pt, count, c->stream0_vb->vb_data + base_off, stride));
  }
  c->flush();
  return static_cast<uint32_t>(c->dev->DrawPrimitive(pt, start, count));
}
uint32_t d3d9_dev_DrawIndexedPrimitive(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  c->flush();
  if (c->stream0_vb && c->stream0_vb->is_shadow_vb) {
    if (auto* real_vb = materialize_shadow_vb32(c->stream0_vb)) {
      c->dev->SetStreamSource(0, real_vb, c->stream0_off, c->stream0_stride);
    }
  }
  return static_cast<uint32_t>(c->dev->DrawIndexedPrimitive(
      static_cast<D3DPRIMITIVETYPE>(a[1]), static_cast<INT>(a[2]), a[3], a[4], a[5], a[6]));
}
uint32_t d3d9_dev_DrawPrimitiveUP(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  c->flush();
  c->stream0_vb = nullptr;
  return static_cast<uint32_t>(c->dev->DrawPrimitiveUP(
      static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], p32(a[3]), a[4]));
}
uint32_t d3d9_dev_DrawIndexedPrimitiveUP(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  c->flush();
  c->stream0_vb = nullptr;
  return static_cast<uint32_t>(c->dev->DrawIndexedPrimitiveUP(
      static_cast<D3DPRIMITIVETYPE>(a[1]), a[2], a[3], a[4], p32(a[5]),
      static_cast<D3DFORMAT>(a[6]), p32(a[7]), a[8]));
}
uint32_t d3d9_dev_SetRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* s1 = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* p2 = a[3] ? static_cast<ComProxy32*>(p32(a[3])) : nullptr;
  if (p2) p2->lock_bounce.invalidate_shadow();
  auto* s2 = p2 ? static_cast<IDirect3DSurface9*>(p2->real) : nullptr;
  return static_cast<uint32_t>(dev->StretchRect(
      s1, static_cast<const RECT*>(p32(a[2])), s2, static_cast<const RECT*>(p32(a[4])),
      static_cast<D3DTEXTUREFILTERTYPE>(a[5])));
}
uint32_t d3d9_dev_ColorFill(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* p1 = a[1] ? static_cast<ComProxy32*>(p32(a[1])) : nullptr;
  if (p1) p1->lock_bounce.invalidate_shadow();
  auto* s = p1 ? static_cast<IDirect3DSurface9*>(p1->real) : nullptr;
  return static_cast<uint32_t>(dev->ColorFill(s, static_cast<const RECT*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_UpdateSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* s1 = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* p2 = a[3] ? static_cast<ComProxy32*>(p32(a[3])) : nullptr;
  if (p2) p2->lock_bounce.invalidate_shadow();
  auto* s2 = p2 ? static_cast<IDirect3DSurface9*>(p2->real) : nullptr;
  return static_cast<uint32_t>(dev->UpdateSurface(
      s1, static_cast<const RECT*>(p32(a[2])), s2, static_cast<const POINT*>(p32(a[4]))));
}
uint32_t d3d9_dev_UpdateTexture(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* t1 = a[1] ? static_cast<IDirect3DBaseTexture9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* p2 = a[2] ? static_cast<ComProxy32*>(p32(a[2])) : nullptr;
  if (p2) p2->lock_bounce.invalidate_shadow();
  auto* t2 = p2 ? static_cast<IDirect3DBaseTexture9*>(p2->real) : nullptr;
  return static_cast<uint32_t>(dev->UpdateTexture(t1, t2));
}
uint32_t d3d9_dev_SetVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* vs = a[1] ? static_cast<IDirect3DVertexShader9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetVertexShader(vs));
}
uint32_t d3d9_dev_SetPixelShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* ps = a[1] ? static_cast<IDirect3DPixelShader9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(dev->SetPixelShader(ps));
}
uint32_t d3d9_dev_CreateVertexBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  if (a[1] > 0 && a[1] <= kShadowVbMaxBytes && a[5]) {
    *static_cast<uint32_t*>(p32(a[5])) = alloc_shadow_vb32(dev, a[1], a[2], a[3], a[4]);
    return 0;
  }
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  c->flush();
  c->fvf_valid = false;
  auto* vd = a[1] ? static_cast<IDirect3DVertexDeclaration9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(c->dev->SetVertexDeclaration(vd));
}
uint32_t d3d9_dev_CreateVertexShader(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DVertexShader9* vs = nullptr;
  HRESULT hr = dev->CreateVertexShader(static_cast<const DWORD*>(p32(a[1])), &vs);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && vs) ? wrap_d3d9_obj(vs, get_vtbl_d3d9_simple32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_SetVertexShaderConstantF(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  return static_cast<uint32_t>(dev->SetVertexShaderConstantF(a[1], static_cast<const float*>(p32(a[2])), a[3]));
}
uint32_t d3d9_dev_SetStreamSource(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  auto* vbp = a[2] ? static_cast<ComProxy32*>(p32(a[2])) : nullptr;
  if (a[1] == 0 && vbp && vbp->is_shadow_vb) {
    c->stream0_vb = vbp;
    c->stream0_off = a[3];
    c->stream0_stride = a[4];
    return 0;
  }
  c->flush();
  if (a[1] == 0) c->stream0_vb = nullptr;
  IDirect3DVertexBuffer9* vb = vbp ? materialize_shadow_vb32(vbp) : nullptr;
  return static_cast<uint32_t>(c->dev->SetStreamSource(a[1], vb, a[3], a[4]));
}
uint32_t d3d9_dev_SetIndices(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  auto* dev = static_cast<IDirect3DDevice9*>(px->real);
  auto* s1 = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  auto* p2 = a[2] ? static_cast<ComProxy32*>(p32(a[2])) : nullptr;
  if (p2) p2->lock_bounce.invalidate_shadow();
  auto* s2 = p2 ? static_cast<IDirect3DSurface9*>(p2->real) : nullptr;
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  c->flush();
  c->recording_sb = true;
  return static_cast<uint32_t>(c->dev->BeginStateBlock());
}
uint32_t d3d9_dev_EndStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  auto* c = dev_cache_for(px);
  c->recording_sb = false;
  c->invalidate_state();
  IDirect3DStateBlock9* sb = nullptr;
  HRESULT hr = c->dev->EndStateBlock(&sb);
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
  auto* px = static_cast<ComProxy32*>(p32(a[0]));
  dev_cache_for(px)->flush();
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(px->real)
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

uint32_t get_vtbl_d3d9_sc32();

uint32_t d3d9_sc_Present(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<IDirect3DSwapChain9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  HRESULT hr = sc->Present(static_cast<const RECT*>(p32(a[1])), static_cast<const RECT*>(p32(a[2])),
                           nullptr, static_cast<const RGNDATA*>(p32(a[4])), a[5]);
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_sc_GetFrontBufferData(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<IDirect3DSwapChain9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  auto* s = a[1] ? static_cast<IDirect3DSurface9*>(static_cast<ComProxy32*>(p32(a[1]))->real) : nullptr;
  return static_cast<uint32_t>(sc->GetFrontBufferData(s));
}
uint32_t d3d9_sc_GetBackBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<IDirect3DSwapChain9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  IDirect3DSurface9* s = nullptr;
  HRESULT hr = sc->GetBackBuffer(a[1], static_cast<D3DBACKBUFFER_TYPE>(a[2]), &s);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = (hr >= 0 && s) ? wrap_d3d9_obj(s, get_vtbl_d3d9_surf32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_sc_GetRasterStatus(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) { auto* r = static_cast<uint32_t*>(p32(a[1])); r[0] = 1u; r[1] = 0u; }
  return 0;
}
uint32_t d3d9_sc_GetDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DSwapChain9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetDisplayMode(static_cast<D3DDISPLAYMODE*>(p32(a[1]))));
}
uint32_t d3d9_sc_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DDevice9* dev = nullptr;
  HRESULT hr = static_cast<IDirect3DSwapChain9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetDevice(&dev);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (hr >= 0 && dev) ? wrap_d3d9_obj(dev, get_vtbl_d3d9_dev32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_sc_GetPresentParameters(const uint32_t* a, cpu::Guest32Regs*) {
  D3DPRESENT_PARAMETERS pp{};
  HRESULT hr = static_cast<IDirect3DSwapChain9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetPresentParameters(&pp);
  if (hr >= 0 && a[1]) pp_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS32*>(p32(a[1])));
  return static_cast<uint32_t>(hr);
}
uint32_t get_vtbl_d3d9_sc32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("sc", 10, {
      {0, {3, d3d9_QI}}, {1, {1, d3d9_AddRef}}, {2, {1, d3d9_Release}},
      {3, {6, d3d9_sc_Present}}, {4, {2, d3d9_sc_GetFrontBufferData}}, {5, {4, d3d9_sc_GetBackBuffer}},
      {6, {2, d3d9_sc_GetRasterStatus}}, {7, {2, d3d9_sc_GetDisplayMode}}, {8, {2, d3d9_sc_GetDevice}},
      {9, {2, d3d9_sc_GetPresentParameters}},
    });
  }
  return s_v;
}

uint32_t d3d9_dev_CursorNoop4(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d3d9_dev_ShowCursor(const uint32_t* a, cpu::Guest32Regs*) { return a[1]; }
uint32_t d3d9_dev_CreateAdditionalSwapChain(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real);
  D3DPRESENT_PARAMETERS pp{};
  if (a[1]) pp32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS32*>(p32(a[1])), &pp);
  IDirect3DSwapChain9* sc = nullptr;
  HRESULT hr = dev->CreateAdditionalSwapChain(&pp, &sc);
  if (hr >= 0 && a[1]) pp_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS32*>(p32(a[1])));
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && sc) ? wrap_d3d9_obj(sc, get_vtbl_d3d9_sc32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetSwapChain(const uint32_t* a, cpu::Guest32Regs*) {
  IDirect3DSwapChain9* sc = nullptr;
  HRESULT hr = static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetSwapChain(a[1], &sc);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (hr >= 0 && sc) ? wrap_d3d9_obj(sc, get_vtbl_d3d9_sc32()) : 0;
  return static_cast<uint32_t>(hr);
}
uint32_t d3d9_dev_GetNumberOfSwapChains(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetNumberOfSwapChains();
}
uint32_t d3d9_dev_GetRasterStatus(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) { auto* r = static_cast<uint32_t*>(p32(a[2])); r[0] = 1u; r[1] = 0u; }
  return 0;
}
uint32_t d3d9_dev_SetClipStatus(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetClipStatus(static_cast<const D3DCLIPSTATUS9*>(p32(a[1]))));
}
uint32_t d3d9_dev_GetClipStatus(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetClipStatus(static_cast<D3DCLIPSTATUS9*>(p32(a[1]))));
}
uint32_t d3d9_dev_SetSoftwareVertexProcessing(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetSoftwareVertexProcessing(static_cast<BOOL>(a[1])));
}
uint32_t d3d9_dev_GetSoftwareVertexProcessing(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetSoftwareVertexProcessing());
}
uint32_t d3d9_dev_SetNPatchMode(const uint32_t* a, cpu::Guest32Regs*) {
  float segs = 0.0f;
  std::memcpy(&segs, &a[1], 4);
  return static_cast<uint32_t>(static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetNPatchMode(segs));
}
uint32_t d3d9_dev_SetDialogBoxMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d3d9_dev_SetGammaRamp(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->SetGammaRamp(a[1], a[2], static_cast<const D3DGAMMARAMP*>(p32(a[3])));
  return 0;
}
uint32_t d3d9_dev_GetGammaRamp(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) static_cast<IDirect3DDevice9*>(static_cast<ComProxy32*>(p32(a[0]))->real)
      ->GetGammaRamp(a[1], static_cast<D3DGAMMARAMP*>(p32(a[2])));
  return 0;
}

} // namespace

namespace d3d9_impl {

void flush_active_d3d9_batch() {
  if (g_active_d3d9_cache && g_active_d3d9_cache->batch_quads > 0) {
    g_active_d3d9_cache->flush();
  }
}

void invalidate_active_d3d9_state_cache() {
  if (g_active_d3d9_cache) {
    g_active_d3d9_cache->flush();
    g_active_d3d9_cache->invalidate_state();
  }
}

uint32_t get_vtbl_d3d9_dev32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_d3d9_vtbl("dev", 119, {
      {0,   {3, d3d9_QI}},
      {1,   {1, d3d9_AddRef}},
      {2,   {1, d3d9_dev_Release}},
      {3,   {1, d3d9_dev_TestCooperativeLevel}},
      {4,   {1, d3d9_dev_GetAvailableTextureMem}},
      {5,   {1, d3d9_dev_EvictManagedResources}},
      {6,   {2, d3d9_dev_GetDirect3D}},
      {7,   {2, d3d9_dev_GetDeviceCaps}},
      {8,   {3, d3d9_dev_GetDisplayMode}},
      {9,   {2, d3d9_dev_GetCreationParameters}},
      {10,  {4, d3d9_dev_CursorNoop4}},
      {11,  {4, d3d9_dev_CursorNoop4}},
      {12,  {2, d3d9_dev_ShowCursor}},
      {13,  {3, d3d9_dev_CreateAdditionalSwapChain}},
      {14,  {3, d3d9_dev_GetSwapChain}},
      {15,  {1, d3d9_dev_GetNumberOfSwapChains}},
      {16,  {2, d3d9_dev_Reset}},
      {17,  {5, d3d9_dev_Present}},
      {18,  {5, d3d9_dev_GetBackBuffer}},
      {19,  {3, d3d9_dev_GetRasterStatus}},
      {20,  {2, d3d9_dev_SetDialogBoxMode}},
      {21,  {4, d3d9_dev_SetGammaRamp}},
      {22,  {3, d3d9_dev_GetGammaRamp}},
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
      {62,  {2, d3d9_dev_SetClipStatus}},
      {63,  {2, d3d9_dev_GetClipStatus}},
      {64,  {3, d3d9_dev_GetTexture}},
      {65,  {3, d3d9_dev_SetTexture}},
      {66,  {4, d3d9_dev_GetTextureStageState}},
      {67,  {4, d3d9_dev_SetTextureStageState}},
      {68,  {4, d3d9_dev_GetSamplerState}},
      {69,  {4, d3d9_dev_SetSamplerState}},
      {70,  {2, d3d9_dev_ValidateDevice}},
      {75,  {2, d3d9_dev_SetScissorRect}},
      {76,  {2, d3d9_dev_GetScissorRect}},
      {77,  {2, d3d9_dev_SetSoftwareVertexProcessing}},
      {78,  {1, d3d9_dev_GetSoftwareVertexProcessing}},
      {79,  {2, d3d9_dev_SetNPatchMode}},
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
} // namespace d3d9_impl

namespace {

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
  auto* dm = static_cast<D3DDISPLAYMODE*>(p32(a[2]));
  HRESULT hr = static_cast<IDirect3D9*>(static_cast<ComProxy32*>(p32(a[0]))->real)->GetAdapterDisplayMode(a[1], dm);
  if (hr >= 0 && dm) {
    int32_t vw = static_cast<int32_t>(dm->Width), vh = static_cast<int32_t>(dm->Height);
    wm::clamp_virtual_display_size(vw, vh, &vw, &vh);
    dm->Width = static_cast<UINT>(vw);
    dm->Height = static_cast<UINT>(vh);
  }
  return static_cast<uint32_t>(hr);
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
  uint32_t focus_hw = a[3];
  D3DPRESENT_PARAMETERS pp{};
  if (a[5]) pp32_to_dxvk(static_cast<const D3DPRESENT_PARAMETERS32*>(p32(a[5])), &pp);
  SDL_Window* sdl_win = nullptr;
  if (d3d9_gles3::should_use_gles3()) {
    sdl_win = wm::ensure_sdl_window_for_gl(focus_hw);
  } else {
    sdl_win = reinterpret_cast<SDL_Window*>(pp.hDeviceWindow);
    if (!sdl_win && focus_hw) sdl_win = wm::sdl_window_for_hwnd(focus_hw);
    if (!sdl_win) sdl_win = wm::primary_sdl_window();
  }
  pp.hDeviceWindow = reinterpret_cast<HWND>(sdl_win);
  d3d_common::ensure_desktop_initial_window_size(sdl_win, pp.Windowed != 0, pp.BackBufferWidth, pp.BackBufferHeight);
  IDirect3DDevice9* dev = nullptr;
  HRESULT hr = d3d->CreateDevice(a[1], static_cast<D3DDEVTYPE>(a[2]),
                                 reinterpret_cast<HWND>(sdl_win),
                                 a[4], &pp, &dev);
  if (hr >= 0 && a[5]) pp_dxvk_to_32(&pp, static_cast<D3DPRESENT_PARAMETERS32*>(p32(a[5])));
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = (hr >= 0 && dev) ? wrap_d3d9_obj(dev, get_vtbl_d3d9_dev32()) : 0;
  if (hr >= 0 && dev) {
    if (pp.BackBufferWidth >= 160 && pp.BackBufferHeight >= 120) {
      wm::notify_swapchain_size(static_cast<int32_t>(pp.BackBufferWidth),
                                static_cast<int32_t>(pp.BackBufferHeight));
    }
    std::lock_guard<std::mutex> lk(g_d3d9_dev_mtx);
    g_active_d3d9_dev = dev;
  }
  URN_INFO("d3d9", "IDirect3D9::CreateDevice(%ux%u fmt=%u ms=%u swap=%u win=%d) -> hr=0x%x dev=%p",
           pp.BackBufferWidth, pp.BackBufferHeight, static_cast<unsigned>(pp.BackBufferFormat),
           static_cast<unsigned>(pp.MultiSampleType), static_cast<unsigned>(pp.SwapEffect),
           static_cast<int>(pp.Windowed), static_cast<unsigned>(hr), static_cast<void*>(dev));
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
  if (d3d9_gles3::should_use_gles3()) {
    IDirect3D9* real = d3d9_gles3::create_d3d9(a[0]);
    if (!real) return 0;
    uint32_t p = wrap_d3d9_obj(real, get_vtbl_d3d9_32());
    URN_INFO("d3d9", "Direct3DCreate9(sdk=%u) -> Native GL/GLES3 0x%08x", a[0], p);
    return p;
  }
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
  if (d3d9_gles3::should_use_gles3()) {
    if (!a[1]) return 0x80070057u;
    IDirect3D9* real = d3d9_gles3::create_d3d9(a[0]);
    *static_cast<uint32_t*>(p32(a[1])) = real ? wrap_d3d9_obj(real, get_vtbl_d3d9_32()) : 0;
    return real ? 0u : 0x80004005u;
  }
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
  HRESULT hr = s->real->GetAdapterDisplayMode(a, dm);
  if (hr >= 0 && dm) {
    int32_t vw = static_cast<int32_t>(dm->Width), vh = static_cast<int32_t>(dm->Height);
    wm::clamp_virtual_display_size(vw, vh, &vw, &vh);
    dm->Width = static_cast<UINT>(vw);
    dm->Height = static_cast<UINT>(vh);
  }
  return hr;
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

bool present_d3d9_video_frame_bgra(const uint8_t* bgra, int w, int h) {
  if (!bgra || w <= 0 || h <= 0) return false;
  std::lock_guard<std::mutex> lk(g_d3d9_dev_mtx);
  IDirect3DDevice9* dev = g_active_d3d9_dev;
  if (!dev) return false;
  IDirect3DSurface9* bb = nullptr;
  if (dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb) < 0 || !bb) return false;
  D3DSURFACE_DESC bd{};
  bb->GetDesc(&bd);
  IDirect3DSurface9* sys = nullptr;
  IDirect3DSurface9* vid = nullptr;
  if (dev->CreateOffscreenPlainSurface(static_cast<UINT>(w), static_cast<UINT>(h), D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr) >= 0 && sys &&
      dev->CreateOffscreenPlainSurface(static_cast<UINT>(w), static_cast<UINT>(h), D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &vid, nullptr) >= 0 && vid) {
    D3DLOCKED_RECT lr{};
    if (sys->LockRect(&lr, nullptr, 0) >= 0 && lr.pBits) {
      for (int y = 0; y < h; ++y) {
        std::memcpy(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch, bgra + static_cast<size_t>(y) * w * 4, static_cast<size_t>(w) * 4);
      }
      sys->UnlockRect();
      dev->UpdateSurface(sys, nullptr, vid, nullptr);
      dev->StretchRect(vid, nullptr, bb, nullptr, D3DTEXF_LINEAR);
      dev->Present(nullptr, nullptr, nullptr, nullptr);
    }
  }
  if (vid) vid->Release();
  if (sys) sys->Release();
  bb->Release();
  return true;
}

URN_MS_ABI UINT d3d9ex_64_GetAdapterModeCountEx(ComProxy64D3D9* s, UINT a, const void* f) {
  return static_cast<IDirect3D9Ex*>(s->real)->GetAdapterModeCountEx(a, static_cast<const D3DDISPLAYMODEFILTER*>(f));
}
URN_MS_ABI HRESULT d3d9ex_64_EnumAdapterModesEx(ComProxy64D3D9* s, UINT a, const void* f, UINT m, void* out) {
  return static_cast<IDirect3D9Ex*>(s->real)->EnumAdapterModesEx(a, static_cast<const D3DDISPLAYMODEFILTER*>(f), m, static_cast<D3DDISPLAYMODEEX*>(out));
}
URN_MS_ABI HRESULT d3d9ex_64_GetAdapterDisplayModeEx(ComProxy64D3D9* s, UINT a, void* dm, void* rot) {
  return static_cast<IDirect3D9Ex*>(s->real)->GetAdapterDisplayModeEx(a, static_cast<D3DDISPLAYMODEEX*>(dm), static_cast<D3DDISPLAYROTATION*>(rot));
}
struct StubD3D9DevEx64 {
  void** vtbl;
  std::atomic<uint32_t> refs{1};
};
void* g_vt_d3d9dev_ex_stub[140]{};

URN_MS_ABI HRESULT d3d9dev_ex_qi(StubD3D9DevEx64* s, const void*, void** ppv) {
  if (!ppv) return static_cast<HRESULT>(0x80004003u);
  s->refs.fetch_add(1, std::memory_order_relaxed);
  *ppv = s;
  return 0;
}
URN_MS_ABI ULONG d3d9dev_ex_addref(StubD3D9DevEx64* s) {
  return s->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
URN_MS_ABI ULONG d3d9dev_ex_release(StubD3D9DevEx64* s) {
  ULONG r = s->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (r == 0) delete s;
  return r;
}
URN_MS_ABI HRESULT d3d9dev_ex_notimpl(void*) { return static_cast<HRESULT>(0x80004001u); }

URN_MS_ABI HRESULT d3d9ex_64_CreateDeviceEx(ComProxy64D3D9*, UINT, DWORD, HANDLE, DWORD, void*, void*, void** ppDev) {
  if (!ppDev) return static_cast<HRESULT>(0x80070057u);
  if (!g_vt_d3d9dev_ex_stub[0]) {
    g_vt_d3d9dev_ex_stub[0] = ::urn::cpu::wrap_com64_slot(&d3d9dev_ex_qi);
    g_vt_d3d9dev_ex_stub[1] = ::urn::cpu::wrap_com64_slot(&d3d9dev_ex_addref);
    g_vt_d3d9dev_ex_stub[2] = ::urn::cpu::wrap_com64_slot(&d3d9dev_ex_release);
    for (int i = 3; i < 140; ++i) {
      g_vt_d3d9dev_ex_stub[i] = ::urn::cpu::wrap_com64_slot(&d3d9dev_ex_notimpl);
    }
  }
  *ppDev = new StubD3D9DevEx64{g_vt_d3d9dev_ex_stub};
  return 0;
}
URN_MS_ABI HRESULT d3d9ex_64_GetAdapterLUID(ComProxy64D3D9* s, UINT a, void* luid) {
  return static_cast<IDirect3D9Ex*>(s->real)->GetAdapterLUID(a, static_cast<LUID*>(luid));
}

URN_MS_ABI LONG guest64_Direct3DCreate9Ex(UINT sdk, void** ppD3D) {
  if (!ppD3D) return static_cast<LONG>(0x80070057u);
  *ppD3D = nullptr;
  if (!ensure_dxvk_d3d9_loaded() || !g_d3d9.Direct3DCreate9Ex) return static_cast<LONG>(0x80004005u);
  IDirect3D9Ex* real = nullptr;
  LONG hr = static_cast<LONG>(0x80004005u);
  try {
    hr = g_d3d9.Direct3DCreate9Ex(sdk, &real);
  } catch (...) {
    return static_cast<LONG>(0x80004005u);
  }
  if (hr < 0 || !real) return hr;
  static void* s_vtbl64_ex[22] = {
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
    ::urn::cpu::wrap_com64_slot(&d3d9ex_64_GetAdapterModeCountEx),
    ::urn::cpu::wrap_com64_slot(&d3d9ex_64_EnumAdapterModesEx),
    ::urn::cpu::wrap_com64_slot(&d3d9ex_64_GetAdapterDisplayModeEx),
    ::urn::cpu::wrap_com64_slot(&d3d9ex_64_CreateDeviceEx),
    ::urn::cpu::wrap_com64_slot(&d3d9ex_64_GetAdapterLUID),
  };
  *ppD3D = new ComProxy64D3D9{s_vtbl64_ex, real};
  return 0;
}

void register_dxvk_d3d9_apis(Runtime& rt) {
  rt.register_api("d3d9.dll", "Direct3DCreate9",   &guest64_Direct3DCreate9);
  rt.register_api("d3d9.dll", "Direct3DCreate9Ex", &guest64_Direct3DCreate9Ex);
}

void register_wow32_d3d9() {
  reg32_custom("d3d9.dll", "Direct3DCreate9",   1, w32_Direct3DCreate9);
  reg32_custom("d3d9.dll", "Direct3DCreate9Ex", 2, w32_Direct3DCreate9Ex);
  reg32_custom("d3d9.dll", "DebugSetMute",      0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0u; });
}

} // namespace urn::win32
