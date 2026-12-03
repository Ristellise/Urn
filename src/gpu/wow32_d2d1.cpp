#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "tools/tas_driver.hpp"
#include "gpu/dxvk_bridge.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"

#include <SDL3/SDL.h>
#include <cairo/cairo.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace urn::win32 {

namespace {

float bits_to_f32(uint32_t b) {
  float v = 0.0f;
  std::memcpy(&v, &b, 4);
  return v;
}

struct RectF32 {
  float left, top, right, bottom;
};

struct ColorF32 {
  float r, g, b, a;
};

struct Matrix3x2F {
  float m11, m12, m21, m22, dx, dy;
};

// ---------------------------------------------------------------------------
// Shared SDL3 Renderer + Texture-backed 2D Surface / Bitmap objects
// ---------------------------------------------------------------------------

struct Tex2D32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  int32_t width = 1280;
  int32_t height = 720;
  int32_t pitch = 1280 * 4;
  uint8_t* bits = nullptr; // in low-4GB memory (BGRA8888 / XRGB8888)
  bool is_backbuffer = false;
  SDL_Texture* sdl_tex = nullptr;
  bool dirty = true;
};

struct D2DBitmap32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  Tex2D32* tex = nullptr; // ref-counted shared pixel store
};

struct SwapChain32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint32_t hwnd32 = 0;
  int32_t width = 1280;
  int32_t height = 720;
  bool fullscreen = false;
  Tex2D32* backbuffer = nullptr;
  SDL_Renderer* ren = nullptr;
  uint64_t frame_count = 0;
};

struct D3D11Ctx32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct D3D11Dev32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D3D11Ctx32* ctx = nullptr;
};

struct DxgiObj32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D3D11Dev32* dev = nullptr;
};

struct D2DFactory32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct D2DDevice32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct D2DContext32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D2DBitmap32* target = nullptr;
  Matrix3x2F transform{1, 0, 0, 1, 0, 0};
  std::vector<SDL_Rect> clip_stack;
  bool in_draw = false;
};

std::mutex g_d2d_mtx;
SDL_Renderer* g_sdl_ren32 = nullptr;

SDL_Renderer* ensure_sdl_renderer32() {
  if (!g_sdl_ren32) {
    auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32());
    if (win) {
      g_sdl_ren32 = SDL_CreateRenderer(win, nullptr);
      if (g_sdl_ren32) {
        SDL_SetRenderDrawBlendMode(g_sdl_ren32, SDL_BLENDMODE_BLEND);
        URN_INFO("d2d1", "Created SDL3 hardware 2D renderer (%s) for 32-bit DrawDevice",
                 SDL_GetRendererName(g_sdl_ren32));
      } else {
        URN_WARN("d2d1", "SDL_CreateRenderer failed: %s", SDL_GetError());
      }
    }
  }
  return g_sdl_ren32;
}

uint32_t get_vtbl_tex2d32();
uint32_t get_vtbl_dxgi_dev32();
uint32_t get_vtbl_dxgi_adapter32();
uint32_t get_vtbl_dxgi_factory32();
uint32_t get_vtbl_swapchain32();
uint32_t get_vtbl_d2d_device32();
uint32_t get_vtbl_d2d_ctx32();
uint32_t get_vtbl_d2d_bmp32();

Tex2D32* create_tex2d32(int32_t w, int32_t h, bool is_bb, const void* init_data = nullptr, int32_t init_pitch = 0) {
  w = std::max(1, w);
  h = std::max(1, h);
  auto* t = new (low32_calloc(1, sizeof(Tex2D32))) Tex2D32();
  t->vtbl32 = get_vtbl_tex2d32();
  t->width = w;
  t->height = h;
  t->pitch = w * 4;
  t->is_backbuffer = is_bb;
  t->bits = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(t->pitch) * static_cast<size_t>(h)));
  if (init_data && t->bits) {
    int32_t sp = init_pitch > 0 ? init_pitch : t->pitch;
    int32_t cp = std::min(sp, t->pitch);
    for (int32_t y = 0; y < h; ++y) {
      std::memcpy(t->bits + y * t->pitch, static_cast<const uint8_t*>(init_data) + y * sp, static_cast<size_t>(cp));
    }
  }
  t->dirty = true;
  return t;
}

void release_tex2d32(Tex2D32* t) {
  if (!t) return;
  if (t->refs.fetch_sub(1) == 1) {
    if (t->sdl_tex) SDL_DestroyTexture(t->sdl_tex);
    if (t->bits) low32_free(t->bits);
    t->~Tex2D32();
    low32_free(t);
  }
}

void save_sdl_renderer_png(SDL_Renderer* ren, const std::string& out_path) {
  if (!ren) return;
  SDL_Surface* surf = SDL_RenderReadPixels(ren, nullptr);
  if (!surf) return;
  SDL_Surface* argb = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_ARGB8888);
  SDL_DestroySurface(surf);
  if (!argb) return;
  cairo_surface_t* cs = cairo_image_surface_create_for_data(
      static_cast<unsigned char*>(argb->pixels), CAIRO_FORMAT_RGB24, argb->w, argb->h, argb->pitch);
  if (cs) {
    cairo_surface_write_to_png(cs, out_path.c_str());
    cairo_surface_destroy(cs);
    URN_INFO("capture", "Saved %dx%d 32-bit screenshot -> %s", argb->w, argb->h, out_path.c_str());
  }
  SDL_DestroySurface(argb);
}

// Generic COM AddRef / Release helpers (all our COM structs have vtbl32 at +0 and refs at +4!)
struct ComBase32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs;
};

uint32_t com_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ComBase32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t com_ReleaseNoFree(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<ComBase32*>(p32(a[0]));
  uint32_t r = b->refs.fetch_sub(1);
  return (r > 0) ? (r - 1) : 0;
}

// Helper to create a 32-bit vtable with explicit slot handlers and trap stubs for any unimplemented slot
uint32_t build_com_vtbl32(const char* dll, const char* iface, int num_slots,
                          const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(num_slots), sizeof(uint32_t)));
  for (int i = 0; i < num_slots; ++i) {
    std::string nm = std::string("__") + iface + "_slot" + std::to_string(i);
    v[i] = to32(resolve_wow32_import(dll, nm, 0, false, true));
  }
  for (const auto& [slot, spec] : methods) {
    if (slot < 0 || slot >= num_slots) continue;
    std::string nm = std::string("__") + iface + "_m" + std::to_string(slot);
    reg32_custom(dll, nm, spec.first, spec.second);
    v[slot] = to32(resolve_wow32_import(dll, nm, 0, false, true));
  }
  return to32(v);
}

// ---------------------------------------------------------------------------
// ID3D11Texture2D / IDXGISurface (slots 0..10)
// ---------------------------------------------------------------------------

uint32_t tex2d_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* t = static_cast<Tex2D32*>(p32(a[0]));
  t->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t tex2d_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<Tex2D32*>(p32(a[0]));
  uint32_t rem = t->refs.load() > 0 ? (t->refs.load() - 1) : 0;
  release_tex2d32(t);
  return rem;
}
uint32_t tex2d_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  // Works for both ID3D11Texture2D::GetDesc (slot 10) and IDXGISurface::GetDesc (slot 8)
  auto* t = static_cast<Tex2D32*>(p32(a[0]));
  if (a[1]) {
    auto* d = static_cast<uint32_t*>(p32(a[1]));
    d[0] = static_cast<uint32_t>(t->width);
    d[1] = static_cast<uint32_t>(t->height);
    d[2] = 1;  // MipLevels / Format
    d[3] = 1;  // ArraySize
    d[4] = 87; // DXGI_FORMAT_B8G8R8A8_UNORM
    d[5] = 1; d[6] = 0; // SampleDesc
    d[7] = 0;  // Usage
    d[8] = 0x28; // BindFlags (SHADER_RESOURCE | RENDER_TARGET)
    d[9] = 0; d[10] = 0;
  }
  return 0;
}
uint32_t dxgi_surf_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<Tex2D32*>(p32(a[0]));
  if (a[1]) {
    auto* d = static_cast<uint32_t*>(p32(a[1]));
    d[0] = static_cast<uint32_t>(t->width);
    d[1] = static_cast<uint32_t>(t->height);
    d[2] = 87; // DXGI_FORMAT_B8G8R8A8_UNORM
    d[3] = 1; d[4] = 0; // SampleDesc
  }
  return 0;
}

uint32_t get_vtbl_tex2d32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d3d11.dll", "tex2d", 12, {
      {0,  {3, tex2d_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, tex2d_Release}},
      {8,  {2, dxgi_surf_GetDesc}},
      {10, {2, tex2d_GetDesc}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// ID3D11DeviceContext (Map=14, Unmap=15, UpdateSubresource=48, Flush=111)
// ---------------------------------------------------------------------------

uint32_t d3d11ctx_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<ComBase32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t d3d11ctx_Map(const uint32_t* a, cpu::Guest32Regs*) {
  // Map(this, pResource, Subresource, MapType, MapFlags, pMappedResource)
  auto* t = static_cast<Tex2D32*>(p32(a[1]));
  if (!t || !a[5]) return 0x80070057u;
  auto* m = static_cast<uint32_t*>(p32(a[5]));
  m[0] = to32(t->bits);
  m[1] = static_cast<uint32_t>(t->pitch);
  m[2] = static_cast<uint32_t>(t->pitch * t->height);
  return 0;
}
uint32_t d3d11ctx_Unmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<Tex2D32*>(p32(a[1]))->dirty = true;
  return 0;
}
uint32_t d3d11ctx_UpdateSubresource(const uint32_t* a, cpu::Guest32Regs*) {
  // UpdateSubresource(this, pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch)
  auto* t = static_cast<Tex2D32*>(p32(a[1]));
  if (!t || !t->bits || !a[4]) return 0;
  int32_t lx = 0, ty = 0, rx = t->width, by = t->height;
  if (a[3]) {
    const auto* box = static_cast<const uint32_t*>(p32(a[3]));
    lx = static_cast<int32_t>(box[0]); ty = static_cast<int32_t>(box[1]);
    rx = static_cast<int32_t>(box[3]); by = static_cast<int32_t>(box[4]);
  }
  lx = std::clamp(lx, 0, t->width);  rx = std::clamp(rx, lx, t->width);
  ty = std::clamp(ty, 0, t->height); by = std::clamp(by, ty, t->height);
  const auto* src = static_cast<const uint8_t*>(p32(a[4]));
  int32_t sp = a[5] ? static_cast<int32_t>(a[5]) : ((rx - lx) * 4);
  int32_t row_bytes = (rx - lx) * 4;
  for (int32_t y = ty; y < by; ++y) {
    std::memcpy(t->bits + y * t->pitch + lx * 4, src + (y - ty) * sp, static_cast<size_t>(row_bytes));
  }
  t->dirty = true;
  return 0;
}
uint32_t d3d11ctx_Flush(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_vtbl_d3d11_ctx32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d3d11.dll", "d3d11ctx", 115, {
      {0,   {3, d3d11ctx_QI}},
      {1,   {1, com_AddRef}},
      {2,   {1, com_ReleaseNoFree}},
      {14,  {6, d3d11ctx_Map}},
      {15,  {3, d3d11ctx_Unmap}},
      {48,  {7, d3d11ctx_UpdateSubresource}},
      {111, {1, d3d11ctx_Flush}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// ID3D11Device (QI=0, CreateTexture2D=5, GetImmediateContext=40)
// ---------------------------------------------------------------------------

uint32_t d3d11dev_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* dev = static_cast<D3D11Dev32*>(p32(a[0]));
  const auto* g = static_cast<const uint32_t*>(p32(a[1]));
  // IDXGIDevice / IDXGIDevice1 / IDXGIDevice2 / IDXGIDevice3
  if (g && (g[0] == 0x54ec77fau || g[0] == 0x77db970fu || g[0] == 0x05008617u || g[0] == 0x6007896cu)) {
    auto* dx = new (low32_calloc(1, sizeof(DxgiObj32))) DxgiObj32();
    dx->vtbl32 = get_vtbl_dxgi_dev32();
    dx->dev = dev;
    dev->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[2])) = to32(dx);
    return 0;
  }
  dev->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}

uint32_t d3d11dev_CreateTexture2D(const uint32_t* a, cpu::Guest32Regs*) {
  // CreateTexture2D(this, pDesc, pInitialData, ppTexture2D)
  if (!a[1] || !a[3]) return 0x80070057u;
  const auto* d = static_cast<const uint32_t*>(p32(a[1]));
  const void* init_ptr = nullptr;
  int32_t init_pitch = 0;
  if (a[2]) {
    const auto* sd = static_cast<const uint32_t*>(p32(a[2]));
    init_ptr = p32(sd[0]);
    init_pitch = static_cast<int32_t>(sd[1]);
  }
  Tex2D32* t = create_tex2d32(static_cast<int32_t>(d[0]), static_cast<int32_t>(d[1]), false, init_ptr, init_pitch);
  *static_cast<uint32_t*>(p32(a[3])) = to32(t);
  return 0;
}

uint32_t d3d11dev_GetImmediateContext(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dev = static_cast<D3D11Dev32*>(p32(a[0]));
  if (a[1] && dev->ctx) {
    dev->ctx->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[1])) = to32(dev->ctx);
  }
  return 0;
}

uint32_t get_vtbl_d3d11_dev32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d3d11.dll", "d3d11dev", 45, {
      {0,  {3, d3d11dev_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {5,  {4, d3d11dev_CreateTexture2D}},
      {40, {2, d3d11dev_GetImmediateContext}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// DXGI: IDXGIDevice -> IDXGIAdapter -> IDXGIFactory2 -> IDXGISwapChain1
// ---------------------------------------------------------------------------

uint32_t dxgi_dev_GetAdapter(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* ad = new (low32_calloc(1, sizeof(DxgiObj32))) DxgiObj32();
  ad->vtbl32 = get_vtbl_dxgi_adapter32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(ad);
  return 0;
}
uint32_t dxgi_dev_SetMaxFrameLatency(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t dxgi_adapter_GetParent(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* fac = new (low32_calloc(1, sizeof(DxgiObj32))) DxgiObj32();
  fac->vtbl32 = get_vtbl_dxgi_factory32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(fac);
  return 0;
}
uint32_t dxgi_adapter_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  std::memset(p32(a[1]), 0, 292);
  const char16_t nm[] = u"Urn SDL3 2D/Vulkan Adapter";
  std::memcpy(p32(a[1]), nm, sizeof(nm));
  return 0;
}

uint32_t dxgi_sc_Present(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(g_d2d_mtx);
  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (ren) {
    ++sc->frame_count;
    if (const char* sp = std::getenv("URN_SHOT_PATH"); sp && *sp) {
      static int s_target = -1;
      if (s_target < 0) {
        const char* sf = std::getenv("URN_SHOT_FRAME");
        s_target = (sf && *sf) ? std::atoi(sf) : 120;
      }
      if (static_cast<int>(sc->frame_count) == s_target) {
        save_sdl_renderer_png(ren, sp);
      }
    }
    if (tas::is_active()) {
      auto cb = [](void* ctx, const char* path) {
        save_sdl_renderer_png(static_cast<SDL_Renderer*>(ctx), path);
      };
      tas::on_frame_presented_sdl(sc->frame_count, cb, ren);
    }
    uint64_t t_p0 = perf::on_present_begin();
    SDL_RenderPresent(ren);
    uint64_t t_p1 = perf::on_present_begin();
    if (!tas::is_active()) gpu::pace_present_frame(a[1]);
    uint64_t t_p2 = perf::on_present_begin();
    perf::on_present_end(t_p0, t_p1, t_p2, sc->frame_count, 0);
    if (sc->frame_count <= 5 || (sc->frame_count % 60) == 0) {
      URN_INFO("d2d1", "SwapChain::Present frame #%llu (%dx%d)",
               static_cast<unsigned long long>(sc->frame_count), sc->width, sc->height);
    }
  }
  return 0;
}
uint32_t dxgi_sc_Present1(const uint32_t* a, cpu::Guest32Regs*) {
  return dxgi_sc_Present(a, nullptr);
}
uint32_t dxgi_sc_GetBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  if (!a[3] || !sc->backbuffer) return 0x80070057u;
  sc->backbuffer->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[3])) = to32(sc->backbuffer);
  return 0;
}
uint32_t dxgi_sc_ResizeBuffers(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  int32_t nw = a[2] ? static_cast<int32_t>(a[2]) : sc->width;
  int32_t nh = a[3] ? static_cast<int32_t>(a[3]) : sc->height;
  sc->width = std::max(1, nw);
  sc->height = std::max(1, nh);
  if (sc->backbuffer) release_tex2d32(sc->backbuffer);
  sc->backbuffer = create_tex2d32(sc->width, sc->height, true);
  if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    SDL_SetWindowSize(win, sc->width, sc->height);
  }
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderLogicalPresentation(ren, sc->width, sc->height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
  }
  URN_INFO("d2d1", "SwapChain::ResizeBuffers(%dx%d)", sc->width, sc->height);
  return 0;
}
uint32_t dxgi_sc_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  if (a[1]) {
    auto* d = static_cast<uint32_t*>(p32(a[1]));
    std::memset(d, 0, 60);
    d[0] = static_cast<uint32_t>(sc->width);
    d[1] = static_cast<uint32_t>(sc->height);
    d[2] = 60; d[3] = 1; d[4] = 87; d[7] = 1; d[10] = 1; d[11] = sc->hwnd32; d[12] = 1;
  }
  return 0;
}
uint32_t dxgi_sc_GetDesc1(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  if (a[1]) {
    auto* d = static_cast<uint32_t*>(p32(a[1]));
    std::memset(d, 0, 48);
    d[0] = static_cast<uint32_t>(sc->width);
    d[1] = static_cast<uint32_t>(sc->height);
    d[2] = 87; d[4] = 1; d[7] = 2;
  }
  return 0;
}
uint32_t dxgi_sc_SetFullscreen(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  sc->fullscreen = (a[1] != 0);
  if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    SDL_SetWindowFullscreen(win, sc->fullscreen);
  }
  return 0;
}
uint32_t dxgi_sc_GetFullscreen(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = sc->fullscreen ? 1u : 0u;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0;
}

uint32_t dxgi_fac_MakeWindowAssociation(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t dxgi_fac_CreateSwapChain(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[3]) return 0x80070057u;
  const auto* d = static_cast<const uint32_t*>(p32(a[2]));
  int32_t w = d[0] ? static_cast<int32_t>(d[0]) : 1280;
  int32_t h = d[1] ? static_cast<int32_t>(d[1]) : 720;
  auto* sc = new (low32_calloc(1, sizeof(SwapChain32))) SwapChain32();
  sc->vtbl32 = get_vtbl_swapchain32();
  sc->hwnd32 = d[11];
  sc->width = w; sc->height = h;
  sc->backbuffer = create_tex2d32(w, h, true);
  sc->ren = ensure_sdl_renderer32();
  if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    SDL_SetWindowSize(win, w, h);
  }
  if (sc->ren) {
    SDL_SetRenderLogicalPresentation(sc->ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
  }
  *static_cast<uint32_t*>(p32(a[3])) = to32(sc);
  URN_INFO("d2d1", "CreateSwapChain(%dx%d, hwnd=0x%x) -> 0x%08x", w, h, sc->hwnd32, to32(sc));
  return 0;
}
uint32_t dxgi_fac_CreateSwapChainForHwnd(const uint32_t* a, cpu::Guest32Regs*) {
  // CreateSwapChainForHwnd(this, pDevice, hWnd, pDesc1, pFullscreenDesc, pRestrictToOutput, ppSwapChain)
  if (!a[3] || !a[6]) return 0x80070057u;
  const auto* d = static_cast<const uint32_t*>(p32(a[3]));
  int32_t w = d[0] ? static_cast<int32_t>(d[0]) : 1280;
  int32_t h = d[1] ? static_cast<int32_t>(d[1]) : 720;
  auto* sc = new (low32_calloc(1, sizeof(SwapChain32))) SwapChain32();
  sc->vtbl32 = get_vtbl_swapchain32();
  sc->hwnd32 = a[2];
  sc->width = w; sc->height = h;
  sc->backbuffer = create_tex2d32(w, h, true);
  sc->ren = ensure_sdl_renderer32();
  if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    SDL_SetWindowSize(win, w, h);
  }
  if (sc->ren) {
    SDL_SetRenderLogicalPresentation(sc->ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
  }
  *static_cast<uint32_t*>(p32(a[6])) = to32(sc);
  URN_INFO("d2d1", "CreateSwapChainForHwnd(%dx%d, hwnd=0x%x) -> 0x%08x", w, h, sc->hwnd32, to32(sc));
  return 0;
}

uint32_t get_vtbl_dxgi_dev32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dxgi.dll", "dxgidev", 16, {
      {0,  {3, d3d11ctx_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {7,  {2, dxgi_dev_GetAdapter}},
      {12, {2, dxgi_dev_SetMaxFrameLatency}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dxgi_adapter32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dxgi.dll", "dxgiadp", 12, {
      {0, {3, d3d11ctx_QI}},
      {1, {1, com_AddRef}},
      {2, {1, com_ReleaseNoFree}},
      {6, {3, dxgi_adapter_GetParent}},
      {8, {2, dxgi_adapter_GetDesc}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_dxgi_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dxgi.dll", "dxgifac", 26, {
      {0,  {3, d3d11ctx_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {8,  {3, dxgi_fac_MakeWindowAssociation}},
      {10, {4, dxgi_fac_CreateSwapChain}},
      {15, {7, dxgi_fac_CreateSwapChainForHwnd}},
    });
  }
  return s_v;
}
uint32_t get_vtbl_swapchain32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dxgi.dll", "dxgisc", 26, {
      {0,  {3, d3d11ctx_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {8,  {3, dxgi_sc_Present}},
      {9,  {4, dxgi_sc_GetBuffer}},
      {10, {3, dxgi_sc_SetFullscreen}},
      {11, {3, dxgi_sc_GetFullscreen}},
      {12, {2, dxgi_sc_GetDesc}},
      {13, {6, dxgi_sc_ResizeBuffers}},
      {18, {2, dxgi_sc_GetDesc1}},
      {22, {4, dxgi_sc_Present1}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// Direct2D: ID2D1Factory1 -> ID2D1Device -> ID2D1DeviceContext -> ID2D1Bitmap1
// ---------------------------------------------------------------------------

uint32_t d2dbmp_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  uint32_t r = b->refs.fetch_sub(1) - 1;
  if (r == 0) {
    release_tex2d32(b->tex);
    b->~D2DBitmap32();
    low32_free(b);
  }
  return r;
}
uint32_t d2dbmp_GetSize(const uint32_t* a, cpu::Guest32Regs*) {
  // On x86 COM, D2D1_SIZE_F (8 bytes) is returned via hidden sret pointer a[1]!
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (a[1] && b->tex) {
    auto* sz = static_cast<float*>(p32(a[1]));
    sz[0] = static_cast<float>(b->tex->width);
    sz[1] = static_cast<float>(b->tex->height);
  }
  return a[1];
}
uint32_t d2dbmp_GetPixelSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (a[1] && b->tex) {
    auto* sz = static_cast<uint32_t*>(p32(a[1]));
    sz[0] = static_cast<uint32_t>(b->tex->width);
    sz[1] = static_cast<uint32_t>(b->tex->height);
  }
  return a[1];
}
uint32_t d2dbmp_CopyFromMemory(const uint32_t* a, cpu::Guest32Regs*) {
  // CopyFromMemory(this, dstRect*, srcData*, pitch)
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (!b || !b->tex || !b->tex->bits || !a[2]) return 0x80070057u;
  Tex2D32* t = b->tex;
  int32_t lx = 0, ty = 0, rx = t->width, by = t->height;
  if (a[1]) {
    const auto* r = static_cast<const uint32_t*>(p32(a[1]));
    lx = static_cast<int32_t>(r[0]); ty = static_cast<int32_t>(r[1]);
    rx = static_cast<int32_t>(r[2]); by = static_cast<int32_t>(r[3]);
  }
  lx = std::clamp(lx, 0, t->width);  rx = std::clamp(rx, lx, t->width);
  ty = std::clamp(ty, 0, t->height); by = std::clamp(by, ty, t->height);
  const auto* src = static_cast<const uint8_t*>(p32(a[2]));
  int32_t sp = a[3] ? static_cast<int32_t>(a[3]) : ((rx - lx) * 4);
  int32_t row_bytes = (rx - lx) * 4;
  for (int32_t y = ty; y < by; ++y) {
    std::memcpy(t->bits + y * t->pitch + lx * 4, src + (y - ty) * sp, static_cast<size_t>(row_bytes));
  }
  t->dirty = true;
  return 0;
}
uint32_t d2dbmp_Map(const uint32_t* a, cpu::Guest32Regs*) {
  // ID2D1Bitmap1::Map(this, options, mappedRect*)
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (!b || !b->tex || !a[2]) return 0x80070057u;
  auto* mr = static_cast<uint32_t*>(p32(a[2]));
  mr[0] = static_cast<uint32_t>(b->tex->pitch);
  mr[1] = to32(b->tex->bits);
  return 0;
}
uint32_t d2dbmp_Unmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (b && b->tex) b->tex->dirty = true;
  return 0;
}

uint32_t get_vtbl_d2d_bmp32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dbmp", 16, {
      {0,  {3, d3d11ctx_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, d2dbmp_Release}},
      {4,  {2, d2dbmp_GetSize}},
      {5,  {2, d2dbmp_GetPixelSize}},
      {10, {4, d2dbmp_CopyFromMemory}},
      {14, {3, d2dbmp_Map}},
      {15, {1, d2dbmp_Unmap}},
    });
  }
  return s_v;
}

// ID2D1DeviceContext methods (inherits ID2D1RenderTarget slots 0..56 + DeviceContext slots 57..91)
uint32_t d2dctx_CreateBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  // CreateBitmap(this, size.w, size.h, srcData, pitch, props*, ppBitmap) -> 7 uint32_t args!
  if (!a[6]) return 0x80070057u;
  Tex2D32* t = create_tex2d32(static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]), false,
                              a[3] ? p32(a[3]) : nullptr, static_cast<int32_t>(a[4]));
  auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
  bmp->vtbl32 = get_vtbl_d2d_bmp32();
  bmp->tex = t;
  *static_cast<uint32_t*>(p32(a[6])) = to32(bmp);
  return 0;
}
uint32_t d2dctx_CreateBitmap1(const uint32_t* a, cpu::Guest32Regs*) {
  return d2dctx_CreateBitmap(a, nullptr);
}
uint32_t d2dctx_CreateBitmapFromDxgiSurface(const uint32_t* a, cpu::Guest32Regs*) {
  // CreateBitmapFromDxgiSurface(this, surface, props*, ppBitmap)
  if (!a[1] || !a[3]) return 0x80070057u;
  auto* t = static_cast<Tex2D32*>(p32(a[1]));
  t->refs.fetch_add(1);
  auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
  bmp->vtbl32 = get_vtbl_d2d_bmp32();
  bmp->tex = t;
  *static_cast<uint32_t*>(p32(a[3])) = to32(bmp);
  return 0;
}
uint32_t d2dctx_DrawBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  // ID2D1RenderTarget::DrawBitmap(this, bmp, dstRect*, opacity, interpMode, srcRect*) [slot 26]
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* bmp = static_cast<D2DBitmap32*>(p32(a[1]));
  if (!bmp || !bmp->tex || !bmp->tex->bits) return 0;
  std::lock_guard<std::mutex> lock(g_d2d_mtx);
  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (!ren) return 0;
  Tex2D32* t = bmp->tex;
  if (!t->sdl_tex) {
    t->sdl_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, t->width, t->height);
    t->dirty = true;
  }
  if (!t->sdl_tex) return 0;
  if (t->dirty) {
    SDL_UpdateTexture(t->sdl_tex, nullptr, t->bits, t->pitch);
    t->dirty = false;
  }
  float opacity = bits_to_f32(a[3]);
  SDL_SetTextureAlphaModFloat(t->sdl_tex, std::clamp(opacity, 0.0f, 1.0f));
  SDL_FRect sr{0, 0, static_cast<float>(t->width), static_cast<float>(t->height)};
  SDL_FRect dr{0, 0, static_cast<float>(t->width), static_cast<float>(t->height)};
  if (a[5]) {
    const auto* r = static_cast<const RectF32*>(p32(a[5]));
    sr = SDL_FRect{r->left, r->top, r->right - r->left, r->bottom - r->top};
  }
  if (a[2]) {
    const auto* r = static_cast<const RectF32*>(p32(a[2]));
    dr = SDL_FRect{r->left, r->top, r->right - r->left, r->bottom - r->top};
  }
  // Apply simple scale/translate from SetTransform
  dr.x = dr.x * ctx->transform.m11 + ctx->transform.dx;
  dr.y = dr.y * ctx->transform.m22 + ctx->transform.dy;
  dr.w *= ctx->transform.m11;
  dr.h *= ctx->transform.m22;
  // If rendering to an offscreen ID2D1Bitmap target (not the SwapChain backbuffer),
  // composite into the target's pixel buffer so subsequent DrawBitmap(target -> backbuffer) sees real pixels!
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (dst->bits) {
      int32_t sx0 = std::clamp(static_cast<int32_t>(sr.x), 0, t->width);
      int32_t sy0 = std::clamp(static_cast<int32_t>(sr.y), 0, t->height);
      int32_t dx0 = std::clamp(static_cast<int32_t>(dr.x), 0, dst->width);
      int32_t dy0 = std::clamp(static_cast<int32_t>(dr.y), 0, dst->height);
      int32_t cw = std::min({static_cast<int32_t>(dr.w), t->width - sx0, dst->width - dx0});
      int32_t ch = std::min({static_cast<int32_t>(dr.h), t->height - sy0, dst->height - dy0});
      if (cw > 0 && ch > 0 && static_cast<int32_t>(sr.w) == static_cast<int32_t>(dr.w) &&
          static_cast<int32_t>(sr.h) == static_cast<int32_t>(dr.h)) {
        for (int32_t y = 0; y < ch; ++y) {
          std::memcpy(dst->bits + (dy0 + y) * dst->pitch + dx0 * 4,
                      t->bits + (sy0 + y) * t->pitch + sx0 * 4,
                      static_cast<size_t>(cw) * 4);
        }
        dst->dirty = true;
      } else if (cw > 0 && ch > 0) {
        // Nearest-neighbor scale for mismatched offscreen rects
        for (int32_t y = 0; y < ch; ++y) {
          int32_t sy = std::clamp(sy0 + static_cast<int32_t>((y * sr.h) / dr.h), 0, t->height - 1);
          auto* drow = reinterpret_cast<uint32_t*>(dst->bits + (dy0 + y) * dst->pitch) + dx0;
          const auto* srow = reinterpret_cast<const uint32_t*>(t->bits + sy * t->pitch);
          for (int32_t x = 0; x < cw; ++x) {
            int32_t sx = std::clamp(sx0 + static_cast<int32_t>((x * sr.w) / dr.w), 0, t->width - 1);
            drow[x] = srow[sx];
          }
        }
        dst->dirty = true;
      }
    }
    return 0;
  }

  SDL_RenderTexture(ren, t->sdl_tex, &sr, &dr);
  return 0;
}
uint32_t d2dctx_SetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) std::memcpy(&ctx->transform, p32(a[1]), sizeof(Matrix3x2F));
  return 0;
}
uint32_t d2dctx_SetAntialiasMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_Clear(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  uint8_t r = 0, g = 0, b = 0, al = 255;
  if (a[1]) {
    const auto* c = static_cast<const ColorF32*>(p32(a[1]));
    r = static_cast<uint8_t>(std::clamp(c->r, 0.0f, 1.0f) * 255.0f);
    g = static_cast<uint8_t>(std::clamp(c->g, 0.0f, 1.0f) * 255.0f);
    b = static_cast<uint8_t>(std::clamp(c->b, 0.0f, 1.0f) * 255.0f);
    al = static_cast<uint8_t>(std::clamp(c->a, 0.0f, 1.0f) * 255.0f);
  }
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (dst->bits) {
      uint32_t px = static_cast<uint32_t>(b) | (static_cast<uint32_t>(g) << 8) |
                    (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(al) << 24);
      auto* p = reinterpret_cast<uint32_t*>(dst->bits);
      size_t count = static_cast<size_t>(dst->width) * static_cast<size_t>(dst->height);
      std::fill(p, p + count, px);
      dst->dirty = true;
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(g_d2d_mtx);
  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (ren) {
    SDL_SetRenderDrawColor(ren, r, g, b, al);
    SDL_RenderClear(ren);
  }
  return 0;
}
uint32_t d2dctx_BeginDraw(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->in_draw = true;
  return 0;
}
uint32_t d2dctx_EndDraw(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->in_draw = false;
  return 0;
}
uint32_t d2dctx_Flush(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_SetDpi(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_GetDpi(const uint32_t* a, cpu::Guest32Regs*) {
  float dpi = 96.0f;
  if (a[1]) std::memcpy(p32(a[1]), &dpi, 4);
  if (a[2]) std::memcpy(p32(a[2]), &dpi, 4);
  return 0;
}
uint32_t d2dctx_SetTarget(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->target = static_cast<D2DBitmap32*>(p32(a[1]));
  return 0;
}
uint32_t d2dctx_GetTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) {
    if (ctx->target) ctx->target->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[1])) = to32(ctx->target);
  }
  return 0;
}
uint32_t d2dctx_PushClip(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0;
  const auto* r = static_cast<const RectF32*>(p32(a[1]));
  SDL_Rect cr{
    static_cast<int>(r->left * ctx->transform.m11 + ctx->transform.dx),
    static_cast<int>(r->top  * ctx->transform.m22 + ctx->transform.dy),
    std::max(0, static_cast<int>((r->right - r->left) * ctx->transform.m11)),
    std::max(0, static_cast<int>((r->bottom - r->top) * ctx->transform.m22))
  };
  ctx->clip_stack.push_back(cr);
  std::lock_guard<std::mutex> lock(g_d2d_mtx);
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderClipRect(ren, &ctx->clip_stack.back());
  }
  return 0;
}
uint32_t d2dctx_PopClip(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!ctx->clip_stack.empty()) ctx->clip_stack.pop_back();
  std::lock_guard<std::mutex> lock(g_d2d_mtx);
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderClipRect(ren, ctx->clip_stack.empty() ? nullptr : &ctx->clip_stack.back());
  }
  return 0;
}
uint32_t d2dctx_SetUnitMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_vtbl_d2d_ctx32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dctx", 92, {
      {0,  {3, d3d11ctx_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {4,  {7, d2dctx_CreateBitmap}},
      {26, {6, d2dctx_DrawBitmap}},
      {30, {2, d2dctx_SetTransform}},
      {32, {2, d2dctx_SetAntialiasMode}},
      {44, {3, d2dctx_Flush}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {57, {7, d2dctx_CreateBitmap1}},
      {62, {4, d2dctx_CreateBitmapFromDxgiSurface}},
      {74, {2, d2dctx_SetTarget}},
      {75, {2, d2dctx_GetTarget}},
      {78, {2, d2dctx_SetUnitMode}},
    });
  }
  return s_v;
}

uint32_t d2ddev_CreateDeviceContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* ctx = new (low32_calloc(1, sizeof(D2DContext32))) D2DContext32();
  ctx->vtbl32 = get_vtbl_d2d_ctx32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(ctx);
  return 0;
}

uint32_t get_vtbl_d2d_device32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2ddev", 10, {
      {0, {3, d3d11ctx_QI}},
      {1, {1, com_AddRef}},
      {2, {1, com_ReleaseNoFree}},
      {4, {3, d2ddev_CreateDeviceContext}},
    });
  }
  return s_v;
}

uint32_t d2dfac_CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* d = new (low32_calloc(1, sizeof(D2DDevice32))) D2DDevice32();
  d->vtbl32 = get_vtbl_d2d_device32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(d);
  return 0;
}
uint32_t d2dfac_GetDesktopDpi(const uint32_t* a, cpu::Guest32Regs*) {
  float dpi = 96.0f;
  if (a[1]) std::memcpy(p32(a[1]), &dpi, 4);
  if (a[2]) std::memcpy(p32(a[2]), &dpi, 4);
  return 0;
}

uint32_t get_vtbl_d2d_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dfac", 22, {
      {0,  {3, d3d11ctx_QI}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {4,  {3, d2dfac_GetDesktopDpi}},
      {17, {3, d2dfac_CreateDevice}},
    });
  }
  return s_v;
}

// ---------------------------------------------------------------------------
// Entry points: d3d11.dll!D3D11CreateDevice & d2d1.dll!D2D1CreateFactory
// ---------------------------------------------------------------------------

uint32_t w32_D3D11CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  // D3D11CreateDevice(pAdapter, DriverType, Software, Flags, pFLs, NumFLs, SDKVer, ppDev, pFL, ppCtx)
  auto* ctx = new (low32_calloc(1, sizeof(D3D11Ctx32))) D3D11Ctx32();
  ctx->vtbl32 = get_vtbl_d3d11_ctx32();
  auto* dev = new (low32_calloc(1, sizeof(D3D11Dev32))) D3D11Dev32();
  dev->vtbl32 = get_vtbl_d3d11_dev32();
  dev->ctx = ctx;

  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = to32(dev);
  if (a[8]) *static_cast<uint32_t*>(p32(a[8])) = 0xb000u; // D3D_FEATURE_LEVEL_11_0
  if (a[9]) *static_cast<uint32_t*>(p32(a[9])) = to32(ctx);
  URN_INFO("d2d1", "D3D11CreateDevice(32, driver=%u, flags=0x%x) -> dev=0x%08x ctx=0x%08x",
           a[1], a[3], to32(dev), to32(ctx));
  return 0; // S_OK
}

uint32_t w32_D2D1CreateFactory(const uint32_t* a, cpu::Guest32Regs*) {
  // D2D1CreateFactory(factoryType, riid, pFactoryOptions, ppIFactory)
  if (!a[3]) return 0x80070057u;
  auto* fac = new (low32_calloc(1, sizeof(D2DFactory32))) D2DFactory32();
  fac->vtbl32 = get_vtbl_d2d_factory32();
  *static_cast<uint32_t*>(p32(a[3])) = to32(fac);
  URN_INFO("d2d1", "D2D1CreateFactory(32) -> 0x%08x", to32(fac));
  return 0; // S_OK
}

} // namespace

void register_wow32_d2d1() {
  reg32_custom("d3d11.dll", "D3D11CreateDevice", 10, w32_D3D11CreateDevice);
  reg32_custom("d2d1.dll",  "D2D1CreateFactory",  4, w32_D2D1CreateFactory);
}

} // namespace urn::win32
