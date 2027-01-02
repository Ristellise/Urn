#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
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

namespace urn::win32 {

int32_t create_ddraw_instance(bool is_v7, void** ppv_out);

namespace {

#pragma pack(push, 4)
struct DDPIXELFORMAT_W {
  uint32_t dwSize;
  uint32_t dwFlags;
  uint32_t dwFourCC;
  uint32_t dwRGBBitCount;
  uint32_t dwRBitMask;
  uint32_t dwGBitMask;
  uint32_t dwBBitMask;
  uint32_t dwRGBAlphaBitMask;
};
static_assert(sizeof(DDPIXELFORMAT_W) == 32);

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
  DDPIXELFORMAT_W ddpfPixelFormat;     // +72
  uint32_t        ddsCaps[4];          // +104
  uint32_t        dwTextureStage;      // +120
};
static_assert(sizeof(DDSURFACEDESC2_32) == 124);
#pragma pack(pop)

struct DDSURFACEDESC2_64 {
  uint32_t        dwSize;              // +0
  uint32_t        dwFlags;             // +4
  uint32_t        dwHeight;            // +8
  uint32_t        dwWidth;             // +12
  int32_t         lPitch;              // +16
  uint32_t        dwBackBufferCount;   // +20
  uint32_t        dwRefreshRate;       // +24
  uint32_t        dwAlphaBitDepth;     // +28
  uint32_t        dwReserved;          // +32
  uint32_t        pad0;                // +36
  void*           lpSurface;           // +40
  uint32_t        ddckCKDestOverlay[2];// +48
  uint32_t        ddckCKDestBlt[2];    // +56
  uint32_t        ddckCKSrcOverlay[2]; // +64
  uint32_t        ddckCKSrcBlt[2];     // +72
  DDPIXELFORMAT_W ddpfPixelFormat;     // +80
  uint32_t        ddsCaps[4];          // +112
  uint32_t        dwTextureStage;      // +128
  uint32_t        pad1;                // +132
};
static_assert(sizeof(DDSURFACEDESC2_64) == 136);

void fill_xrgb8888_ddpf(DDPIXELFORMAT_W* pf) {
  std::memset(pf, 0, sizeof(*pf));
  pf->dwSize        = sizeof(DDPIXELFORMAT_W);
  pf->dwFlags       = 0x00000040u; // DDPF_RGB
  pf->dwRGBBitCount = 32;
  pf->dwRBitMask    = 0x00FF0000u;
  pf->dwGBitMask    = 0x0000FF00u;
  pf->dwBBitMask    = 0x000000FFu;
}

struct DDClipperObj {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
  void* hwnd = nullptr;
};

struct DDraw7Obj {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
  void*    hwnd = nullptr;
  uint32_t mode_w = 0;
  uint32_t mode_h = 0;
  uint32_t mode_bpp = 32;
};

struct DDSurf7Obj {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
  DDraw7Obj*    owner = nullptr;
  bool          is_primary = false;
  int32_t       width = 640;
  int32_t       height = 480;
  int32_t       pitch = 2560;
  uint8_t*      pixels = nullptr;
  DDClipperObj* clipper = nullptr;
  DDSurf7Obj*   backbuf = nullptr;
  uint32_t      gdi_hdc  = 0;
  uint32_t      gdi_hbmp = 0;
  bool          locked = false;
};

const omg64::ComVtblDual& get_vtbl_dd1();
const omg64::ComVtblDual& get_vtbl_dd7();
const omg64::ComVtblDual& get_vtbl_dds7();
const omg64::ComVtblDual& get_vtbl_ddc();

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

// Generic OK no-ops with exact parameter counts for unimplemented DDraw slots
URN_MS_ABI int32_t dd_Ok1(void*) { return 0; }
URN_MS_ABI int32_t dd_Ok2(void*, void*) { return 0; }
URN_MS_ABI int32_t dd_Ok3(void*, void*, void*) { return 0; }
URN_MS_ABI int32_t dd_Ok4(void*, void*, void*, void*) { return 0; }
URN_MS_ABI int32_t dd_Ok5(void*, void*, void*, void*, void*) { return 0; }
URN_MS_ABI int32_t dd_Ok6(void*, void*, void*, void*, void*, void*) { return 0; }

// ---------------------------------------------------------------------------
// IDirectDrawClipper (9 slots)
// ---------------------------------------------------------------------------
URN_MS_ABI int32_t ddc_QI(DDClipperObj* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t ddc_AddRef(DDClipperObj* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t ddc_Release(DDClipperObj* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~DDClipperObj(); low32_free(self); }
  return r;
}
URN_MS_ABI int32_t ddc_GetHWnd(DDClipperObj* self, void** phwnd) {
  if (!phwnd) return static_cast<int32_t>(0x80070057u);
  *phwnd = self->hwnd;
  return 0;
}
URN_MS_ABI int32_t ddc_SetHWnd(DDClipperObj* self, uint32_t, void* hwnd) {
  self->hwnd = hwnd;
  return 0;
}

const omg64::ComVtblDual& get_vtbl_ddc() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("ddraw.dll", "IDirectDrawClipper", 9, {
    {0, omg64::com_slot_dual<&ddc_QI>()},
    {1, omg64::com_slot_dual<&ddc_AddRef>()},
    {2, omg64::com_slot_dual<&ddc_Release>()},
    {3, omg64::com_slot_dual<&dd_Ok4>()},
    {4, omg64::com_slot_dual<&ddc_GetHWnd>()},
    {5, omg64::com_slot_dual<&dd_Ok3>()},
    {6, omg64::com_slot_dual<&dd_Ok2>()},
    {7, omg64::com_slot_dual<&dd_Ok3>()},
    {8, omg64::com_slot_dual<&ddc_SetHWnd>()},
  });
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirectDrawSurface7 (49 slots)
// ---------------------------------------------------------------------------
URN_MS_ABI int32_t dds_QI(DDSurf7Obj* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t dds_AddRef(DDSurf7Obj* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t dds_Release(DDSurf7Obj* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) {
    if (self->gdi_hdc || self->gdi_hbmp) gdi32_impl::destroy_external_surface_dc(self->gdi_hdc, self->gdi_hbmp);
    if (self->backbuf) dds_Release(self->backbuf);
    if (self->clipper) ddc_Release(self->clipper);
    if (self->pixels) low32_free(self->pixels);
    self->~DDSurf7Obj();
    low32_free(self);
  }
  return r;
}

void fill_surf_desc(const DDSurf7Obj* s, void* d_raw, uint8_t* ptr_override, bool set_lp) {
  uint32_t caps0 = s->is_primary ? 0x200u : 0x840u;
  uint32_t flags = 0x0000100Fu | (set_lp ? 0x00000800u : 0u);
  uint8_t* lp = ptr_override ? ptr_override : s->pixels;
  if (Runtime::instance().is_32bit_process()) {
    auto* d = static_cast<DDSURFACEDESC2_32*>(d_raw);
    uint32_t in_sz = (d->dwSize == 108u) ? 108u : sizeof(DDSURFACEDESC2_32);
    std::memset(d, 0, in_sz);
    d->dwSize    = in_sz;
    d->dwFlags   = flags;
    d->dwHeight  = static_cast<uint32_t>(s->height);
    d->dwWidth   = static_cast<uint32_t>(s->width);
    d->lPitch    = s->pitch;
    d->lpSurface = to32(lp);
    fill_xrgb8888_ddpf(&d->ddpfPixelFormat);
    d->ddsCaps[0] = caps0;
  } else {
    auto* d = static_cast<DDSURFACEDESC2_64*>(d_raw);
    uint32_t in_sz = (d->dwSize == 120u) ? 120u : sizeof(DDSURFACEDESC2_64);
    std::memset(d, 0, in_sz);
    d->dwSize    = in_sz;
    d->dwFlags   = flags;
    d->dwHeight  = static_cast<uint32_t>(s->height);
    d->dwWidth   = static_cast<uint32_t>(s->width);
    d->lPitch    = s->pitch;
    d->lpSurface = lp;
    fill_xrgb8888_ddpf(&d->ddpfPixelFormat);
    d->ddsCaps[0] = caps0;
  }
}

URN_MS_ABI int32_t dds_GetSurfaceDesc(DDSurf7Obj* self, void* desc) {
  if (!desc) return static_cast<int32_t>(0x80070057u);
  fill_surf_desc(self, desc, nullptr, false);
  return 0;
}
URN_MS_ABI int32_t dds_GetPixelFormat(DDSurf7Obj*, DDPIXELFORMAT_W* pf) {
  if (!pf) return static_cast<int32_t>(0x80070057u);
  fill_xrgb8888_ddpf(pf);
  return 0;
}
URN_MS_ABI int32_t dds_GetCaps(DDSurf7Obj* self, uint32_t* caps) {
  if (!caps) return static_cast<int32_t>(0x80070057u);
  std::memset(caps, 0, 16);
  caps[0] = self->is_primary ? 0x200u : 0x840u;
  return 0;
}
URN_MS_ABI int32_t dds_GetAttachedSurface(DDSurf7Obj* self, const void*, void** ppSurf) {
  if (!ppSurf || !self->backbuf) return static_cast<int32_t>(0x887600FFu);
  self->backbuf->refs.fetch_add(1);
  *ppSurf = self->backbuf;
  return 0;
}
URN_MS_ABI int32_t dds_SetClipper(DDSurf7Obj* self, DDClipperObj* clip) {
  if (clip) clip->refs.fetch_add(1);
  if (self->clipper) ddc_Release(self->clipper);
  self->clipper = clip;
  return 0;
}
URN_MS_ABI int32_t dds_GetClipper(DDSurf7Obj* self, void** ppClip) {
  if (!ppClip || !self->clipper) return static_cast<int32_t>(0x8876023Cu);
  self->clipper->refs.fetch_add(1);
  *ppClip = self->clipper;
  return 0;
}
URN_MS_ABI int32_t dds_Lock(DDSurf7Obj* self, const int32_t* rc, void* desc, uint32_t, void*) {
  if (!desc) return static_cast<int32_t>(0x80070057u);
  uint8_t* ptr = self->pixels;
  if (rc && self->pixels) {
    int32_t x = std::clamp(rc[0], 0, self->width - 1);
    int32_t y = std::clamp(rc[1], 0, self->height - 1);
    ptr = self->pixels + y * self->pitch + x * 4;
  }
  fill_surf_desc(self, desc, ptr, true);
  self->locked = true;
  return 0;
}
URN_MS_ABI int32_t dds_Unlock(DDSurf7Obj* self, const void*) {
  self->locked = false;
  if (self->is_primary && self->pixels) {
    present_ddraw_pixels(self->pixels, self->width, self->height, self->pitch, 0, 0, self->width, self->height);
  }
  return 0;
}
URN_MS_ABI int32_t dds_GetDC(DDSurf7Obj* self, void** phdc) {
  if (!phdc) return static_cast<int32_t>(0x80070057u);
  if (self->pixels && self->width > 0 && self->height > 0) {
    if (!self->gdi_hdc) {
      self->gdi_hdc = gdi32_impl::create_external_surface_dc(self->pixels, self->width, self->height, self->pitch, &self->gdi_hbmp);
    }
    *phdc = reinterpret_cast<void*>(static_cast<uintptr_t>(self->gdi_hdc));
    return 0;
  }
  *phdc = reinterpret_cast<void*>(0x00DC0001ULL);
  return 0;
}
URN_MS_ABI int32_t dds_ReleaseDC(DDSurf7Obj* self, void*) {
  if (self && self->is_primary && self->pixels) {
    present_ddraw_pixels(self->pixels, self->width, self->height, self->pitch, 0, 0, self->width, self->height);
  }
  return 0;
}

URN_MS_ABI int32_t dds_Blt(DDSurf7Obj* dst, const int32_t* drect, DDSurf7Obj* src,
                           const int32_t* srect, uint32_t flags, const uint8_t* bltfx) {
  if ((flags & 0x00000400u /*DDBLT_COLORFILL*/) && bltfx && dst->pixels) {
    size_t col_off = Runtime::instance().is_32bit_process() ? 80u : 104u;
    uint32_t col = *reinterpret_cast<const uint32_t*>(bltfx + col_off);
    int32_t x0 = 0, y0 = 0, x1 = dst->width, y1 = dst->height;
    if (drect) {
      x0 = std::clamp(drect[0], 0, dst->width);  y0 = std::clamp(drect[1], 0, dst->height);
      x1 = std::clamp(drect[2], 0, dst->width);  y1 = std::clamp(drect[3], 0, dst->height);
    }
    for (int32_t y = y0; y < y1; ++y) {
      auto* row = reinterpret_cast<uint32_t*>(dst->pixels + y * dst->pitch) + x0;
      std::fill(row, row + (x1 - x0), col);
    }
    if (dst->is_primary) present_ddraw_pixels(dst->pixels, dst->width, dst->height, dst->pitch, 0, 0, dst->width, dst->height);
    return 0;
  }
  if (!src || !src->pixels) return 0;
  int32_t sx = 0, sy = 0, sw = src->width, sh = src->height;
  if (srect) {
    sx = std::clamp(srect[0], 0, src->width);
    sy = std::clamp(srect[1], 0, src->height);
    sw = std::clamp(srect[2] - sx, 0, src->width - sx);
    sh = std::clamp(srect[3] - sy, 0, src->height - sy);
  }
  if (dst->is_primary) {
    present_ddraw_pixels(src->pixels, src->width, src->height, src->pitch, sx, sy, sw, sh);
    return 0;
  }
  if (dst->pixels && sw > 0 && sh > 0) {
    int32_t dx = 0, dy = 0, dw = dst->width, dh = dst->height;
    if (drect) {
      dx = std::clamp(drect[0], 0, dst->width);
      dy = std::clamp(drect[1], 0, dst->height);
      dw = std::clamp(drect[2] - dx, 0, dst->width - dx);
      dh = std::clamp(drect[3] - dy, 0, dst->height - dy);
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

URN_MS_ABI int32_t dds_BltFast(DDSurf7Obj* dst, uint32_t dx, uint32_t dy,
                               DDSurf7Obj* src, const int32_t* srect, uint32_t) {
  if (!src) return 0;
  int32_t sw = src->width, sh = src->height;
  if (srect) { sw = srect[2] - srect[0]; sh = srect[3] - srect[1]; }
  int32_t drect[4] = {static_cast<int32_t>(dx), static_cast<int32_t>(dy),
                      static_cast<int32_t>(dx) + sw, static_cast<int32_t>(dy) + sh};
  return dds_Blt(dst, drect, src, srect, 0, nullptr);
}

URN_MS_ABI int32_t dds_Flip(DDSurf7Obj* self, DDSurf7Obj* target, uint32_t) {
  DDSurf7Obj* bb = target ? target : self->backbuf;
  if (bb && bb->pixels) {
    present_ddraw_pixels(bb->pixels, bb->width, bb->height, bb->pitch, 0, 0, bb->width, bb->height);
  }
  return 0;
}

const omg64::ComVtblDual& get_vtbl_dds7() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("ddraw.dll", "IDirectDrawSurface7", 49, {
    {0,  omg64::com_slot_dual<&dds_QI>()},
    {1,  omg64::com_slot_dual<&dds_AddRef>()},
    {2,  omg64::com_slot_dual<&dds_Release>()},
    {3,  omg64::com_slot_dual<&dd_Ok2>()},
    {4,  omg64::com_slot_dual<&dd_Ok2>()},
    {5,  omg64::com_slot_dual<&dds_Blt>()},
    {6,  omg64::com_slot_dual<&dd_Ok4>()},
    {7,  omg64::com_slot_dual<&dds_BltFast>()},
    {8,  omg64::com_slot_dual<&dd_Ok3>()},
    {9,  omg64::com_slot_dual<&dd_Ok3>()},
    {10, omg64::com_slot_dual<&dd_Ok4>()},
    {11, omg64::com_slot_dual<&dds_Flip>()},
    {12, omg64::com_slot_dual<&dds_GetAttachedSurface>()},
    {13, omg64::com_slot_dual<&dd_Ok2>()},
    {14, omg64::com_slot_dual<&dds_GetCaps>()},
    {15, omg64::com_slot_dual<&dds_GetClipper>()},
    {16, omg64::com_slot_dual<&dd_Ok3>()},
    {17, omg64::com_slot_dual<&dds_GetDC>()},
    {18, omg64::com_slot_dual<&dd_Ok2>()},
    {19, omg64::com_slot_dual<&dd_Ok3>()},
    {20, omg64::com_slot_dual<&dd_Ok2>()},
    {21, omg64::com_slot_dual<&dds_GetPixelFormat>()},
    {22, omg64::com_slot_dual<&dds_GetSurfaceDesc>()},
    {23, omg64::com_slot_dual<&dd_Ok3>()},
    {24, omg64::com_slot_dual<&dd_Ok1>()},
    {25, omg64::com_slot_dual<&dds_Lock>()},
    {26, omg64::com_slot_dual<&dds_ReleaseDC>()},
    {27, omg64::com_slot_dual<&dd_Ok1>()},
    {28, omg64::com_slot_dual<&dds_SetClipper>()},
    {29, omg64::com_slot_dual<&dd_Ok3>()},
    {30, omg64::com_slot_dual<&dd_Ok3>()},
    {31, omg64::com_slot_dual<&dd_Ok2>()},
    {32, omg64::com_slot_dual<&dds_Unlock>()},
    {33, omg64::com_slot_dual<&dd_Ok6>()},
    {34, omg64::com_slot_dual<&dd_Ok2>()},
    {35, omg64::com_slot_dual<&dd_Ok3>()},
    {36, omg64::com_slot_dual<&dd_Ok2>()},
    {37, omg64::com_slot_dual<&dd_Ok2>()},
    {38, omg64::com_slot_dual<&dd_Ok2>()},
    {39, omg64::com_slot_dual<&dd_Ok3>()},
    {40, omg64::com_slot_dual<&dd_Ok5>()},
    {41, omg64::com_slot_dual<&dd_Ok4>()},
    {42, omg64::com_slot_dual<&dd_Ok2>()},
    {43, omg64::com_slot_dual<&dd_Ok2>()},
    {44, omg64::com_slot_dual<&dd_Ok1>()},
    {45, omg64::com_slot_dual<&dd_Ok2>()},
    {46, omg64::com_slot_dual<&dd_Ok2>()},
    {47, omg64::com_slot_dual<&dd_Ok2>()},
    {48, omg64::com_slot_dual<&dd_Ok2>()},
  });
  return s_v;
}

// ---------------------------------------------------------------------------
// IDirectDraw (23 slots) & IDirectDraw7 (30 slots)
// ---------------------------------------------------------------------------
URN_MS_ABI int32_t dd7_QueryInterface(DDraw7Obj* self, const uint32_t* iid, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  // If an IDirectDraw v1 object queries IID_IDirectDraw2/4/7, upgrade/return an IDirectDraw7 wrapper!
  if (iid && (iid[0] == 0xB3A6F3E0u || iid[0] == 0x9C59509Au || iid[0] == 0x15E65EC0u)) {
    auto* d7 = new (low32_calloc(1, sizeof(DDraw7Obj))) DDraw7Obj();
    get_vtbl_dd7().bind(&d7->vt, Runtime::instance().is_32bit_process());
    d7->hwnd     = self->hwnd;
    d7->mode_w   = self->mode_w;
    d7->mode_h   = self->mode_h;
    d7->mode_bpp = self->mode_bpp;
    *ppv = d7;
    return 0;
  }
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t dd7_AddRef(DDraw7Obj* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t dd7_Release(DDraw7Obj* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~DDraw7Obj(); low32_free(self); }
  return r;
}
URN_MS_ABI int32_t dd7_CreateClipper(DDraw7Obj*, uint32_t, void** ppClip, void*) {
  if (!ppClip) return static_cast<int32_t>(0x80070057u);
  auto* c = new (low32_calloc(1, sizeof(DDClipperObj))) DDClipperObj();
  get_vtbl_ddc().bind(&c->vt, Runtime::instance().is_32bit_process());
  *ppClip = c;
  return 0;
}

DDSurf7Obj* alloc_dd_surf(DDraw7Obj* dd, bool primary, int32_t w, int32_t h) {
  auto* s = new (low32_calloc(1, sizeof(DDSurf7Obj))) DDSurf7Obj();
  get_vtbl_dds7().bind(&s->vt, Runtime::instance().is_32bit_process());
  s->owner = dd;
  s->is_primary = primary;
  s->width  = std::max<int32_t>(1, w);
  s->height = std::max<int32_t>(1, h);
  s->pitch  = s->width * 4;
  s->pixels = static_cast<uint8_t*>(low32_calloc(static_cast<size_t>(s->height), static_cast<size_t>(s->pitch)));
  return s;
}

URN_MS_ABI int32_t dd7_CreateSurface(DDraw7Obj* dd, const void* desc_raw, void** ppSurf, void*) {
  if (!desc_raw || !ppSurf) return static_cast<int32_t>(0x80070057u);
  const auto* u = static_cast<const uint32_t*>(desc_raw);
  uint32_t sz      = u[0];
  uint32_t flags   = u[1];
  uint32_t desc_h  = u[2];
  uint32_t desc_w  = u[3];
  uint32_t bb_cnt  = u[5];
  uint32_t caps0   = 0;
  if (Runtime::instance().is_32bit_process()) {
    caps0 = (sz == 108u) ? u[104 / 4] : u[104 / 4]; // +104 in both DDSURFACEDESC_32 (108B) and DDSURFACEDESC2_32 (124B)!
  } else {
    caps0 = u[112 / 4]; // +112 in both DDSURFACEDESC_64 (120B) and DDSURFACEDESC2_64 (136B)!
  }
  bool primary = (caps0 & 0x200u /*DDSCAPS_PRIMARYSURFACE*/) != 0;
  auto dm = wm::query_display_metrics();
  int32_t w = primary ? (dd->mode_w ? static_cast<int32_t>(dd->mode_w) : dm.mon_w)
                      : static_cast<int32_t>(desc_w ? desc_w : 640);
  int32_t h = primary ? (dd->mode_h ? static_cast<int32_t>(dd->mode_h) : dm.mon_h)
                      : static_cast<int32_t>(desc_h ? desc_h : 480);
  DDSurf7Obj* s = alloc_dd_surf(dd, primary, w, h);
  if (primary && (flags & 0x20u /*DDSD_BACKBUFFERCOUNT*/) && bb_cnt > 0) {
    s->backbuf = alloc_dd_surf(dd, false, w, h);
  }
  *ppSurf = s;
  URN_INFO("ddraw7", "CreateSurface(primary=%d, %dx%d) -> %p", primary ? 1 : 0, w, h, static_cast<void*>(s));
  return 0;
}

URN_MS_ABI int32_t dd7_GetCaps(DDraw7Obj*, uint32_t* c1, uint32_t* c2) {
  auto fill = [](uint32_t* c) {
    if (!c) return;
    uint32_t sz = c[0];
    if (sz >= 16 && sz <= 512) {
      std::memset(c, 0, sz);
      c[0] = sz;
      c[1] = 0x05400440u;
      if (sz >= 60) { c[13] = 512u * 1024 * 1024; c[14] = 512u * 1024 * 1024; }
    }
  };
  fill(c1);
  fill(c2);
  return 0;
}

URN_MS_ABI int32_t dd7_GetDisplayMode(DDraw7Obj* dd, void* desc_raw) {
  if (!desc_raw) return static_cast<int32_t>(0x80070057u);
  auto dm = wm::query_display_metrics();
  uint32_t w  = dd->mode_w ? dd->mode_w : static_cast<uint32_t>(dm.mon_w);
  uint32_t h  = dd->mode_h ? dd->mode_h : static_cast<uint32_t>(dm.mon_h);
  uint32_t hz = static_cast<uint32_t>(dm.hz ? dm.hz : 60);
  if (Runtime::instance().is_32bit_process()) {
    auto* d = static_cast<DDSURFACEDESC2_32*>(desc_raw);
    uint32_t in_sz = (d->dwSize == 108u) ? 108u : sizeof(DDSURFACEDESC2_32);
    std::memset(d, 0, in_sz);
    d->dwSize        = in_sz;
    d->dwFlags       = 0x0004100Eu;
    d->dwHeight      = h;
    d->dwWidth       = w;
    d->lPitch        = static_cast<int32_t>(w * 4);
    d->dwRefreshRate = hz;
    fill_xrgb8888_ddpf(&d->ddpfPixelFormat);
  } else {
    auto* d = static_cast<DDSURFACEDESC2_64*>(desc_raw);
    uint32_t in_sz = (d->dwSize == 120u) ? 120u : sizeof(DDSURFACEDESC2_64);
    std::memset(d, 0, in_sz);
    d->dwSize        = in_sz;
    d->dwFlags       = 0x0004100Eu;
    d->dwHeight      = h;
    d->dwWidth       = w;
    d->lPitch        = static_cast<int32_t>(w * 4);
    d->dwRefreshRate = hz;
    fill_xrgb8888_ddpf(&d->ddpfPixelFormat);
  }
  return 0;
}

URN_MS_ABI int32_t dd7_GetMonitorFrequency(DDraw7Obj*, uint32_t* pfreq) {
  if (pfreq) *pfreq = 60;
  return 0;
}
URN_MS_ABI int32_t dd7_GetScanLine(DDraw7Obj*, uint32_t* pline) {
  if (pline) *pline = 0;
  return static_cast<int32_t>(0x88760219u); // DDERR_VERTICALBLANKINPROGRESS
}
URN_MS_ABI int32_t dd7_GetVerticalBlankStatus(DDraw7Obj*, int32_t* pvb) {
  static uint32_t s_vb = 0;
  if (pvb) *pvb = static_cast<int32_t>(++s_vb & 1u);
  return 0;
}
URN_MS_ABI int32_t dd7_SetCooperativeLevel(DDraw7Obj* dd, void* hwnd, uint32_t flags) {
  dd->hwnd = hwnd;
#ifndef __ANDROID__
  if (auto* win = wm::primary_sdl_window()) {
    bool fs = (flags & 0x00000001u /*DDSCL_FULLSCREEN*/) != 0;
    SDL_SetWindowFullscreen(win, fs);
  }
#else
  (void)flags;
#endif
  return 0;
}
URN_MS_ABI int32_t dd1_SetDisplayMode(DDraw7Obj* dd, uint32_t w, uint32_t h, uint32_t bpp) {
  dd->mode_w = w; dd->mode_h = h; dd->mode_bpp = bpp;
  return 0;
}
URN_MS_ABI int32_t dd7_SetDisplayMode(DDraw7Obj* dd, uint32_t w, uint32_t h, uint32_t bpp, uint32_t, uint32_t) {
  return dd1_SetDisplayMode(dd, w, h, bpp);
}
URN_MS_ABI int32_t dd7_RestoreDisplayMode(DDraw7Obj* dd) {
  dd->mode_w = 0; dd->mode_h = 0;
#ifndef __ANDROID__
  if (auto* win = wm::primary_sdl_window()) SDL_SetWindowFullscreen(win, false);
#endif
  return 0;
}
URN_MS_ABI int32_t dd7_WaitForVerticalBlank(DDraw7Obj*, uint32_t, void*) {
  if (!tas::is_active()) gpu::wait_for_vblank_tick();
  return 0;
}
URN_MS_ABI int32_t dd7_GetAvailableVidMem(DDraw7Obj*, const void*, uint32_t* total, uint32_t* free_mem) {
  if (total)    *total    = 512u * 1024 * 1024;
  if (free_mem) *free_mem = 512u * 1024 * 1024;
  return 0;
}

const omg64::ComVtblDual& get_vtbl_dd1() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("ddraw.dll", "IDirectDraw", 23, {
    {0,  omg64::com_slot_dual<&dd7_QueryInterface>()},
    {1,  omg64::com_slot_dual<&dd7_AddRef>()},
    {2,  omg64::com_slot_dual<&dd7_Release>()},
    {3,  omg64::com_slot_dual<&dd_Ok1>()},
    {4,  omg64::com_slot_dual<&dd7_CreateClipper>()},
    {5,  omg64::com_slot_dual<&dd_Ok5>()},
    {6,  omg64::com_slot_dual<&dd7_CreateSurface>()},
    {7,  omg64::com_slot_dual<&dd_Ok3>()},
    {8,  omg64::com_slot_dual<&dd_Ok5>()},
    {9,  omg64::com_slot_dual<&dd_Ok5>()},
    {10, omg64::com_slot_dual<&dd_Ok1>()},
    {11, omg64::com_slot_dual<&dd7_GetCaps>()},
    {12, omg64::com_slot_dual<&dd7_GetDisplayMode>()},
    {13, omg64::com_slot_dual<&dd_Ok3>()},
    {14, omg64::com_slot_dual<&dd_Ok2>()},
    {15, omg64::com_slot_dual<&dd7_GetMonitorFrequency>()},
    {16, omg64::com_slot_dual<&dd7_GetScanLine>()},
    {17, omg64::com_slot_dual<&dd7_GetVerticalBlankStatus>()},
    {18, omg64::com_slot_dual<&dd_Ok2>()},
    {19, omg64::com_slot_dual<&dd7_RestoreDisplayMode>()},
    {20, omg64::com_slot_dual<&dd7_SetCooperativeLevel>()},
    {21, omg64::com_slot_dual<&dd1_SetDisplayMode>()},
    {22, omg64::com_slot_dual<&dd7_WaitForVerticalBlank>()},
  });
  return s_v;
}

const omg64::ComVtblDual& get_vtbl_dd7() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("ddraw.dll", "IDirectDraw7", 30, {
    {0,  omg64::com_slot_dual<&dd7_QueryInterface>()},
    {1,  omg64::com_slot_dual<&dd7_AddRef>()},
    {2,  omg64::com_slot_dual<&dd7_Release>()},
    {3,  omg64::com_slot_dual<&dd_Ok1>()},
    {4,  omg64::com_slot_dual<&dd7_CreateClipper>()},
    {5,  omg64::com_slot_dual<&dd_Ok5>()},
    {6,  omg64::com_slot_dual<&dd7_CreateSurface>()},
    {7,  omg64::com_slot_dual<&dd_Ok3>()},
    {8,  omg64::com_slot_dual<&dd_Ok5>()},
    {9,  omg64::com_slot_dual<&dd_Ok5>()},
    {10, omg64::com_slot_dual<&dd_Ok1>()},
    {11, omg64::com_slot_dual<&dd7_GetCaps>()},
    {12, omg64::com_slot_dual<&dd7_GetDisplayMode>()},
    {13, omg64::com_slot_dual<&dd_Ok3>()},
    {14, omg64::com_slot_dual<&dd_Ok2>()},
    {15, omg64::com_slot_dual<&dd7_GetMonitorFrequency>()},
    {16, omg64::com_slot_dual<&dd7_GetScanLine>()},
    {17, omg64::com_slot_dual<&dd7_GetVerticalBlankStatus>()},
    {18, omg64::com_slot_dual<&dd_Ok2>()},
    {19, omg64::com_slot_dual<&dd7_RestoreDisplayMode>()},
    {20, omg64::com_slot_dual<&dd7_SetCooperativeLevel>()},
    {21, omg64::com_slot_dual<&dd7_SetDisplayMode>()},
    {22, omg64::com_slot_dual<&dd7_WaitForVerticalBlank>()},
    {23, omg64::com_slot_dual<&dd7_GetAvailableVidMem>()},
    {24, omg64::com_slot_dual<&dd_Ok3>()},
    {25, omg64::com_slot_dual<&dd_Ok1>()},
    {26, omg64::com_slot_dual<&dd_Ok1>()},
    {27, omg64::com_slot_dual<&dd_Ok3>()},
    {28, omg64::com_slot_dual<&dd_Ok4>()},
    {29, omg64::com_slot_dual<&dd_Ok3>()},
  });
  return s_v;
}

URN_MS_ABI int32_t ddraw_Create(const void* /*guid*/, void** ppDD, void* /*unk*/) {
  return create_ddraw_instance(false, ppDD);
}
URN_MS_ABI int32_t ddraw_CreateEx(const void* /*guid*/, void** ppDD, const uint32_t* iid, void* /*unk*/) {
  bool v7 = !iid || iid[0] == 0x15E65EC0u || iid[0] == 0x9C59509Au || iid[0] == 0xB3A6F3E0u;
  return create_ddraw_instance(v7, ppDD);
}
URN_MS_ABI int32_t ddraw_EnumerateA(void* cb, void* ctx) {
  if (!cb) return static_cast<int32_t>(0x80070057u);
  static uint32_t s_low32_strs = 0;
  if (Runtime::instance().is_32bit_process()) {
    if (!s_low32_strs) {
      auto* p = static_cast<char*>(low32_calloc(1, 64));
      std::memcpy(p, "Display\0Primary Display Driver\0", 31);
      s_low32_strs = to32(p);
    }
    uint32_t args[4] = {0, s_low32_strs + 8, s_low32_strs, to32(ctx)};
    cpu::call_guest32(to32(cb), args, 4);
    return 0;
  }
  const char* desc = "Primary Display Driver";
  const char* name = "Display";
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb), 0,
                              reinterpret_cast<uint64_t>(desc),
                              reinterpret_cast<uint64_t>(name),
                              reinterpret_cast<uint64_t>(ctx));
  return 0;
}
URN_MS_ABI int32_t ddraw_EnumerateW(void* cb, void* ctx) {
  if (!cb) return static_cast<int32_t>(0x80070057u);
  static uint32_t s_low32_wstrs = 0;
  static const char16_t kName[] = u"Display";
  static const char16_t kDesc[] = u"Primary Display Driver";
  if (Runtime::instance().is_32bit_process()) {
    if (!s_low32_wstrs) {
      auto* p = static_cast<char16_t*>(low32_calloc(64, sizeof(char16_t)));
      std::memcpy(p, kName, sizeof(kName));
      std::memcpy(p + 16, kDesc, sizeof(kDesc));
      s_low32_wstrs = to32(p);
    }
    uint32_t args[4] = {0, s_low32_wstrs + 32, s_low32_wstrs, to32(ctx)};
    cpu::call_guest32(to32(cb), args, 4);
    return 0;
  }
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb), 0,
                              reinterpret_cast<uint64_t>(kDesc),
                              reinterpret_cast<uint64_t>(kName),
                              reinterpret_cast<uint64_t>(ctx));
  return 0;
}
URN_MS_ABI int32_t ddraw_EnumerateExA(void* cb, void* ctx, uint32_t /*flags*/) {
  if (!cb) return static_cast<int32_t>(0x80070057u);
  static uint32_t s_low32_strs = 0;
  if (Runtime::instance().is_32bit_process()) {
    if (!s_low32_strs) {
      auto* p = static_cast<char*>(low32_calloc(1, 64));
      std::memcpy(p, "Display\0Primary Display Driver\0", 31);
      s_low32_strs = to32(p);
    }
    uint32_t args[5] = {0, s_low32_strs + 8, s_low32_strs, to32(ctx), 0x00010001u};
    cpu::call_guest32(to32(cb), args, 5);
    return 0;
  }
  const char* desc = "Primary Display Driver";
  const char* name = "Display";
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb), 0,
                              reinterpret_cast<uint64_t>(desc),
                              reinterpret_cast<uint64_t>(name),
                              reinterpret_cast<uint64_t>(ctx),
                              0x00010001ULL);
  return 0;
}
URN_MS_ABI int32_t ddraw_EnumerateExW(void* cb, void* ctx, uint32_t /*flags*/) {
  if (!cb) return static_cast<int32_t>(0x80070057u);
  static uint32_t s_low32_wstrs = 0;
  static const char16_t kName[] = u"Display";
  static const char16_t kDesc[] = u"Primary Display Driver";
  if (Runtime::instance().is_32bit_process()) {
    if (!s_low32_wstrs) {
      auto* p = static_cast<char16_t*>(low32_calloc(64, sizeof(char16_t)));
      std::memcpy(p, kName, sizeof(kName));
      std::memcpy(p + 16, kDesc, sizeof(kDesc));
      s_low32_wstrs = to32(p);
    }
    uint32_t args[5] = {0, s_low32_wstrs + 32, s_low32_wstrs, to32(ctx), 0x00010001u};
    cpu::call_guest32(to32(cb), args, 5);
    return 0;
  }
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb), 0,
                              reinterpret_cast<uint64_t>(kDesc),
                              reinterpret_cast<uint64_t>(kName),
                              reinterpret_cast<uint64_t>(ctx),
                              0x00010001ULL);
  return 0;
}

} // namespace

int32_t create_ddraw_instance(bool is_v7, void** ppv_out) {
  if (!ppv_out) return static_cast<int32_t>(0x80070057u);
  auto* dd = new (low32_calloc(1, sizeof(DDraw7Obj))) DDraw7Obj();
  (is_v7 ? get_vtbl_dd7() : get_vtbl_dd1()).bind(&dd->vt, Runtime::instance().is_32bit_process());
  *ppv_out = dd;
  URN_INFO("ddraw7", "Created %s instance -> %p", is_v7 ? "IDirectDraw7" : "IDirectDraw", static_cast<void*>(dd));
  return 0;
}

uint32_t create_ddraw7_instance32(uint32_t ppv32) {
  if (!ppv32) return 0x80070057u;
  void* dd = nullptr;
  int32_t hr = create_ddraw_instance(true, &dd);
  *static_cast<uint32_t*>(p32(ppv32)) = to32(dd);
  return static_cast<uint32_t>(hr);
}

void register_ddraw7_apis(Runtime& rt) {
  rt.register_api_both<&ddraw_Create>("ddraw.dll",       "DirectDrawCreate");
  rt.register_api_both<&ddraw_CreateEx>("ddraw.dll",     "DirectDrawCreateEx");
  rt.register_api_both<&ddraw_EnumerateA>("ddraw.dll",   "DirectDrawEnumerateA");
  rt.register_api_both<&ddraw_EnumerateW>("ddraw.dll",   "DirectDrawEnumerateW");
  rt.register_api_both<&ddraw_EnumerateExA>("ddraw.dll", "DirectDrawEnumerateExA");
  rt.register_api_both<&ddraw_EnumerateExW>("ddraw.dll", "DirectDrawEnumerateExW");
}

void register_wow32_ddraw7() {
  // Registered dual-ABI via register_ddraw7_apis(rt).
}

} // namespace urn::win32
