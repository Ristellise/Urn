#include "gpu/wow32_d2d1_internal.hpp"
#include "common/log.hpp"

#include <algorithm>

namespace urn::win32 {

namespace {

using namespace d2d32;

uint32_t get_vtbl_d2d_device32();
uint32_t get_vtbl_d2d_ctx32();
uint32_t get_vtbl_d2d_bmp32();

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
  t->dirty = true;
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
  if (b && b->tex) b->tex->dirty = true;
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
      {10, {4, d2dbmp_CopyFromMemory}},
      {14, {3, d2dbmp_Map}},
      {15, {1, d2dbmp_Unmap}},
    });
  }
  return s_v;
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
uint32_t d2dctx_DrawBitmap(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ctx = static_cast<D2DContext32*>(p32(a[0]));
  auto* bmp = static_cast<D2DBitmap32*>(p32(a[1]));
  if (!bmp || !bmp->tex || !bmp->tex->bits) return 0;
  std::lock_guard<std::mutex> lock(d2d_mutex());
  SDL_Renderer* ren = ensure_sdl_renderer32();
  if (!ren) return 0;
  Tex2D32* t = bmp->tex;
  if (!t->sdl_tex) {
    t->sdl_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, t->width, t->height);
    t->mark_dirty_full();
  }
  if (!t->sdl_tex) return 0;
  if (t->dirty) {
    if (t->dirty_x1 > t->dirty_x0 && t->dirty_y1 > t->dirty_y0 &&
        (t->dirty_x0 > 0 || t->dirty_y0 > 0 || t->dirty_x1 < t->width || t->dirty_y1 < t->height)) {
      SDL_Rect ur{t->dirty_x0, t->dirty_y0, t->dirty_x1 - t->dirty_x0, t->dirty_y1 - t->dirty_y0};
      const uint8_t* ptr = t->bits + static_cast<size_t>(ur.y) * t->pitch + static_cast<size_t>(ur.x) * 4;
      SDL_UpdateTexture(t->sdl_tex, &ur, ptr, t->pitch);
    } else {
      SDL_UpdateTexture(t->sdl_tex, nullptr, t->bits, t->pitch);
    }
    t->dirty = false;
    t->dirty_x0 = t->dirty_y0 = t->dirty_x1 = t->dirty_y1 = 0;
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
  dr.x = dr.x * ctx->transform.m11 + ctx->transform.dx;
  dr.y = dr.y * ctx->transform.m22 + ctx->transform.dy;
  dr.w *= ctx->transform.m11;
  dr.h *= ctx->transform.m22;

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
        dst->mark_dirty_rect(dx0, dy0, dx0 + cw, dy0 + ch);
      } else if (cw > 0 && ch > 0) {
        for (int32_t y = 0; y < ch; ++y) {
          int32_t sy = std::clamp(sy0 + static_cast<int32_t>((y * sr.h) / dr.h), 0, t->height - 1);
          auto* drow = reinterpret_cast<uint32_t*>(dst->bits + (dy0 + y) * dst->pitch) + dx0;
          const auto* srow = reinterpret_cast<const uint32_t*>(t->bits + sy * t->pitch);
          for (int32_t x = 0; x < cw; ++x) {
            int32_t sx = std::clamp(sx0 + static_cast<int32_t>((x * sr.w) / dr.w), 0, t->width - 1);
            drow[x] = srow[sx];
          }
        }
        dst->mark_dirty_rect(dx0, dy0, dx0 + cw, dy0 + ch);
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
  static_cast<D2DContext32*>(p32(a[0]))->in_draw = false;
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
uint32_t d2dctx_SetUnitMode(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t get_vtbl_d2d_ctx32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dctx", 92, {
      {0,  {3, com_QI_self}},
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
uint32_t get_vtbl_d2d_factory32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = build_com_vtbl32("d2d1.dll", "d2dfac", 22, {
      {0,  {3, com_QI_self}},
      {1,  {1, com_AddRef}},
      {2,  {1, com_ReleaseNoFree}},
      {4,  {3, d2dfac_GetDesktopDpi}},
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

} // namespace

void register_wow32_d2d1() {
  d2d32::register_wow32_d3d11_dxgi();
  reg32_custom("d2d1.dll", "D2D1CreateFactory", 4, w32_D2D1CreateFactory);
}

} // namespace urn::win32
