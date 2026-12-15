#include "gpu/wow32_d2d1_internal.hpp"
#include "gpu/wow32_wic.hpp"
#include "gpu/wow32_dwrite.hpp"
#include "gpu/dxvk_bridge.hpp"
#include "wm/wm_core.hpp"
#include "tools/tas_driver.hpp"
#include "common/log.hpp"
#include <cairo/cairo.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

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

#ifdef __ANDROID__
inline void swizzle_bgra_to_rgba_row(const uint8_t* src, uint8_t* dst, int32_t pixels) {
  int32_t x = 0;
#if defined(__aarch64__)
  for (; x + 16 <= pixels; x += 16) {
    uint8x16x4_t v = vld4q_u8(src + x * 4);
    uint8x16_t tmp = v.val[0];
    v.val[0] = v.val[2];
    v.val[2] = tmp;
    vst4q_u8(dst + x * 4, v);
  }
#endif
  for (; x < pixels; ++x) {
    dst[x * 4 + 0] = src[x * 4 + 2];
    dst[x * 4 + 1] = src[x * 4 + 1];
    dst[x * 4 + 2] = src[x * 4 + 0];
    dst[x * 4 + 3] = src[x * 4 + 3];
  }
}
#endif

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
      {10, {4, d2dbmp_CopyFromMemory}},
      {14, {3, d2dbmp_Map}},
      {15, {1, d2dbmp_Unmap}},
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
uint32_t d2dctx_DrawLine(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[5]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
  float x0 = bits_to_f32(a[1]) * ctx->transform.m11 + ctx->transform.dx;
  float y0 = bits_to_f32(a[2]) * ctx->transform.m22 + ctx->transform.dy;
  float x1 = bits_to_f32(a[3]) * ctx->transform.m11 + ctx->transform.dx;
  float y1 = bits_to_f32(a[4]) * ctx->transform.m22 + ctx->transform.dy;
  if (!ctx->target || ctx->target->tex->is_backbuffer) {
    std::lock_guard<std::mutex> lock(d2d_mutex());
    if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
      SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
      SDL_SetRenderDrawColor(ren, r, g, b, al);
      SDL_RenderLine(ren, x0, y0, x1, y1);
    }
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
  SDL_FRect dr{
    rc->left * ctx->transform.m11 + ctx->transform.dx,
    rc->top * ctx->transform.m22 + ctx->transform.dy,
    (rc->right - rc->left) * ctx->transform.m11,
    (rc->bottom - rc->top) * ctx->transform.m22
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
uint32_t d2dctx_FillRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  if (!a[1]) return 0;
  const auto* rc = static_cast<const RectF32*>(p32(a[1]));
  auto* br = static_cast<const D2DSolidBrush32*>(p32(a[2]));
  uint8_t r, g, b, al;
  brush_rgba(br, r, g, b, al);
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
        for (int32_t x = x0; x < x1; ++x) {
          row[x] = blend_premul_pixel(row[x], spx, 255u);
        }
      }
      dst->mark_dirty_rect(x0, y0, x1, y1);
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(d2d_mutex());
  if (SDL_Renderer* ren = ensure_sdl_renderer32()) {
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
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
uint32_t d2dctx_DrawBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* bmp = static_cast<D2DBitmap32*>(p32(a[1]));
  if (!bmp || !bmp->tex || !bmp->tex->bits) return 0;
  std::lock_guard<std::mutex> lock(d2d_mutex());
  Tex2D32* t = bmp->tex;

  float opacity = bits_to_f32(a[3]);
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
        uint32_t op = static_cast<uint32_t>(std::clamp(opacity, 0.0f, 1.0f) * 255.0f + 0.5f);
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
          for (int32_t y = 0; y < ch; ++y) {
            int32_t sy = same_h
                             ? (sy0 + y)
                             : std::clamp(sy0 + static_cast<int32_t>((y * sr.h) / dr.h), 0, t->height - 1);
            auto* drow = reinterpret_cast<uint32_t*>(dst->bits + (dy0 + y) * dst->pitch) + dx0;
            const auto* srow = reinterpret_cast<const uint32_t*>(t->bits + sy * t->pitch);
            if (same_w) {
              const auto* sp = srow + sx0;
              for (int32_t x = 0; x < cw; ++x) {
                drow[x] = blend_premul_pixel(drow[x], sp[x], op);
              }
            } else {
              for (int32_t x = 0; x < cw; ++x) {
                int32_t sx = std::clamp(sx0 + static_cast<int32_t>((x * sr.w) / dr.w), 0, t->width - 1);
                drow[x] = blend_premul_pixel(drow[x], srow[sx], op);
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

  // Only ping-pong GPU texture slots on large (>=25% area) dirty updates so tiny cursor/text
  // dirty rects don't bounce onto a cold full-dirty slot!
  int slot = t->tex_idx;
  if (t->dirty[slot] && t->sdl_tex[slot]) {
    int64_t dirty_area = static_cast<int64_t>(std::max(0, t->dirty_x1[slot] - t->dirty_x0[slot])) *
                         static_cast<int64_t>(std::max(0, t->dirty_y1[slot] - t->dirty_y0[slot]));
    int64_t full_area  = static_cast<int64_t>(t->width) * static_cast<int64_t>(t->height);
    if (dirty_area * 4 >= full_area) {
      slot = 1 - slot;
      t->tex_idx = static_cast<uint8_t>(slot);
    }
  }
  if (!t->sdl_tex[slot]) {
#ifdef __ANDROID__
    // Native GL_RGBA8 on Adreno/Mali GLES (avoids slow GL_BGRA driver CPU swizzle!)
    constexpr SDL_PixelFormat kTexFmt = SDL_PIXELFORMAT_ABGR8888;
#else
    constexpr SDL_PixelFormat kTexFmt = SDL_PIXELFORMAT_ARGB8888;
#endif
    t->sdl_tex[slot] = SDL_CreateTexture(ren, kTexFmt, SDL_TEXTUREACCESS_STREAMING, t->width, t->height);
    if (t->sdl_tex[slot]) SDL_SetTextureBlendMode(t->sdl_tex[slot], SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    t->dirty_x0[slot] = 0; t->dirty_y0[slot] = 0;
    t->dirty_x1[slot] = t->width; t->dirty_y1[slot] = t->height;
    t->dirty[slot] = true;
  }
  SDL_Texture* gtex = t->sdl_tex[slot];
  if (!gtex) return 0;
  if (t->dirty[slot]) {
    bool partial = (t->dirty_x1[slot] > t->dirty_x0[slot] && t->dirty_y1[slot] > t->dirty_y0[slot] &&
                    (t->dirty_x0[slot] > 0 || t->dirty_y0[slot] > 0 ||
                     t->dirty_x1[slot] < t->width || t->dirty_y1[slot] < t->height));
    SDL_Rect ur = partial
        ? SDL_Rect{t->dirty_x0[slot], t->dirty_y0[slot],
                   t->dirty_x1[slot] - t->dirty_x0[slot], t->dirty_y1[slot] - t->dirty_y0[slot]}
        : SDL_Rect{0, 0, t->width, t->height};
#ifdef __ANDROID__
    void* locked_px = nullptr;
    int locked_pitch = 0;
    if (SDL_LockTexture(gtex, partial ? &ur : nullptr, &locked_px, &locked_pitch) && locked_px) {
      for (int32_t y = 0; y < ur.h; ++y) {
        const uint8_t* src_row = t->bits + static_cast<size_t>(ur.y + y) * t->pitch + static_cast<size_t>(ur.x) * 4u;
        uint8_t* dst_row = static_cast<uint8_t*>(locked_px) + static_cast<size_t>(y) * locked_pitch;
        swizzle_bgra_to_rgba_row(src_row, dst_row, ur.w);
      }
      SDL_UnlockTexture(gtex);
    }
#else
    if (partial) {
      const uint8_t* ptr = t->bits + static_cast<size_t>(ur.y) * t->pitch + static_cast<size_t>(ur.x) * 4u;
      SDL_UpdateTexture(gtex, &ur, ptr, t->pitch);
    } else {
      SDL_UpdateTexture(gtex, nullptr, t->bits, t->pitch);
    }
#endif
    t->dirty[slot] = false;
    t->dirty_x0[slot] = t->dirty_y0[slot] = t->dirty_x1[slot] = t->dirty_y1[slot] = 0;
  }
  SDL_SetTextureAlphaModFloat(gtex, std::clamp(opacity, 0.0f, 1.0f));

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
uint32_t d2dctx_SetAntialiasMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_SetTextAntialiasMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_GetZero1(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_SetTextRenderingParams(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_GetTextRenderingParams(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0;
}
uint32_t d2dctx_SetTags(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_GetTags(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 8);
  if (a[2]) std::memset(p32(a[2]), 0, 8);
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
      if (!tas::is_active()) gpu::pace_present_frame(1);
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
uint32_t d2dctx_Flush(const uint32_t*, cpu::Guest32Regs*)  { return 0; }
uint32_t d2dctx_SetDpi(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d2dctx_GetDpi(const uint32_t* a, cpu::Guest32Regs*) {
  float dpi = 96.0f;
  if (a[1]) std::memcpy(p32(a[1]), &dpi, 4);
  if (a[2]) std::memcpy(p32(a[2]), &dpi, 4);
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
uint32_t d2dctx_SetUnitMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }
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
  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC,
                                       static_cast<int>(w), static_cast<int>(h));
  if (!tex) return;
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
  SDL_UpdateTexture(tex, nullptr, px, static_cast<int>(w * 4u));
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
      {33, {1, d2dctx_GetZero1}},
      {34, {2, d2dctx_SetTextAntialiasMode}},
      {35, {1, d2dctx_GetZero1}},
      {36, {2, d2dctx_SetTextRenderingParams}},
      {37, {2, d2dctx_GetTextRenderingParams}},
      {38, {5, d2dctx_SetTags}},
      {39, {3, d2dctx_GetTags}},
      {44, {3, d2dctx_Flush}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {53, {2, d2dctx_GetSize}},
      {54, {2, d2dctx_GetPixelSize}},
      {55, {2, d2dctx_GetPixelFormat}},
      {57, {7, d2dctx_CreateBitmap1}},
      {62, {4, d2dctx_CreateBitmapFromDxgiSurface}},
      {74, {2, d2dctx_SetTarget}},
      {75, {2, d2dctx_GetTarget}},
      {78, {2, d2dctx_SetPrimitiveBlend}},
      {79, {1, d2dctx_GetPrimitiveBlend}},
      {80, {2, d2dctx_SetUnitMode}},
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
      {33, {1, d2dctx_GetZero1}},
      {34, {2, d2dctx_SetTextAntialiasMode}},
      {35, {1, d2dctx_GetZero1}},
      {36, {2, d2dctx_SetTextRenderingParams}},
      {37, {2, d2dctx_GetTextRenderingParams}},
      {38, {5, d2dctx_SetTags}},
      {39, {3, d2dctx_GetTags}},
      {44, {3, d2dctx_Flush}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {53, {2, d2dctx_GetSize}},
      {54, {2, d2dctx_GetPixelSize}},
      {55, {2, d2dctx_GetPixelFormat}},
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
      {33, {1, d2dctx_GetZero1}},
      {34, {2, d2dctx_SetTextAntialiasMode}},
      {35, {1, d2dctx_GetZero1}},
      {36, {2, d2dctx_SetTextRenderingParams}},
      {37, {2, d2dctx_GetTextRenderingParams}},
      {38, {5, d2dctx_SetTags}},
      {39, {3, d2dctx_GetTags}},
      {44, {3, d2dctx_Flush}},
      {45, {3, d2dctx_PushClip}},
      {46, {1, d2dctx_PopClip}},
      {47, {2, d2dctx_Clear}},
      {48, {1, d2dctx_BeginDraw}},
      {49, {3, d2dctx_EndDraw}},
      {51, {3, d2dctx_SetDpi}},
      {52, {3, d2dctx_GetDpi}},
      {53, {2, d2dctx_GetSize}},
      {54, {2, d2dctx_GetPixelSize}},
      {55, {2, d2dctx_GetPixelFormat}},
      {57, {2, d2dbmprt_GetBitmap}},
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

uint32_t get_vtbl_d2d_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dfac", 22, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {4,  {3, d2dfac_GetDesktopDpi}},
      {5,  {3, d2dfac_CreateRectangleGeometry}},
      {10, {2, d2dfac_CreatePathGeometry}},
      {14, {4, d2dfac_CreateHwndRenderTarget}},
      {17, {3, d2dfac_CreateDevice}},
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

} // namespace

void register_wow32_d2d1() {
  d2d32::register_wow32_d3d11_dxgi();
  register_wow32_dwrite();
  reg32_custom("d2d1.dll", "D2D1CreateFactory",    4, w32_D2D1CreateFactory);
  reg32_custom("d2d1.dll", "D2D1MakeRotateMatrix", 4, w32_D2D1MakeRotateMatrix);
}

} // namespace urn::win32
