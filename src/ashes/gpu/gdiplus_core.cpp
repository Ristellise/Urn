#include "ashes/gpu/gdiplus_internal.hpp"
#include <algorithm>
#include "common/log.hpp"

namespace urn::win32 {

namespace gp {

GpState& state() {
  static GpState s;
  return s;
}

void apply_brush(cairo_t* cr, const GpBrushObj& b) {
  if (!cr) return;
  if (b.kind == BrushKind::LinearGrad) {
    cairo_pattern_t* pat = cairo_pattern_create_linear(b.x1, b.y1, b.x2, b.y2);
    if (!b.stops.empty()) {
      for (const auto& [pos, col] : b.stops) {
        cairo_pattern_add_color_stop_rgba(pat, pos,
            ((col >> 16) & 0xFFu) / 255.0, ((col >> 8) & 0xFFu) / 255.0,
            (col & 0xFFu) / 255.0, ((col >> 24) & 0xFFu) / 255.0);
      }
    } else {
      cairo_pattern_add_color_stop_rgba(pat, 0.0,
          ((b.argb >> 16) & 0xFFu) / 255.0, ((b.argb >> 8) & 0xFFu) / 255.0,
          (b.argb & 0xFFu) / 255.0, ((b.argb >> 24) & 0xFFu) / 255.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.0,
          ((b.argb2 >> 16) & 0xFFu) / 255.0, ((b.argb2 >> 8) & 0xFFu) / 255.0,
          (b.argb2 & 0xFFu) / 255.0, ((b.argb2 >> 24) & 0xFFu) / 255.0);
    }
    cairo_pattern_set_extend(pat, (b.wrap_mode == 0) ? CAIRO_EXTEND_REPEAT :
                                  (b.wrap_mode == 4) ? CAIRO_EXTEND_PAD : CAIRO_EXTEND_REFLECT);
    cairo_set_source(cr, pat);
    cairo_pattern_destroy(pat);
    return;
  }
  if (b.kind == BrushKind::RadialGrad) {
    cairo_pattern_t* pat = cairo_pattern_create_radial(b.cx, b.cy, 0.0, b.cx, b.cy, std::max(1.0f, b.radius));
    cairo_pattern_add_color_stop_rgba(pat, 0.0,
        ((b.argb >> 16) & 0xFFu) / 255.0, ((b.argb >> 8) & 0xFFu) / 255.0,
        (b.argb & 0xFFu) / 255.0, ((b.argb >> 24) & 0xFFu) / 255.0);
    cairo_pattern_add_color_stop_rgba(pat, 1.0,
        ((b.argb2 >> 16) & 0xFFu) / 255.0, ((b.argb2 >> 8) & 0xFFu) / 255.0,
        (b.argb2 & 0xFFu) / 255.0, ((b.argb2 >> 24) & 0xFFu) / 255.0);
    cairo_set_source(cr, pat);
    cairo_pattern_destroy(pat);
    return;
  }
  if (b.kind == BrushKind::Texture) {
    auto it = state().images.find(b.tex_image_id);
    if (it != state().images.end() && it->second->surf) {
      cairo_pattern_t* pat = cairo_pattern_create_for_surface(it->second->surf);
      cairo_pattern_set_extend(pat, (b.wrap_mode == 4) ? CAIRO_EXTEND_PAD : CAIRO_EXTEND_REPEAT);
      cairo_set_source(cr, pat);
      cairo_pattern_destroy(pat);
      return;
    }
  }
  set_cairo_argb(cr, b.argb);
}

void apply_pen(cairo_t* cr, const GpPenObj& p) {
  if (!cr) return;
  if (p.brush_id) {
    if (auto it = state().brushes.find(p.brush_id); it != state().brushes.end()) {
      apply_brush(cr, *it->second);
    } else {
      set_cairo_argb(cr, p.argb);
    }
  } else {
    set_cairo_argb(cr, p.argb);
  }
  cairo_set_line_width(cr, std::max(0.5, static_cast<double>(p.width)));
  cairo_set_line_join(cr, (p.line_join == 1) ? CAIRO_LINE_JOIN_BEVEL :
                          (p.line_join == 2) ? CAIRO_LINE_JOIN_ROUND : CAIRO_LINE_JOIN_MITER);
  cairo_set_miter_limit(cr, std::max(1.0, static_cast<double>(p.miter_limit)));
  cairo_set_line_cap(cr, (p.start_cap == 2) ? CAIRO_LINE_CAP_ROUND :
                         (p.start_cap == 1) ? CAIRO_LINE_CAP_SQUARE : CAIRO_LINE_CAP_BUTT);
  if (!p.dashes.empty()) {
    std::vector<double> d;
    d.reserve(p.dashes.size());
    for (float v : p.dashes) d.push_back(std::max(0.5, static_cast<double>(v) * std::max(1.0f, p.width)));
    cairo_set_dash(cr, d.data(), static_cast<int>(d.size()), p.dash_offset);
  } else if (p.dash_style != 0) {
    double w = std::max(1.0, static_cast<double>(p.width));
    double dash[2] = {w * 3.0, w * 1.5};
    if (p.dash_style == 2) { dash[0] = w; dash[1] = w; }
    cairo_set_dash(cr, dash, 2, p.dash_offset);
  } else {
    cairo_set_dash(cr, nullptr, 0, 0.0);
  }
}

void replay_path(cairo_t* cr, const GpPathObj& path) {
  cairo_new_path(cr);
  constexpr double kDeg = 3.14159265358979323846 / 180.0;
  for (const auto& c : path.cmds) {
    switch (c.kind) {
      case 0: cairo_move_to(cr, c.x1, c.y1); break;
      case 1: cairo_line_to(cr, c.x1, c.y1); break;
      case 2: cairo_curve_to(cr, c.x1, c.y1, c.x2, c.y2, c.x3, c.y3); break;
      case 3: cairo_close_path(cr); break;
      case 4: cairo_rectangle(cr, c.x1, c.y1, c.x2, c.y2); break;
      case 5: {
        cairo_save(cr);
        cairo_translate(cr, c.x1 + c.x2 * 0.5, c.y1 + c.y2 * 0.5);
        if (c.x2 > 0.0f && c.y2 > 0.0f) {
          cairo_scale(cr, c.x2 * 0.5, c.y2 * 0.5);
          cairo_arc(cr, 0.0, 0.0, 1.0, 0.0, 2.0 * 3.14159265358979323846);
        }
        cairo_restore(cr);
        break;
      }
      case 6:
      case 7: {
        double rx = std::max(0.5, static_cast<double>(c.x2) * 0.5);
        double ry = std::max(0.5, static_cast<double>(c.y2) * 0.5);
        double cx = c.x1 + rx, cy = c.y1 + ry;
        double a1 = c.x3 * kDeg, a2 = (c.x3 + c.y3) * kDeg;
        cairo_save(cr);
        cairo_translate(cr, cx, cy);
        cairo_scale(cr, rx, ry);
        if (c.kind == 7) cairo_move_to(cr, 0.0, 0.0);
        if (c.y3 >= 0.0f) cairo_arc(cr, 0.0, 0.0, 1.0, a1, a2);
        else cairo_arc_negative(cr, 0.0, 0.0, 1.0, a1, a2);
        if (c.kind == 7) cairo_close_path(cr);
        cairo_restore(cr);
        break;
      }
    }
  }
}

} // namespace gp

namespace {

using namespace gp;

uint32_t gp_GdiplusStartup(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x6D100001u;
  return kGdipOk;
}
uint32_t gp_GdiplusShutdown(const uint32_t*, cpu::Guest32Regs*) { return kGdipOk; }
uint32_t gp_GdipAlloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_malloc(a[0])); }
uint32_t gp_GdipFree(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[0])); return kGdipOk; }

uint32_t gp_CreateBitmapFromScan0(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t w = static_cast<int32_t>(a[0]), h = static_cast<int32_t>(a[1]);
  int32_t stride = static_cast<int32_t>(a[2]);
  uint32_t scan0_32 = a[4], out32 = a[5];
  if (w <= 0 || h <= 0 || !out32) return 2;
  if (stride == 0) stride = w * 4;
  auto* img = new GpImageObj{};
  img->width = w; img->height = h; img->stride = std::abs(stride);
  img->pixel_format = a[3] ? a[3] : 0x0026200Au;
  if (scan0_32) {
    img->scan0 = static_cast<uint8_t*>(p32(scan0_32));
    img->owns_scan0 = false;
  } else {
    img->scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(img->stride) * static_cast<size_t>(h)));
    img->owns_scan0 = true;
  }
  img->surf = cairo_image_surface_create_for_data(img->scan0, CAIRO_FORMAT_ARGB32, w, h, img->stride);
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.images[id] = img;
  *static_cast<uint32_t*>(p32(out32)) = id;
  return kGdipOk;
}

uint32_t gp_DisposeImage(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.images.find(a[0]); it != st.images.end()) {
    if (it->second->surf) cairo_surface_destroy(it->second->surf);
    if (it->second->owns_scan0 && it->second->scan0) low32_free(it->second->scan0);
    delete it->second;
    st.images.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_GetImageGraphicsContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !it->second->surf) return 2;
  auto* g = new GpGraphicsObj{cairo_create(it->second->surf), it->second, 0};
  uint32_t id = st.next_id++;
  st.graphics[id] = g;
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteGraphics(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.graphics.find(a[0]); it != st.graphics.end()) {
    if (it->second->cr) cairo_destroy(it->second->cr);
    delete it->second;
    st.graphics.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_GraphicsClear(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.graphics.find(a[0]);
  if (it == st.graphics.end() || !it->second->cr) return 2;
  cairo_save(it->second->cr);
  cairo_set_operator(it->second->cr, CAIRO_OPERATOR_SOURCE);
  set_cairo_argb(it->second->cr, a[1]);
  cairo_paint(it->second->cr);
  cairo_restore(it->second->cr);
  return kGdipOk;
}

uint32_t gp_CreateSolidFill(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* b = new GpBrushObj{};
  b->argb = a[0];
  uint32_t id = st.next_id++;
  st.brushes[id] = b;
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteBrush(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.brushes.find(a[0]); it != st.brushes.end()) { delete it->second; st.brushes.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreatePen1(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* p = new GpPenObj{};
  p->argb = a[0]; p->width = f32(a[1]);
  uint32_t id = st.next_id++;
  st.pens[id] = p;
  *static_cast<uint32_t*>(p32(a[3])) = id;
  return kGdipOk;
}

uint32_t gp_DeletePen(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.pens.find(a[0]); it != st.pens.end()) { delete it->second; st.pens.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreateMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* m = new GpMatrixObj{};
  cairo_matrix_init_identity(&m->m);
  uint32_t id = st.next_id++;
  st.matrices[id] = m;
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_CreateMatrix2(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* m = new GpMatrixObj{};
  cairo_matrix_init(&m->m, f32(a[0]), f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]));
  uint32_t id = st.next_id++;
  st.matrices[id] = m;
  *static_cast<uint32_t*>(p32(a[6])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.matrices.find(a[0]); it != st.matrices.end()) { delete it->second; st.matrices.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreatePath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.paths[id] = new GpPathObj{};
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_DeletePath(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.paths.find(a[0]); it != st.paths.end()) { delete it->second; st.paths.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreateRegion(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.regions[id] = new GpRegionObj{};
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteRegion(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.regions.find(a[0]); it != st.regions.end()) { delete it->second; st.regions.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreateFontFamilyFromName(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 2;
  std::string nm = a[0] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))) : "sans-serif";
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.families[id] = new GpFontFamilyObj{std::move(nm)};
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteFontFamily(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.families.find(a[0]); it != st.families.end()) { delete it->second; st.families.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreateFont(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  std::string fam = "sans-serif";
  if (auto it = st.families.find(a[0]); it != st.families.end()) fam = it->second->name;
  uint32_t id = st.next_id++;
  st.fonts[id] = new GpFontObj{fam, f32(a[1]), static_cast<int32_t>(a[2])};
  *static_cast<uint32_t*>(p32(a[4])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteFont(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.fonts.find(a[0]); it != st.fonts.end()) { delete it->second; st.fonts.erase(it); }
  return kGdipOk;
}

uint32_t gp_CreateStringFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.sfs[id] = new GpStringFormatObj{a[0], 0, 0, {}};
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteStringFormat(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.sfs.find(a[0]); it != st.sfs.end()) { delete it->second; st.sfs.erase(it); }
  return kGdipOk;
}

uint32_t gp_NewPrivateFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  uint32_t id = st.next_id++;
  st.fcolls[id] = new GpFontCollectionObj{};
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_DeletePrivateFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return kGdipOk;
  uint32_t id = *static_cast<uint32_t*>(p32(a[0]));
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.fcolls.find(id); it != st.fcolls.end()) { delete it->second; st.fcolls.erase(it); }
  return kGdipOk;
}

uint32_t gp_GetImageWidth(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(it->second->width);
  return kGdipOk;
}

uint32_t gp_GetImageHeight(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(it->second->height);
  return kGdipOk;
}

uint32_t gp_FillRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto bit = st.brushes.find(a[1]);
  if (git == st.graphics.end() || bit == st.brushes.end()) return 2;
  apply_brush(git->second->cr, *bit->second);
  cairo_rectangle(git->second->cr, f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]));
  cairo_fill(git->second->cr);
  return kGdipOk;
}

uint32_t gp_DrawRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto pit = st.pens.find(a[1]);
  if (git == st.graphics.end() || pit == st.pens.end()) return 2;
  apply_pen(git->second->cr, *pit->second);
  cairo_rectangle(git->second->cr, f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]));
  cairo_stroke(git->second->cr);
  return kGdipOk;
}

uint32_t gp_FillRectangleI(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto bit = st.brushes.find(a[1]);
  if (git == st.graphics.end() || bit == st.brushes.end()) return 2;
  apply_brush(git->second->cr, *bit->second);
  cairo_rectangle(git->second->cr, static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]),
                  static_cast<int32_t>(a[4]), static_cast<int32_t>(a[5]));
  cairo_fill(git->second->cr);
  return kGdipOk;
}
uint32_t gp_DrawRectangleI(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto pit = st.pens.find(a[1]);
  if (git == st.graphics.end() || pit == st.pens.end()) return 2;
  apply_pen(git->second->cr, *pit->second);
  cairo_rectangle(git->second->cr, static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]),
                  static_cast<int32_t>(a[4]), static_cast<int32_t>(a[5]));
  cairo_stroke(git->second->cr);
  return kGdipOk;
}
uint32_t gp_DrawLine(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto pit = st.pens.find(a[1]);
  if (git == st.graphics.end() || pit == st.pens.end()) return 2;
  apply_pen(git->second->cr, *pit->second);
  cairo_move_to(git->second->cr, f32(a[2]), f32(a[3]));
  cairo_line_to(git->second->cr, f32(a[4]), f32(a[5]));
  cairo_stroke(git->second->cr);
  return kGdipOk;
}
uint32_t gp_DrawLineI(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto pit = st.pens.find(a[1]);
  if (git == st.graphics.end() || pit == st.pens.end()) return 2;
  apply_pen(git->second->cr, *pit->second);
  cairo_move_to(git->second->cr, static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]));
  cairo_line_to(git->second->cr, static_cast<int32_t>(a[4]), static_cast<int32_t>(a[5]));
  cairo_stroke(git->second->cr);
  return kGdipOk;
}
uint32_t gp_FillEllipse(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto bit = st.brushes.find(a[1]);
  if (git == st.graphics.end() || bit == st.brushes.end()) return 2;
  double w = f32(a[4]), h = f32(a[5]);
  if (w <= 0 || h <= 0) return kGdipOk;
  cairo_save(git->second->cr);
  cairo_translate(git->second->cr, f32(a[2]) + w * 0.5, f32(a[3]) + h * 0.5);
  cairo_scale(git->second->cr, w * 0.5, h * 0.5);
  cairo_arc(git->second->cr, 0.0, 0.0, 1.0, 0.0, 2.0 * 3.14159265358979323846);
  cairo_restore(git->second->cr);
  apply_brush(git->second->cr, *bit->second);
  cairo_fill(git->second->cr);
  return kGdipOk;
}
uint32_t gp_DrawEllipse(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto pit = st.pens.find(a[1]);
  if (git == st.graphics.end() || pit == st.pens.end()) return 2;
  double w = f32(a[4]), h = f32(a[5]);
  if (w <= 0 || h <= 0) return kGdipOk;
  cairo_save(git->second->cr);
  cairo_translate(git->second->cr, f32(a[2]) + w * 0.5, f32(a[3]) + h * 0.5);
  cairo_scale(git->second->cr, w * 0.5, h * 0.5);
  cairo_arc(git->second->cr, 0.0, 0.0, 1.0, 0.0, 2.0 * 3.14159265358979323846);
  cairo_restore(git->second->cr);
  apply_pen(git->second->cr, *pit->second);
  cairo_stroke(git->second->cr);
  return kGdipOk;
}
uint32_t gp_BitmapSetPixel(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !it->second->scan0) return 2;
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  if (x >= 0 && x < it->second->width && y >= 0 && y < it->second->height) {
    uint32_t px = a[3];
    std::memcpy(it->second->scan0 + y * it->second->stride + x * 4, &px, 4);
  }
  return kGdipOk;
}
uint32_t gp_BitmapLockBits(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipBitmapLockBits(bitmap, rect, flags, format, lockedBitmapData)
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto it = st.images.find(a[0]);
  if (it == st.images.end() || !a[4]) return 2;
  auto* bd = static_cast<uint32_t*>(p32(a[4]));
  int32_t rx = 0, ry = 0, rw = it->second->width, rh = it->second->height;
  if (a[1]) {
    const auto* r = static_cast<const int32_t*>(p32(a[1]));
    rx = std::clamp(r[0], 0, it->second->width);
    ry = std::clamp(r[1], 0, it->second->height);
    rw = std::clamp(r[2], 0, it->second->width - rx);
    rh = std::clamp(r[3], 0, it->second->height - ry);
  }
  bd[0] = static_cast<uint32_t>(rw);
  bd[1] = static_cast<uint32_t>(rh);
  bd[2] = static_cast<uint32_t>(it->second->stride);
  bd[3] = it->second->pixel_format;
  bd[4] = to32(it->second->scan0 ? (it->second->scan0 + ry * it->second->stride + rx * 4) : nullptr);
  bd[5] = 0;
  return kGdipOk;
}
uint32_t gp_BitmapUnlockBits(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.images.find(a[0]); it != st.images.end() && it->second->surf) {
    cairo_surface_mark_dirty(it->second->surf);
  }
  return kGdipOk;
}
uint32_t gp_CreateFromHDC(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCreateFromHDC(hdc, **graphics) — create a scratch 1x1 or 640x480 Cairo graphics target
  if (!a[1]) return 2;
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 64, 64);
  auto* g = new GpGraphicsObj{};
  g->cr = cairo_create(surf);
  cairo_surface_destroy(surf);
  uint32_t id = st.next_id++;
  st.graphics[id] = g;
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}
uint32_t gp_DrawImageRectI(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto iit = st.images.find(a[1]);
  if (git == st.graphics.end() || iit == st.images.end() || !iit->second->surf) return 2;
  int32_t x = static_cast<int32_t>(a[2]), y = static_cast<int32_t>(a[3]);
  int32_t w = static_cast<int32_t>(a[4]), h = static_cast<int32_t>(a[5]);
  if (w <= 0 || h <= 0 || iit->second->width <= 0 || iit->second->height <= 0) return kGdipOk;
  cairo_save(git->second->cr);
  cairo_translate(git->second->cr, x, y);
  cairo_scale(git->second->cr, static_cast<double>(w) / iit->second->width,
              static_cast<double>(h) / iit->second->height);
  cairo_set_source_surface(git->second->cr, iit->second->surf, 0, 0);
  cairo_paint(git->second->cr);
  cairo_restore(git->second->cr);
  return kGdipOk;
}
uint32_t gp_DrawImageI(const uint32_t* a, cpu::Guest32Regs* r) {
  auto& st = state();
  int32_t w = 0, h = 0;
  {
    std::lock_guard<std::mutex> lock(st.mtx);
    if (auto it = st.images.find(a[1]); it != st.images.end()) { w = it->second->width; h = it->second->height; }
  }
  uint32_t ra[6] = {a[0], a[1], a[2], a[3], static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
  return gp_DrawImageRectI(ra, r);
}

uint32_t gp_SetSmoothingMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  if (git != st.graphics.end() && git->second->cr) {
    cairo_set_antialias(git->second->cr, (a[1] == 2 || a[1] == 4) ? CAIRO_ANTIALIAS_BEST : CAIRO_ANTIALIAS_NONE);
  }
  return kGdipOk;
}

uint32_t gp_SetCompositingMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  if (git != st.graphics.end() && git->second->cr) {
    cairo_set_operator(git->second->cr, (a[1] == 1) ? CAIRO_OPERATOR_SOURCE : CAIRO_OPERATOR_OVER);
  }
  return kGdipOk;
}

uint32_t gp_SetWorldTransform(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  auto git = st.graphics.find(a[0]);
  auto mit = st.matrices.find(a[1]);
  if (git != st.graphics.end() && mit != st.matrices.end()) {
    cairo_set_matrix(git->second->cr, &mit->second->m);
  }
  return kGdipOk;
}

} // namespace

void register_wow32_gdiplus() {
  reg32_custom("gdiplus.dll", "GdiplusStartup",               3, gp_GdiplusStartup);
  reg32_custom("gdiplus.dll", "GdiplusShutdown",              1, gp_GdiplusShutdown);
  reg32_custom("gdiplus.dll", "GdipAlloc",                    1, gp_GdipAlloc);
  reg32_custom("gdiplus.dll", "GdipFree",                     1, gp_GdipFree);
  reg32_custom("gdiplus.dll", "GdipCreateBitmapFromScan0",    6, gp_CreateBitmapFromScan0);
  reg32_custom("gdiplus.dll", "GdipDisposeImage",             1, gp_DisposeImage);
  reg32_custom("gdiplus.dll", "GdipGetImageGraphicsContext",  2, gp_GetImageGraphicsContext);
  reg32_custom("gdiplus.dll", "GdipDeleteGraphics",           1, gp_DeleteGraphics);
  reg32_custom("gdiplus.dll", "GdipGraphicsClear",            2, gp_GraphicsClear);
  reg32_custom("gdiplus.dll", "GdipCreateSolidFill",          2, gp_CreateSolidFill);
  reg32_custom("gdiplus.dll", "GdipDeleteBrush",              1, gp_DeleteBrush);
  reg32_custom("gdiplus.dll", "GdipCreatePen1",               4, gp_CreatePen1);
  reg32_custom("gdiplus.dll", "GdipDeletePen",                1, gp_DeletePen);
  reg32_custom("gdiplus.dll", "GdipCreateMatrix",             1, gp_CreateMatrix);
  reg32_custom("gdiplus.dll", "GdipCreateMatrix2",            7, gp_CreateMatrix2);
  reg32_custom("gdiplus.dll", "GdipDeleteMatrix",             1, gp_DeleteMatrix);
  reg32_custom("gdiplus.dll", "GdipCreatePath",               2, gp_CreatePath);
  reg32_custom("gdiplus.dll", "GdipDeletePath",               1, gp_DeletePath);
  reg32_custom("gdiplus.dll", "GdipCreateRegion",             1, gp_CreateRegion);
  reg32_custom("gdiplus.dll", "GdipDeleteRegion",             1, gp_DeleteRegion);
  reg32_custom("gdiplus.dll", "GdipCreateFontFamilyFromName", 3, gp_CreateFontFamilyFromName);
  reg32_custom("gdiplus.dll", "GdipDeleteFontFamily",         1, gp_DeleteFontFamily);
  reg32_custom("gdiplus.dll", "GdipCreateFont",               5, gp_CreateFont);
  reg32_custom("gdiplus.dll", "GdipDeleteFont",               1, gp_DeleteFont);
  reg32_custom("gdiplus.dll", "GdipCreateStringFormat",       3, gp_CreateStringFormat);
  reg32_custom("gdiplus.dll", "GdipDeleteStringFormat",       1, gp_DeleteStringFormat);
  reg32_custom("gdiplus.dll", "GdipNewPrivateFontCollection", 1, gp_NewPrivateFontCollection);
  reg32_custom("gdiplus.dll", "GdipDeletePrivateFontCollection", 1, gp_DeletePrivateFontCollection);
  reg32_custom("gdiplus.dll", "GdipGetImageWidth",            2, gp_GetImageWidth);
  reg32_custom("gdiplus.dll", "GdipGetImageHeight",           2, gp_GetImageHeight);
  reg32_custom("gdiplus.dll", "GdipCreateFromHDC",            2, gp_CreateFromHDC);
  reg32_custom("gdiplus.dll", "GdipBitmapSetPixel",           4, gp_BitmapSetPixel);
  reg32_custom("gdiplus.dll", "GdipBitmapLockBits",           5, gp_BitmapLockBits);
  reg32_custom("gdiplus.dll", "GdipBitmapUnlockBits",         2, gp_BitmapUnlockBits);
  reg32_custom("gdiplus.dll", "GdipFillRectangle",            6, gp_FillRectangle);
  reg32_custom("gdiplus.dll", "GdipFillRectangleI",           6, gp_FillRectangleI);
  reg32_custom("gdiplus.dll", "GdipDrawRectangle",            6, gp_DrawRectangle);
  reg32_custom("gdiplus.dll", "GdipDrawRectangleI",           6, gp_DrawRectangleI);
  reg32_custom("gdiplus.dll", "GdipDrawLine",                 6, gp_DrawLine);
  reg32_custom("gdiplus.dll", "GdipDrawLineI",                6, gp_DrawLineI);
  reg32_custom("gdiplus.dll", "GdipFillEllipse",              6, gp_FillEllipse);
  reg32_custom("gdiplus.dll", "GdipDrawEllipse",              6, gp_DrawEllipse);
  reg32_custom("gdiplus.dll", "GdipDrawImageI",               4, gp_DrawImageI);
  reg32_custom("gdiplus.dll", "GdipDrawImageRectI",           6, gp_DrawImageRectI);
  reg32_custom("gdiplus.dll", "GdipSetSmoothingMode",         2, gp_SetSmoothingMode);
  reg32_custom("gdiplus.dll", "GdipSetCompositingMode",       2, gp_SetCompositingMode);
  reg32_custom("gdiplus.dll", "GdipSetWorldTransform",        2, gp_SetWorldTransform);

  gp::register_gdiplus_paths();
  gp::register_gdiplus_brushes();
  gp::register_gdiplus_text_img();
}

} // namespace urn::win32
