#include "ashes/gpu/wow32_d2d1_internal.hpp"
#include "ashes/gpu/wow32_wic.hpp"
#include "ashes/gpu/wow32_dwrite.hpp"
#include "ashes/gpu/dxvk_bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "tools/tas_driver.hpp"
#include "common/log.hpp"
#include <cairo/cairo.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace urn::win32 {

namespace {

using namespace d2d32;

uint32_t get_vtbl_d2d_device32();
uint32_t get_vtbl_d2d_ctx32();
uint32_t get_vtbl_d2d_hwnd_rt32();
uint32_t get_vtbl_d2d_bmp_rt32();
uint32_t get_vtbl_d2d_bmp32();
uint32_t get_vtbl_d2d_solid_brush32();
uint32_t get_vtbl_d2d_geom32();
uint32_t get_vtbl_d2d_layer32();
uint32_t get_vtbl_d2d_state_block32();

struct D2DSolidBrush32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  ColorF32 color{0, 0, 0, 1};
  float opacity = 1.0f;
  Matrix3x2F transform{1, 0, 0, 1, 0, 0};
};

struct D2DGeom32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  RectF32 bounds{0, 0, 0, 0};
};

struct D2DLayer32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  float width = 0.0f;
  float height = 0.0f;
};

struct D2DDrawingStateDesc1_32 {
  uint32_t antialiasMode = 0;
  uint32_t textAntialiasMode = 0;
  uint64_t tag1 = 0;
  uint64_t tag2 = 0;
  Matrix3x2F transform{1, 0, 0, 1, 0, 0};
  uint32_t primitiveBlend = 0;
  uint32_t unitMode = 0;
};

struct D2DDrawingStateBlock32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D2DDrawingStateDesc1_32 desc{};
  uint32_t text_rendering_params32 = 0;
};

struct D2DLayerParams32 {
  RectF32 contentBounds;
  uint32_t geometricMask;
  uint32_t maskAntialiasMode;
  Matrix3x2F maskTransform;
  float opacity;
  uint32_t opacityBrush;
  uint32_t layerOptions;
};

inline uint32_t blend_add_pixel(uint32_t dst_px, uint32_t src_px, uint32_t op) {
  uint32_t sb = ((src_px & 0xFFu) * op + 127u) / 255u;
  uint32_t sg = (((src_px >> 8) & 0xFFu) * op + 127u) / 255u;
  uint32_t sr = (((src_px >> 16) & 0xFFu) * op + 127u) / 255u;
  uint32_t sa = (((src_px >> 24) & 0xFFu) * op + 127u) / 255u;
  uint32_t db = std::min<uint32_t>(255u, (dst_px & 0xFFu) + sb);
  uint32_t dg = std::min<uint32_t>(255u, ((dst_px >> 8) & 0xFFu) + sg);
  uint32_t dr = std::min<uint32_t>(255u, ((dst_px >> 16) & 0xFFu) + sr);
  uint32_t da = std::min<uint32_t>(255u, ((dst_px >> 24) & 0xFFu) + sa);
  return db | (dg << 8) | (dr << 16) | (da << 24);
}

inline SDL_BlendMode sdl_blend_for_d2d(uint32_t primitive_blend) {
  switch (primitive_blend) {
    case 1u: return SDL_BLENDMODE_NONE;  // D2D1_PRIMITIVE_BLEND_COPY
    case 3u: return SDL_BLENDMODE_ADD;   // D2D1_PRIMITIVE_BLEND_ADD
    default: return SDL_BLENDMODE_BLEND_PREMULTIPLIED;
  }
}

inline uint32_t blend_premul_pixel(uint32_t dst_px, uint32_t src_px, uint32_t op) {
  uint32_t sa = src_px >> 24;
  if (sa == 0) return dst_px;
  if (op >= 255u && sa == 255u) return src_px;
  uint32_t sb, sg, sr;
  if (op >= 255u) {
    sb = src_px & 0xFFu;
    sg = (src_px >> 8) & 0xFFu;
    sr = (src_px >> 16) & 0xFFu;
  } else {
    sb = (((src_px & 0xFFu) * op) + 128u) >> 8;
    sg = ((((src_px >> 8) & 0xFFu) * op) + 128u) >> 8;
    sr = ((((src_px >> 16) & 0xFFu) * op) + 128u) >> 8;
    sa = ((sa * op) + 128u) >> 8;
    if (sa >= 255u) return sb | (sg << 8) | (sr << 16) | 0xFF000000u;
  }
  uint32_t inv_a = 255u - sa;
  uint32_t db = sb + ((((dst_px & 0xFFu) * inv_a) + 128u) >> 8);
  uint32_t dg = sg + (((((dst_px >> 8) & 0xFFu) * inv_a) + 128u) >> 8);
  uint32_t dr = sr + (((((dst_px >> 16) & 0xFFu) * inv_a) + 128u) >> 8);
  uint32_t da = sa + ((((dst_px >> 24) * inv_a) + 128u) >> 8);
  if (db > 255u) db = 255u;
  if (dg > 255u) dg = 255u;
  if (dr > 255u) dr = 255u;
  if (da > 255u) da = 255u;
  return db | (dg << 8) | (dr << 16) | (da << 24);
}

inline void brush_rgba(const D2DSolidBrush32* br, uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a) {
  if (!br) { r = g = b = 0; a = 255; return; }
  r = static_cast<uint8_t>(std::clamp(br->color.r, 0.0f, 1.0f) * 255.0f + 0.5f);
  g = static_cast<uint8_t>(std::clamp(br->color.g, 0.0f, 1.0f) * 255.0f + 0.5f);
  b = static_cast<uint8_t>(std::clamp(br->color.b, 0.0f, 1.0f) * 255.0f + 0.5f);
  a = static_cast<uint8_t>(std::clamp(br->color.a * br->opacity, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// --- ID2D1Bitmap ---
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
uint32_t d2dbmp_GetPixelFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* pf = static_cast<uint32_t*>(p32(a[1]));
    pf[0] = 87;
    pf[1] = 1;
  }
  return a[1];
}
uint32_t d2dbmp_GetDpi(const uint32_t* a, cpu::Guest32Regs*) {
  float dpi = 96.0f;
  if (a[1]) std::memcpy(p32(a[1]), &dpi, 4);
  if (a[2]) std::memcpy(p32(a[2]), &dpi, 4);
  return 0;
}
uint32_t d2dbmp_CopyFromBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst_b = static_cast<D2DBitmap32*>(p32(a[0]));
  auto* src_b = static_cast<D2DBitmap32*>(p32(a[2]));
  if (!dst_b || !dst_b->tex || !dst_b->tex->bits || !src_b || !src_b->tex || !src_b->tex->bits) {
    return 0x80070057u;
  }
  Tex2D32* dt = dst_b->tex;
  Tex2D32* st = src_b->tex;
  int32_t dx = 0, dy = 0;
  if (a[1]) {
    const auto* pt = static_cast<const uint32_t*>(p32(a[1]));
    dx = static_cast<int32_t>(pt[0]);
    dy = static_cast<int32_t>(pt[1]);
  }
  int32_t sx0 = 0, sy0 = 0, sx1 = st->width, sy1 = st->height;
  if (a[3]) {
    const auto* r = static_cast<const uint32_t*>(p32(a[3]));
    sx0 = static_cast<int32_t>(r[0]); sy0 = static_cast<int32_t>(r[1]);
    sx1 = static_cast<int32_t>(r[2]); sy1 = static_cast<int32_t>(r[3]);
  }
  sx0 = std::clamp(sx0, 0, st->width);  sx1 = std::clamp(sx1, sx0, st->width);
  sy0 = std::clamp(sy0, 0, st->height); sy1 = std::clamp(sy1, sy0, st->height);
  if (dx < 0) { sx0 -= dx; dx = 0; }
  if (dy < 0) { sy0 -= dy; dy = 0; }
  int32_t cw = std::min(sx1 - sx0, dt->width - dx);
  int32_t ch = std::min(sy1 - sy0, dt->height - dy);
  if (cw > 0 && ch > 0) {
    for (int32_t y = 0; y < ch; ++y) {
      std::memmove(dt->bits + static_cast<size_t>(dy + y) * dt->pitch + static_cast<size_t>(dx) * 4u,
                   st->bits + static_cast<size_t>(sy0 + y) * st->pitch + static_cast<size_t>(sx0) * 4u,
                   static_cast<size_t>(cw) * 4u);
    }
    dt->mark_dirty_rect(dx, dy, dx + cw, dy + ch);
  }
  return 0;
}
uint32_t d2dbmp_CopyFromRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst_b = static_cast<D2DBitmap32*>(p32(a[0]));
  auto* rt = static_cast<D2DContext32*>(p32(a[2]));
  if (!dst_b || !dst_b->tex || !dst_b->tex->bits || !rt) return 0x80070057u;
  if (rt->target && rt->target->tex && rt->target->tex->bits && !rt->target->tex->is_backbuffer) {
    uint32_t fwd[4] = {a[0], a[1], to32(rt->target), a[3]};
    return d2dbmp_CopyFromBitmap(fwd, nullptr);
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (!ren) return 0;
  SDL_Surface* surf = SDL_RenderReadPixels(ren, nullptr);
  if (!surf) return 0;
  SDL_Surface* bgra = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_ARGB8888);
  SDL_DestroySurface(surf);
  if (!bgra) return 0;
  Tex2D32* dt = dst_b->tex;
  int32_t dx = 0, dy = 0;
  if (a[1]) {
    const auto* pt = static_cast<const uint32_t*>(p32(a[1]));
    dx = static_cast<int32_t>(pt[0]); dy = static_cast<int32_t>(pt[1]);
  }
  int32_t sx0 = 0, sy0 = 0, sx1 = bgra->w, sy1 = bgra->h;
  if (a[3]) {
    const auto* r = static_cast<const uint32_t*>(p32(a[3]));
    sx0 = std::clamp(static_cast<int32_t>(r[0]), 0, bgra->w);
    sy0 = std::clamp(static_cast<int32_t>(r[1]), 0, bgra->h);
    sx1 = std::clamp(static_cast<int32_t>(r[2]), sx0, bgra->w);
    sy1 = std::clamp(static_cast<int32_t>(r[3]), sy0, bgra->h);
  }
  int32_t cw = std::min(sx1 - sx0, dt->width - std::max(0, dx));
  int32_t ch = std::min(sy1 - sy0, dt->height - std::max(0, dy));
  if (cw > 0 && ch > 0 && dx >= 0 && dy >= 0) {
    const auto* spx = static_cast<const uint8_t*>(bgra->pixels);
    for (int32_t y = 0; y < ch; ++y) {
      std::memcpy(dt->bits + static_cast<size_t>(dy + y) * dt->pitch + static_cast<size_t>(dx) * 4u,
                  spx + static_cast<size_t>(sy0 + y) * bgra->pitch + static_cast<size_t>(sx0) * 4u,
                  static_cast<size_t>(cw) * 4u);
    }
    dt->mark_dirty_rect(dx, dy, dx + cw, dy + ch);
  }
  SDL_DestroySurface(bgra);
  return 0;
}
uint32_t d2dbmp_GetOptions(const uint32_t*, cpu::Guest32Regs*) {
  return 0x1u | 0x4u; // D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CPU_READ
}
uint32_t d2dbmp_GetSurface(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (!b || !b->tex || !a[1]) return 0x80070057u;
  b->tex->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[1])) = to32(b->tex);
  return 0;
}
uint32_t d2dbmp_CopyFromMemory(const uint32_t* a, cpu::Guest32Regs*) {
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
  t->mark_dirty_rect(lx, ty, rx, by);
  return 0;
}
uint32_t d2dbmp_Map(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (!b || !b->tex || !a[2]) return 0x80070057u;
  auto* mr = static_cast<uint32_t*>(p32(a[2]));
  mr[0] = static_cast<uint32_t>(b->tex->pitch);
  mr[1] = to32(b->tex->bits);
  return 0;
}
uint32_t d2dbmp_Unmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* b = static_cast<D2DBitmap32*>(p32(a[0]));
  if (b && b->tex) b->tex->mark_dirty_full();
  return 0;
}

uint32_t get_vtbl_d2d_bmp32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dbmp", 16, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, d2dbmp_Release}},
      {4,  {2, d2dbmp_GetSize}},
      {5,  {2, d2dbmp_GetPixelSize}},
      {6,  {2, d2dbmp_GetPixelFormat}},
      {7,  {3, d2dbmp_GetDpi}},
      {8,  {4, d2dbmp_CopyFromBitmap}},
      {9,  {4, d2dbmp_CopyFromRenderTarget}},
      {10, {4, d2dbmp_CopyFromMemory}},
      {12, {1, d2dbmp_GetOptions}},
      {13, {2, d2dbmp_GetSurface}},
      {14, {3, d2dbmp_Map}},
      {15, {1, d2dbmp_Unmap}},
    });
  }
  return s_v;
}

uint32_t d2dlayer_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* l = static_cast<D2DLayer32*>(p32(a[0]));
  uint32_t r = l->refs.fetch_sub(1) - 1;
  if (r == 0) { l->~D2DLayer32(); low32_free(l); }
  return r;
}
uint32_t d2dlayer_GetSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* l = static_cast<D2DLayer32*>(p32(a[0]));
  if (a[1]) {
    auto* sz = static_cast<float*>(p32(a[1]));
    sz[0] = l->width;
    sz[1] = l->height;
  }
  return a[1];
}
uint32_t get_vtbl_d2d_layer32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dlayer", 5, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, d2dlayer_Release}},
      {4, {2, d2dlayer_GetSize}},
    });
  }
  return s_v;
}

uint32_t d2dsb_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[0]));
  uint32_t r = sb->refs.fetch_sub(1) - 1;
  if (r == 0) { sb->~D2DDrawingStateBlock32(); low32_free(sb); }
  return r;
}
uint32_t d2dsb_GetDescription(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &sb->desc, 48); // D2D1_DRAWING_STATE_DESCRIPTION (48 bytes)
  return 0;
}
uint32_t d2dsb_SetDescription(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[0]));
  if (a[1]) std::memcpy(&sb->desc, p32(a[1]), 48);
  return 0;
}
uint32_t d2dsb_SetTextRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DDrawingStateBlock32*>(p32(a[0]))->text_rendering_params32 = a[1];
  return 0;
}
uint32_t d2dsb_GetTextRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<D2DDrawingStateBlock32*>(p32(a[0]))->text_rendering_params32;
  return 0;
}
uint32_t d2dsb_GetDescription1(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &sb->desc, sizeof(D2DDrawingStateDesc1_32));
  return 0;
}
uint32_t d2dsb_SetDescription1(const uint32_t* a, cpu::Guest32Regs*) {
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[0]));
  if (a[1]) std::memcpy(&sb->desc, p32(a[1]), sizeof(D2DDrawingStateDesc1_32));
  return 0;
}
uint32_t get_vtbl_d2d_state_block32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dsb", 10, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, d2dsb_Release}},
      {4, {2, d2dsb_GetDescription}},
      {5, {2, d2dsb_SetDescription}},
      {6, {2, d2dsb_SetTextRenderingParams}},
      {7, {2, d2dsb_GetTextRenderingParams}},
      {8, {2, d2dsb_GetDescription1}},
      {9, {2, d2dsb_SetDescription1}},
    });
  }
  return s_v;
}

uint32_t d2dbr_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* br = static_cast<D2DSolidBrush32*>(p32(a[0]));
  uint32_t r = br->refs.fetch_sub(1) - 1;
  if (r == 0) { br->~D2DSolidBrush32(); low32_free(br); }
  return r;
}
uint32_t d2dbr_SetOpacity(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DSolidBrush32*>(p32(a[0]))->opacity = bits_to_f32(a[1]);
  return 0;
}
uint32_t d2dbr_SetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memcpy(&static_cast<D2DSolidBrush32*>(p32(a[0]))->transform, p32(a[1]), sizeof(Matrix3x2F));
  return 0;
}
uint32_t d2dbr_GetOpacity(const uint32_t* a, cpu::Guest32Regs* r) {
  float op = static_cast<D2DSolidBrush32*>(p32(a[0]))->opacity;
  uint32_t bits = 0;
  std::memcpy(&bits, &op, 4);
  return bits;
}
uint32_t d2dbr_GetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memcpy(p32(a[1]), &static_cast<D2DSolidBrush32*>(p32(a[0]))->transform, sizeof(Matrix3x2F));
  return 0;
}
uint32_t d2dbr_SetColor(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memcpy(&static_cast<D2DSolidBrush32*>(p32(a[0]))->color, p32(a[1]), sizeof(ColorF32));
  return 0;
}
uint32_t d2dbr_GetColor(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memcpy(p32(a[1]), &static_cast<D2DSolidBrush32*>(p32(a[0]))->color, sizeof(ColorF32));
  return a[1];
}
uint32_t get_vtbl_d2d_solid_brush32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dsbr", 10, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, d2dbr_Release}},
      {4, {2, d2dbr_SetOpacity}},
      {5, {2, d2dbr_SetTransform}},
      {6, {1, d2dbr_GetOpacity}},
      {7, {2, d2dbr_GetTransform}},
      {8, {2, d2dbr_SetColor}},
      {9, {2, d2dbr_GetColor}},
    });
  }
  return s_v;
}

uint32_t d2dgeom_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<D2DGeom32*>(p32(a[0]));
  uint32_t r = g->refs.fetch_sub(1) - 1;
  if (r == 0) { g->~D2DGeom32(); low32_free(g); }
  return r;
}
uint32_t d2dgeom_GetBounds(const uint32_t* a, cpu::Guest32Regs*) {
  auto* g = static_cast<D2DGeom32*>(p32(a[0]));
  if (a[2]) std::memcpy(p32(a[2]), &g->bounds, sizeof(RectF32));
  return 0;
}
uint32_t get_vtbl_d2d_geom32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dgeom", 18, {
      {0, {3, com_QI_self}},
      {1, {1, com_AddRef}},
      {2, {1, d2dgeom_Release}},
      {4, {3, d2dgeom_GetBounds}},
    });
  }
  return s_v;
}

// --- ID2D1RenderTarget / ID2D1DeviceContext ---
uint32_t d2dctx_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  uint32_t r = ctx->refs.fetch_sub(1) - 1;
  if (r == 0) {
    ctx->~D2DContext32();
    low32_free(ctx);
  }
  return r;
}
uint32_t d2dctx_GetFactory(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) {
    if (ctx->factory32) {
      static_cast<D2DFactory32*>(p32(ctx->factory32))->refs.fetch_add(1);
    }
    *static_cast<uint32_t*>(p32(a[1])) = ctx->factory32;
  }
  return 0;
}
uint32_t d2dctx_CreateBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return 0x80070057u;
  Tex2D32* t = create_tex2d32(static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]), false,
                              a[3] ? p32(a[3]) : nullptr, static_cast<int32_t>(a[4]));
  auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
  bmp->vtbl32 = get_vtbl_d2d_bmp32();
  bmp->tex = t;
  *static_cast<uint32_t*>(p32(a[6])) = to32(bmp);
  return 0;
}
uint32_t d2dctx_CreateBitmapFromWicBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[3]) return 0x80070057u;
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> pbgra;
  if (!wic_extract_source_pbgra(a[1], w, h, pbgra)) {
    return 0x80004005u;
  }
  Tex2D32* t = create_tex2d32(static_cast<int32_t>(w), static_cast<int32_t>(h), false,
                              pbgra.data(), static_cast<int32_t>(w * 4u));
  auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
  bmp->vtbl32 = get_vtbl_d2d_bmp32();
  bmp->tex = t;
  *static_cast<uint32_t*>(p32(a[3])) = to32(bmp);
  return 0;
}
uint32_t d2dctx_CreateSolidColorBrush(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[3]) return 0x80070057u;
  auto* br = new (low32_calloc(1, sizeof(D2DSolidBrush32))) D2DSolidBrush32();
  br->vtbl32 = get_vtbl_d2d_solid_brush32();
  std::memcpy(&br->color, p32(a[1]), sizeof(ColorF32));
  if (a[2]) {
    const auto* bp = static_cast<const float*>(p32(a[2]));
    br->opacity = bp[0];
  }
  *static_cast<uint32_t*>(p32(a[3])) = to32(br);
  return 0;
}
uint32_t d2dctx_CreateCompatibleRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  auto* parent = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[5]) return 0x80070057u;
  int32_t w = parent->width > 0 ? parent->width : 640;
  int32_t h = parent->height > 0 ? parent->height : 480;
  if (a[2]) {
    const auto* psz = static_cast<const uint32_t*>(p32(a[2]));
    if (psz[0] > 0 && psz[1] > 0) { w = static_cast<int32_t>(psz[0]); h = static_cast<int32_t>(psz[1]); }
  } else if (a[1]) {
    const auto* fsz = static_cast<const float*>(p32(a[1]));
    if (fsz[0] > 0 && fsz[1] > 0) { w = static_cast<int32_t>(fsz[0]); h = static_cast<int32_t>(fsz[1]); }
  }
  Tex2D32* t = create_tex2d32(w, h, false, nullptr, w * 4);
  auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
  bmp->vtbl32 = get_vtbl_d2d_bmp32();
  bmp->tex = t;

  auto* rt = new (low32_calloc(1, sizeof(D2DContext32))) D2DContext32();
  rt->vtbl32 = get_vtbl_d2d_bmp_rt32();
  rt->target = bmp;
  rt->width = w;
  rt->height = h;
  rt->factory32 = parent->factory32;
  *static_cast<uint32_t*>(p32(a[5])) = to32(rt);
  return 0;
}
uint32_t d2dctx_CreateBitmap1(const uint32_t* a, cpu::Guest32Regs*) { return d2dctx_CreateBitmap(a, nullptr); }
uint32_t d2dctx_CreateBitmapFromDxgiSurface(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[3]) return 0x80070057u;
  auto* t = static_cast<Tex2D32*>(p32(a[1]));
  t->refs.fetch_add(1);
  auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
  bmp->vtbl32 = get_vtbl_d2d_bmp32();
  bmp->tex = t;
  *static_cast<uint32_t*>(p32(a[3])) = to32(bmp);
  return 0;
}
uint32_t d2dctx_CreateLayer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[2]) return 0x80070057u;
  auto* l = new (low32_calloc(1, sizeof(D2DLayer32))) D2DLayer32();
  l->vtbl32 = get_vtbl_d2d_layer32();
  if (a[1]) {
    const auto* sz = static_cast<const float*>(p32(a[1]));
    l->width = sz[0]; l->height = sz[1];
  } else {
    l->width = static_cast<float>(ctx->width > 0 ? ctx->width : 1280);
    l->height = static_cast<float>(ctx->height > 0 ? ctx->height : 720);
  }
  *static_cast<uint32_t*>(p32(a[2])) = to32(l);
  return 0;
}
uint32_t d2dctx_DrawLine(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[5]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  al = static_cast<uint8_t>(std::clamp(static_cast<float>(al) * ctx->layer_opacity, 0.0f, 255.0f));
  float x0 = bits_to_f32(a[1]) * ctx->transform.m11 + ctx->transform.dx;
  float y0 = bits_to_f32(a[2]) * ctx->transform.m22 + ctx->transform.dy;
  float x1 = bits_to_f32(a[3]) * ctx->transform.m11 + ctx->transform.dx;
  float y1 = bits_to_f32(a[4]) * ctx->transform.m22 + ctx->transform.dy;
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (dst->bits) {
      int32_t ix0 = static_cast<int32_t>(std::lround(x0)), iy0 = static_cast<int32_t>(std::lround(y0));
      int32_t ix1 = static_cast<int32_t>(std::lround(x1)), iy1 = static_cast<int32_t>(std::lround(y1));
      uint32_t sr = (static_cast<uint32_t>(r) * al + 127u) / 255u;
      uint32_t sg = (static_cast<uint32_t>(g) * al + 127u) / 255u;
      uint32_t sb = (static_cast<uint32_t>(b) * al + 127u) / 255u;
      uint32_t spx = sb | (sg << 8) | (sr << 16) | (static_cast<uint32_t>(al) << 24);
      int32_t dx = std::abs(ix1 - ix0), sx = (ix0 < ix1) ? 1 : -1;
      int32_t dy = -std::abs(iy1 - iy0), sy = (iy0 < iy1) ? 1 : -1;
      int32_t err = dx + dy;
      int32_t minx = std::min(ix0, ix1), maxx = std::max(ix0, ix1) + 1;
      int32_t miny = std::min(iy0, iy1), maxy = std::max(iy0, iy1) + 1;
      for (;;) {
        if (ix0 >= 0 && ix0 < dst->width && iy0 >= 0 && iy0 < dst->height) {
          auto* row = reinterpret_cast<uint32_t*>(dst->bits + iy0 * dst->pitch);
          row[ix0] = blend_premul_pixel(row[ix0], spx, 255u);
        }
        if (ix0 == ix1 && iy0 == iy1) break;
        int32_t e2 = 2 * err;
        if (e2 >= dy) { err += dy; ix0 += sx; }
        if (e2 <= dx) { err += dx; iy0 += sy; }
      }
      dst->mark_dirty_rect(minx, miny, maxx, maxy);
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderDrawBlendMode(ren, ctx->primitive_blend == 1u ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, r, g, b, al);
    SDL_RenderLine(ren, x0, y0, x1, y1);
  }
  return 0;
}
uint32_t d2dctx_DrawRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0;
  const auto* rc = static_cast<const RectF32*>(p32(a[1]));
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[2]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  al = static_cast<uint8_t>(std::clamp(static_cast<float>(al) * ctx->layer_opacity, 0.0f, 255.0f));
  SDL_FRect dr{
    rc->left * ctx->transform.m11 + ctx->transform.dx,
    rc->top * ctx->transform.m22 + ctx->transform.dy,
    (rc->right - rc->left) * ctx->transform.m11,
    (rc->bottom - rc->top) * ctx->transform.m22
  };
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (dst->bits && dst->width > 0 && dst->height > 0) {
      int32_t x0 = std::clamp(static_cast<int32_t>(dr.x), 0, dst->width - 1);
      int32_t y0 = std::clamp(static_cast<int32_t>(dr.y), 0, dst->height - 1);
      int32_t x1 = std::clamp(static_cast<int32_t>(dr.x + dr.w), x0, dst->width - 1);
      int32_t y1 = std::clamp(static_cast<int32_t>(dr.y + dr.h), y0, dst->height - 1);
      uint32_t sr = (static_cast<uint32_t>(r) * al + 127u) / 255u;
      uint32_t sg = (static_cast<uint32_t>(g) * al + 127u) / 255u;
      uint32_t sb = (static_cast<uint32_t>(b) * al + 127u) / 255u;
      uint32_t spx = sb | (sg << 8) | (sr << 16) | (static_cast<uint32_t>(al) << 24);
      auto* top_row = reinterpret_cast<uint32_t*>(dst->bits + y0 * dst->pitch);
      auto* bot_row = reinterpret_cast<uint32_t*>(dst->bits + y1 * dst->pitch);
      for (int32_t x = x0; x <= x1; ++x) {
        top_row[x] = blend_premul_pixel(top_row[x], spx, 255u);
        bot_row[x] = blend_premul_pixel(bot_row[x], spx, 255u);
      }
      for (int32_t y = y0; y <= y1; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(dst->bits + y * dst->pitch);
        row[x0] = blend_premul_pixel(row[x0], spx, 255u);
        row[x1] = blend_premul_pixel(row[x1], spx, 255u);
      }
      dst->mark_dirty_rect(x0, y0, x1 + 1, y1 + 1);
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderDrawBlendMode(ren, ctx->primitive_blend == 1u ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, r, g, b, al);
    SDL_RenderRect(ren, &dr);
  }
  return 0;
}
uint32_t d2dctx_FillRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0;
  const auto* rc = static_cast<const RectF32*>(p32(a[1]));
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[2]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  al = static_cast<uint8_t>(std::clamp(static_cast<float>(al) * ctx->layer_opacity, 0.0f, 255.0f));
  SDL_FRect dr{
    rc->left * ctx->transform.m11 + ctx->transform.dx,
    rc->top * ctx->transform.m22 + ctx->transform.dy,
    (rc->right - rc->left) * ctx->transform.m11,
    (rc->bottom - rc->top) * ctx->transform.m22
  };
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (dst->bits) {
      int32_t x0 = std::clamp(static_cast<int32_t>(dr.x), 0, dst->width);
      int32_t y0 = std::clamp(static_cast<int32_t>(dr.y), 0, dst->height);
      int32_t x1 = std::clamp(static_cast<int32_t>(dr.x + dr.w), x0, dst->width);
      int32_t y1 = std::clamp(static_cast<int32_t>(dr.y + dr.h), y0, dst->height);
      uint32_t sr = (static_cast<uint32_t>(r) * al + 127u) / 255u;
      uint32_t sg = (static_cast<uint32_t>(g) * al + 127u) / 255u;
      uint32_t sb = (static_cast<uint32_t>(b) * al + 127u) / 255u;
      uint32_t spx = sb | (sg << 8) | (sr << 16) | (static_cast<uint32_t>(al) << 24);
      for (int32_t y = y0; y < y1; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(dst->bits + y * dst->pitch);
        if (ctx->primitive_blend == 1u) {
          std::fill(row + x0, row + x1, spx);
        } else if (ctx->primitive_blend == 3u) {
          for (int32_t x = x0; x < x1; ++x) row[x] = blend_add_pixel(row[x], spx, 255u);
        } else {
          for (int32_t x = x0; x < x1; ++x) row[x] = blend_premul_pixel(row[x], spx, 255u);
        }
      }
      dst->mark_dirty_rect(x0, y0, x1, y1);
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderDrawBlendMode(ren, ctx->primitive_blend == 1u ? SDL_BLENDMODE_NONE :
                                    ctx->primitive_blend == 3u ? SDL_BLENDMODE_ADD : SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, r, g, b, al);
    SDL_RenderFillRect(ren, &dr);
  }
  return 0;
}
uint32_t d2dctx_DrawRoundedRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t fwd[5] = {a[0], a[1], a[2], a[3], a[4]};
  return d2dctx_DrawRectangle(fwd, nullptr);
}
uint32_t d2dctx_FillRoundedRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t fwd[3] = {a[0], a[1], a[2]};
  return d2dctx_FillRectangle(fwd, nullptr);
}
uint32_t d2dctx_DrawEllipse(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0;
  const auto* el = static_cast<const float*>(p32(a[1]));
  RectF32 rc{el[0] - el[2], el[1] - el[3], el[0] + el[2], el[1] + el[3]};
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[2]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  SDL_FRect dr{
    rc.left * ctx->transform.m11 + ctx->transform.dx,
    rc.top * ctx->transform.m22 + ctx->transform.dy,
    (rc.right - rc.left) * ctx->transform.m11,
    (rc.bottom - rc.top) * ctx->transform.m22
  };
  if (!ctx->target || ctx->target->tex->is_backbuffer) {
    std::lock_guard<std::mutex> lock(d2d_mutex());
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
      SDL_SetRenderDrawColor(ren, r, g, b, al);
      SDL_RenderRect(ren, &dr);
    }
  }
  return 0;
}
uint32_t d2dctx_FillEllipse(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0;
  const auto* el = static_cast<const float*>(p32(a[1]));
  RectF32 rc{el[0] - el[2], el[1] - el[3], el[0] + el[2], el[1] + el[3]};
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[2]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  SDL_FRect dr{
    rc.left * ctx->transform.m11 + ctx->transform.dx,
    rc.top * ctx->transform.m22 + ctx->transform.dy,
    (rc.right - rc.left) * ctx->transform.m11,
    (rc.bottom - rc.top) * ctx->transform.m22
  };
  if (!ctx->target || ctx->target->tex->is_backbuffer) {
    std::lock_guard<std::mutex> lock(d2d_mutex());
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
      SDL_SetRenderDrawColor(ren, r, g, b, al);
      SDL_RenderFillRect(ren, &dr);
    }
  }
  return 0;
}
uint32_t draw_bitmap_common(D2DContext32* ctx, D2DBitmap32* bmp, const RectF32* dst_rc,
                            float opacity, uint32_t interp_mode, const RectF32* src_rc) {
  if (!ctx || !bmp || !bmp->tex || !bmp->tex->bits) return 0;
  std::lock_guard<std::mutex> lock(d2d_mutex());
  Tex2D32* t = bmp->tex;

  opacity = std::clamp(opacity * ctx->layer_opacity, 0.0f, 1.0f);
  SDL_FRect sr{0, 0, static_cast<float>(t->width), static_cast<float>(t->height)};
  SDL_FRect dr{0, 0, static_cast<float>(t->width), static_cast<float>(t->height)};
  if (src_rc) {
    sr = SDL_FRect{src_rc->left, src_rc->top, src_rc->right - src_rc->left, src_rc->bottom - src_rc->top};
    dr = SDL_FRect{0, 0, sr.w, sr.h};
  }
  if (dst_rc) {
    dr = SDL_FRect{dst_rc->left, dst_rc->top, dst_rc->right - dst_rc->left, dst_rc->bottom - dst_rc->top};
  }
  float sx_scale = std::hypot(ctx->transform.m11, ctx->transform.m12);
  float sy_scale = std::hypot(ctx->transform.m21, ctx->transform.m22);
  float tx = dr.x * ctx->transform.m11 + dr.y * ctx->transform.m21 + ctx->transform.dx;
  float ty = dr.x * ctx->transform.m12 + dr.y * ctx->transform.m22 + ctx->transform.dy;
  dr.x = tx;
  dr.y = ty;
  dr.w *= sx_scale;
  dr.h *= sy_scale;

  // Offscreen CPU bitmap target: blend directly in RAM without creating/uploading GPU textures!
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (dst->bits) {
      int32_t sx0 = std::clamp(static_cast<int32_t>(sr.x), 0, t->width);
      int32_t sy0 = std::clamp(static_cast<int32_t>(sr.y), 0, t->height);
      int32_t dx0 = std::clamp(static_cast<int32_t>(dr.x), 0, dst->width);
      int32_t dy0 = std::clamp(static_cast<int32_t>(dr.y), 0, dst->height);
      int32_t cw = std::min({static_cast<int32_t>(dr.w), t->width - sx0, dst->width - dx0});
      int32_t ch = std::min({static_cast<int32_t>(dr.h), t->height - sy0, dst->height - dy0});
      if (cw > 0 && ch > 0) {
        uint32_t op = static_cast<uint32_t>(opacity * 255.0f + 0.5f);
        bool same_w = (static_cast<int32_t>(sr.w) == static_cast<int32_t>(dr.w));
        bool same_h = (static_cast<int32_t>(sr.h) == static_cast<int32_t>(dr.h));
        if (ctx->primitive_blend == 1u /*D2D1_PRIMITIVE_BLEND_COPY*/ && op >= 255u && same_w && same_h) {
          size_t row_bytes = static_cast<size_t>(cw) * 4u;
          if (dx0 == 0 && sx0 == 0 && cw == dst->width && cw == t->width && dst->pitch == t->pitch) {
            std::memcpy(dst->bits + static_cast<size_t>(dy0) * dst->pitch,
                        t->bits + static_cast<size_t>(sy0) * t->pitch,
                        static_cast<size_t>(ch) * static_cast<size_t>(dst->pitch));
          } else {
            for (int32_t y = 0; y < ch; ++y) {
              std::memcpy(dst->bits + static_cast<size_t>(dy0 + y) * dst->pitch + static_cast<size_t>(dx0) * 4u,
                          t->bits + static_cast<size_t>(sy0 + y) * t->pitch + static_cast<size_t>(sx0) * 4u,
                          row_bytes);
            }
          }
        } else {
          bool is_add = (ctx->primitive_blend == 3u);
          for (int32_t y = 0; y < ch; ++y) {
            int32_t sy = same_h
                             ? (sy0 + y)
                             : std::clamp(sy0 + static_cast<int32_t>((y * sr.h) / dr.h), 0, t->height - 1);
            auto* drow = reinterpret_cast<uint32_t*>(dst->bits + (dy0 + y) * dst->pitch) + dx0;
            const auto* srow = reinterpret_cast<const uint32_t*>(t->bits + sy * t->pitch);
            if (same_w) {
              const auto* sp = srow + sx0;
              if (is_add) {
                for (int32_t x = 0; x < cw; ++x) drow[x] = blend_add_pixel(drow[x], sp[x], op);
              } else {
                for (int32_t x = 0; x < cw; ++x) drow[x] = blend_premul_pixel(drow[x], sp[x], op);
              }
            } else {
              // 16.16 fixed-point horizontal stepping (avoids per-pixel float division during zoom animations!)
              const uint32_t du = static_cast<uint32_t>((sr.w / std::max(1.0f, dr.w)) * 65536.0f);
              const int32_t max_sx = t->width - 1;
              uint32_t u = static_cast<uint32_t>(sx0) << 16;
              if (is_add) {
                for (int32_t x = 0; x < cw; ++x, u += du) {
                  int32_t sx = std::min(static_cast<int32_t>(u >> 16), max_sx);
                  drow[x] = blend_add_pixel(drow[x], srow[sx], op);
                }
              } else {
                for (int32_t x = 0; x < cw; ++x, u += du) {
                  int32_t sx = std::min(static_cast<int32_t>(u >> 16), max_sx);
                  uint32_t spx = srow[sx];
                  if (op >= 255u) {
                    uint32_t a = spx >> 24;
                    if (a == 255u) { drow[x] = spx; continue; }
                    if (a == 0u) continue;
                  }
                  drow[x] = blend_premul_pixel(drow[x], spx, op);
                }
              }
            }
          }
        }
        dst->mark_dirty_rect(dx0, dy0, dx0 + cw, dy0 + ch);
      }
    }
    return 0;
  }

  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (!ren) return 0;

  SDL_BlendMode bmode = sdl_blend_for_d2d(ctx->primitive_blend);
  SDL_Texture* gtex = t->gpu_surf.upload(
      ren, t->width, t->height, t->bits, t->pitch, SDL_BLENDMODE_BLEND_PREMULTIPLIED, false);
  if (!gtex) return 0;
  SDL_SetTextureBlendMode(gtex, bmode);
  SDL_SetTextureScaleMode(gtex, interp_mode == 0u ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR);
  SDL_SetTextureAlphaModFloat(gtex, opacity);

  if (std::fabs(ctx->transform.m12) > 1e-4f || std::fabs(ctx->transform.m21) > 1e-4f) {
    double angle = std::atan2(static_cast<double>(ctx->transform.m12),
                              static_cast<double>(ctx->transform.m11)) * (180.0 / 3.14159265358979323846);
    SDL_FPoint origin{0.0f, 0.0f};
    SDL_RenderTextureRotated(ren, gtex, &sr, &dr, angle, &origin, SDL_FLIP_NONE);
  } else {
    SDL_RenderTexture(ren, gtex, &sr, &dr);
  }
  return 0;
}

uint32_t d2dctx_DrawBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  return draw_bitmap_common(static_cast<D2DContext32*>(p32(a[0])),
                            static_cast<D2DBitmap32*>(p32(a[1])),
                            a[2] ? static_cast<const RectF32*>(p32(a[2])) : nullptr,
                            bits_to_f32(a[3]), a[4],
                            a[5] ? static_cast<const RectF32*>(p32(a[5])) : nullptr);
}
uint32_t d2dctx_DrawBitmap1(const uint32_t* a, cpu::Guest32Regs*) {
  return draw_bitmap_common(static_cast<D2DContext32*>(p32(a[0])),
                            static_cast<D2DBitmap32*>(p32(a[1])),
                            a[2] ? static_cast<const RectF32*>(p32(a[2])) : nullptr,
                            bits_to_f32(a[3]), a[4],
                            a[5] ? static_cast<const RectF32*>(p32(a[5])) : nullptr);
}
uint32_t d2dctx_DrawImage(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* bmp = static_cast<D2DBitmap32*>(p32(a[1]));
  if (!ctx || !bmp || !bmp->tex) return 0;
  const RectF32* src_rc = a[3] ? static_cast<const RectF32*>(p32(a[3])) : nullptr;
  float w = src_rc ? (src_rc->right - src_rc->left) : static_cast<float>(bmp->tex->width);
  float h = src_rc ? (src_rc->bottom - src_rc->top) : static_cast<float>(bmp->tex->height);
  float ox = 0.0f, oy = 0.0f;
  if (a[2]) {
    const auto* pt = static_cast<const float*>(p32(a[2]));
    ox = pt[0]; oy = pt[1];
  }
  RectF32 dst_rc{ox, oy, ox + w, oy + h};
  return draw_bitmap_common(ctx, bmp, &dst_rc, 1.0f, a[4], src_rc);
}
uint32_t d2dctx_SetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) std::memcpy(&ctx->transform, p32(a[1]), sizeof(Matrix3x2F));
  return 0;
}
uint32_t d2dctx_GetTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &ctx->transform, sizeof(Matrix3x2F));
  return 0;
}
uint32_t d2dctx_SetAntialiasMode(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->antialias_mode = a[1];
  return 0;
}
uint32_t d2dctx_GetAntialiasMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<D2DContext32*>(p32(a[0]))->antialias_mode;
}
uint32_t d2dctx_SetTextAntialiasMode(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->text_antialias_mode = a[1];
  return 0;
}
uint32_t d2dctx_GetTextAntialiasMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<D2DContext32*>(p32(a[0]))->text_antialias_mode;
}
uint32_t d2dctx_SetTextRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->text_rendering_params32 = a[1];
  return 0;
}
uint32_t d2dctx_GetTextRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<D2DContext32*>(p32(a[0]))->text_rendering_params32;
  return 0;
}
uint32_t d2dctx_SetTags(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  ctx->tag1 = static_cast<uint64_t>(a[1]) | (static_cast<uint64_t>(a[2]) << 32);
  ctx->tag2 = static_cast<uint64_t>(a[3]) | (static_cast<uint64_t>(a[4]) << 32);
  return 0;
}
uint32_t d2dctx_GetTags(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &ctx->tag1, 8);
  if (a[2]) std::memcpy(p32(a[2]), &ctx->tag2, 8);
  return 0;
}
uint32_t d2dctx_SaveDrawingState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[1]));
  if (!ctx || !sb) return 0;
  sb->desc.antialiasMode = ctx->antialias_mode;
  sb->desc.textAntialiasMode = ctx->text_antialias_mode;
  sb->desc.tag1 = ctx->tag1;
  sb->desc.tag2 = ctx->tag2;
  sb->desc.transform = ctx->transform;
  sb->desc.primitiveBlend = ctx->primitive_blend;
  sb->desc.unitMode = ctx->unit_mode;
  sb->text_rendering_params32 = ctx->text_rendering_params32;
  return 0;
}
uint32_t d2dctx_RestoreDrawingState(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* sb = static_cast<D2DDrawingStateBlock32*>(p32(a[1]));
  if (!ctx || !sb) return 0;
  ctx->antialias_mode = sb->desc.antialiasMode;
  ctx->text_antialias_mode = sb->desc.textAntialiasMode;
  ctx->tag1 = sb->desc.tag1;
  ctx->tag2 = sb->desc.tag2;
  ctx->transform = sb->desc.transform;
  ctx->primitive_blend = sb->desc.primitiveBlend;
  ctx->unit_mode = sb->desc.unitMode;
  ctx->text_rendering_params32 = sb->text_rendering_params32;
  return 0;
}
uint32_t d2dctx_PushLayer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  D2DLayerEntry32 entry{false, ctx->layer_opacity};
  if (a[1]) {
    const auto* lp = static_cast<const D2DLayerParams32*>(p32(a[1]));
    if (std::isfinite(lp->opacity)) {
      ctx->layer_opacity = std::clamp(ctx->layer_opacity * lp->opacity, 0.0f, 1.0f);
    }
    const auto& cb = lp->contentBounds;
    if (std::isfinite(cb.left) && std::isfinite(cb.top) && std::isfinite(cb.right) && std::isfinite(cb.bottom) &&
        cb.right > cb.left && cb.bottom > cb.top && (cb.right - cb.left) < 1e6f && (cb.bottom - cb.top) < 1e6f) {
      SDL_Rect cr{
        static_cast<int>(cb.left * ctx->transform.m11 + ctx->transform.dx),
        static_cast<int>(cb.top  * ctx->transform.m22 + ctx->transform.dy),
        std::max(0, static_cast<int>((cb.right - cb.left) * ctx->transform.m11)),
        std::max(0, static_cast<int>((cb.bottom - cb.top) * ctx->transform.m22))
      };
      ctx->clip_stack.push_back(cr);
      entry.pushed_clip = true;
      std::lock_guard<std::mutex> lock(d2d_mutex());
      if (SDL_Renderer* ren = ensure_sdl_renderer32()) SDL_SetRenderClipRect(ren, &ctx->clip_stack.back());
    }
  }
  ctx->layer_stack.push_back(entry);
  return 0;
}
uint32_t d2dctx_PopLayer(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (ctx->layer_stack.empty()) return 0;
  D2DLayerEntry32 entry = ctx->layer_stack.back();
  ctx->layer_stack.pop_back();
  ctx->layer_opacity = entry.prev_opacity;
  if (entry.pushed_clip) {
    if (!ctx->clip_stack.empty()) ctx->clip_stack.pop_back();
    std::lock_guard<std::mutex> lock(d2d_mutex());
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      SDL_SetRenderClipRect(ren, ctx->clip_stack.empty() ? nullptr : &ctx->clip_stack.back());
    }
  }
  return 0;
}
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
      uint32_t sr = (static_cast<uint32_t>(r) * al + 127u) / 255u;
      uint32_t sg = (static_cast<uint32_t>(g) * al + 127u) / 255u;
      uint32_t sb = (static_cast<uint32_t>(b) * al + 127u) / 255u;
      uint32_t px = sb | (sg << 8) | (sr << 16) | (static_cast<uint32_t>(al) << 24);
      auto* p = reinterpret_cast<uint32_t*>(dst->bits);
      size_t count = static_cast<size_t>(dst->width) * static_cast<size_t>(dst->height);
      std::fill(p, p + count, px);
      dst->mark_dirty_full();
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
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
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  ctx->in_draw = false;
  if (a[1]) std::memset(p32(a[1]), 0, 8);
  if (a[2]) std::memset(p32(a[2]), 0, 8);
  if (ctx->hwnd32) {
    std::lock_guard<std::mutex> lock(d2d_mutex());
    wm::sdl_window_for_hwnd(ctx->hwnd32);
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      ctx->frame_count++;
      if (tas::is_active()) {
        auto cb = [](void* rctx, const char* path) {
          SDL_Surface* surf = SDL_RenderReadPixels(static_cast<SDL_Renderer*>(rctx), nullptr);
          if (!surf) return;
          SDL_Surface* argb = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_ARGB8888);
          SDL_DestroySurface(surf);
          if (!argb) return;
          cairo_surface_t* cs = cairo_image_surface_create_for_data(
              static_cast<unsigned char*>(argb->pixels), CAIRO_FORMAT_RGB24, argb->w, argb->h, argb->pitch);
          if (cs) {
            cairo_surface_write_to_png(cs, path);
            cairo_surface_destroy(cs);
            URN_INFO("capture", "Saved %dx%d D2D1 screenshot -> %s", argb->w, argb->h, path);
          }
          SDL_DestroySurface(argb);
        };
        tas::on_frame_presented_sdl(ctx->frame_count, cb, ren);
      }
      SDL_RenderPresent(ren);
      if (ctx->frame_count <= 5 || (ctx->frame_count % 60) == 0) {
        URN_INFO("d2d1", "HwndRenderTarget::EndDraw frame #%llu (%dx%d)",
                 static_cast<unsigned long long>(ctx->frame_count), ctx->width, ctx->height);
      }
    } else {
      ctx->frame_count++;
      if (ctx->frame_count <= 3) URN_WARN("d2d1", "HwndRenderTarget::EndDraw(%llu): no SDL_Renderer!", static_cast<unsigned long long>(ctx->frame_count));
    }
  }
  return 0;
}
uint32_t d2dctx_Flush(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &ctx->tag1, 8);
  if (a[2]) std::memcpy(p32(a[2]), &ctx->tag2, 8);
  return 0;
}
uint32_t d2dctx_SetDpi(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  float dx = bits_to_f32(a[1]), dy = bits_to_f32(a[2]);
  ctx->dpi_x = (dx > 0.0f) ? dx : 96.0f;
  ctx->dpi_y = (dy > 0.0f) ? dy : ctx->dpi_x;
  return 0;
}
uint32_t d2dctx_GetDpi(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) std::memcpy(p32(a[1]), &ctx->dpi_x, 4);
  if (a[2]) std::memcpy(p32(a[2]), &ctx->dpi_y, 4);
  return 0;
}
uint32_t d2dctx_GetMaximumBitmapSize(const uint32_t*, cpu::Guest32Regs*) { return 16384u; }
uint32_t d2dctx_IsSupported(const uint32_t*, cpu::Guest32Regs*) { return 1u; }
uint32_t d2dctx_IsDxgiFormatSupported(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t fmt = a[1];
  return (fmt == 87u || fmt == 88u || fmt == 28u || fmt == 91u || fmt == 65u) ? 1u : 0u;
}
uint32_t d2dctx_IsBufferPrecisionSupported(const uint32_t*, cpu::Guest32Regs*) { return 1u; }
uint32_t d2dctx_GetDevice(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) {
    if (ctx->device32) static_cast<D2DDevice32*>(p32(ctx->device32))->refs.fetch_add(1);
    *static_cast<uint32_t*>(p32(a[1])) = ctx->device32;
  }
  return 0;
}
uint32_t d2dctx_GetSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) {
    auto* sz = static_cast<float*>(p32(a[1]));
    sz[0] = static_cast<float>(ctx->width > 0 ? ctx->width : 640);
    sz[1] = static_cast<float>(ctx->height > 0 ? ctx->height : 480);
  }
  return a[1];
}
uint32_t d2dctx_GetPixelSize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) {
    auto* sz = static_cast<uint32_t*>(p32(a[1]));
    sz[0] = static_cast<uint32_t>(ctx->width > 0 ? ctx->width : 640);
    sz[1] = static_cast<uint32_t>(ctx->height > 0 ? ctx->height : 480);
  }
  return a[1];
}
uint32_t d2dctx_GetPixelFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* pf = static_cast<uint32_t*>(p32(a[1]));
    pf[0] = 87;
    pf[1] = 1;
  }
  return a[1];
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
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) SDL_SetRenderClipRect(ren, &ctx->clip_stack.back());
  return 0;
}
uint32_t d2dctx_PopClip(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!ctx->clip_stack.empty()) ctx->clip_stack.pop_back();
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderClipRect(ren, ctx->clip_stack.empty() ? nullptr : &ctx->clip_stack.back());
  }
  return 0;
}
uint32_t d2dctx_SetPrimitiveBlend(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (ctx) ctx->primitive_blend = a[1];
  return 0;
}
uint32_t d2dctx_GetPrimitiveBlend(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  return ctx ? ctx->primitive_blend : 0u;
}
uint32_t d2dctx_SetUnitMode(const uint32_t* a, cpu::Guest32Regs*) {
  static_cast<D2DContext32*>(p32(a[0]))->unit_mode = a[1];
  return 0;
}
uint32_t d2dctx_GetUnitMode(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<D2DContext32*>(p32(a[0]))->unit_mode;
}
void blit_pbgra_to_ctx(D2DContext32* ctx, float ox, float oy, uint32_t w, uint32_t h, const uint8_t* px) {
  float dx = ox * ctx->transform.m11 + oy * ctx->transform.m21 + ctx->transform.dx;
  float dy = ox * ctx->transform.m12 + oy * ctx->transform.m22 + ctx->transform.dy;
  if (ctx->target && ctx->target->tex && !ctx->target->tex->is_backbuffer) {
    Tex2D32* dst = ctx->target->tex;
    if (!dst->bits) return;
    int32_t dx0 = std::max(0, static_cast<int32_t>(dx));
    int32_t dy0 = std::max(0, static_cast<int32_t>(dy));
    int32_t cw = std::min(static_cast<int32_t>(w), dst->width - dx0);
    int32_t ch = std::min(static_cast<int32_t>(h), dst->height - dy0);
    for (int32_t y = 0; y < ch; ++y) {
      auto* drow = reinterpret_cast<uint32_t*>(dst->bits + (dy0 + y) * dst->pitch) + dx0;
      const auto* srow = reinterpret_cast<const uint32_t*>(px + static_cast<size_t>(y) * w * 4u);
      for (int32_t x = 0; x < cw; ++x) {
        drow[x] = blend_premul_pixel(drow[x], srow[x], 255u);
      }
    }
    if (cw > 0 && ch > 0) dst->mark_dirty_rect(dx0, dy0, dx0 + cw, dy0 + ch);
    return;
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (!ren) return;
#ifdef __ANDROID__
  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
                                       static_cast<int>(w), static_cast<int>(h));
  if (!tex) return;
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
  void* lpx = nullptr;
  int lpitch = 0;
  if (SDL_LockTexture(tex, nullptr, &lpx, &lpitch) && lpx) {
    for (uint32_t y = 0; y < h; ++y) {
      urn::gpu::swizzle_bgra_to_rgba_row(px + static_cast<size_t>(y) * w * 4u,
                                         static_cast<uint8_t*>(lpx) + static_cast<size_t>(y) * lpitch,
                                         static_cast<int32_t>(w));
    }
    SDL_UnlockTexture(tex);
  }
#else
  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC,
                                       static_cast<int>(w), static_cast<int>(h));
  if (!tex) return;
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
  SDL_UpdateTexture(tex, nullptr, px, static_cast<int>(w * 4u));
#endif
  SDL_FRect dr{dx, dy, static_cast<float>(w), static_cast<float>(h)};
  SDL_RenderTexture(ren, tex, nullptr, &dr);
  SDL_DestroyTexture(tex);
}

uint32_t d2dctx_DrawText(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1] || a[2] == 0 || !a[3] || !a[4]) return 0;
  const auto* rc = static_cast<const RectF32*>(p32(a[4]));
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[5]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> px;
  if (dwrite_render_text_pbgra(a[3], static_cast<const char16_t*>(p32(a[1])), a[2],
                               rc->right - rc->left, rc->bottom - rc->top,
                               r, g, b, al, w, h, px)) {
    blit_pbgra_to_ctx(ctx, rc->left, rc->top, w, h, px.data());
  }
  return 0;
}
uint32_t d2dctx_DrawTextLayout(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[3]) return 0;
  float ox = bits_to_f32(a[1]);
  float oy = bits_to_f32(a[2]);
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[4]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> px;
  if (dwrite_render_text_pbgra(a[3], nullptr, 0, 0.0f, 0.0f, r, g, b, al, w, h, px)) {
    blit_pbgra_to_ctx(ctx, ox, oy, w, h, px.data());
  }
  return 0;
}

uint32_t d2dhwnd_CheckWindowState(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dhwnd_Resize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (a[1]) {
    const auto* sz = static_cast<const uint32_t*>(p32(a[1]));
    ctx->width = std::max(1, static_cast<int32_t>(sz[0]));
    ctx->height = std::max(1, static_cast<int32_t>(sz[1]));
    std::lock_guard<std::mutex> lock(d2d_mutex());
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      SDL_SetRenderLogicalPresentation(ren, ctx->width, ctx->height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
  }
  return 0;
}
uint32_t d2dhwnd_GetHwnd(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<D2DContext32*>(p32(a[0]))->hwnd32;
}
uint32_t d2dbmprt_GetBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0x80004003u;
  if (ctx->target) ctx->target->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[1])) = to32(ctx->target);
  return 0;
}

uint32_t get_vtbl_d2d_ctx32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dctx", 92, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, d2dctx_Release}},
      {3,  {2, d2dctx_GetFactory}},
      {4,  {7, d2dctx_CreateBitmap}},
      {5,  {4, d2dctx_CreateBitmapFromWicBitmap}},
      {8,  {4, d2dctx_CreateSolidColorBrush}},
      {12, {6, d2dctx_CreateCompatibleRenderTarget}},
      {13, {3, d2dctx_CreateLayer}},
      {15, {8, d2dctx_DrawLine}},
      {16, {5, d2dctx_DrawRectangle}},
      {17, {3, d2dctx_FillRectangle}},
      {18, {5, d2dctx_DrawRoundedRectangle}},
      {19, {3, d2dctx_FillRoundedRectangle}},
      {20, {5, d2dctx_DrawEllipse}},
      {21, {3, d2dctx_FillEllipse}},
      {26, {6, d2dctx_DrawBitmap}},
      {27, {8, d2dctx_DrawText}},
      {28, {6, d2dctx_DrawTextLayout}},
      {30, {2, d2dctx_SetTransform}},
      {31, {2, d2dctx_GetTransform}},
      {32, {2, d2dctx_SetAntialiasMode}},
      {33, {1, d2dctx_GetAntialiasMode}},
      {34, {2, d2dctx_SetTextAntialiasMode}},
      {35, {1, d2dctx_GetTextAntialiasMode}},
      {36, {2, d2dctx_SetTextRenderingParams}},
      {37, {2, d2dctx_GetTextRenderingParams}},
      {38, {5, d2dctx_SetTags}},
      {39, {3, d2dctx_GetTags}},
      {40, {3, d2dctx_PushLayer}},
      {41, {1, d2dctx_PopLayer}},
      {42, {3, d2dctx_Flush}},
      {43, {2, d2dctx_SaveDrawingState}},
      {44, {2, d2dctx_RestoreDrawingState}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {50, {2, d2dctx_GetPixelFormat}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {53, {2, d2dctx_GetSize}},
      {54, {2, d2dctx_GetPixelSize}},
      {55, {1, d2dctx_GetMaximumBitmapSize}},
      {56, {2, d2dctx_IsSupported}},
      {57, {7, d2dctx_CreateBitmap1}},
      {58, {4, d2dctx_CreateBitmapFromWicBitmap}},
      {62, {4, d2dctx_CreateBitmapFromDxgiSurface}},
      {68, {2, d2dctx_IsDxgiFormatSupported}},
      {69, {2, d2dctx_IsBufferPrecisionSupported}},
      {73, {2, d2dctx_GetDevice}},
      {74, {2, d2dctx_SetTarget}},
      {75, {2, d2dctx_GetTarget}},
      {78, {2, d2dctx_SetPrimitiveBlend}},
      {79, {1, d2dctx_GetPrimitiveBlend}},
      {80, {2, d2dctx_SetUnitMode}},
      {81, {1, d2dctx_GetUnitMode}},
      {83, {6, d2dctx_DrawImage}},
      {85, {7, d2dctx_DrawBitmap1}},
      {86, {3, d2dctx_PushLayer}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_d2d_hwnd_rt32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dhwndrt", 60, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, d2dctx_Release}},
      {3,  {2, d2dctx_GetFactory}},
      {4,  {7, d2dctx_CreateBitmap}},
      {5,  {4, d2dctx_CreateBitmapFromWicBitmap}},
      {8,  {4, d2dctx_CreateSolidColorBrush}},
      {12, {6, d2dctx_CreateCompatibleRenderTarget}},
      {13, {3, d2dctx_CreateLayer}},
      {15, {8, d2dctx_DrawLine}},
      {16, {5, d2dctx_DrawRectangle}},
      {17, {3, d2dctx_FillRectangle}},
      {18, {5, d2dctx_DrawRoundedRectangle}},
      {19, {3, d2dctx_FillRoundedRectangle}},
      {20, {5, d2dctx_DrawEllipse}},
      {21, {3, d2dctx_FillEllipse}},
      {26, {6, d2dctx_DrawBitmap}},
      {27, {8, d2dctx_DrawText}},
      {28, {6, d2dctx_DrawTextLayout}},
      {30, {2, d2dctx_SetTransform}},
      {31, {2, d2dctx_GetTransform}},
      {32, {2, d2dctx_SetAntialiasMode}},
      {33, {1, d2dctx_GetAntialiasMode}},
      {34, {2, d2dctx_SetTextAntialiasMode}},
      {35, {1, d2dctx_GetTextAntialiasMode}},
      {36, {2, d2dctx_SetTextRenderingParams}},
      {37, {2, d2dctx_GetTextRenderingParams}},
      {38, {5, d2dctx_SetTags}},
      {39, {3, d2dctx_GetTags}},
      {40, {3, d2dctx_PushLayer}},
      {41, {1, d2dctx_PopLayer}},
      {42, {3, d2dctx_Flush}},
      {43, {2, d2dctx_SaveDrawingState}},
      {44, {2, d2dctx_RestoreDrawingState}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {50, {2, d2dctx_GetPixelFormat}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {53, {2, d2dctx_GetSize}},
      {54, {2, d2dctx_GetPixelSize}},
      {55, {1, d2dctx_GetMaximumBitmapSize}},
      {56, {2, d2dctx_IsSupported}},
      {57, {1, d2dhwnd_CheckWindowState}},
      {58, {2, d2dhwnd_Resize}},
      {59, {1, d2dhwnd_GetHwnd}},
    });
  }
  return s_v;
}

uint32_t get_vtbl_d2d_bmp_rt32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dbmprt", 58, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, d2dctx_Release}},
      {3,  {2, d2dctx_GetFactory}},
      {4,  {7, d2dctx_CreateBitmap}},
      {5,  {4, d2dctx_CreateBitmapFromWicBitmap}},
      {8,  {4, d2dctx_CreateSolidColorBrush}},
      {12, {6, d2dctx_CreateCompatibleRenderTarget}},
      {13, {3, d2dctx_CreateLayer}},
      {15, {8, d2dctx_DrawLine}},
      {16, {5, d2dctx_DrawRectangle}},
      {17, {3, d2dctx_FillRectangle}},
      {18, {5, d2dctx_DrawRoundedRectangle}},
      {19, {3, d2dctx_FillRoundedRectangle}},
      {20, {5, d2dctx_DrawEllipse}},
      {21, {3, d2dctx_FillEllipse}},
      {26, {6, d2dctx_DrawBitmap}},
      {27, {8, d2dctx_DrawText}},
      {28, {6, d2dctx_DrawTextLayout}},
      {30, {2, d2dctx_SetTransform}},
      {31, {2, d2dctx_GetTransform}},
      {32, {2, d2dctx_SetAntialiasMode}},
      {33, {1, d2dctx_GetAntialiasMode}},
      {34, {2, d2dctx_SetTextAntialiasMode}},
      {35, {1, d2dctx_GetTextAntialiasMode}},
      {36, {2, d2dctx_SetTextRenderingParams}},
      {37, {2, d2dctx_GetTextRenderingParams}},
      {38, {5, d2dctx_SetTags}},
      {39, {3, d2dctx_GetTags}},
      {40, {3, d2dctx_PushLayer}},
      {41, {1, d2dctx_PopLayer}},
      {42, {3, d2dctx_Flush}},
      {43, {2, d2dctx_SaveDrawingState}},
      {44, {2, d2dctx_RestoreDrawingState}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {50, {2, d2dctx_GetPixelFormat}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {53, {2, d2dctx_GetSize}},
      {54, {2, d2dctx_GetPixelSize}},
      {55, {1, d2dctx_GetMaximumBitmapSize}},
      {56, {2, d2dctx_IsSupported}},
      {57, {2, d2dbmprt_GetBitmap}},
    });
  }
  return s_v;
}

uint32_t d2ddev_CreateDeviceContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* ctx = new (low32_calloc(1, sizeof(D2DContext32))) D2DContext32();
  ctx->vtbl32 = get_vtbl_d2d_ctx32();
  ctx->device32 = a[0];
  *static_cast<uint32_t*>(p32(a[2])) = to32(ctx);
  return 0;
}
uint32_t get_vtbl_d2d_device32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2ddev", 10, {
      {0, {3, com_QI_self}},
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
uint32_t d2dfac_CreateRectangleGeometry(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0x80070057u;
  auto* g = new (low32_calloc(1, sizeof(D2DGeom32))) D2DGeom32();
  g->vtbl32 = get_vtbl_d2d_geom32();
  std::memcpy(&g->bounds, p32(a[1]), sizeof(RectF32));
  *static_cast<uint32_t*>(p32(a[2])) = to32(g);
  return 0;
}
uint32_t d2dfac_CreatePathGeometry(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80070057u;
  auto* g = new (low32_calloc(1, sizeof(D2DGeom32))) D2DGeom32();
  g->vtbl32 = get_vtbl_d2d_geom32();
  *static_cast<uint32_t*>(p32(a[1])) = to32(g);
  return 0;
}
uint32_t d2dfac_CreateHwndRenderTarget(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[3]) return 0x80070057u;
  const auto* hp = static_cast<const uint32_t*>(p32(a[2]));
  uint32_t hwnd32 = hp[0];
  int32_t w = static_cast<int32_t>(hp[1]);
  int32_t h = static_cast<int32_t>(hp[2]);
  if ((w <= 0 || h <= 0) && hwnd32) {
    wm::get_client_rect(hwnd32, &w, &h);
  }
  w = std::max(1, w);
  h = std::max(1, h);
  auto* ctx = new (low32_calloc(1, sizeof(D2DContext32))) D2DContext32();
  ctx->vtbl32 = get_vtbl_d2d_hwnd_rt32();
  ctx->hwnd32 = hwnd32;
  ctx->width = w;
  ctx->height = h;
  ctx->factory32 = a[0];
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderLogicalPresentation(ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
  }
  *static_cast<uint32_t*>(p32(a[3])) = to32(ctx);
  URN_INFO("d2d1", "CreateHwndRenderTarget(hwnd=0x%x, %dx%d) -> 0x%08x", hwnd32, w, h, to32(ctx));
  return 0;
}

uint32_t d2dfac_CreateDrawingStateBlock(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80070057u;
  auto* sb = new (low32_calloc(1, sizeof(D2DDrawingStateBlock32))) D2DDrawingStateBlock32();
  sb->vtbl32 = get_vtbl_d2d_state_block32();
  if (a[1]) std::memcpy(&sb->desc, p32(a[1]), 48);
  sb->text_rendering_params32 = a[2];
  *static_cast<uint32_t*>(p32(a[3])) = to32(sb);
  return 0;
}
uint32_t d2dfac_CreateDrawingStateBlock1(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80070057u;
  auto* sb = new (low32_calloc(1, sizeof(D2DDrawingStateBlock32))) D2DDrawingStateBlock32();
  sb->vtbl32 = get_vtbl_d2d_state_block32();
  if (a[1]) std::memcpy(&sb->desc, p32(a[1]), sizeof(D2DDrawingStateDesc1_32));
  sb->text_rendering_params32 = a[2];
  *static_cast<uint32_t*>(p32(a[3])) = to32(sb);
  return 0;
}
uint32_t get_vtbl_d2d_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dfac", 27, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {4,  {3, d2dfac_GetDesktopDpi}},
      {5,  {3, d2dfac_CreateRectangleGeometry}},
      {10, {2, d2dfac_CreatePathGeometry}},
      {12, {4, d2dfac_CreateDrawingStateBlock}},
      {14, {4, d2dfac_CreateHwndRenderTarget}},
      {17, {3, d2dfac_CreateDevice}},
      {19, {2, d2dfac_CreatePathGeometry}},
      {20, {4, d2dfac_CreateDrawingStateBlock1}},
    });
  }
  return s_v;
}

uint32_t w32_D2D1CreateFactory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80070057u;
  d2d32::notify_d2d1_factory_created32();
  auto* fac = new (low32_calloc(1, sizeof(D2DFactory32))) D2DFactory32();
  fac->vtbl32 = get_vtbl_d2d_factory32();
  *static_cast<uint32_t*>(p32(a[3])) = to32(fac);
  URN_INFO("d2d1", "D2D1CreateFactory(32) -> 0x%08x", to32(fac));
  return 0;
}

uint32_t w32_D2D1CreateDevice(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  d2d32::notify_d2d1_factory_created32();
  auto* d = new (low32_calloc(1, sizeof(D2DDevice32))) D2DDevice32();
  d->vtbl32 = get_vtbl_d2d_device32();
  *static_cast<uint32_t*>(p32(a[2])) = to32(d);
  return 0;
}

uint32_t w32_D2D1CreateDeviceContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  d2d32::notify_d2d1_factory_created32();
  auto* ctx = new (low32_calloc(1, sizeof(D2DContext32))) D2DContext32();
  ctx->vtbl32 = get_vtbl_d2d_ctx32();
  if (a[0]) {
    auto* t = static_cast<Tex2D32*>(p32(a[0]));
    t->refs.fetch_add(1);
    auto* bmp = new (low32_calloc(1, sizeof(D2DBitmap32))) D2DBitmap32();
    bmp->vtbl32 = get_vtbl_d2d_bmp32();
    bmp->tex = t;
    ctx->target = bmp;
    ctx->width = t->width;
    ctx->height = t->height;
  }
  *static_cast<uint32_t*>(p32(a[2])) = to32(ctx);
  return 0;
}

uint32_t w32_D2D1MakeRotateMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  float angle = bits_to_f32(a[0]);
  float cx = bits_to_f32(a[1]);
  float cy = bits_to_f32(a[2]);
  double rad = static_cast<double>(angle) * (3.14159265358979323846 / 180.0);
  float c = static_cast<float>(std::cos(rad));
  float s = static_cast<float>(std::sin(rad));
  Matrix3x2F m;
  m.m11 = c;
  m.m12 = s;
  m.m21 = -s;
  m.m22 = c;
  m.dx = cx - cx * c + cy * s;
  m.dy = cy - cx * s - cy * c;
  std::memcpy(p32(a[3]), &m, sizeof(Matrix3x2F));
  return 0;
}

uint32_t w32_D2D1MakeSkewMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return 0;
  constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
  float tx = static_cast<float>(std::tan(static_cast<double>(bits_to_f32(a[0])) * kDegToRad));
  float ty = static_cast<float>(std::tan(static_cast<double>(bits_to_f32(a[1])) * kDegToRad));
  float cx = bits_to_f32(a[2]);
  float cy = bits_to_f32(a[3]);
  Matrix3x2F m{1.0f, ty, tx, 1.0f, -cy * tx, -cx * ty};
  std::memcpy(p32(a[4]), &m, sizeof(Matrix3x2F));
  return 0;
}

URN_MS_ABI int32_t d2d64_CreateFactory(uint32_t, const void*, const void*, void** pp) {
  if (pp) *pp = nullptr;
  return static_cast<int32_t>(0x80004001u);
}
URN_MS_ABI int32_t d2d64_CreateDevice(void*, const void*, void** pp) {
  if (pp) *pp = nullptr;
  return static_cast<int32_t>(0x80004001u);
}
URN_MS_ABI int32_t d2d64_CreateDeviceContext(void*, const void*, void** pp) {
  if (pp) *pp = nullptr;
  return static_cast<int32_t>(0x80004001u);
}
URN_MS_ABI void d2d64_MakeRotateMatrix(float angle, uint64_t center_bits, Matrix3x2F* out) {
  if (!out) return;
  float cx = 0, cy = 0;
  std::memcpy(&cx, &center_bits, 4);
  std::memcpy(&cy, reinterpret_cast<const uint8_t*>(&center_bits) + 4, 4);
  double rad = static_cast<double>(angle) * (3.14159265358979323846 / 180.0);
  float c = static_cast<float>(std::cos(rad)), s = static_cast<float>(std::sin(rad));
  *out = Matrix3x2F{c, s, -s, c, cx - cx * c + cy * s, cy - cx * s - cy * c};
}
URN_MS_ABI void d2d64_MakeSkewMatrix(float ax, float ay, uint64_t center_bits, Matrix3x2F* out) {
  if (!out) return;
  float cx = 0, cy = 0;
  std::memcpy(&cx, &center_bits, 4);
  std::memcpy(&cy, reinterpret_cast<const uint8_t*>(&center_bits) + 4, 4);
  constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
  float tx = static_cast<float>(std::tan(static_cast<double>(ax) * kDegToRad));
  float ty = static_cast<float>(std::tan(static_cast<double>(ay) * kDegToRad));
  *out = Matrix3x2F{1.0f, ty, tx, 1.0f, -cy * tx, -cx * ty};
}
URN_MS_ABI int32_t d2d64_IsMatrixInvertible(const Matrix3x2F* m) {
  if (!m) return 0;
  double det = static_cast<double>(m->m11) * m->m22 - static_cast<double>(m->m12) * m->m21;
  return (std::fabs(det) > 1e-12) ? 1 : 0;
}
URN_MS_ABI int32_t d2d64_InvertMatrix(Matrix3x2F* m) {
  if (!m) return 0;
  double det = static_cast<double>(m->m11) * m->m22 - static_cast<double>(m->m12) * m->m21;
  if (std::fabs(det) <= 1e-12) return 0;
  double inv = 1.0 / det;
  *m = Matrix3x2F{
    static_cast<float>( m->m22 * inv),
    static_cast<float>(-m->m12 * inv),
    static_cast<float>(-m->m21 * inv),
    static_cast<float>( m->m11 * inv),
    static_cast<float>((static_cast<double>(m->m21) * m->dy - static_cast<double>(m->m22) * m->dx) * inv),
    static_cast<float>((static_cast<double>(m->m12) * m->dx - static_cast<double>(m->m11) * m->dy) * inv),
  };
  return 1;
}

} // namespace

void register_d2d1_apis(Runtime& rt) {
  rt.register_api_with_32("d2d1.dll", "D2D1CreateFactory",       &d2d64_CreateFactory,       4, w32_D2D1CreateFactory);
  rt.register_api_with_32("d2d1.dll", "D2D1CreateDevice",        &d2d64_CreateDevice,        3, w32_D2D1CreateDevice);
  rt.register_api_with_32("d2d1.dll", "D2D1CreateDeviceContext", &d2d64_CreateDeviceContext, 3, w32_D2D1CreateDeviceContext);
  rt.register_api_with_32("d2d1.dll", "D2D1MakeRotateMatrix",    &d2d64_MakeRotateMatrix,    4, w32_D2D1MakeRotateMatrix);
  rt.register_api_with_32("d2d1.dll", "D2D1MakeSkewMatrix",      &d2d64_MakeSkewMatrix,      5, w32_D2D1MakeSkewMatrix);
  rt.register_api_both<&d2d64_IsMatrixInvertible>("d2d1.dll",    "D2D1IsMatrixInvertible");
  rt.register_api_both<&d2d64_InvertMatrix>("d2d1.dll",          "D2D1InvertMatrix");
}

void register_wow32_d2d1() {
  d2d32::register_wow32_d3d11_dxgi();
  register_wow32_dwrite();
}

} // namespace urn::win32
