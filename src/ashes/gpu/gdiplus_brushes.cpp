#include "ashes/gpu/gdiplus_internal.hpp"

#include <algorithm>
#include <cmath>

namespace urn::win32::gp {

namespace {

struct PointF { float x, y; };
struct RectF  { float x, y, w, h; };

URN_MS_ABI uint32_t gp_ok2(void*, uint32_t) { return kGdipOk; }
URN_MS_ABI uint32_t gp_ok2p(void*, void*) { return kGdipOk; }
URN_MS_ABI uint32_t gp_ok3f(void*, float, float) { return kGdipOk; }
URN_MS_ABI uint32_t gp_ok3p(void*, void*, int32_t) { return kGdipOk; }
URN_MS_ABI uint32_t gp_ok4p(void*, void*, void*, int32_t) { return kGdipOk; }

// ---------------------------------------------------------------------------
// Brushes & Gradients (24 functions) — native 64-bit + auto-marshaled 32-bit
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_CloneBrush(void* hBrush, void** out) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(h32(hBrush));
  if (it == st.brushes.end() || !out) return 2;
  uint32_t id = st.next_id++;
  st.brushes[id] = new GpBrushObj(*it->second);
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateHatchBrush(int32_t /*style*/, uint32_t fg, uint32_t bg, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::Hatch; b->argb = fg; b->argb2 = bg;
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateTexture(void* hImg, uint32_t wrap, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::Texture; b->tex_image_id = h32(hImg); b->wrap_mode = wrap;
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateTexture2(void* hImg, uint32_t wrap, float /*x*/, float /*y*/,
                                      float /*w*/, float /*h*/, void** out) {
  return gp_CreateTexture(hImg, wrap, out);
}

URN_MS_ABI uint32_t gp_CreateLineBrush(const PointF* p1, const PointF* p2,
                                       uint32_t c1, uint32_t c2, uint32_t wrap, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::LinearGrad;
  if (p1) { b->x1 = p1->x; b->y1 = p1->y; }
  if (p2) { b->x2 = p2->x; b->y2 = p2->y; }
  b->argb = c1; b->argb2 = c2; b->wrap_mode = wrap;
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateLineBrushFromRect(const RectF* r, uint32_t c1, uint32_t c2,
                                               uint32_t mode, uint32_t wrap, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::LinearGrad;
  if (r) {
    b->x1 = r->x; b->y1 = r->y;
    if (mode == 1 /*Vertical*/) { b->x2 = r->x; b->y2 = r->y + r->h; }
    else { b->x2 = r->x + r->w; b->y2 = r->y; }
  }
  b->argb = c1; b->argb2 = c2; b->wrap_mode = wrap;
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreateLineBrushFromRectWithAngle(const RectF* r, uint32_t c1, uint32_t c2,
                                                        float angle, BOOL /*isAngleScalable*/,
                                                        uint32_t wrap, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::LinearGrad;
  if (r) {
    double rad = angle * 3.14159265358979323846 / 180.0;
    b->x1 = r->x; b->y1 = r->y;
    b->x2 = r->x + static_cast<float>(std::cos(rad) * r->w);
    b->y2 = r->y + static_cast<float>(std::sin(rad) * r->h);
  }
  b->argb = c1; b->argb2 = c2; b->wrap_mode = wrap;
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetLinePresetBlend(void* hBrush, const uint32_t* cols, const float* pos, int32_t n) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(h32(hBrush));
  if (it == st.brushes.end() || !cols || !pos) return 2;
  it->second->stops.clear();
  for (int32_t i = 0; i < n; ++i) it->second->stops.emplace_back(pos[i], cols[i]);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetLineWrapMode(void* hBrush, uint32_t wrap) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.brushes.find(h32(hBrush)); it != st.brushes.end()) it->second->wrap_mode = wrap;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_CreatePathGradient(const PointF* pts, int32_t n, uint32_t wrap, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::RadialGrad;
  b->wrap_mode = wrap;
  if (pts && n > 0) {
    float sx = 0, sy = 0;
    for (int32_t i = 0; i < n; ++i) { b->path_pts.emplace_back(pts[i].x, pts[i].y); sx += pts[i].x; sy += pts[i].y; }
    b->cx = sx / n; b->cy = sy / n;
    float mr = 1.0f;
    for (int32_t i = 0; i < n; ++i) mr = std::max(mr, std::hypot(pts[i].x - b->cx, pts[i].y - b->cy));
    b->radius = mr;
  }
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetPathGradientPointCount(void* hBrush, int32_t* out_cnt) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(h32(hBrush));
  if (it == st.brushes.end() || !out_cnt) return 2;
  *out_cnt = static_cast<int32_t>(it->second->path_pts.size());
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetPathGradientCenterColor(void* hBrush, uint32_t argb) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.brushes.find(h32(hBrush)); it != st.brushes.end()) it->second->argb = argb;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetPathGradientCenterPoint(void* hBrush, const PointF* pt) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(h32(hBrush));
  if (it != st.brushes.end() && pt) {
    it->second->cx = pt->x; it->second->cy = pt->y;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetPathGradientSurroundColors(void* hBrush, const uint32_t* cols, int32_t* /*count*/) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(h32(hBrush));
  if (it != st.brushes.end() && cols) it->second->argb2 = cols[0];
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// Pens & Line Caps (18 functions)
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_CreatePen2(void* hBrush, float width, int32_t /*unit*/, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* p = new GpPenObj{};
  p->brush_id = h32(hBrush); p->width = width;
  if (auto it = st.brushes.find(p->brush_id); it != st.brushes.end()) p->argb = it->second->argb;
  uint32_t id = st.next_id++;
  st.pens[id] = p;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_ClonePen(void* hPen, void** out) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.pens.find(h32(hPen));
  if (it == st.pens.end() || !out) return 2;
  uint32_t id = st.next_id++;
  st.pens[id] = new GpPenObj(*it->second);
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetPenWidth(void* hPen, float w) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->width = w;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenLineJoin(void* hPen, int32_t j) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->line_join = j;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenMiterLimit(void* hPen, float lim) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->miter_limit = lim;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenStartCap(void* hPen, int32_t c) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->start_cap = c;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenEndCap(void* hPen, int32_t c) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->end_cap = c;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenDashStyle(void* hPen, int32_t s) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->dash_style = s;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenDashOffset(void* hPen, float off) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(h32(hPen)); it != st.pens.end()) it->second->dash_offset = off;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetPenDashArray(void* hPen, const float* d, int32_t n) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.pens.find(h32(hPen));
  if (it != st.pens.end() && d && n > 0) it->second->dashes.assign(d, d + n);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_CreateAdjustableArrowCap(float height, float width, BOOL isFilled, void** out) {
  if (!out) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.caps[id] = new GpCustomCapObj{width, height, 0.0f, isFilled != 0};
  *out = to_h(id);
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_SetAdjustableArrowCapMiddleInset(void* hCap, float inset) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.caps.find(h32(hCap)); it != st.caps.end()) it->second->inset = inset;
  return kGdipOk;
}
URN_MS_ABI uint32_t gp_DeleteCustomLineCap(void* hCap) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.caps.find(h32(hCap)); it != st.caps.end()) { delete it->second; st.caps.erase(it); }
  return kGdipOk;
}

} // namespace

void register_gdiplus_brushes(Runtime& rt) {
  // Brushes & Gradients (24)
  rt.register_api_both<&gp_CloneBrush>("gdiplus.dll",                          "GdipCloneBrush");
  rt.register_api_both<&gp_CreateHatchBrush>("gdiplus.dll",                    "GdipCreateHatchBrush");
  rt.register_api_both<&gp_CreateTexture>("gdiplus.dll",                       "GdipCreateTexture");
  rt.register_api_both<&gp_CreateTexture2>("gdiplus.dll",                      "GdipCreateTexture2");
  rt.register_api_both<&gp_CreateLineBrush>("gdiplus.dll",                     "GdipCreateLineBrush");
  rt.register_api_both<&gp_CreateLineBrushFromRect>("gdiplus.dll",             "GdipCreateLineBrushFromRect");
  rt.register_api_both<&gp_CreateLineBrushFromRectWithAngle>("gdiplus.dll",    "GdipCreateLineBrushFromRectWithAngle");
  rt.register_api_both<&gp_ok4p>("gdiplus.dll",                                "GdipSetLineBlend");
  rt.register_api_both<&gp_ok3f>("gdiplus.dll",                                "GdipSetLineLinearBlend");
  rt.register_api_both<&gp_SetLinePresetBlend>("gdiplus.dll",                  "GdipSetLinePresetBlend");
  rt.register_api_both<&gp_ok3f>("gdiplus.dll",                                "GdipSetLineSigmaBlend");
  rt.register_api_both<&gp_SetLineWrapMode>("gdiplus.dll",                     "GdipSetLineWrapMode");
  rt.register_api_both<&gp_ok2>("gdiplus.dll",                                 "GdipSetLineGammaCorrection");
  rt.register_api_both<&gp_CreatePathGradient>("gdiplus.dll",                  "GdipCreatePathGradient");
  rt.register_api_both<&gp_GetPathGradientPointCount>("gdiplus.dll",           "GdipGetPathGradientPointCount");
  rt.register_api_both<&gp_SetPathGradientCenterColor>("gdiplus.dll",          "GdipSetPathGradientCenterColor");
  rt.register_api_both<&gp_SetPathGradientCenterPoint>("gdiplus.dll",          "GdipSetPathGradientCenterPoint");
  rt.register_api_both<&gp_SetPathGradientSurroundColors>("gdiplus.dll",       "GdipSetPathGradientSurroundColorsWithCount");
  rt.register_api_both<&gp_ok4p>("gdiplus.dll",                                "GdipSetPathGradientBlend");
  rt.register_api_both<&gp_ok3f>("gdiplus.dll",                                "GdipSetPathGradientLinearBlend");
  rt.register_api_both<&gp_SetLinePresetBlend>("gdiplus.dll",                  "GdipSetPathGradientPresetBlend");
  rt.register_api_both<&gp_ok3f>("gdiplus.dll",                                "GdipSetPathGradientSigmaBlend");
  rt.register_api_both<&gp_ok3f>("gdiplus.dll",                                "GdipSetPathGradientFocusScales");
  rt.register_api_both<&gp_ok2>("gdiplus.dll",                                 "GdipSetPathGradientGammaCorrection");

  // Pens & Line Caps (18)
  rt.register_api_both<&gp_CreatePen2>("gdiplus.dll",                          "GdipCreatePen2");
  rt.register_api_both<&gp_ClonePen>("gdiplus.dll",                            "GdipClonePen");
  rt.register_api_both<&gp_SetPenWidth>("gdiplus.dll",                         "GdipSetPenWidth");
  rt.register_api_both<&gp_ok2>("gdiplus.dll",                                 "GdipSetPenMode");
  rt.register_api_both<&gp_SetPenLineJoin>("gdiplus.dll",                      "GdipSetPenLineJoin");
  rt.register_api_both<&gp_SetPenMiterLimit>("gdiplus.dll",                    "GdipSetPenMiterLimit");
  rt.register_api_both<&gp_SetPenStartCap>("gdiplus.dll",                      "GdipSetPenStartCap");
  rt.register_api_both<&gp_SetPenEndCap>("gdiplus.dll",                        "GdipSetPenEndCap");
  rt.register_api_both<&gp_SetPenDashStyle>("gdiplus.dll",                     "GdipSetPenDashStyle");
  rt.register_api_both<&gp_SetPenDashOffset>("gdiplus.dll",                    "GdipSetPenDashOffset");
  rt.register_api_both<&gp_SetPenDashArray>("gdiplus.dll",                     "GdipSetPenDashArray");
  rt.register_api_both<&gp_ok2>("gdiplus.dll",                                 "GdipSetPenDashCap197819");
  rt.register_api_both<&gp_ok3p>("gdiplus.dll",                                "GdipSetPenCompoundArray");
  rt.register_api_both<&gp_CreateAdjustableArrowCap>("gdiplus.dll",            "GdipCreateAdjustableArrowCap");
  rt.register_api_both<&gp_SetAdjustableArrowCapMiddleInset>("gdiplus.dll",    "GdipSetAdjustableArrowCapMiddleInset");
  rt.register_api_both<&gp_ok2p>("gdiplus.dll",                                "GdipSetPenCustomStartCap");
  rt.register_api_both<&gp_ok2p>("gdiplus.dll",                                "GdipSetPenCustomEndCap");
  rt.register_api_both<&gp_DeleteCustomLineCap>("gdiplus.dll",                 "GdipDeleteCustomLineCap");
}

} // namespace urn::win32::gp
