#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "ashes/wm/wm_core.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include "ashes/gpu/surface_upload.hpp"
#include "tools/tas_driver.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

namespace urn::win32 {

namespace {

#pragma pack(push, 4)
struct DDPIXELFORMAT32 {
  uint32_t dwSize;
  uint32_t dwFlags;
  uint32_t dwFourCC;
  uint32_t dwRGBBitCount;
  uint32_t dwRBitMask;
  uint32_t dwGBitMask;
  uint32_t dwBBitMask;
  uint32_t dwRGBAlphaBitMask;
};
static_assert(sizeof(DDPIXELFORMAT32) == 32);

struct DDSURFACEDESC2_32 {
  uint32_t        dwSize;              // +0
  uint32_t        dwFlags;             // +4
  uint32_t        dwHeight;            // +8
  uint32_t        dwWidth;             // +12
  int32_t         lPitch;              // +16
  uint32_t        dwBackBufferCount;   // +20
  uint32_t        dwRefreshRate;       // +24
  uint32_t        dwAlphaBitDepth;     // +28
  uint32_t        dwReserved;          // +32
  uint32_t        lpSurface;           // +36
  uint32_t        ddckCKDestOverlay[2];// +40
  uint32_t        ddckCKDestBlt[2];    // +48
  uint32_t        ddckCKSrcOverlay[2]; // +56
  uint32_t        ddckCKSrcBlt[2];     // +64
  DDPIXELFORMAT32 ddpfPixelFormat;     // +72
  uint32_t        ddsCaps[4];          // +104
  uint32_t        dwTextureStage;      // +120
};
static_assert(sizeof(DDSURFACEDESC2_32) == 124);
#pragma pack(pop)

void fill_xrgb8888_ddpf(DDPIXELFORMAT32* pf) {
  std::memset(pf, 0, sizeof(*pf));
  pf->dwSize        = sizeof(DDPIXELFORMAT32);
  pf->dwFlags       = 0x00000040u; // DDPF_RGB
  pf->dwRGBBitCount = 32;
  pf->dwRBitMask    = 0x00FF0000u;
  pf->dwGBitMask    = 0x0000FF00u;
  pf->dwBBitMask    = 0x000000FFu;
}

struct DDClipperObj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint32_t hwnd = 0;
};

struct DDraw7Obj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint32_t hwnd = 0;
  uint32_t mode_w = 0;
  uint32_t mode_h = 0;
  uint32_t mode_bpp = 32;
};

struct DDSurf7Obj {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  DDraw7Obj* owner = nullptr;
  bool     is_primary = false;
  int32_t  width = 640;
  int32_t  height = 480;
  int32_t  pitch = 2560;
  uint8_t* pixels = nullptr;
  uint32_t clipper32 = 0;
  uint32_t backbuf32 = 0;
  uint32_t gdi_hdc   = 0;
  uint32_t gdi_hbmp  = 0;
  bool     locked = false;
};

uint32_t get_vtbl_dd7();
uint32_t get_vtbl_dds7();
uint32_t get_vtbl_ddc();

void present_ddraw_pixels(const uint8_t* src_bits, int32_t src_w, int32_t src_h, int32_t src_pitch,
                          int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
  auto* win = wm::primary_sdl_window();
  if (!win || !src_bits || src_w <= 0 || src_h <= 0 || sw <= 0 || sh <= 0) return;

  static urn::gpu::StreamingSurface2D s_surf;
  static SDL_Renderer* s_lp_ren = nullptr;
  static int32_t       s_lp_w = 0, s_lp_h = 0;
  static uint64_t      s_frames = 0;

  SDL_Renderer* ren = SDL_GetRenderer(win);
  if (!ren) ren = SDL_CreateRenderer(win, nullptr);
  if (!ren) return;

  if (s_lp_ren != ren || s_lp_w != sw || s_lp_h != sh) {
    SDL_SetRenderLogicalPresentation(ren, sw, sh, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    s_lp_ren = ren;
    s_lp_w = sw;
    s_lp_h = sh;
  }

  s_surf.mark_dirty_rect(sx, sy, sx + sw, sy + sh, src_w, src_h);
  SDL_Texture* s_tex = s_surf.upload(ren, src_w, src_h, src_bits, src_pitch, SDL_BLENDMODE_NONE, true);
  if (!s_tex) return;
  SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
  SDL_RenderClear(ren);
  SDL_FRect sr{static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(sw), static_cast<float>(sh)};
  SDL_RenderTexture(ren, s_tex, &sr, nullptr);

  ++s_frames;
  if (tas::is_active()) {
    auto cb = [](void* ctx, const char* path) {
      if (SDL_Surface* surf = SDL_RenderReadPixels(static_cast<SDL_Renderer*>(ctx), nullptr)) {
        SDL_SavePNG(surf, path);
        SDL_DestroySurface(surf);
      }
    };
    tas::on_frame_presented_sdl(s_frames, cb, ren);
  }
  uint64_t t0 = perf::on_present_begin();
  SDL_RenderPresent(ren);
  uint64_t t1 = perf::on_present_begin();
  perf::on_present_end(t0, t1, t1, s_frames, 0);
  if (s_frames <= 5 || (s_frames % 60) == 0) {
    URN_INFO("ddraw7", "Presented DDraw7 frame #%llu (%dx%d)",
             static_cast<unsigned long long>(s_frames), sw, sh);
  }
}

// ---------------------------------------------------------------------------
// IDirectDrawClipper (9 slots)
// ---------------------------------------------------------------------------
uint32_t ddc_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DDClipperObj*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t ddc_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DDClipperObj*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t ddc_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* c = static_cast<DDClipperObj*>(p32(a[0]));
  uint32_t r = c->refs.fetch_sub(1) - 1;
  if (r == 0) { c->~DDClipperObj(); low32_free(c); }
  return r;
}
uint32_t ddc_GetHWnd(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  *static_cast<uint32_t*>(p32(a[1])) = static_cast<DDClipperObj*>(p32(a[0]))->hwnd;
  return 0;
}
uint32_t ddc_SetHWnd(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<DDClipperObj*>(p32(a[0]))->hwnd = a[2];
  return 0;
}
uint32_t dd_Ok0(const uint32_t*, cpu::Guest32Regs*) { return 0; }

// ---------------------------------------------------------------------------
// IDirectDrawSurface7 (49 slots)
// ---------------------------------------------------------------------------
uint32_t dds_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DDSurf7Obj*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t dds_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DDSurf7Obj*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t dds_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  uint32_t r = s->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (s->gdi_hdc || s->gdi_hbmp) gdi32_impl::destroy_external_surface_dc(s->gdi_hdc, s->gdi_hbmp);
    if (s->backbuf32) { uint32_t ba[1] = {s->backbuf32}; dds_Release(ba, nullptr); }
    if (s->clipper32) { uint32_t ca[1] = {s->clipper32}; ddc_Release(ca, nullptr); }
    if (s->pixels) low32_free(s->pixels);
    s->~DDSurf7Obj();
    low32_free(s);
  }
  return r;
}

void fill_surf_desc(const DDSurf7Obj* s, DDSURFACEDESC2_32* d) {
  std::memset(d, 0, sizeof(*d));
  d->dwSize   = sizeof(*d);
  d->dwFlags  = 0x0000100Fu; // DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT
  d->dwHeight = static_cast<uint32_t>(s->height);
  d->dwWidth  = static_cast<uint32_t>(s->width);
  d->lPitch   = s->pitch;
  d->lpSurface = to32(s->pixels);
  fill_xrgb8888_ddpf(&d->ddpfPixelFormat);
  d->ddsCaps[0] = s->is_primary ? 0x200u : 0x840u;
}

uint32_t dds_GetSurfaceDesc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  fill_surf_desc(static_cast<DDSurf7Obj*>(p32(a[0])), static_cast<DDSURFACEDESC2_32*>(p32(a[1])));
  return 0;
}
uint32_t dds_GetPixelFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  fill_xrgb8888_ddpf(static_cast<DDPIXELFORMAT32*>(p32(a[1])));
  return 0;
}
uint32_t dds_GetCaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  auto* caps = static_cast<uint32_t*>(p32(a[1]));
  std::memset(caps, 0, 16);
  caps[0] = s->is_primary ? 0x200u : 0x840u;
  return 0;
}
uint32_t dds_GetAttachedSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  if (!a[2] || !s->backbuf32) return 0x887600FFu; // DDERR_NOTFOUND
  static_cast<DDSurf7Obj*>(p32(s->backbuf32))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = s->backbuf32;
  return 0;
}
uint32_t dds_SetClipper(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  if (a[1]) static_cast<DDClipperObj*>(p32(a[1]))->refs.fetch_add(1);
  if (s->clipper32) { uint32_t ca[1] = {s->clipper32}; ddc_Release(ca, nullptr); }
  s->clipper32 = a[1];
  return 0;
}
uint32_t dds_GetClipper(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  if (!a[1] || !s->clipper32) return 0x8876023Cu; // DDERR_NOCLIPPERATTACHED
  static_cast<DDClipperObj*>(p32(s->clipper32))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[1])) = s->clipper32;
  return 0;
}
uint32_t dds_Lock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  if (!a[2]) return 0x80070057u;
  auto* d = static_cast<DDSURFACEDESC2_32*>(p32(a[2]));
  fill_surf_desc(s, d);
  d->dwFlags |= 0x00000800u; // DDSD_LPSURFACE
  if (a[1]) {
    const auto* r = static_cast<const int32_t*>(p32(a[1]));
    int32_t x = std::clamp(r[0], 0, s->width - 1);
    int32_t y = std::clamp(r[1], 0, s->height - 1);
    d->lpSurface = to32(s->pixels + y * s->pitch + x * 4);
  }
  s->locked = true;
  return 0;
}
uint32_t dds_Unlock(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  s->locked = false;
  if (s->is_primary && s->pixels) {
    present_ddraw_pixels(s->pixels, s->width, s->height, s->pitch, 0, 0, s->width, s->height);
  }
  return 0;
}
uint32_t dds_GetDC(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  if (s->pixels && s->width > 0 && s->height > 0) {
    if (!s->gdi_hdc) {
      s->gdi_hdc = gdi32_impl::create_external_surface_dc(s->pixels, s->width, s->height, s->pitch, &s->gdi_hbmp);
    }
    *static_cast<uint32_t*>(p32(a[1])) = s->gdi_hdc;
    return 0;
  }
  *static_cast<uint32_t*>(p32(a[1])) = 0x00DC0001u;
  return 0;
}
uint32_t dds_ReleaseDC(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  if (s && s->is_primary && s->pixels) {
    present_ddraw_pixels(s->pixels, s->width, s->height, s->pitch, 0, 0, s->width, s->height);
  }
  return 0;
}

uint32_t dds_Blt(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT Blt(LPRECT lpDestRect, LPDIRECTDRAWSURFACE7 lpDDSrcSurface, LPRECT lpSrcRect, DWORD dwFlags, LPDDBLTFX lpDDBltFx)
  auto* dst = static_cast<DDSurf7Obj*>(p32(a[0]));
  uint32_t flags = a[4];
  if ((flags & 0x00000400u /*DDBLT_COLORFILL*/) && a[5] && dst->pixels) {
    uint32_t col = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(p32(a[5])) + 80);
    int32_t x0 = 0, y0 = 0, x1 = dst->width, y1 = dst->height;
    if (a[1]) {
      const auto* r = static_cast<const int32_t*>(p32(a[1]));
      x0 = std::clamp(r[0], 0, dst->width);  y0 = std::clamp(r[1], 0, dst->height);
      x1 = std::clamp(r[2], 0, dst->width);  y1 = std::clamp(r[3], 0, dst->height);
    }
    for (int32_t y = y0; y < y1; ++y) {
      auto* row = reinterpret_cast<uint32_t*>(dst->pixels + y * dst->pitch) + x0;
      std::fill(row, row + (x1 - x0), col);
    }
    if (dst->is_primary) present_ddraw_pixels(dst->pixels, dst->width, dst->height, dst->pitch, 0, 0, dst->width, dst->height);
    return 0;
  }
  if (!a[2]) return 0;
  auto* src = static_cast<DDSurf7Obj*>(p32(a[2]));
  if (!src->pixels) return 0;
  int32_t sx = 0, sy = 0, sw = src->width, sh = src->height;
  if (a[3]) {
    const auto* sr = static_cast<const int32_t*>(p32(a[3]));
    sx = std::clamp(sr[0], 0, src->width);
    sy = std::clamp(sr[1], 0, src->height);
    sw = std::clamp(sr[2] - sx, 0, src->width - sx);
    sh = std::clamp(sr[3] - sy, 0, src->height - sy);
  }
  if (dst->is_primary) {
    present_ddraw_pixels(src->pixels, src->width, src->height, src->pitch, sx, sy, sw, sh);
    return 0;
  }
  if (dst->pixels && sw > 0 && sh > 0) {
    int32_t dx = 0, dy = 0, dw = dst->width, dh = dst->height;
    if (a[1]) {
      const auto* dr = static_cast<const int32_t*>(p32(a[1]));
      dx = std::clamp(dr[0], 0, dst->width);
      dy = std::clamp(dr[1], 0, dst->height);
      dw = std::clamp(dr[2] - dx, 0, dst->width - dx);
      dh = std::clamp(dr[3] - dy, 0, dst->height - dy);
    }
    for (int32_t y = 0; y < dh; ++y) {
      int32_t src_y = sy + (y * sh) / std::max(1, dh);
      const auto* srow = reinterpret_cast<const uint32_t*>(src->pixels + src_y * src->pitch) + sx;
      auto* drow = reinterpret_cast<uint32_t*>(dst->pixels + (dy + y) * dst->pitch) + dx;
      if (dw == sw) std::memcpy(drow, srow, static_cast<size_t>(dw) * 4);
      else for (int32_t x = 0; x < dw; ++x) drow[x] = srow[(x * sw) / std::max(1, dw)];
    }
  }
  return 0;
}

uint32_t dds_BltFast(const uint32_t* a, cpu::Guest32Regs* r) {
  int32_t drect[4] = {static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]), 0, 0};
  auto* src = a[3] ? static_cast<DDSurf7Obj*>(p32(a[3])) : nullptr;
  if (!src) return 0;
  int32_t sw = src->width, sh = src->height;
  if (a[4]) {
    const auto* sr = static_cast<const int32_t*>(p32(a[4]));
    sw = sr[2] - sr[0]; sh = sr[3] - sr[1];
  }
  drect[2] = drect[0] + sw; drect[3] = drect[1] + sh;
  void* tmp = low32_malloc(16);
  std::memcpy(tmp, drect, 16);
  uint32_t ba[6] = {a[0], to32(tmp), a[3], a[4], 0, 0};
  uint32_t res = dds_Blt(ba, r);
  low32_free(tmp);
  return res;
}

uint32_t dds_Flip(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s = static_cast<DDSurf7Obj*>(p32(a[0]));
  uint32_t src32 = a[1] ? a[1] : s->backbuf32;
  if (src32) {
    auto* bb = static_cast<DDSurf7Obj*>(p32(src32));
    if (bb->pixels) present_ddraw_pixels(bb->pixels, bb->width, bb->height, bb->pitch, 0, 0, bb->width, bb->height);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// IDirectDraw7 (30 slots)
// ---------------------------------------------------------------------------
uint32_t dd7_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<DDraw7Obj*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t dd7_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<DDraw7Obj*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t dd7_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* d = static_cast<DDraw7Obj*>(p32(a[0]));
  uint32_t r = d->refs.fetch_sub(1) - 1;
  if (r == 0) { d->~DDraw7Obj(); low32_free(d); }
  return r;
}

uint32_t dd7_CreateClipper(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* c = new (low32_calloc(1, sizeof(DDClipperObj))) DDClipperObj();
  c->vtbl32 = get_vtbl_ddc();
  *static_cast<uint32_t*>(p32(a[2])) = to32(c);
  return 0;
}

DDSurf7Obj* alloc_dd_surf(DDraw7Obj* dd, bool primary, int32_t w, int32_t h) {
  auto* s = new (low32_calloc(1, sizeof(DDSurf7Obj))) DDSurf7Obj();
  s->vtbl32 = get_vtbl_dds7();
  s->owner = dd;
  s->is_primary = primary;
  s->width  = std::max<int32_t>(1, w);
  s->height = std::max<int32_t>(1, h);
  s->pitch  = s->width * 4;
  s->pixels = static_cast<uint8_t*>(low32_calloc(static_cast<size_t>(s->height), static_cast<size_t>(s->pitch)));
  return s;
}

uint32_t dd7_CreateSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dd = static_cast<DDraw7Obj*>(p32(a[0]));
  if (!a[1] || !a[2]) return 0x80070057u;
  const auto* desc = static_cast<const DDSURFACEDESC2_32*>(p32(a[1]));
  bool primary = (desc->ddsCaps[0] & 0x200u /*DDSCAPS_PRIMARYSURFACE*/) != 0;
  auto dm = wm::query_display_metrics();
  int32_t w = primary ? (dd->mode_w ? static_cast<int32_t>(dd->mode_w) : dm.mon_w)
                      : static_cast<int32_t>(desc->dwWidth ? desc->dwWidth : 640);
  int32_t h = primary ? (dd->mode_h ? static_cast<int32_t>(dd->mode_h) : dm.mon_h)
                      : static_cast<int32_t>(desc->dwHeight ? desc->dwHeight : 480);
  DDSurf7Obj* s = alloc_dd_surf(dd, primary, w, h);
  if (primary && (desc->dwFlags & 0x20u /*DDSD_BACKBUFFERCOUNT*/) && desc->dwBackBufferCount > 0) {
    s->backbuf32 = to32(alloc_dd_surf(dd, false, w, h));
  }
  *static_cast<uint32_t*>(p32(a[2])) = to32(s);
  URN_INFO("ddraw7", "CreateSurface(primary=%d, %dx%d) -> 0x%08x", primary ? 1 : 0, w, h, to32(s));
  return 0;
}

uint32_t dd7_GetCaps(const uint32_t* a, cpu::Guest32Regs*) {
  auto fill = [](uint32_t p) {
    if (!p) return;
    auto* c = static_cast<uint32_t*>(p32(p));
    uint32_t sz = c[0];
    if (sz >= 16 && sz <= 512) {
      std::memset(c, 0, sz);
      c[0] = sz;
      c[1] = 0x05400440u; // DDCAPS_BLT | DDCAPS_BLTSTRETCH | DDCAPS_BLTCOLORFILL
      if (sz >= 60) { c[13] = 512u * 1024 * 1024; c[14] = 512u * 1024 * 1024; }
    }
  };
  fill(a[1]); fill(a[2]);
  return 0;
}

uint32_t dd7_GetDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* dd = static_cast<DDraw7Obj*>(p32(a[0]));
  auto* d  = static_cast<DDSURFACEDESC2_32*>(p32(a[1]));
  auto dm  = wm::query_display_metrics();
  uint32_t w = dd->mode_w ? dd->mode_w : static_cast<uint32_t>(dm.mon_w);
  uint32_t h = dd->mode_h ? dd->mode_h : static_cast<uint32_t>(dm.mon_h);
  std::memset(d, 0, sizeof(*d));
  d->dwSize        = sizeof(*d);
  d->dwFlags       = 0x0004100Eu; // DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE
  d->dwHeight      = h;
  d->dwWidth       = w;
  d->lPitch        = static_cast<int32_t>(w * 4);
  d->dwRefreshRate = static_cast<uint32_t>(dm.hz ? dm.hz : 60);
  fill_xrgb8888_ddpf(&d->ddpfPixelFormat);
  return 0;
}

uint32_t dd7_GetMonitorFrequency(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 60;
  return 0;
}
uint32_t dd7_GetScanLine(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0x88760219u; // DDERR_VERTICALBLANKINPROGRESS
}
uint32_t dd7_GetVerticalBlankStatus(const uint32_t* a, cpu::Guest32Regs*) {
  static uint32_t s_vb = 0;
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = (++s_vb & 1u);
  return 0;
}
uint32_t dd7_SetCooperativeLevel(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dd = static_cast<DDraw7Obj*>(p32(a[0]));
  dd->hwnd = a[1];
#ifndef __ANDROID__
  if (auto* win = wm::primary_sdl_window()) {
    bool fs = (a[2] & 0x00000001u /*DDSCL_FULLSCREEN*/) != 0;
    SDL_SetWindowFullscreen(win, fs);
  }
#endif
  return 0;
}
uint32_t dd7_SetDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dd = static_cast<DDraw7Obj*>(p32(a[0]));
  dd->mode_w = a[1]; dd->mode_h = a[2]; dd->mode_bpp = a[3];
  return 0;
}
uint32_t dd7_RestoreDisplayMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dd = static_cast<DDraw7Obj*>(p32(a[0]));
  dd->mode_w = 0; dd->mode_h = 0;
#ifndef __ANDROID__
  if (auto* win = wm::primary_sdl_window()) SDL_SetWindowFullscreen(win, false);
#endif
  return 0;
}
uint32_t dd7_WaitForVerticalBlank(const uint32_t*, cpu::Guest32Regs*) {
  if (!tas::is_active()) gpu::wait_for_vblank_tick();
  return 0;
}
uint32_t dd7_GetAvailableVidMem(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 512u * 1024 * 1024;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 512u * 1024 * 1024;
  return 0;
}

uint32_t build_dd_vtbl(const char* pfx, int count, const uint8_t* nargs_tbl,
                       const std::initializer_list<std::pair<int, Custom32Fn>>& overrides) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(count), 4));
  for (int i = 0; i < count; ++i) {
    std::string nm = std::string("__dd_") + pfx + "_" + std::to_string(i);
    reg32_custom("ddraw.dll", nm, nargs_tbl[i], dd_Ok0);
    v[i] = to32(resolve_wow32_import("ddraw.dll", nm, 0, false, true));
  }
  for (const auto& [slot, fn] : overrides) {
    std::string nm = std::string("__dd_") + pfx + "_m" + std::to_string(slot);
    reg32_custom("ddraw.dll", nm, nargs_tbl[slot], fn);
    v[slot] = to32(resolve_wow32_import("ddraw.dll", nm, 0, false, true));
  }
  return to32(v);
}

uint32_t get_vtbl_ddc() {
  static uint32_t s_v = 0;
  static const uint8_t kN[9] = {3, 1, 1, 4, 2, 3, 2, 3, 3};
  if (!s_v) s_v = build_dd_vtbl("clip", 9, kN, {{0, ddc_QI}, {1, ddc_AddRef}, {2, ddc_Release}, {4, ddc_GetHWnd}, {8, ddc_SetHWnd}});
  return s_v;
}

uint32_t get_vtbl_dds7() {
  static uint32_t s_v = 0;
  static const uint8_t kN[49] = {
    3,1,1,2,2,6,4,6,3,3,3,3,3,2,2,2,3,2,2,3,2,2,2,3,1,
    5,2,1,2,3,3,2,2,6,2,3,2,2,2,3,5,4,2,2,1,2,2,2,2
  };
  if (!s_v) {
    s_v = build_dd_vtbl("surf7", 49, kN, {
      {0, dds_QI}, {1, dds_AddRef}, {2, dds_Release},
      {5, dds_Blt}, {7, dds_BltFast}, {11, dds_Flip},
      {12, dds_GetAttachedSurface}, {14, dds_GetCaps}, {15, dds_GetClipper},
      {17, dds_GetDC}, {21, dds_GetPixelFormat}, {22, dds_GetSurfaceDesc},
      {25, dds_Lock}, {26, dds_ReleaseDC}, {28, dds_SetClipper}, {32, dds_Unlock},
    });
  }
  return s_v;
}

uint32_t get_vtbl_dd7() {
  static uint32_t s_v = 0;
  static const uint8_t kN[30] = {
    3,1,1,1,4,5,4,3,5,5,1,3,2,3,2,2,2,2,2,1,3,6,3,4,3,1,1,3,4,3
  };
  if (!s_v) {
    s_v = build_dd_vtbl("dd7", 30, kN, {
      {0, dd7_QI}, {1, dd7_AddRef}, {2, dd7_Release},
      {4, dd7_CreateClipper}, {6, dd7_CreateSurface}, {11, dd7_GetCaps},
      {12, dd7_GetDisplayMode}, {15, dd7_GetMonitorFrequency}, {16, dd7_GetScanLine},
      {17, dd7_GetVerticalBlankStatus}, {19, dd7_RestoreDisplayMode},
      {20, dd7_SetCooperativeLevel}, {21, dd7_SetDisplayMode},
      {22, dd7_WaitForVerticalBlank}, {23, dd7_GetAvailableVidMem},
    });
  }
  return s_v;
}

uint32_t w32_DirectDrawCreateEx(const uint32_t* a, cpu::Guest32Regs*) {
  return create_ddraw7_instance32(a[1]);
}
uint32_t w32_DirectDrawCreate(const uint32_t* a, cpu::Guest32Regs*) {
  return create_ddraw7_instance32(a[1]);
}

} // namespace

uint32_t create_ddraw7_instance32(uint32_t ppv32) {
  if (!ppv32) return 0x80070057u;
  auto* dd = new (low32_calloc(1, sizeof(DDraw7Obj))) DDraw7Obj();
  dd->vtbl32 = get_vtbl_dd7();
  *static_cast<uint32_t*>(p32(ppv32)) = to32(dd);
  URN_INFO("ddraw7", "Created IDirectDraw7 instance -> 0x%08x", to32(dd));
  return 0;
}

void register_wow32_ddraw7() {
  reg32_custom("ddraw.dll", "DirectDrawCreate",   3, w32_DirectDrawCreate);
  reg32_custom("ddraw.dll", "DirectDrawCreateEx", 4, w32_DirectDrawCreateEx);
}

} // namespace urn::win32
