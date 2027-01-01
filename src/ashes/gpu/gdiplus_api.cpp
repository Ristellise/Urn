#include "ashes/gpu/gdiplus_internal.hpp"
#include "runtime/runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace urn::win32 {

namespace {

using namespace gp;

struct GpRectF64 { float x, y, w, h; };
struct GpRectI64 { int32_t x, y, w, h; };
struct GpBitmapData64 {
  uint32_t Width;
  uint32_t Height;
  int32_t  Stride;
  int32_t  PixelFormat;
  void*    Scan0;
  uintptr_t Reserved;
};

// Startup / Shutdown / Alloc
URN_MS_ABI uint32_t gp64_GdiplusStartup(uintptr_t* token, const void*, void*) {
  if (token) *token = 0x6D1B0001ULL;
  return kGdipOk;
}
URN_MS_ABI void  gp64_GdiplusShutdown(uintptr_t) {}
URN_MS_ABI void* gp64_GdipAlloc(size_t n) { return std::calloc(1, n ? n : 1); }
URN_MS_ABI void  gp64_GdipFree(void* p) { std::free(p); }
URN_MS_ABI uint32_t gp64_Ok1(void*) { return kGdipOk; }
URN_MS_ABI uint32_t gp64_Ok2(void*, int32_t) { return kGdipOk; }
URN_MS_ABI uint32_t gp64_Ok6(void*, int32_t, BOOL, const void*, const void*, int32_t) { return kGdipOk; }

// Bitmap / Image
URN_MS_ABI uint32_t gp64_CreateBitmapFromScan0(int32_t w, int32_t h, int32_t stride,
                                               uint32_t fmt, uint8_t* scan0, void** out_bmp) {
  if (!out_bmp || w <= 0 || h <= 0) return 2;
  auto* img = new GpImageObj{};
  img->width = w;
  img->height = h;
  img->pixel_format = fmt ? fmt : 0x0026200Au;
  int32_t abs_stride = stride ? std::abs(stride) : (w * 4);
  if (scan0 && stride > 0 && (fmt == 0x0026200Au || fmt == 0x000E200Bu || fmt == 0x00022009u || fmt == 0)) {
    img->stride = stride;
    img->scan0 = scan0;
    img->owns_scan0 = false;
  } else {
    img->stride = w * 4;
    img->scan0 = static_cast<uint8_t*>(std::calloc(1, static_cast<size_t>(img->stride) * h));
    img->owns_scan0 = true;
    if (scan0 && abs_stride > 0) {
      img->guest_scan0 = scan0;
      img->guest_stride = stride;
      for (int32_t y = 0; y < h; ++y) {
        const uint8_t* src = (stride < 0) ? (scan0 + static_cast<int64_t>(y) * stride) : (scan0 + static_cast<size_t>(y) * abs_stride);
        uint8_t* dst = img->scan0 + static_cast<size_t>(y) * img->stride;
        if (fmt == 0x00021808u /*24bppRGB*/) {
          for (int32_t x = 0; x < w; ++x) {
            dst[x * 4 + 0] = src[x * 3 + 0];
            dst[x * 4 + 1] = src[x * 3 + 1];
            dst[x * 4 + 2] = src[x * 3 + 2];
            dst[x * 4 + 3] = 0xFF;
          }
        } else {
          std::memcpy(dst, src, static_cast<size_t>(std::min(img->stride, abs_stride)));
        }
      }
    }
  }
  img->surf = cairo_image_surface_create_for_data(img->scan0, CAIRO_FORMAT_ARGB32, w, h, img->stride);
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.images[id] = img;
  *out_bmp = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_DisposeImage(void* hImg) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end()) return kGdipOk;
  auto* img = it->second;
  if (img->surf) cairo_surface_destroy(img->surf);
  if (img->owns_scan0 && img->scan0) std::free(img->scan0);
  if (img->lock_owns_buf && img->lock_buf) std::free(img->lock_buf);
  delete img;
  st.images.erase(it);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_GetImageWidth(void* hImg, uint32_t* w) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !w) return 2;
  *w = static_cast<uint32_t>(it->second->width);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_GetImageHeight(void* hImg, uint32_t* h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !h) return 2;
  *h = static_cast<uint32_t>(it->second->height);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_GetImageDimension(void* hImg, float* w, float* h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end()) return 2;
  if (w) *w = static_cast<float>(it->second->width);
  if (h) *h = static_cast<float>(it->second->height);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_GetImagePixelFormat(void* hImg, uint32_t* fmt) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !fmt) return 2;
  *fmt = it->second->pixel_format;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_BitmapGetPixel(void* hImg, int32_t x, int32_t y, uint32_t* argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !argb) return 2;
  auto* img = it->second;
  if (x < 0 || y < 0 || x >= img->width || y >= img->height || !img->scan0) return 2;
  std::memcpy(argb, img->scan0 + static_cast<size_t>(y) * img->stride + static_cast<size_t>(x) * 4, 4);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_BitmapSetPixel(void* hImg, int32_t x, int32_t y, uint32_t argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end()) return 2;
  auto* img = it->second;
  if (x < 0 || y < 0 || x >= img->width || y >= img->height || !img->scan0) return 2;
  std::memcpy(img->scan0 + static_cast<size_t>(y) * img->stride + static_cast<size_t>(x) * 4, &argb, 4);
  if (img->surf) cairo_surface_mark_dirty(img->surf);
  sync_image_to_guest(img);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_BitmapLockBits(void* hImg, const GpRectI64* rect, uint32_t flags,
                                        int32_t fmt, GpBitmapData64* out_bd) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !out_bd) return 2;
  auto* img = it->second;
  int32_t rx = rect ? std::clamp(rect->x, 0, img->width) : 0;
  int32_t ry = rect ? std::clamp(rect->y, 0, img->height) : 0;
  int32_t rw = rect ? std::clamp(rect->w, 0, img->width - rx) : img->width;
  int32_t rh = rect ? std::clamp(rect->h, 0, img->height - ry) : img->height;
  if (img->surf) cairo_surface_flush(img->surf);
  img->lock_x = rx; img->lock_y = ry; img->lock_w = rw; img->lock_h = rh;
  img->lock_flags = flags; img->lock_fmt = static_cast<uint32_t>(fmt);
  out_bd->Width = static_cast<uint32_t>(rw);
  out_bd->Height = static_cast<uint32_t>(rh);
  out_bd->Stride = img->stride;
  out_bd->PixelFormat = fmt ? fmt : static_cast<int32_t>(img->pixel_format);
  out_bd->Scan0 = img->scan0 + static_cast<size_t>(ry) * img->stride + static_cast<size_t>(rx) * 4;
  out_bd->Reserved = 0;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_BitmapUnlockBits(void* hImg, GpBitmapData64*) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end()) return kGdipOk;
  auto* img = it->second;
  if (img->surf) cairo_surface_mark_dirty(img->surf);
  sync_image_to_guest(img);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_CloneImage(void* hImg, void** out_clone) {
  if (!out_clone) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end()) return 2;
  auto* src = it->second;
  auto* dst = new GpImageObj{};
  dst->width = src->width; dst->height = src->height; dst->stride = src->width * 4;
  dst->pixel_format = src->pixel_format;
  dst->scan0 = static_cast<uint8_t*>(std::calloc(1, static_cast<size_t>(dst->stride) * dst->height));
  dst->owns_scan0 = true;
  if (src->scan0) {
    for (int32_t y = 0; y < src->height; ++y) {
      std::memcpy(dst->scan0 + static_cast<size_t>(y) * dst->stride,
                  src->scan0 + static_cast<size_t>(y) * src->stride,
                  static_cast<size_t>(std::min(dst->stride, src->stride)));
    }
  }
  dst->surf = cairo_image_surface_create_for_data(dst->scan0, CAIRO_FORMAT_ARGB32, dst->width, dst->height, dst->stride);
  uint32_t id = st.next_id++;
  st.images[id] = dst;
  *out_clone = to_h(id);
  return kGdipOk;
}

// Graphics
URN_MS_ABI uint32_t gp64_GetImageGraphicsContext(void* hImg, void** out_gfx) {
  if (!out_gfx) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.images.find(h32(hImg));
  if (it == st.images.end() || !it->second->surf) return 2;
  auto* g = new GpGraphicsObj{};
  g->target = it->second;
  g->cr = cairo_create(g->target->surf);
  uint32_t id = st.next_id++;
  st.graphics[id] = g;
  *out_gfx = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_CreateFromHDC(void*, void** out_gfx) {
  if (!out_gfx) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto* g = new GpGraphicsObj{};
  cairo_surface_t* dummy = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
  g->cr = cairo_create(dummy);
  cairo_surface_destroy(dummy);
  uint32_t id = st.next_id++;
  st.graphics[id] = g;
  *out_gfx = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_DeleteGraphics(void* hGfx) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.graphics.find(h32(hGfx));
  if (it == st.graphics.end()) return kGdipOk;
  auto* g = it->second;
  if (g->target) sync_image_to_guest(g->target);
  if (g->cr) cairo_destroy(g->cr);
  delete g;
  st.graphics.erase(it);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_GraphicsClear(void* hGfx, uint32_t argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto it = st.graphics.find(h32(hGfx));
  if (it == st.graphics.end() || !it->second->cr) return kGdipOk;
  cairo_t* cr = it->second->cr;
  cairo_save(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  set_cairo_argb(cr, argb);
  cairo_paint(cr);
  cairo_restore(cr);
  if (it->second->target) sync_image_to_guest(it->second->target);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp64_SetInterpolationMode(void* hGfx, int32_t mode) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end()) it->second->interp_mode = mode;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetTextRenderingHint(void* hGfx, int32_t hint) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end()) it->second->text_hint = hint;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetCompositingMode(void* hGfx, int32_t mode) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) {
    cairo_set_operator(it->second->cr, mode == 1 ? CAIRO_OPERATOR_SOURCE : CAIRO_OPERATOR_OVER);
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_ResetWorldTransform(void* hGfx) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) {
    cairo_identity_matrix(it->second->cr);
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_TranslateWorldTransform(void* hGfx, float dx, float dy, int32_t) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) {
    cairo_translate(it->second->cr, dx, dy);
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_ScaleWorldTransform(void* hGfx, float sx, float sy, int32_t) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) {
    cairo_scale(it->second->cr, sx, sy);
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_RotateWorldTransform(void* hGfx, float deg, int32_t) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) {
    cairo_rotate(it->second->cr, static_cast<double>(deg) * 3.14159265358979323846 / 180.0);
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SaveGraphics(void* hGfx, uint32_t* out_state) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) cairo_save(it->second->cr);
  if (out_state) *out_state = 1;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_RestoreGraphics(void* hGfx, uint32_t) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) cairo_restore(it->second->cr);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_ResetClip(void* hGfx) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) cairo_reset_clip(it->second->cr);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetClipRect(void* hGfx, float x, float y, float w, float h, int32_t mode) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.graphics.find(h32(hGfx)); it != st.graphics.end() && it->second->cr) {
    if (mode == 0) cairo_reset_clip(it->second->cr);
    cairo_rectangle(it->second->cr, x, y, w, h);
    cairo_clip(it->second->cr);
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetClipRectI(void* hGfx, int32_t x, int32_t y, int32_t w, int32_t h, int32_t mode) {
  return gp64_SetClipRect(hGfx, static_cast<float>(x), static_cast<float>(y),
                          static_cast<float>(w), static_cast<float>(h), mode);
}

// Brushes & Pens
URN_MS_ABI uint32_t gp64_CreateSolidFill(uint32_t argb, void** out_br) {
  if (!out_br) return 2;
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::Solid; b->argb = argb;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out_br = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetSolidFillColor(void* hBr, uint32_t argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.brushes.find(h32(hBr)); it != st.brushes.end()) it->second->argb = argb;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_GetSolidFillColor(void* hBr, uint32_t* argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.brushes.find(h32(hBr)); it != st.brushes.end() && argb) *argb = it->second->argb;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeleteBrush(void* hBr) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.brushes.find(h32(hBr)); it != st.brushes.end()) { delete it->second; st.brushes.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreatePen1(uint32_t argb, float width, int32_t, void** out_pen) {
  if (!out_pen) return 2;
  auto* p = new GpPenObj{};
  p->argb = argb; p->width = width > 0 ? width : 1.0f;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.pens[id] = p;
  *out_pen = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreatePen2(void* hBr, float width, int32_t, void** out_pen) {
  if (!out_pen) return 2;
  auto* p = new GpPenObj{};
  p->brush_id = h32(hBr); p->width = width > 0 ? width : 1.0f;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.pens[id] = p;
  *out_pen = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetPenColor(void* hPen, uint32_t argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) { it->second->argb = argb; it->second->brush_id = 0; }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetPenWidth(void* hPen, float w) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->width = w;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetPenLineJoin(void* hPen, int32_t j) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->line_join = j;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeletePen(void* hPen) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) { delete it->second; st.pens.erase(it); }
  return kGdipOk;
}

// Drawing primitives + Images
URN_MS_ABI uint32_t gp64_DrawLine(void* hGfx, void* hPen, float x1, float y1, float x2, float y2) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto pi = st.pens.find(h32(hPen));
  if (gi == st.graphics.end() || pi == st.pens.end() || !gi->second->cr) return kGdipOk;
  cairo_t* cr = gi->second->cr;
  apply_pen(cr, *pi->second);
  cairo_move_to(cr, x1, y1); cairo_line_to(cr, x2, y2); cairo_stroke(cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DrawLineI(void* g, void* p, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  return gp64_DrawLine(g, p, static_cast<float>(x1), static_cast<float>(y1), static_cast<float>(x2), static_cast<float>(y2));
}
URN_MS_ABI uint32_t gp64_DrawRectangle(void* hGfx, void* hPen, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto pi = st.pens.find(h32(hPen));
  if (gi == st.graphics.end() || pi == st.pens.end() || !gi->second->cr) return kGdipOk;
  apply_pen(gi->second->cr, *pi->second);
  cairo_rectangle(gi->second->cr, x, y, w, h); cairo_stroke(gi->second->cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DrawRectangleI(void* g, void* p, int32_t x, int32_t y, int32_t w, int32_t h) {
  return gp64_DrawRectangle(g, p, static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h));
}
URN_MS_ABI uint32_t gp64_FillRectangle(void* hGfx, void* hBr, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto bi = st.brushes.find(h32(hBr));
  if (gi == st.graphics.end() || bi == st.brushes.end() || !gi->second->cr) return kGdipOk;
  apply_brush(gi->second->cr, *bi->second);
  cairo_rectangle(gi->second->cr, x, y, w, h); cairo_fill(gi->second->cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_FillRectangleI(void* g, void* b, int32_t x, int32_t y, int32_t w, int32_t h) {
  return gp64_FillRectangle(g, b, static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h));
}
URN_MS_ABI uint32_t gp64_DrawEllipse(void* hGfx, void* hPen, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto pi = st.pens.find(h32(hPen));
  if (gi == st.graphics.end() || pi == st.pens.end() || !gi->second->cr || w <= 0 || h <= 0) return kGdipOk;
  cairo_t* cr = gi->second->cr;
  cairo_save(cr);
  cairo_translate(cr, x + w * 0.5, y + h * 0.5);
  cairo_scale(cr, w * 0.5, h * 0.5);
  cairo_arc(cr, 0, 0, 1.0, 0, 2.0 * 3.14159265358979323846);
  cairo_restore(cr);
  apply_pen(cr, *pi->second);
  cairo_stroke(cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DrawEllipseI(void* g, void* p, int32_t x, int32_t y, int32_t w, int32_t h) {
  return gp64_DrawEllipse(g, p, static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h));
}
URN_MS_ABI uint32_t gp64_FillEllipse(void* hGfx, void* hBr, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto bi = st.brushes.find(h32(hBr));
  if (gi == st.graphics.end() || bi == st.brushes.end() || !gi->second->cr || w <= 0 || h <= 0) return kGdipOk;
  cairo_t* cr = gi->second->cr;
  cairo_save(cr);
  cairo_translate(cr, x + w * 0.5, y + h * 0.5);
  cairo_scale(cr, w * 0.5, h * 0.5);
  cairo_arc(cr, 0, 0, 1.0, 0, 2.0 * 3.14159265358979323846);
  cairo_restore(cr);
  apply_brush(cr, *bi->second);
  cairo_fill(cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_FillEllipseI(void* g, void* b, int32_t x, int32_t y, int32_t w, int32_t h) {
  return gp64_FillEllipse(g, b, static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h));
}

URN_MS_ABI uint32_t gp64_DrawImageRectRect(void* hGfx, void* hImg,
                                           float dx, float dy, float dw, float dh,
                                           float sx, float sy, float sw, float sh,
                                           int32_t, void*, void*, void*) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto ii = st.images.find(h32(hImg));
  if (gi == st.graphics.end() || ii == st.images.end() || !gi->second->cr || !ii->second->surf) return kGdipOk;
  if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return kGdipOk;
  cairo_t* cr = gi->second->cr;
  cairo_save(cr);
  cairo_rectangle(cr, dx, dy, dw, dh);
  cairo_clip(cr);
  cairo_translate(cr, dx, dy);
  cairo_scale(cr, dw / sw, dh / sh);
  cairo_set_source_surface(cr, ii->second->surf, -sx, -sy);
  cairo_pattern_set_filter(cairo_get_source(cr), cairo_filter_for_interp(gi->second->interp_mode));
  cairo_paint(cr);
  cairo_restore(cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DrawImageRectRectI(void* g, void* i, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                                            int32_t sx, int32_t sy, int32_t sw, int32_t sh,
                                            int32_t u, void* a, void* cb, void* cbd) {
  return gp64_DrawImageRectRect(g, i, static_cast<float>(dx), static_cast<float>(dy),
                                static_cast<float>(dw), static_cast<float>(dh),
                                static_cast<float>(sx), static_cast<float>(sy),
                                static_cast<float>(sw), static_cast<float>(sh), u, a, cb, cbd);
}
URN_MS_ABI uint32_t gp64_DrawImageRect(void* hGfx, void* hImg, float dx, float dy, float dw, float dh) {
  uint32_t iw = 0, ih = 0;
  if (gp64_GetImageWidth(hImg, &iw) != 0 || gp64_GetImageHeight(hImg, &ih) != 0) return kGdipOk;
  return gp64_DrawImageRectRect(hGfx, hImg, dx, dy, dw, dh, 0, 0, static_cast<float>(iw), static_cast<float>(ih), 2, nullptr, nullptr, nullptr);
}
URN_MS_ABI uint32_t gp64_DrawImageRectI(void* g, void* i, int32_t dx, int32_t dy, int32_t dw, int32_t dh) {
  return gp64_DrawImageRect(g, i, static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(dw), static_cast<float>(dh));
}
URN_MS_ABI uint32_t gp64_DrawImage(void* hGfx, void* hImg, float dx, float dy) {
  uint32_t iw = 0, ih = 0;
  if (gp64_GetImageWidth(hImg, &iw) != 0 || gp64_GetImageHeight(hImg, &ih) != 0) return kGdipOk;
  return gp64_DrawImageRect(hGfx, hImg, dx, dy, static_cast<float>(iw), static_cast<float>(ih));
}
URN_MS_ABI uint32_t gp64_DrawImageI(void* g, void* i, int32_t dx, int32_t dy) {
  return gp64_DrawImage(g, i, static_cast<float>(dx), static_cast<float>(dy));
}

// Paths
URN_MS_ABI uint32_t gp64_CreatePath(int32_t, void** out_p) {
  if (!out_p) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.paths[id] = new GpPathObj{};
  *out_p = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeletePath(void* hP) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.paths.find(h32(hP)); it != st.paths.end()) { delete it->second; st.paths.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_ResetPath(void* hP) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.paths.find(h32(hP)); it != st.paths.end()) { it->second->cmds.clear(); it->second->has_cur = false; }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_ClosePathFigure(void* hP) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.paths.find(h32(hP)); it != st.paths.end()) it->second->cmds.push_back(GpPathCmd{3, 0, 0, 0, 0, 0, 0});
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_AddPathLine(void* hP, float x1, float y1, float x2, float y2) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.paths.find(h32(hP)); it != st.paths.end()) {
    if (!it->second->has_cur) { it->second->cmds.push_back(GpPathCmd{0, x1, y1, 0, 0, 0, 0}); it->second->has_cur = true; }
    else it->second->cmds.push_back(GpPathCmd{1, x1, y1, 0, 0, 0, 0});
    it->second->cmds.push_back(GpPathCmd{1, x2, y2, 0, 0, 0, 0});
  }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_AddPathRectangle(void* hP, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.paths.find(h32(hP)); it != st.paths.end()) it->second->cmds.push_back(GpPathCmd{4, x, y, w, h, 0, 0});
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_AddPathEllipse(void* hP, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.paths.find(h32(hP)); it != st.paths.end()) it->second->cmds.push_back(GpPathCmd{5, x, y, w, h, 0, 0});
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DrawPath(void* hGfx, void* hPen, void* hP) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto pi = st.pens.find(h32(hPen));
  auto pa = st.paths.find(h32(hP));
  if (gi == st.graphics.end() || pi == st.pens.end() || pa == st.paths.end() || !gi->second->cr) return kGdipOk;
  replay_path(gi->second->cr, *pa->second);
  apply_pen(gi->second->cr, *pi->second);
  cairo_stroke(gi->second->cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_FillPath(void* hGfx, void* hBr, void* hP) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto bi = st.brushes.find(h32(hBr));
  auto pa = st.paths.find(h32(hP));
  if (gi == st.graphics.end() || bi == st.brushes.end() || pa == st.paths.end() || !gi->second->cr) return kGdipOk;
  replay_path(gi->second->cr, *pa->second);
  apply_brush(gi->second->cr, *bi->second);
  cairo_fill(gi->second->cr);
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}

// Fonts / StringFormat / Text / Matrix / Region
URN_MS_ABI uint32_t gp64_CreateFontFamilyFromName(LPCWSTR name, void*, void** out_ff) {
  if (!out_ff) return 2;
  auto* ff = new GpFontFamilyObj{};
  ff->name = name ? utf::wstr_to_utf8(name) : "Sans";
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.families[id] = ff;
  *out_ff = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeleteFontFamily(void* hFf) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.families.find(h32(hFf)); it != st.families.end()) { delete it->second; st.families.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreateFont(void* hFf, float em_size, int32_t style, int32_t, void** out_f) {
  if (!out_f) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto* f = new GpFontObj{};
  if (auto it = st.families.find(h32(hFf)); it != st.families.end()) f->family = it->second->name;
  else f->family = "Sans";
  f->size = em_size > 0 ? em_size : 16.0f;
  f->style = style;
  uint32_t id = st.next_id++;
  st.fonts[id] = f;
  *out_f = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeleteFont(void* hF) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.fonts.find(h32(hF)); it != st.fonts.end()) { delete it->second; st.fonts.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreateStringFormat(uint32_t flags, uint16_t, void** out_sf) {
  if (!out_sf) return 2;
  auto* sf = new GpStringFormatObj{};
  sf->flags = flags;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.sfs[id] = sf;
  *out_sf = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeleteStringFormat(void* hSf) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.sfs.find(h32(hSf)); it != st.sfs.end()) { delete it->second; st.sfs.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetStringFormatAlign(void* hSf, int32_t al) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.sfs.find(h32(hSf)); it != st.sfs.end()) it->second->align = al;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetStringFormatLineAlign(void* hSf, int32_t al) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.sfs.find(h32(hSf)); it != st.sfs.end()) it->second->line_align = al;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DrawString(void* hGfx, LPCWSTR str, int32_t len, void* hF,
                                    const GpRectF64* rect, void*, void* hBr) {
  if (!str || !rect) return kGdipOk;
  std::string u8 = (len >= 0) ? utf::utf16_to_utf8(std::u16string(str, static_cast<size_t>(len))) : utf::wstr_to_utf8(str);
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto fi = st.fonts.find(h32(hF));
  auto bi = st.brushes.find(h32(hBr));
  if (gi == st.graphics.end() || !gi->second->cr) return kGdipOk;
  cairo_t* cr = gi->second->cr;
  if (fi != st.fonts.end()) apply_font(cr, *fi->second);
  if (bi != st.brushes.end()) apply_brush(cr, *bi->second);
  cairo_font_extents_t fe{};
  cairo_font_extents(cr, &fe);
  cairo_move_to(cr, rect->x, rect->y + fe.ascent);
  cairo_show_text(cr, u8.c_str());
  if (gi->second->target) sync_image_to_guest(gi->second->target);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_MeasureString(void* hGfx, LPCWSTR str, int32_t len, void* hF,
                                       const GpRectF64* layout, void*, GpRectF64* out_bb,
                                       int32_t* out_fitted, int32_t* out_lines) {
  std::string u8 = str ? ((len >= 0) ? utf::utf16_to_utf8(std::u16string(str, static_cast<size_t>(len))) : utf::wstr_to_utf8(str)) : "";
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  auto gi = st.graphics.find(h32(hGfx));
  auto fi = st.fonts.find(h32(hF));
  double w = 0, h = 16.0;
  if (gi != st.graphics.end() && gi->second->cr) {
    if (fi != st.fonts.end()) apply_font(gi->second->cr, *fi->second);
    cairo_text_extents_t te{};
    cairo_font_extents_t fe{};
    cairo_text_extents(gi->second->cr, u8.c_str(), &te);
    cairo_font_extents(gi->second->cr, &fe);
    w = std::max(te.x_advance, te.width);
    h = fe.height > 0 ? fe.height : (fi != st.fonts.end() ? fi->second->size : 16.0);
  }
  if (out_bb) {
    out_bb->x = layout ? layout->x : 0.0f;
    out_bb->y = layout ? layout->y : 0.0f;
    out_bb->w = static_cast<float>(w);
    out_bb->h = static_cast<float>(h);
  }
  if (out_fitted) *out_fitted = static_cast<int32_t>(len >= 0 ? len : static_cast<int32_t>(u8.size()));
  if (out_lines) *out_lines = 1;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreateMatrix(void** out_m) {
  if (!out_m) return 2;
  auto* m = new GpMatrixObj{};
  cairo_matrix_init_identity(&m->m);
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.matrices[id] = m;
  *out_m = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeleteMatrix(void* hM) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.matrices.find(h32(hM)); it != st.matrices.end()) { delete it->second; st.matrices.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreateRegion(void** out_r) {
  if (!out_r) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.regions[id] = new GpRegionObj{};
  *out_r = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeleteRegion(void* hR) {
  auto& st = state();
  std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.regions.find(h32(hR)); it != st.regions.end()) { delete it->second; st.regions.erase(it); }
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreateImageAttributes(void** out_a) {
  if (out_a) *out_a = to_h(0x00650001u);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_CreateMatrix2(float m11, float m12, float m21, float m22, float dx, float dy, void** out) {
  if (!out) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lk(st.mtx);
  auto* m = new GpMatrixObj{};
  cairo_matrix_init(&m->m, m11, m12, m21, m22, dx, dy);
  uint32_t id = st.next_id++;
  st.matrices[id] = m;
  *out = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_NewPrivateFontCollection(void** out) {
  if (!out) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lk(st.mtx);
  uint32_t id = st.next_id++;
  st.fcolls[id] = new GpFontCollectionObj{};
  *out = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_DeletePrivateFontCollection(void** pfc) {
  if (!pfc || !*pfc) return kGdipOk;
  auto& st = state(); std::lock_guard<std::mutex> lk(st.mtx);
  if (auto it = st.fcolls.find(h32(*pfc)); it != st.fcolls.end()) { delete it->second; st.fcolls.erase(it); }
  *pfc = nullptr;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp64_SetWorldTransform(void* hG, void* hMat) {
  auto& st = state(); std::lock_guard<std::mutex> lk(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto mit = st.matrices.find(h32(hMat));
  if (git != st.graphics.end() && mit != st.matrices.end()) cairo_set_matrix(git->second->cr, &mit->second->m);
  return kGdipOk;
}

} // namespace

void register_gdiplus_apis(Runtime& rt) {
  auto reg = [&](const char* name, auto fn) { rt.register_api("gdiplus.dll", name, fn); };
  reg("GdiplusStartup",                  &gp64_GdiplusStartup);
  reg("GdiplusShutdown",                 &gp64_GdiplusShutdown);
  reg("GdipAlloc",                       &gp64_GdipAlloc);
  reg("GdipFree",                        &gp64_GdipFree);
  reg("GdipCreateBitmapFromScan0",       &gp64_CreateBitmapFromScan0);
  reg("GdipDisposeImage",                &gp64_DisposeImage);
  reg("GdipCloneImage",                  &gp64_CloneImage);
  reg("GdipGetImageWidth",               &gp64_GetImageWidth);
  reg("GdipGetImageHeight",              &gp64_GetImageHeight);
  rt.register_api_both<&gp64_GetImageDimension>("gdiplus.dll",        "GdipGetImageDimension");
  reg("GdipGetImagePixelFormat",         &gp64_GetImagePixelFormat);
  reg("GdipBitmapGetPixel",              &gp64_BitmapGetPixel);
  reg("GdipBitmapSetPixel",              &gp64_BitmapSetPixel);
  reg("GdipBitmapLockBits",              &gp64_BitmapLockBits);
  reg("GdipBitmapUnlockBits",            &gp64_BitmapUnlockBits);
  reg("GdipGetImageGraphicsContext",     &gp64_GetImageGraphicsContext);
  reg("GdipCreateFromHDC",               &gp64_CreateFromHDC);
  reg("GdipDeleteGraphics",              &gp64_DeleteGraphics);
  reg("GdipGraphicsClear",               &gp64_GraphicsClear);
  rt.register_api_both<&gp64_Ok2>("gdiplus.dll",                      "GdipFlush");
  reg("GdipSetSmoothingMode",            &gp64_Ok2);
  rt.register_api_both<&gp64_Ok2>("gdiplus.dll",                      "GdipSetPixelOffsetMode");
  rt.register_api_both<&gp64_Ok2>("gdiplus.dll",                      "GdipSetCompositingQuality");
  reg("GdipSetInterpolationMode",        &gp64_SetInterpolationMode);
  reg("GdipSetTextRenderingHint",        &gp64_SetTextRenderingHint);
  reg("GdipSetCompositingMode",          &gp64_SetCompositingMode);
  reg("GdipResetWorldTransform",         &gp64_ResetWorldTransform);
  rt.register_api_both<&gp64_TranslateWorldTransform>("gdiplus.dll",  "GdipTranslateWorldTransform");
  rt.register_api_both<&gp64_ScaleWorldTransform>("gdiplus.dll",      "GdipScaleWorldTransform");
  rt.register_api_both<&gp64_RotateWorldTransform>("gdiplus.dll",     "GdipRotateWorldTransform");
  rt.register_api_both<&gp64_SetWorldTransform>("gdiplus.dll",        "GdipSetWorldTransform");
  rt.register_api_both<&gp64_SaveGraphics>("gdiplus.dll",             "GdipSaveGraphics");
  rt.register_api_both<&gp64_RestoreGraphics>("gdiplus.dll",          "GdipRestoreGraphics");
  rt.register_api_both<&gp64_ResetClip>("gdiplus.dll",                "GdipResetClip");
  rt.register_api_both<&gp64_SetClipRect>("gdiplus.dll",              "GdipSetClipRect");
  rt.register_api_both<&gp64_SetClipRectI>("gdiplus.dll",             "GdipSetClipRectI");
  reg("GdipCreateSolidFill",             &gp64_CreateSolidFill);
  rt.register_api_both<&gp64_SetSolidFillColor>("gdiplus.dll",        "GdipSetSolidFillColor");
  rt.register_api_both<&gp64_GetSolidFillColor>("gdiplus.dll",        "GdipGetSolidFillColor");
  reg("GdipDeleteBrush",                 &gp64_DeleteBrush);
  reg("GdipCreatePen1",                  &gp64_CreatePen1);
  reg("GdipCreatePen2",                  &gp64_CreatePen2);
  rt.register_api_both<&gp64_SetPenColor>("gdiplus.dll",              "GdipSetPenColor");
  reg("GdipSetPenWidth",                 &gp64_SetPenWidth);
  reg("GdipSetPenLineJoin",              &gp64_SetPenLineJoin);
  reg("GdipDeletePen",                   &gp64_DeletePen);
  reg("GdipDrawLine",                    &gp64_DrawLine);
  reg("GdipDrawLineI",                   &gp64_DrawLineI);
  reg("GdipDrawRectangle",               &gp64_DrawRectangle);
  reg("GdipDrawRectangleI",              &gp64_DrawRectangleI);
  reg("GdipFillRectangle",               &gp64_FillRectangle);
  reg("GdipFillRectangleI",              &gp64_FillRectangleI);
  reg("GdipDrawEllipse",                 &gp64_DrawEllipse);
  rt.register_api_both<&gp64_DrawEllipseI>("gdiplus.dll",             "GdipDrawEllipseI");
  reg("GdipFillEllipse",                 &gp64_FillEllipse);
  rt.register_api_both<&gp64_FillEllipseI>("gdiplus.dll",             "GdipFillEllipseI");
  rt.register_api_both<&gp64_DrawImage>("gdiplus.dll",                "GdipDrawImage");
  reg("GdipDrawImageI",                  &gp64_DrawImageI);
  reg("GdipDrawImageRect",               &gp64_DrawImageRect);
  reg("GdipDrawImageRectI",              &gp64_DrawImageRectI);
  reg("GdipDrawImageRectRect",           &gp64_DrawImageRectRect);
  rt.register_api_both<&gp64_DrawImageRectRectI>("gdiplus.dll",       "GdipDrawImageRectRectI");
  reg("GdipCreatePath",                  &gp64_CreatePath);
  reg("GdipDeletePath",                  &gp64_DeletePath);
  rt.register_api_both<&gp64_ResetPath>("gdiplus.dll",                "GdipResetPath");
  reg("GdipClosePathFigure",             &gp64_ClosePathFigure);
  reg("GdipAddPathLine",                 &gp64_AddPathLine);
  reg("GdipAddPathRectangle",            &gp64_AddPathRectangle);
  reg("GdipAddPathEllipse",              &gp64_AddPathEllipse);
  reg("GdipDrawPath",                    &gp64_DrawPath);
  reg("GdipFillPath",                    &gp64_FillPath);
  reg("GdipCreateFontFamilyFromName",    &gp64_CreateFontFamilyFromName);
  reg("GdipDeleteFontFamily",            &gp64_DeleteFontFamily);
  reg("GdipCreateFont",                  &gp64_CreateFont);
  reg("GdipDeleteFont",                  &gp64_DeleteFont);
  reg("GdipCreateStringFormat",          &gp64_CreateStringFormat);
  reg("GdipDeleteStringFormat",          &gp64_DeleteStringFormat);
  reg("GdipSetStringFormatAlign",        &gp64_SetStringFormatAlign);
  rt.register_api_both<&gp64_SetStringFormatLineAlign>("gdiplus.dll", "GdipSetStringFormatLineAlign");
  reg("GdipDrawString",                  &gp64_DrawString);
  reg("GdipMeasureString",               &gp64_MeasureString);
  reg("GdipCreateMatrix",                &gp64_CreateMatrix);
  rt.register_api_both<&gp64_CreateMatrix2>("gdiplus.dll",            "GdipCreateMatrix2");
  reg("GdipDeleteMatrix",                &gp64_DeleteMatrix);
  reg("GdipCreateRegion",                &gp64_CreateRegion);
  reg("GdipDeleteRegion",                &gp64_DeleteRegion);
  rt.register_api_both<&gp64_NewPrivateFontCollection>("gdiplus.dll",    "GdipNewPrivateFontCollection");
  rt.register_api_both<&gp64_DeletePrivateFontCollection>("gdiplus.dll", "GdipDeletePrivateFontCollection");
  rt.register_api_both<&gp64_CreateImageAttributes>("gdiplus.dll",       "GdipCreateImageAttributes");
  rt.register_api_both<&gp64_Ok1>("gdiplus.dll",                         "GdipDisposeImageAttributes");
  rt.register_api_both<&gp64_Ok6>("gdiplus.dll",                         "GdipSetImageAttributesColorMatrix");

  gp::register_gdiplus_paths(rt);
  gp::register_gdiplus_brushes(rt);
  gp::register_gdiplus_text_img(rt);
}

} // namespace urn::win32
