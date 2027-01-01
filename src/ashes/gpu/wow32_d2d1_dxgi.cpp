#include "ashes/gpu/wow32_d2d1_internal.hpp"
#include "ashes/wm/wm_core.hpp"
#include "ashes/wm/user32_win.hpp"
#include "tools/tas_driver.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "common/stall_trace.hpp"

#include <cairo/cairo.h>
#include <algorithm>

namespace urn::win32::d2d32 {

namespace {

std::mutex g_d2d_mtx;
SDL_Renderer* g_sdl_ren32 = nullptr;

uint32_t get_vtbl_tex2d32();
uint32_t get_vtbl_dxgi_dev32();
uint32_t get_vtbl_dxgi_adapter32();
uint32_t get_vtbl_dxgi_factory32();
uint32_t get_vtbl_swapchain32();
uint32_t get_vtbl_d3d11_ctx32();
uint32_t get_vtbl_d3d11_dev32();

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

// ID3D11Texture2D / IDXGISurface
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
  auto* t = static_cast<Tex2D32*>(p32(a[0]));
  if (a[1]) {
    auto* d = static_cast<uint32_t*>(p32(a[1]));
    d[0] = static_cast<uint32_t>(t->width);
    d[1] = static_cast<uint32_t>(t->height);
    d[2] = 1; d[3] = 1; d[4] = 87; d[5] = 1; d[6] = 0; d[7] = 0; d[8] = 0x28; d[9] = 0; d[10] = 0;
  }
  return 0;
}
uint32_t dxgi_surf_GetDesc(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<Tex2D32*>(p32(a[0]));
  if (a[1]) {
    auto* d = static_cast<uint32_t*>(p32(a[1]));
    d[0] = static_cast<uint32_t>(t->width);
    d[1] = static_cast<uint32_t>(t->height);
    d[2] = 87; d[3] = 1; d[4] = 0;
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

// ID3D11DeviceContext
uint32_t d3d11ctx_Map(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = static_cast<Tex2D32*>(p32(a[1]));
  if (!t || !a[5]) return 0x80070057u;
  auto* m = static_cast<uint32_t*>(p32(a[5]));
  m[0] = to32(t->bits);
  m[1] = static_cast<uint32_t>(t->pitch);
  m[2] = static_cast<uint32_t>(t->pitch * t->height);
  return 0;
}
uint32_t d3d11ctx_Unmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) static_cast<Tex2D32*>(p32(a[1]))->mark_dirty_full();
  return 0;
}
uint32_t d3d11ctx_UpdateSubresource(const uint32_t* a, cpu::Guest32Regs*) {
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
  t->mark_dirty_rect(lx, ty, rx, by);
  return 0;
}
uint32_t d3d11ctx_Flush(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t get_vtbl_d3d11_ctx32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d3d11.dll", "d3d11ctx", 115, {
      {0,   {3, com_QI_self}},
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

// ID3D11Device
uint32_t d3d11dev_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  auto* dev = static_cast<D3D11Dev32*>(p32(a[0]));
  const auto* g = static_cast<const uint32_t*>(p32(a[1]));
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

// DXGI Device / Adapter / Factory / SwapChain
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
      if (static_cast<int>(sc->frame_count) == s_target) save_sdl_renderer_png(ren, sp);
    }
    if (tas::is_active()) {
      auto cb = [](void* ctx, const char* path) {
        save_sdl_renderer_png(static_cast<SDL_Renderer*>(ctx), path);
      };
      tas::on_frame_presented_sdl(sc->frame_count, cb, ren);
    }
    uint32_t sync_interval = a[1];
    static int s_last_vsync = -1;
    // Windowed DXGI/D2D1 swapchains are always VSync'd by Windows DWM (even on Present(0,0)).
    // Handing hardware VSync to SDL3/SurfaceFlinger gives tear-free, judder-free 60 Hz pacing
    // with zero Urn software sleeps!
    int want_vsync = tas::is_active() ? 0 : 1;
    if (want_vsync != s_last_vsync) {
      s_last_vsync = want_vsync;
      SDL_SetRenderVSync(ren, want_vsync);
    }
    uint64_t t_p0 = perf::on_present_begin();
    SDL_RenderPresent(ren);
    uint64_t t_p1 = perf::on_present_begin();
    perf::on_present_end(t_p0, t_p1, t_p1, sc->frame_count, 0);
    if (stall_trace::is_enabled()) {
      static uint64_t s_prev_p1 = 0;
      uint64_t work_us = (s_prev_p1 && t_p0 > s_prev_p1) ? ((t_p0 - s_prev_p1) / 1000ULL) : 0;
      uint64_t gpu_us  = (t_p1 > t_p0) ? ((t_p1 - t_p0) / 1000ULL) : 0;
      double total_ms = (s_prev_p1 && t_p1 > s_prev_p1) ? (static_cast<double>(t_p1 - s_prev_p1) * 1e-6) : 0.0;
      s_prev_p1 = t_p1;
      stall_trace::record(stall_trace::Kind::Present, sync_interval,
                          static_cast<uint32_t>(work_us), static_cast<uint32_t>(gpu_us), 0);
      if (total_ms >= 28.0 && total_ms < 500.0) {
        stall_trace::dump_on_slow_frame(total_ms);
      }
    }
    if (sc->frame_count <= 5 || (sc->frame_count % 60) == 0) {
      URN_INFO("d2d1", "SwapChain::Present frame #%llu (%dx%d)",
               static_cast<unsigned long long>(sc->frame_count), sc->width, sc->height);
    }
  }
  return 0;
}
uint32_t dxgi_sc_Present1(const uint32_t* a, cpu::Guest32Regs*) { return dxgi_sc_Present(a, nullptr); }
uint32_t dxgi_sc_GetBuffer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  if (!a[3] || !sc->backbuffer) return 0x80070057u;
  sc->backbuffer->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[3])) = to32(sc->backbuffer);
  return 0;
}
uint32_t dxgi_sc_ResizeBuffers(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sc = static_cast<SwapChain32*>(p32(a[0]));
  int32_t cw = sc->width, ch = sc->height;
  if (sc->hwnd32) wm::get_client_rect(sc->hwnd32, &cw, &ch);
  int32_t nw = a[2] ? static_cast<int32_t>(a[2]) : cw;
  int32_t nh = a[3] ? static_cast<int32_t>(a[3]) : ch;
  sc->width = std::max(1, nw);
  sc->height = std::max(1, nh);
  if (sc->backbuffer) release_tex2d32(sc->backbuffer);
  sc->backbuffer = create_tex2d32(sc->width, sc->height, true);
  if (sc->hwnd32) {
#ifndef __ANDROID__
    if (!wm::is_window_zoomed(sc->hwnd32)) {
      if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
        SDL_SetWindowSize(win, sc->width, sc->height);
      }
    }
#endif
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      SDL_SetRenderLogicalPresentation(ren, sc->width, sc->height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    notify_swapchain_size(sc->width, sc->height);
  }
  URN_INFO("d2d1", "SwapChain::ResizeBuffers(%dx%d, hwnd=0x%x)", sc->width, sc->height, sc->hwnd32);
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

void configure_swapchain_window(SwapChain32* sc, uint32_t hwnd, int32_t w, int32_t h) {
  if (hwnd) {
#ifndef __ANDROID__
    if (!wm::is_window_zoomed(hwnd)) {
      if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
        SDL_SetWindowSize(win, w, h);
      }
    }
#endif
    if (sc->ren) {
      SDL_SetRenderLogicalPresentation(sc->ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    notify_swapchain_size(w, h);
  } else if (sc->ren) {
    int lw = 0, lh = 0;
    SDL_RendererLogicalPresentation mode = SDL_LOGICAL_PRESENTATION_DISABLED;
    SDL_GetRenderLogicalPresentation(sc->ren, &lw, &lh, &mode);
    if (lw <= 0 || lh <= 0) {
      SDL_SetRenderLogicalPresentation(sc->ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
  }
}

uint32_t dxgi_fac_CreateSwapChain(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[3]) return 0x80070057u;
  const auto* d = static_cast<const uint32_t*>(p32(a[2]));
  uint32_t hwnd = d[11];
  int32_t cw = 1280, ch = 720;
  if (hwnd) wm::get_client_rect(hwnd, &cw, &ch);
  int32_t w = d[0] ? static_cast<int32_t>(d[0]) : cw;
  int32_t h = d[1] ? static_cast<int32_t>(d[1]) : ch;
  auto* sc = new (low32_calloc(1, sizeof(SwapChain32))) SwapChain32();
  sc->vtbl32 = get_vtbl_swapchain32();
  sc->hwnd32 = hwnd;
  sc->width = w; sc->height = h;
  sc->backbuffer = create_tex2d32(w, h, true);
  sc->ren = ensure_sdl_renderer32();
  configure_swapchain_window(sc, hwnd, w, h);
  *static_cast<uint32_t*>(p32(a[3])) = to32(sc);
  URN_INFO("d2d1", "CreateSwapChain(%dx%d, hwnd=0x%x) -> 0x%08x", w, h, sc->hwnd32, to32(sc));
  return 0;
}
uint32_t dxgi_fac_CreateSwapChainForHwnd(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3] || !a[6]) return 0x80070057u;
  const auto* d = static_cast<const uint32_t*>(p32(a[3]));
  uint32_t hwnd = a[2];
  int32_t cw = 1280, ch = 720;
  if (hwnd) wm::get_client_rect(hwnd, &cw, &ch);
  int32_t w = d[0] ? static_cast<int32_t>(d[0]) : cw;
  int32_t h = d[1] ? static_cast<int32_t>(d[1]) : ch;
  auto* sc = new (low32_calloc(1, sizeof(SwapChain32))) SwapChain32();
  sc->vtbl32 = get_vtbl_swapchain32();
  sc->hwnd32 = hwnd;
  sc->width = w; sc->height = h;
  sc->backbuffer = create_tex2d32(w, h, true);
  sc->ren = ensure_sdl_renderer32();
  configure_swapchain_window(sc, hwnd, w, h);
  *static_cast<uint32_t*>(p32(a[6])) = to32(sc);
  URN_INFO("d2d1", "CreateSwapChainForHwnd(%dx%d, hwnd=0x%x) -> 0x%08x", w, h, sc->hwnd32, to32(sc));
  return 0;
}

uint32_t get_vtbl_dxgi_dev32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("dxgi.dll", "dxgidev", 16, {
      {0,  {3, com_QI_self}},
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
      {0, {3, com_QI_self}},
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
      {0,  {3, com_QI_self}},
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
      {0,  {3, com_QI_self}},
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

bool g_d2d1_factory_active = false;

uint32_t w32_D3D11CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  // Route D2D1/BGRA interop apps (e.g. DrawDeviceD2Dm, which calls D3D11CreateDevice with
  // D3D11_CREATE_DEVICE_BGRA_SUPPORT before D2D1CreateFactory) to the D2D1/SDL3 bridge,
  // and pure 3D D3D11 engines directly to hardware DXVK-Native D3D11!
  bool is_d2d_interop = g_d2d1_factory_active ||
                        ((a[3] & 0x20u /*D3D11_CREATE_DEVICE_BGRA_SUPPORT*/) != 0);
  if (!is_d2d_interop) {
    return create_dxvk_d3d11_device32(a);
  }
  auto* ctx = new (low32_calloc(1, sizeof(D3D11Ctx32))) D3D11Ctx32();
  ctx->vtbl32 = get_vtbl_d3d11_ctx32();
  auto* dev = new (low32_calloc(1, sizeof(D3D11Dev32))) D3D11Dev32();
  dev->vtbl32 = get_vtbl_d3d11_dev32();
  dev->ctx = ctx;

  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = to32(dev);
  if (a[8]) *static_cast<uint32_t*>(p32(a[8])) = 0xb000u;
  if (a[9]) *static_cast<uint32_t*>(p32(a[9])) = to32(ctx);
  URN_INFO("d2d1", "D3D11CreateDevice(32, driver=%u, flags=0x%x) -> dev=0x%08x ctx=0x%08x",
           a[1], a[3], to32(dev), to32(ctx));
  return 0;
}

} // namespace

std::mutex& d2d_mutex() { return g_d2d_mtx; }

SDL_Renderer* ensure_sdl_renderer32() {
  if (!g_sdl_ren32) {
    if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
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

Tex2D32* create_tex2d32(int32_t w, int32_t h, bool is_bb, const void* init_data, int32_t init_pitch) {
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
  t->mark_dirty_full();
  return t;
}

void release_tex2d32(Tex2D32* t) {
  if (!t) return;
  if (t->refs.fetch_sub(1) == 1) {
    t->gpu_surf.destroy();
    if (t->bits) low32_free(t->bits);
    t->~Tex2D32();
    low32_free(t);
  }
}

uint32_t com_QI_self(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<ComBase32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t com_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<ComBase32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t com_ReleaseNoFree(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<ComBase32*>(p32(a[0]));
  uint32_t r = b->refs.fetch_sub(1);
  return (r > 0) ? (r - 1) : 0;
}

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

void notify_d2d1_factory_created32() { g_d2d1_factory_active = true; }

void register_wow32_d3d11_dxgi() {
  reg32_custom("d3d11.dll", "D3D11CreateDevice",             10, w32_D3D11CreateDevice);
  reg32_custom("d3d11.dll", "D3D11CreateDeviceAndSwapChain", 12, [](const uint32_t* a, cpu::Guest32Regs* r) -> uint32_t {
    uint32_t da[10] = {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[9], a[10], a[11]};
    uint32_t hr = w32_D3D11CreateDevice(da, r);
    if (hr != 0) return hr;
    if (a[8]) *static_cast<uint32_t*>(p32(a[8])) = 0;
    return 0;
  });
  reg32_custom("dxgi.dll",  "CreateDXGIFactory",              2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return create_dxvk_dxgi_factory32(a);
  });
  reg32_custom("dxgi.dll",  "CreateDXGIFactory1",             2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return create_dxvk_dxgi_factory32(a);
  });
  reg32_custom("dxgi.dll",  "CreateDXGIFactory2",             3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    uint32_t fa[2] = {a[1], a[2]};
    return create_dxvk_dxgi_factory32(fa);
  });
}

} // namespace urn::win32::d2d32
