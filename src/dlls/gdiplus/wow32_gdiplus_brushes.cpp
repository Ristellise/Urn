#include "dlls/gdiplus/wow32_gdiplus_internal.hpp"

namespace urn::win32::gp {

namespace {

struct PointF { float x, y; };
struct RectF  { float x, y, w, h; };

uint32_t gp_ok(const uint32_t*, cpu::Guest32Regs*) { return kGdipOk; }

// ---------------------------------------------------------------------------
// Brushes & Gradients (24 functions)
// ---------------------------------------------------------------------------
uint32_t gp_CloneBrush(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(a[0]);
  if (it == st.brushes.end() || !a[1]) return 2;
  uint32_t id = st.next_id++;
  st.brushes[id] = new GpBrushObj(*it->second);
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_CreateHatchBrush(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::Hatch; b->argb = a[1]; b->argb2 = a[2];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[3])) = id;
  return kGdipOk;
}

uint32_t gp_CreateTexture(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::Texture; b->tex_image_id = a[0]; b->wrap_mode = a[1];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_CreateTexture2(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::Texture; b->tex_image_id = a[0]; b->wrap_mode = a[1];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[6])) = id;
  return kGdipOk;
}

uint32_t gp_CreateLineBrush(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[5]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::LinearGrad;
  if (a[0]) { auto* p = static_cast<const PointF*>(p32(a[0])); b->x1 = p->x; b->y1 = p->y; }
  if (a[1]) { auto* p = static_cast<const PointF*>(p32(a[1])); b->x2 = p->x; b->y2 = p->y; }
  b->argb = a[2]; b->argb2 = a[3]; b->wrap_mode = a[4];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[5])) = id;
  return kGdipOk;
}

uint32_t gp_CreateLineBrushFromRect(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[5]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::LinearGrad;
  if (a[0]) {
    auto* r = static_cast<const RectF*>(p32(a[0]));
    b->x1 = r->x; b->y1 = r->y;
    if (a[3] == 1 /*Vertical*/) { b->x2 = r->x; b->y2 = r->y + r->h; }
    else { b->x2 = r->x + r->w; b->y2 = r->y; }
  }
  b->argb = a[1]; b->argb2 = a[2]; b->wrap_mode = a[4];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[5])) = id;
  return kGdipOk;
}

uint32_t gp_CreateLineBrushFromRectWithAngle(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::LinearGrad;
  if (a[0]) {
    auto* r = static_cast<const RectF*>(p32(a[0]));
    double rad = f32(a[3]) * 3.14159265358979323846 / 180.0;
    b->x1 = r->x; b->y1 = r->y;
    b->x2 = r->x + static_cast<float>(std::cos(rad) * r->w);
    b->y2 = r->y + static_cast<float>(std::sin(rad) * r->h);
  }
  b->argb = a[1]; b->argb2 = a[2]; b->wrap_mode = a[5];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[6])) = id;
  return kGdipOk;
}

uint32_t gp_SetLinePresetBlend(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(a[0]);
  if (it == st.brushes.end() || !a[1] || !a[2]) return 2;
  auto* cols = static_cast<const uint32_t*>(p32(a[1]));
  auto* pos  = static_cast<const float*>(p32(a[2]));
  int32_t n = static_cast<int32_t>(a[3]);
  it->second->stops.clear();
  for (int32_t i = 0; i < n; ++i) it->second->stops.emplace_back(pos[i], cols[i]);
  return kGdipOk;
}

uint32_t gp_SetLineWrapMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.brushes.find(a[0]); it != st.brushes.end()) it->second->wrap_mode = a[1];
  return kGdipOk;
}

uint32_t gp_CreatePathGradient(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->kind = BrushKind::RadialGrad;
  b->wrap_mode = a[2];
  if (a[0] && static_cast<int32_t>(a[1]) > 0) {
    auto* pts = static_cast<const PointF*>(p32(a[0]));
    int32_t n = static_cast<int32_t>(a[1]);
    float sx = 0, sy = 0;
    for (int32_t i = 0; i < n; ++i) { b->path_pts.emplace_back(pts[i].x, pts[i].y); sx += pts[i].x; sy += pts[i].y; }
    b->cx = sx / n; b->cy = sy / n;
    float mr = 1.0f;
    for (int32_t i = 0; i < n; ++i) mr = std::max(mr, std::hypot(pts[i].x - b->cx, pts[i].y - b->cy));
    b->radius = mr;
  }
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[3])) = id;
  return kGdipOk;
}

uint32_t gp_GetPathGradientPointCount(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(a[0]);
  if (it == st.brushes.end() || !a[1]) return 2;
  *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>(it->second->path_pts.size());
  return kGdipOk;
}

uint32_t gp_SetPathGradientCenterColor(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.brushes.find(a[0]); it != st.brushes.end()) it->second->argb = a[1];
  return kGdipOk;
}

uint32_t gp_SetPathGradientCenterPoint(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(a[0]);
  if (it != st.brushes.end() && a[1]) {
    auto* pt = static_cast<const PointF*>(p32(a[1]));
    it->second->cx = pt->x; it->second->cy = pt->y;
  }
  return kGdipOk;
}

uint32_t gp_SetPathGradientSurroundColors(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.brushes.find(a[0]);
  if (it != st.brushes.end() && a[1]) it->second->argb2 = *static_cast<const uint32_t*>(p32(a[1]));
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// Pens & Line Caps (18 functions)
// ---------------------------------------------------------------------------
uint32_t gp_CreatePen2(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* p = new GpPenObj{};
  p->brush_id = a[0]; p->width = f32(a[1]);
  if (auto it = st.brushes.find(a[0]); it != st.brushes.end()) p->argb = it->second->argb;
  uint32_t id = st.next_id++;
  st.pens[id] = p;
  *static_cast<uint32_t*>(p32(a[3])) = id;
  return kGdipOk;
}

uint32_t gp_ClonePen(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.pens.find(a[0]);
  if (it == st.pens.end() || !a[1]) return 2;
  uint32_t id = st.next_id++;
  st.pens[id] = new GpPenObj(*it->second);
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_SetPenWidth(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->width = f32(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenLineJoin(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->line_join = static_cast<int32_t>(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenMiterLimit(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->miter_limit = f32(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenStartCap(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->start_cap = static_cast<int32_t>(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenEndCap(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->end_cap = static_cast<int32_t>(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenDashStyle(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->dash_style = static_cast<int32_t>(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenDashOffset(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) it->second->dash_offset = f32(a[1]);
  return kGdipOk;
}
uint32_t gp_SetPenDashArray(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.pens.find(a[0]);
  if (it != st.pens.end() && a[1] && static_cast<int32_t>(a[2]) > 0) {
    auto* d = static_cast<const float*>(p32(a[1]));
    it->second->dashes.assign(d, d + a[2]);
  }
  return kGdipOk;
}
uint32_t gp_CreateAdjustableArrowCap(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 2;
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.caps[id] = new GpCustomCapObj{f32(a[1]), f32(a[0]), 0.0f, a[2] != 0};
  *static_cast<uint32_t*>(p32(a[3])) = id;
  return kGdipOk;
}
uint32_t gp_SetAdjustableArrowCapMiddleInset(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.caps.find(a[0]); it != st.caps.end()) it->second->inset = f32(a[1]);
  return kGdipOk;
}
uint32_t gp_DeleteCustomLineCap(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state(); std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.caps.find(a[0]); it != st.caps.end()) { delete it->second; st.caps.erase(it); }
  return kGdipOk;
}

} // namespace

void register_gdiplus_brushes() {
  // Brushes & Gradients (24)
  reg32_custom("gdiplus.dll", "GdipCloneBrush",                               2, gp_CloneBrush);
  reg32_custom("gdiplus.dll", "GdipCreateHatchBrush",                         4, gp_CreateHatchBrush);
  reg32_custom("gdiplus.dll", "GdipCreateTexture",                            3, gp_CreateTexture);
  reg32_custom("gdiplus.dll", "GdipCreateTexture2",                           7, gp_CreateTexture2);
  reg32_custom("gdiplus.dll", "GdipCreateLineBrush",                          6, gp_CreateLineBrush);
  reg32_custom("gdiplus.dll", "GdipCreateLineBrushFromRect",                  6, gp_CreateLineBrushFromRect);
  reg32_custom("gdiplus.dll", "GdipCreateLineBrushFromRectWithAngle",         7, gp_CreateLineBrushFromRectWithAngle);
  reg32_custom("gdiplus.dll", "GdipSetLineBlend",                             4, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetLineLinearBlend",                       3, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetLinePresetBlend",                       4, gp_SetLinePresetBlend);
  reg32_custom("gdiplus.dll", "GdipSetLineSigmaBlend",                        3, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetLineWrapMode",                          2, gp_SetLineWrapMode);
  reg32_custom("gdiplus.dll", "GdipSetLineGammaCorrection",                   2, gp_ok);
  reg32_custom("gdiplus.dll", "GdipCreatePathGradient",                       4, gp_CreatePathGradient);
  reg32_custom("gdiplus.dll", "GdipGetPathGradientPointCount",                2, gp_GetPathGradientPointCount);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientCenterColor",               2, gp_SetPathGradientCenterColor);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientCenterPoint",               2, gp_SetPathGradientCenterPoint);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientSurroundColorsWithCount",   3, gp_SetPathGradientSurroundColors);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientBlend",                     4, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientLinearBlend",               3, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientPresetBlend",               4, gp_SetLinePresetBlend);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientSigmaBlend",                3, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientFocusScales",               3, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPathGradientGammaCorrection",           2, gp_ok);

  // Pens & Line Caps (18)
  reg32_custom("gdiplus.dll", "GdipCreatePen2",                               4, gp_CreatePen2);
  reg32_custom("gdiplus.dll", "GdipClonePen",                                 2, gp_ClonePen);
  reg32_custom("gdiplus.dll", "GdipSetPenWidth",                              2, gp_SetPenWidth);
  reg32_custom("gdiplus.dll", "GdipSetPenMode",                               2, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPenLineJoin",                           2, gp_SetPenLineJoin);
  reg32_custom("gdiplus.dll", "GdipSetPenMiterLimit",                         2, gp_SetPenMiterLimit);
  reg32_custom("gdiplus.dll", "GdipSetPenStartCap",                           2, gp_SetPenStartCap);
  reg32_custom("gdiplus.dll", "GdipSetPenEndCap",                             2, gp_SetPenEndCap);
  reg32_custom("gdiplus.dll", "GdipSetPenDashStyle",                          2, gp_SetPenDashStyle);
  reg32_custom("gdiplus.dll", "GdipSetPenDashOffset",                         2, gp_SetPenDashOffset);
  reg32_custom("gdiplus.dll", "GdipSetPenDashArray",                          3, gp_SetPenDashArray);
  reg32_custom("gdiplus.dll", "GdipSetPenDashCap197819",                      2, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPenCompoundArray",                      3, gp_ok);
  reg32_custom("gdiplus.dll", "GdipCreateAdjustableArrowCap",                 4, gp_CreateAdjustableArrowCap);
  reg32_custom("gdiplus.dll", "GdipSetAdjustableArrowCapMiddleInset",         2, gp_SetAdjustableArrowCapMiddleInset);
  reg32_custom("gdiplus.dll", "GdipSetPenCustomStartCap",                     2, gp_ok);
  reg32_custom("gdiplus.dll", "GdipSetPenCustomEndCap",                       2, gp_ok);
  reg32_custom("gdiplus.dll", "GdipDeleteCustomLineCap",                      1, gp_DeleteCustomLineCap);
}

} // namespace urn::win32::gp
