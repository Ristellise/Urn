#include "ashes/gpu/gdiplus_internal.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cmath>

namespace urn::win32::gp {

namespace {

struct PointF { float x, y; };
struct RectF  { float x, y, w, h; };

void mul_order(cairo_matrix_t* dst, const cairo_matrix_t* op, uint32_t order) {
  cairo_matrix_t res{};
  if (order == 0 /*MatrixOrderPrepend*/) cairo_matrix_multiply(&res, op, dst);
  else cairo_matrix_multiply(&res, dst, op);
  *dst = res;
}

// ---------------------------------------------------------------------------
// Matrix & World Transform (15 functions) — native 64-bit + auto-marshaled 32-bit
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_CreateMatrix3(const RectF* r, const PointF* pt, void** out) {
  if (!out) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* m = new GpMatrixObj{};
  cairo_matrix_init_identity(&m->m);
  if (r && pt && r->w != 0.0f && r->h != 0.0f) {
    double m11 = (pt[1].x - pt[0].x) / r->w;
    double m12 = (pt[1].y - pt[0].y) / r->w;
    double m21 = (pt[2].x - pt[0].x) / r->h;
    double m22 = (pt[2].y - pt[0].y) / r->h;
    double dx = pt[0].x - r->x * m11 - r->y * m21;
    double dy = pt[0].y - r->x * m12 - r->y * m22;
    cairo_matrix_init(&m->m, m11, m12, m21, m22, dx, dy);
  }
  uint32_t id = st.next_id++;
  st.matrices[id] = m;
  *out = to_h(id);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetMatrixElements(void* hMat, float* out) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end() || !out) return 2;
  const auto& m = it->second->m;
  out[0] = static_cast<float>(m.xx); out[1] = static_cast<float>(m.yx);
  out[2] = static_cast<float>(m.xy); out[3] = static_cast<float>(m.yy);
  out[4] = static_cast<float>(m.x0); out[5] = static_cast<float>(m.y0);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_SetMatrixElements(void* hMat, float m11, float m12, float m21, float m22, float dx, float dy) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end()) return 2;
  cairo_matrix_init(&it->second->m, m11, m12, m21, m22, dx, dy);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_MultiplyMatrix(void* hM1, void* hM2, uint32_t order) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto i1 = st.matrices.find(h32(hM1)), i2 = st.matrices.find(h32(hM2));
  if (i1 == st.matrices.end() || i2 == st.matrices.end()) return 2;
  mul_order(&i1->second->m, &i2->second->m, order);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_TranslateMatrix(void* hMat, float ox, float oy, uint32_t order) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init_translate(&op, ox, oy);
  mul_order(&it->second->m, &op, order);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_ScaleMatrix(void* hMat, float sx, float sy, uint32_t order) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init_scale(&op, sx, sy);
  mul_order(&it->second->m, &op, order);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_RotateMatrix(void* hMat, float angle, uint32_t order) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init_rotate(&op, angle * 3.14159265358979323846 / 180.0);
  mul_order(&it->second->m, &op, order);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_ShearMatrix(void* hMat, float sx, float sy, uint32_t order) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init(&op, 1.0, sy, sx, 1.0, 0.0, 0.0);
  mul_order(&it->second->m, &op, order);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_InvertMatrix(void* hMat) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end()) return 2;
  return (cairo_matrix_invert(&it->second->m) == CAIRO_STATUS_SUCCESS) ? kGdipOk : 2;
}

URN_MS_ABI uint32_t gp_IsMatrixInvertible(void* hMat, BOOL* out) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end() || !out) return 2;
  cairo_matrix_t tmp = it->second->m;
  *out = (cairo_matrix_invert(&tmp) == CAIRO_STATUS_SUCCESS) ? 1 : 0;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_IsMatrixIdentity(void* hMat, BOOL* out) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end() || !out) return 2;
  const auto& m = it->second->m;
  bool id = (std::fabs(m.xx - 1.0) < 1e-6 && std::fabs(m.yy - 1.0) < 1e-6 &&
             std::fabs(m.xy) < 1e-6 && std::fabs(m.yx) < 1e-6 &&
             std::fabs(m.x0) < 1e-6 && std::fabs(m.y0) < 1e-6);
  *out = id ? 1 : 0;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_IsMatrixEqual(void* hM1, void* hM2, BOOL* out) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto i1 = st.matrices.find(h32(hM1)), i2 = st.matrices.find(h32(hM2));
  if (i1 == st.matrices.end() || i2 == st.matrices.end() || !out) return 2;
  const auto &m1 = i1->second->m, &m2 = i2->second->m;
  bool eq = (std::fabs(m1.xx - m2.xx) < 1e-6 && std::fabs(m1.yx - m2.yx) < 1e-6 &&
             std::fabs(m1.xy - m2.xy) < 1e-6 && std::fabs(m1.yy - m2.yy) < 1e-6 &&
             std::fabs(m1.x0 - m2.x0) < 1e-6 && std::fabs(m1.y0 - m2.y0) < 1e-6);
  *out = eq ? 1 : 0;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_TransformMatrixPoints(void* hMat, PointF* pts, int32_t n) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(h32(hMat));
  if (it == st.matrices.end() || !pts) return 2;
  for (int32_t i = 0; i < n; ++i) {
    double x = pts[i].x, y = pts[i].y;
    cairo_matrix_transform_point(&it->second->m, &x, &y);
    pts[i].x = static_cast<float>(x); pts[i].y = static_cast<float>(y);
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_MultiplyWorldTransform(void* hG, void* hMat, uint32_t order) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto mit = st.matrices.find(h32(hMat));
  if (git == st.graphics.end() || mit == st.matrices.end()) return 2;
  cairo_matrix_t cur{};
  cairo_get_matrix(git->second->cr, &cur);
  mul_order(&cur, &mit->second->m, order);
  cairo_set_matrix(git->second->cr, &cur);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_ResetWorldTransform(void* hG) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  if (git == st.graphics.end()) return 2;
  cairo_identity_matrix(git->second->cr);
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// GraphicsPath & DrawPath / FillPath (22 functions)
// ---------------------------------------------------------------------------
URN_MS_ABI uint32_t gp_StartPathFigure(void* hPath) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(h32(hPath)); it != st.paths.end()) it->second->has_cur = false;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_ClosePathFigure(void* hPath) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(h32(hPath)); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{3, 0, 0, 0, 0, 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathLine(void* hPath, float x1, float y1, float x2, float y2) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end()) return 2;
  if (!it->second->has_cur) it->second->cmds.push_back(GpPathCmd{0, x1, y1, 0, 0, 0, 0});
  else it->second->cmds.push_back(GpPathCmd{1, x1, y1, 0, 0, 0, 0});
  it->second->cmds.push_back(GpPathCmd{1, x2, y2, 0, 0, 0, 0});
  it->second->has_cur = true;
  return kGdipOk;
}

uint32_t add_path_points(void* hPath, const PointF* pts, int32_t n, bool close_fig) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end() || !pts) return 2;
  for (int32_t i = 0; i < n; ++i) {
    uint8_t k = (i == 0 && !it->second->has_cur) ? 0 : 1;
    it->second->cmds.push_back(GpPathCmd{k, pts[i].x, pts[i].y, 0, 0, 0, 0});
    it->second->has_cur = true;
  }
  if (close_fig && n > 0) {
    it->second->cmds.push_back(GpPathCmd{3, 0, 0, 0, 0, 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathLine2(void* hP, const PointF* pts, int32_t n) { return add_path_points(hP, pts, n, false); }
URN_MS_ABI uint32_t gp_AddPathPolygon(void* hP, const PointF* pts, int32_t n) { return add_path_points(hP, pts, n, true); }
URN_MS_ABI uint32_t gp_AddPathCurve(void* hP, const PointF* pts, int32_t n) { return add_path_points(hP, pts, n, false); }
URN_MS_ABI uint32_t gp_AddPathCurve2(void* hP, const PointF* pts, int32_t n, float /*tension*/) { return add_path_points(hP, pts, n, false); }
URN_MS_ABI uint32_t gp_AddPathCurve3(void* hP, const PointF* pts, int32_t n, int32_t /*off*/, int32_t /*nseg*/, float /*tension*/) { return add_path_points(hP, pts, n, false); }
URN_MS_ABI uint32_t gp_AddPathClosedCurve(void* hP, const PointF* pts, int32_t n) { return add_path_points(hP, pts, n, true); }
URN_MS_ABI uint32_t gp_AddPathClosedCurve2(void* hP, const PointF* pts, int32_t n, float /*tension*/) { return add_path_points(hP, pts, n, true); }

URN_MS_ABI uint32_t gp_AddPathBezier(void* hPath, float x1, float y1, float x2, float y2,
                                     float x3, float y3, float x4, float y4) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end()) return 2;
  if (!it->second->has_cur) it->second->cmds.push_back(GpPathCmd{0, x1, y1, 0, 0, 0, 0});
  it->second->cmds.push_back(GpPathCmd{2, x2, y2, x3, y3, x4, y4});
  it->second->has_cur = true;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathBeziers(void* hPath, const PointF* pts, int32_t n) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end() || !pts || n < 4) return 2;
  if (!it->second->has_cur) it->second->cmds.push_back(GpPathCmd{0, pts[0].x, pts[0].y, 0, 0, 0, 0});
  for (int32_t i = 1; i + 2 < n; i += 3) {
    it->second->cmds.push_back(GpPathCmd{2, pts[i].x, pts[i].y, pts[i+1].x, pts[i+1].y, pts[i+2].x, pts[i+2].y});
  }
  it->second->has_cur = true;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathArc(void* hPath, float x, float y, float w, float h, float start, float sweep) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(h32(hPath)); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{6, x, y, w, h, start, sweep});
    it->second->has_cur = true;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathPie(void* hPath, float x, float y, float w, float h, float start, float sweep) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(h32(hPath)); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{7, x, y, w, h, start, sweep});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathEllipse(void* hPath, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(h32(hPath)); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{5, x, y, w, h, 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathRectangle(void* hPath, float x, float y, float w, float h) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(h32(hPath)); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{4, x, y, w, h, 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathRectangles(void* hPath, const RectF* rs, int32_t n) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end() || !rs) return 2;
  for (int32_t i = 0; i < n; ++i) {
    it->second->cmds.push_back(GpPathCmd{4, rs[i].x, rs[i].y, rs[i].w, rs[i].h, 0, 0});
  }
  it->second->has_cur = false;
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathPath(void* hP1, void* hP2, BOOL /*connect*/) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto i1 = st.paths.find(h32(hP1)), i2 = st.paths.find(h32(hP2));
  if (i1 == st.paths.end() || i2 == st.paths.end()) return 2;
  i1->second->cmds.insert(i1->second->cmds.end(), i2->second->cmds.begin(), i2->second->cmds.end());
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_AddPathString(void* hPath, LPCWSTR str, int32_t len, void* hFam,
                                     int32_t style, float emSize, const RectF* r, void* hSf) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end()) return 2;
  std::string text = read_u16_ptr(str, len);
  if (text.empty()) return kGdipOk;

  GpFontObj font{};
  if (auto fam_it = st.families.find(h32(hFam)); fam_it != st.families.end()) {
    font.family = fam_it->second->name;
  } else {
    font.family = "sans-serif";
  }
  font.style = style;
  font.size  = std::max(1.0f, emSize);

  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
  cairo_t* cr = cairo_create(s);
  apply_font(cr, font);
  cairo_font_extents_t fext{};
  cairo_font_extents(cr, &fext);
  float ascent = (fext.ascent > 0.0) ? static_cast<float>(fext.ascent) : font.size;
  float x = 0.0f, y = ascent;
  if (r) {
    x = r->x;
    y = r->y + ascent;
    if (hSf && r->w > 0.0f) {
      if (auto sfit = st.sfs.find(h32(hSf)); sfit != st.sfs.end() && sfit->second->align != 0) {
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, text.c_str(), &ext);
        float tw = static_cast<float>(std::max(ext.x_advance, ext.width));
        if (sfit->second->align == 1) x = r->x + (r->w - tw) * 0.5f;
        else if (sfit->second->align == 2) x = r->x + (r->w - tw);
      }
    }
  }
  if (gdiplus_trace_enabled()) {
    URN_INFO("gdip", "AddPathString(x=%.1f,y=%.1f em=%.1f fam='%s') '%s'",
             x, y, font.size, font.family.c_str(), text.c_str());
  }
  cairo_move_to(cr, x, y);
  cairo_text_path(cr, text.c_str());
  cairo_path_t* cp = cairo_copy_path(cr);
  if (cp) {
    for (int i = 0; i < cp->num_data; i += cp->data[i].header.length) {
      const cairo_path_data_t* d = &cp->data[i];
      switch (d->header.type) {
        case CAIRO_PATH_MOVE_TO:
          it->second->cmds.push_back(GpPathCmd{0, static_cast<float>(d[1].point.x), static_cast<float>(d[1].point.y), 0, 0, 0, 0});
          break;
        case CAIRO_PATH_LINE_TO:
          it->second->cmds.push_back(GpPathCmd{1, static_cast<float>(d[1].point.x), static_cast<float>(d[1].point.y), 0, 0, 0, 0});
          break;
        case CAIRO_PATH_CURVE_TO:
          it->second->cmds.push_back(GpPathCmd{2,
              static_cast<float>(d[1].point.x), static_cast<float>(d[1].point.y),
              static_cast<float>(d[2].point.x), static_cast<float>(d[2].point.y),
              static_cast<float>(d[3].point.x), static_cast<float>(d[3].point.y)});
          break;
        case CAIRO_PATH_CLOSE_PATH:
          it->second->cmds.push_back(GpPathCmd{3, 0, 0, 0, 0, 0, 0});
          break;
      }
    }
    cairo_path_destroy(cp);
  }
  cairo_destroy(cr);
  cairo_surface_destroy(s);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_GetPathWorldBounds(void* hPath, RectF* out, void* hMat, void* /*hPen*/) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(h32(hPath));
  if (it == st.paths.end() || !out) return 2;
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
  cairo_t* cr = cairo_create(s);
  if (hMat) {
    if (auto mit = st.matrices.find(h32(hMat)); mit != st.matrices.end()) cairo_set_matrix(cr, &mit->second->m);
  }
  replay_path(cr, *it->second);
  double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  cairo_path_extents(cr, &x1, &y1, &x2, &y2);
  cairo_destroy(cr);
  cairo_surface_destroy(s);
  out->x = static_cast<float>(x1); out->y = static_cast<float>(y1);
  out->w = static_cast<float>(x2 - x1); out->h = static_cast<float>(y2 - y1);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_DrawPath(void* hG, void* hPen, void* hPath) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto pit = st.pens.find(h32(hPen));
  auto ph = st.paths.find(h32(hPath));
  if (git == st.graphics.end() || pit == st.pens.end() || ph == st.paths.end()) return 2;
  if (gdiplus_trace_enabled()) {
    URN_INFO("gdip", "DrawPath(cmds=%zu pen_argb=0x%08x w=%.1f brush=%u)",
             ph->second->cmds.size(), pit->second->argb, pit->second->width, pit->second->brush_id);
  }
  apply_pen(git->second->cr, *pit->second);
  replay_path(git->second->cr, *ph->second);
  cairo_stroke(git->second->cr);
  if (git->second->target) sync_image_to_guest(git->second->target);
  return kGdipOk;
}

URN_MS_ABI uint32_t gp_FillPath(void* hG, void* hBrush, void* hPath) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(h32(hG));
  auto bit = st.brushes.find(h32(hBrush));
  auto ph = st.paths.find(h32(hPath));
  if (git == st.graphics.end() || bit == st.brushes.end() || ph == st.paths.end()) return 2;
  if (gdiplus_trace_enabled()) {
    URN_INFO("gdip", "FillPath(cmds=%zu brush_kind=%d argb=0x%08x argb2=0x%08x)",
             ph->second->cmds.size(), static_cast<int>(bit->second->kind), bit->second->argb, bit->second->argb2);
  }
  apply_brush(git->second->cr, *bit->second);
  replay_path(git->second->cr, *ph->second);
  cairo_fill(git->second->cr);
  if (git->second->target) sync_image_to_guest(git->second->target);
  return kGdipOk;
}

} // namespace

void register_gdiplus_paths(Runtime& rt) {
  // Matrices (15)
  rt.register_api_both<&gp_CreateMatrix3>("gdiplus.dll",          "GdipCreateMatrix3");
  rt.register_api_both<&gp_GetMatrixElements>("gdiplus.dll",      "GdipGetMatrixElements");
  rt.register_api_both<&gp_SetMatrixElements>("gdiplus.dll",      "GdipSetMatrixElements");
  rt.register_api_both<&gp_MultiplyMatrix>("gdiplus.dll",         "GdipMultiplyMatrix");
  rt.register_api_both<&gp_TranslateMatrix>("gdiplus.dll",        "GdipTranslateMatrix");
  rt.register_api_both<&gp_ScaleMatrix>("gdiplus.dll",            "GdipScaleMatrix");
  rt.register_api_both<&gp_RotateMatrix>("gdiplus.dll",           "GdipRotateMatrix");
  rt.register_api_both<&gp_ShearMatrix>("gdiplus.dll",            "GdipShearMatrix");
  rt.register_api_both<&gp_InvertMatrix>("gdiplus.dll",           "GdipInvertMatrix");
  rt.register_api_both<&gp_IsMatrixInvertible>("gdiplus.dll",     "GdipIsMatrixInvertible");
  rt.register_api_both<&gp_IsMatrixIdentity>("gdiplus.dll",       "GdipIsMatrixIdentity");
  rt.register_api_both<&gp_IsMatrixEqual>("gdiplus.dll",          "GdipIsMatrixEqual");
  rt.register_api_both<&gp_TransformMatrixPoints>("gdiplus.dll",  "GdipTransformMatrixPoints");
  rt.register_api_both<&gp_MultiplyWorldTransform>("gdiplus.dll", "GdipMultiplyWorldTransform");
  rt.register_api_both<&gp_ResetWorldTransform>("gdiplus.dll",    "GdipResetWorldTransform");

  // Paths & Draw/Fill (22)
  rt.register_api_both<&gp_StartPathFigure>("gdiplus.dll",        "GdipStartPathFigure");
  rt.register_api_both<&gp_ClosePathFigure>("gdiplus.dll",        "GdipClosePathFigure");
  rt.register_api_both<&gp_AddPathLine>("gdiplus.dll",            "GdipAddPathLine");
  rt.register_api_both<&gp_AddPathLine2>("gdiplus.dll",           "GdipAddPathLine2");
  rt.register_api_both<&gp_AddPathArc>("gdiplus.dll",             "GdipAddPathArc");
  rt.register_api_both<&gp_AddPathBezier>("gdiplus.dll",          "GdipAddPathBezier");
  rt.register_api_both<&gp_AddPathBeziers>("gdiplus.dll",         "GdipAddPathBeziers");
  rt.register_api_both<&gp_AddPathCurve>("gdiplus.dll",           "GdipAddPathCurve");
  rt.register_api_both<&gp_AddPathCurve2>("gdiplus.dll",          "GdipAddPathCurve2");
  rt.register_api_both<&gp_AddPathCurve3>("gdiplus.dll",          "GdipAddPathCurve3");
  rt.register_api_both<&gp_AddPathClosedCurve>("gdiplus.dll",     "GdipAddPathClosedCurve");
  rt.register_api_both<&gp_AddPathClosedCurve2>("gdiplus.dll",    "GdipAddPathClosedCurve2");
  rt.register_api_both<&gp_AddPathEllipse>("gdiplus.dll",         "GdipAddPathEllipse");
  rt.register_api_both<&gp_AddPathPie>("gdiplus.dll",             "GdipAddPathPie");
  rt.register_api_both<&gp_AddPathPolygon>("gdiplus.dll",         "GdipAddPathPolygon");
  rt.register_api_both<&gp_AddPathRectangle>("gdiplus.dll",       "GdipAddPathRectangle");
  rt.register_api_both<&gp_AddPathRectangles>("gdiplus.dll",      "GdipAddPathRectangles");
  rt.register_api_both<&gp_AddPathPath>("gdiplus.dll",            "GdipAddPathPath");
  rt.register_api_both<&gp_AddPathString>("gdiplus.dll",          "GdipAddPathString");
  rt.register_api_both<&gp_GetPathWorldBounds>("gdiplus.dll",     "GdipGetPathWorldBounds");
  rt.register_api_both<&gp_DrawPath>("gdiplus.dll",               "GdipDrawPath");
  rt.register_api_both<&gp_FillPath>("gdiplus.dll",               "GdipFillPath");
}

} // namespace urn::win32::gp
