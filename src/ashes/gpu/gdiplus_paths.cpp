#include "ashes/gpu/gdiplus_internal.hpp"
#include "common/log.hpp"

namespace urn::win32::gp {

namespace {

struct PointF { float x, y; };
struct RectF  { float x, y, w, h; };

// ---------------------------------------------------------------------------
// Matrix & World Transform (15 functions)
// ---------------------------------------------------------------------------
uint32_t gp_CreateMatrix3(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCreateMatrix3(const GpRectF* rect, const GpPointF* dstplg, GpMatrix** matrix)
  if (!a[2]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* m = new GpMatrixObj{};
  cairo_matrix_init_identity(&m->m);
  if (a[0] && a[1]) {
    auto* r = static_cast<const RectF*>(p32(a[0]));
    auto* pt = static_cast<const PointF*>(p32(a[1]));
    if (r->w != 0.0f && r->h != 0.0f) {
      double m11 = (pt[1].x - pt[0].x) / r->w;
      double m12 = (pt[1].y - pt[0].y) / r->w;
      double m21 = (pt[2].x - pt[0].x) / r->h;
      double m22 = (pt[2].y - pt[0].y) / r->h;
      double dx = pt[0].x - r->x * m11 - r->y * m21;
      double dy = pt[0].y - r->x * m12 - r->y * m22;
      cairo_matrix_init(&m->m, m11, m12, m21, m22, dx, dy);
    }
  }
  uint32_t id = st.next_id++;
  st.matrices[id] = m;
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_GetMatrixElements(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end() || !a[1]) return 2;
  auto* out = static_cast<float*>(p32(a[1]));
  const auto& m = it->second->m;
  out[0] = static_cast<float>(m.xx); out[1] = static_cast<float>(m.yx);
  out[2] = static_cast<float>(m.xy); out[3] = static_cast<float>(m.yy);
  out[4] = static_cast<float>(m.x0); out[5] = static_cast<float>(m.y0);
  return kGdipOk;
}

uint32_t gp_SetMatrixElements(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end()) return 2;
  cairo_matrix_init(&it->second->m, f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]), f32(a[6]));
  return kGdipOk;
}

void mul_order(cairo_matrix_t* dst, const cairo_matrix_t* op, uint32_t order) {
  cairo_matrix_t res{};
  if (order == 0 /*MatrixOrderPrepend*/) cairo_matrix_multiply(&res, op, dst);
  else cairo_matrix_multiply(&res, dst, op);
  *dst = res;
}

uint32_t gp_MultiplyMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto i1 = st.matrices.find(a[0]), i2 = st.matrices.find(a[1]);
  if (i1 == st.matrices.end() || i2 == st.matrices.end()) return 2;
  mul_order(&i1->second->m, &i2->second->m, a[2]);
  return kGdipOk;
}

uint32_t gp_TranslateMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init_translate(&op, f32(a[1]), f32(a[2]));
  mul_order(&it->second->m, &op, a[3]);
  return kGdipOk;
}

uint32_t gp_ScaleMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init_scale(&op, f32(a[1]), f32(a[2]));
  mul_order(&it->second->m, &op, a[3]);
  return kGdipOk;
}

uint32_t gp_RotateMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init_rotate(&op, f32(a[1]) * 3.14159265358979323846 / 180.0);
  mul_order(&it->second->m, &op, a[2]);
  return kGdipOk;
}

uint32_t gp_ShearMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end()) return 2;
  cairo_matrix_t op{};
  cairo_matrix_init(&op, 1.0, f32(a[2]), f32(a[1]), 1.0, 0.0, 0.0);
  mul_order(&it->second->m, &op, a[3]);
  return kGdipOk;
}

uint32_t gp_InvertMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end()) return 2;
  return (cairo_matrix_invert(&it->second->m) == CAIRO_STATUS_SUCCESS) ? kGdipOk : 2;
}

uint32_t gp_IsMatrixInvertible(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end() || !a[1]) return 2;
  cairo_matrix_t tmp = it->second->m;
  *static_cast<int32_t*>(p32(a[1])) = (cairo_matrix_invert(&tmp) == CAIRO_STATUS_SUCCESS) ? 1 : 0;
  return kGdipOk;
}

uint32_t gp_IsMatrixIdentity(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end() || !a[1]) return 2;
  const auto& m = it->second->m;
  bool id = (std::fabs(m.xx - 1.0) < 1e-6 && std::fabs(m.yy - 1.0) < 1e-6 &&
             std::fabs(m.xy) < 1e-6 && std::fabs(m.yx) < 1e-6 &&
             std::fabs(m.x0) < 1e-6 && std::fabs(m.y0) < 1e-6);
  *static_cast<int32_t*>(p32(a[1])) = id ? 1 : 0;
  return kGdipOk;
}

uint32_t gp_IsMatrixEqual(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto i1 = st.matrices.find(a[0]), i2 = st.matrices.find(a[1]);
  if (i1 == st.matrices.end() || i2 == st.matrices.end() || !a[2]) return 2;
  const auto &m1 = i1->second->m, &m2 = i2->second->m;
  bool eq = (std::fabs(m1.xx - m2.xx) < 1e-6 && std::fabs(m1.yx - m2.yx) < 1e-6 &&
             std::fabs(m1.xy - m2.xy) < 1e-6 && std::fabs(m1.yy - m2.yy) < 1e-6 &&
             std::fabs(m1.x0 - m2.x0) < 1e-6 && std::fabs(m1.y0 - m2.y0) < 1e-6);
  *static_cast<int32_t*>(p32(a[2])) = eq ? 1 : 0;
  return kGdipOk;
}

uint32_t gp_TransformMatrixPoints(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.matrices.find(a[0]);
  if (it == st.matrices.end() || !a[1]) return 2;
  auto* pts = static_cast<PointF*>(p32(a[1]));
  int32_t n = static_cast<int32_t>(a[2]);
  for (int32_t i = 0; i < n; ++i) {
    double x = pts[i].x, y = pts[i].y;
    cairo_matrix_transform_point(&it->second->m, &x, &y);
    pts[i].x = static_cast<float>(x); pts[i].y = static_cast<float>(y);
  }
  return kGdipOk;
}

uint32_t gp_MultiplyWorldTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto mit = st.matrices.find(a[1]);
  if (git == st.graphics.end() || mit == st.matrices.end()) return 2;
  cairo_matrix_t cur{};
  cairo_get_matrix(git->second->cr, &cur);
  mul_order(&cur, &mit->second->m, a[2]);
  cairo_set_matrix(git->second->cr, &cur);
  return kGdipOk;
}

uint32_t gp_ResetWorldTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  if (git == st.graphics.end()) return 2;
  cairo_identity_matrix(git->second->cr);
  return kGdipOk;
}

// ---------------------------------------------------------------------------
// GraphicsPath & DrawPath / FillPath (22 functions)
// ---------------------------------------------------------------------------
uint32_t gp_StartPathFigure(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) it->second->has_cur = false;
  return kGdipOk;
}

uint32_t gp_ClosePathFigure(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{3, 0, 0, 0, 0, 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

uint32_t gp_AddPathLine(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end()) return 2;
  if (!it->second->has_cur) it->second->cmds.push_back(GpPathCmd{0, f32(a[1]), f32(a[2]), 0, 0, 0, 0});
  else it->second->cmds.push_back(GpPathCmd{1, f32(a[1]), f32(a[2]), 0, 0, 0, 0});
  it->second->cmds.push_back(GpPathCmd{1, f32(a[3]), f32(a[4]), 0, 0, 0, 0});
  it->second->has_cur = true;
  return kGdipOk;
}

uint32_t gp_AddPathPoints(const uint32_t* a, bool close_fig) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end() || !a[1]) return 2;
  auto* pts = static_cast<const PointF*>(p32(a[1]));
  int32_t n = static_cast<int32_t>(a[2]);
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

uint32_t gp_AddPathLine2(const uint32_t* a, cpu::Guest32Regs*) { return gp_AddPathPoints(a, false); }
uint32_t gp_AddPathPolygon(const uint32_t* a, cpu::Guest32Regs*) { return gp_AddPathPoints(a, true); }
uint32_t gp_AddPathCurve(const uint32_t* a, cpu::Guest32Regs*) { return gp_AddPathPoints(a, false); }
uint32_t gp_AddPathClosedCurve(const uint32_t* a, cpu::Guest32Regs*) { return gp_AddPathPoints(a, true); }

uint32_t gp_AddPathBezier(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end()) return 2;
  if (!it->second->has_cur) it->second->cmds.push_back(GpPathCmd{0, f32(a[1]), f32(a[2]), 0, 0, 0, 0});
  it->second->cmds.push_back(GpPathCmd{2, f32(a[3]), f32(a[4]), f32(a[5]), f32(a[6]), f32(a[7]), f32(a[8])});
  it->second->has_cur = true;
  return kGdipOk;
}

uint32_t gp_AddPathBeziers(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end() || !a[1]) return 2;
  auto* pts = static_cast<const PointF*>(p32(a[1]));
  int32_t n = static_cast<int32_t>(a[2]);
  if (n < 4) return 2;
  if (!it->second->has_cur) it->second->cmds.push_back(GpPathCmd{0, pts[0].x, pts[0].y, 0, 0, 0, 0});
  for (int32_t i = 1; i + 2 < n; i += 3) {
    it->second->cmds.push_back(GpPathCmd{2, pts[i].x, pts[i].y, pts[i+1].x, pts[i+1].y, pts[i+2].x, pts[i+2].y});
  }
  it->second->has_cur = true;
  return kGdipOk;
}

uint32_t gp_AddPathArc(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{6, f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]), f32(a[6])});
    it->second->has_cur = true;
  }
  return kGdipOk;
}

uint32_t gp_AddPathPie(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{7, f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]), f32(a[6])});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

uint32_t gp_AddPathEllipse(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{5, f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

uint32_t gp_AddPathRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) {
    it->second->cmds.push_back(GpPathCmd{4, f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), 0, 0});
    it->second->has_cur = false;
  }
  return kGdipOk;
}

uint32_t gp_AddPathRectangles(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end() || !a[1]) return 2;
  auto* rs = static_cast<const RectF*>(p32(a[1]));
  int32_t n = static_cast<int32_t>(a[2]);
  for (int32_t i = 0; i < n; ++i) {
    it->second->cmds.push_back(GpPathCmd{4, rs[i].x, rs[i].y, rs[i].w, rs[i].h, 0, 0});
  }
  it->second->has_cur = false;
  return kGdipOk;
}

uint32_t gp_AddPathPath(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto i1 = st.paths.find(a[0]), i2 = st.paths.find(a[1]);
  if (i1 == st.paths.end() || i2 == st.paths.end()) return 2;
  i1->second->cmds.insert(i1->second->cmds.end(), i2->second->cmds.begin(), i2->second->cmds.end());
  return kGdipOk;
}

uint32_t gp_AddPathString(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipAddPathString(path, str, len, family, style, emSize, layoutRect*, format)
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end()) return 2;
  std::string text = read_u16(a[1], static_cast<int32_t>(a[2]));
  if (text.empty()) return kGdipOk;

  GpFontObj font{};
  if (auto fam_it = st.families.find(a[3]); fam_it != st.families.end()) {
    font.family = fam_it->second->name;
  } else {
    font.family = "sans-serif";
  }
  font.style = static_cast<int32_t>(a[4]);
  font.size  = std::max(1.0f, f32(a[5]));

  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
  cairo_t* cr = cairo_create(s);
  apply_font(cr, font);
  cairo_font_extents_t fext{};
  cairo_font_extents(cr, &fext);
  float ascent = (fext.ascent > 0.0) ? static_cast<float>(fext.ascent) : font.size;
  float x = 0.0f, y = ascent;
  if (a[6]) {
    auto* r = static_cast<const RectF*>(p32(a[6]));
    x = r->x;
    y = r->y + ascent;
    if (a[7] && r->w > 0.0f) {
      if (auto sfit = st.sfs.find(a[7]); sfit != st.sfs.end() && sfit->second->align != 0) {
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

uint32_t gp_GetPathWorldBounds(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.paths.find(a[0]);
  if (it == st.paths.end() || !a[1]) return 2;
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
  cairo_t* cr = cairo_create(s);
  if (a[2]) {
    if (auto mit = st.matrices.find(a[2]); mit != st.matrices.end()) cairo_set_matrix(cr, &mit->second->m);
  }
  replay_path(cr, *it->second);
  double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  cairo_path_extents(cr, &x1, &y1, &x2, &y2);
  cairo_destroy(cr);
  cairo_surface_destroy(s);
  auto* out = static_cast<RectF*>(p32(a[1]));
  out->x = static_cast<float>(x1); out->y = static_cast<float>(y1);
  out->w = static_cast<float>(x2 - x1); out->h = static_cast<float>(y2 - y1);
  return kGdipOk;
}

uint32_t gp_DrawPath(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto pit = st.pens.find(a[1]);
  auto ph = st.paths.find(a[2]);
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

uint32_t gp_FillPath(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto bit = st.brushes.find(a[1]);
  auto ph = st.paths.find(a[2]);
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

void register_gdiplus_paths() {
  // Matrices (15)
  reg32_custom("gdiplus.dll", "GdipCreateMatrix3",          3, gp_CreateMatrix3);
  reg32_custom("gdiplus.dll", "GdipGetMatrixElements",      2, gp_GetMatrixElements);
  reg32_custom("gdiplus.dll", "GdipSetMatrixElements",      7, gp_SetMatrixElements);
  reg32_custom("gdiplus.dll", "GdipMultiplyMatrix",         3, gp_MultiplyMatrix);
  reg32_custom("gdiplus.dll", "GdipTranslateMatrix",        4, gp_TranslateMatrix);
  reg32_custom("gdiplus.dll", "GdipScaleMatrix",            4, gp_ScaleMatrix);
  reg32_custom("gdiplus.dll", "GdipRotateMatrix",           3, gp_RotateMatrix);
  reg32_custom("gdiplus.dll", "GdipShearMatrix",            4, gp_ShearMatrix);
  reg32_custom("gdiplus.dll", "GdipInvertMatrix",           1, gp_InvertMatrix);
  reg32_custom("gdiplus.dll", "GdipIsMatrixInvertible",     2, gp_IsMatrixInvertible);
  reg32_custom("gdiplus.dll", "GdipIsMatrixIdentity",       2, gp_IsMatrixIdentity);
  reg32_custom("gdiplus.dll", "GdipIsMatrixEqual",          3, gp_IsMatrixEqual);
  reg32_custom("gdiplus.dll", "GdipTransformMatrixPoints",  3, gp_TransformMatrixPoints);
  reg32_custom("gdiplus.dll", "GdipMultiplyWorldTransform", 3, gp_MultiplyWorldTransform);
  reg32_custom("gdiplus.dll", "GdipResetWorldTransform",    1, gp_ResetWorldTransform);

  // Paths & Draw/Fill (22)
  reg32_custom("gdiplus.dll", "GdipStartPathFigure",        1, gp_StartPathFigure);
  reg32_custom("gdiplus.dll", "GdipClosePathFigure",        1, gp_ClosePathFigure);
  reg32_custom("gdiplus.dll", "GdipAddPathLine",            5, gp_AddPathLine);
  reg32_custom("gdiplus.dll", "GdipAddPathLine2",           3, gp_AddPathLine2);
  reg32_custom("gdiplus.dll", "GdipAddPathArc",             7, gp_AddPathArc);
  reg32_custom("gdiplus.dll", "GdipAddPathBezier",          9, gp_AddPathBezier);
  reg32_custom("gdiplus.dll", "GdipAddPathBeziers",         3, gp_AddPathBeziers);
  reg32_custom("gdiplus.dll", "GdipAddPathCurve",           3, gp_AddPathCurve);
  reg32_custom("gdiplus.dll", "GdipAddPathCurve2",          4, gp_AddPathCurve);
  reg32_custom("gdiplus.dll", "GdipAddPathCurve3",          6, gp_AddPathCurve);
  reg32_custom("gdiplus.dll", "GdipAddPathClosedCurve",     3, gp_AddPathClosedCurve);
  reg32_custom("gdiplus.dll", "GdipAddPathClosedCurve2",    4, gp_AddPathClosedCurve);
  reg32_custom("gdiplus.dll", "GdipAddPathEllipse",         5, gp_AddPathEllipse);
  reg32_custom("gdiplus.dll", "GdipAddPathPie",             7, gp_AddPathPie);
  reg32_custom("gdiplus.dll", "GdipAddPathPolygon",         3, gp_AddPathPolygon);
  reg32_custom("gdiplus.dll", "GdipAddPathRectangle",       5, gp_AddPathRectangle);
  reg32_custom("gdiplus.dll", "GdipAddPathRectangles",      3, gp_AddPathRectangles);
  reg32_custom("gdiplus.dll", "GdipAddPathPath",            3, gp_AddPathPath);
  reg32_custom("gdiplus.dll", "GdipAddPathString",          8, gp_AddPathString);
  reg32_custom("gdiplus.dll", "GdipGetPathWorldBounds",     4, gp_GetPathWorldBounds);
  reg32_custom("gdiplus.dll", "GdipDrawPath",               3, gp_DrawPath);
  reg32_custom("gdiplus.dll", "GdipFillPath",               3, gp_FillPath);
}

} // namespace urn::win32::gp
