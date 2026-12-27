#include "ashes/gpu/gdiplus_internal.hpp"
#include "ashes/gpu/gdi_internal.hpp"
#include <algorithm>
#include "common/log.hpp"

namespace urn::win32 {

namespace gp {

GpState& state() {
  static GpState s;
  return s;
}

bool gdiplus_trace_enabled() {
  static int v = []() {
    const char* e = std::getenv("URN_GDI_TRACE");
    return (e && *e && *e != '0') ? 1 : 0;
  }();
  return v != 0;
}

void sync_image_to_guest(GpImageObj* img) {
  if (!img || !img->guest_scan0 || !img->scan0 || img->width <= 0 || img->height <= 0) return;
  if (img->surf) cairo_surface_flush(img->surf);
  const int32_t w = img->width, h = img->height;
  const int32_t dst_st = img->guest_stride;
  for (int32_t y = 0; y < h; ++y) {
    const uint8_t* sr = img->scan0 + static_cast<ptrdiff_t>(y) * img->stride;
    uint8_t* dr = img->guest_scan0 + static_cast<ptrdiff_t>(y) * dst_st;
    if (img->pixel_format == 0x00021808u) {
      for (int32_t x = 0; x < w; ++x) {
        dr[x * 3 + 0] = sr[x * 4 + 0];
        dr[x * 3 + 1] = sr[x * 4 + 1];
        dr[x * 3 + 2] = sr[x * 4 + 2];
      }
    } else {
      std::memcpy(dr, sr, static_cast<size_t>(w) * 4);
    }
  }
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
  int32_t in_stride = static_cast<int32_t>(a[2]);
  uint32_t fmt = a[3] ? a[3] : 0x0026200Au;
  uint32_t scan0_32 = a[4], out32 = a[5];
  if (w <= 0 || h <= 0 || !out32) return 2;
  auto* img = new GpImageObj{};
  img->width = w; img->height = h;
  img->pixel_format = fmt;
  if (scan0_32 && fmt != 0x00021808u && fmt != 0x00030803u && in_stride >= w * 4) {
    img->stride = in_stride;
    img->scan0 = static_cast<uint8_t*>(p32(scan0_32));
    img->owns_scan0 = false;
  } else {
    img->stride = w * 4;
    img->scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(img->stride) * static_cast<size_t>(h)));
    img->owns_scan0 = true;
    if (scan0_32) {
      auto* src = static_cast<uint8_t*>(p32(scan0_32));
      int32_t src_st = in_stride ? in_stride : ((fmt == 0x00021808u) ? ((w * 3 + 3) & ~3) : (w * 4));
      img->guest_scan0 = src;
      img->guest_stride = src_st;
      // In GDI+ Bitmap(w, h, stride, fmt, scan0), scan0 ALWAYS points to row 0 (highest address
      // when stride < 0 for bottom-up DIBs / KirikiriZ layers), so row y is at scan0 + y * stride!
      for (int32_t y = 0; y < h; ++y) {
        const uint8_t* sr = src + static_cast<ptrdiff_t>(y) * src_st;
        uint8_t* dr = img->scan0 + static_cast<ptrdiff_t>(y) * img->stride;
        if (fmt == 0x00021808u) {
          for (int32_t x = 0; x < w; ++x) {
            dr[x * 4 + 0] = sr[x * 3 + 0];
            dr[x * 4 + 1] = sr[x * 3 + 1];
            dr[x * 4 + 2] = sr[x * 3 + 2];
            dr[x * 4 + 3] = 0xFF;
          }
        } else {
          std::memcpy(dr, sr, static_cast<size_t>(w) * 4);
        }
      }
    }
  }
  if (gdiplus_trace_enabled()) {
    URN_INFO("gdip", "CreateBitmapFromScan0(%dx%d stride=%d fmt=0x%x scan0=0x%x)", w, h, in_stride, fmt, scan0_32);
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
    sync_image_to_guest(it->second);
    if (it->second->lock_owns_buf && it->second->lock_buf) low32_free(it->second->lock_buf);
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
    if (it->second->target) sync_image_to_guest(it->second->target);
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
  std::string nm = a[0] ? wstr32_to_utf8(a[0]) : "sans-serif";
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
  if (it == st.images.end() || !a[4] || !it->second->scan0) return 2;
  auto* img = it->second;
  if (img->surf) cairo_surface_flush(img->surf);
  auto* bd = static_cast<uint32_t*>(p32(a[4]));
  int32_t rx = 0, ry = 0, rw = img->width, rh = img->height;
  if (a[1]) {
    const auto* r = static_cast<const int32_t*>(p32(a[1]));
    rx = std::clamp(r[0], 0, img->width);
    ry = std::clamp(r[1], 0, img->height);
    rw = std::clamp(r[2], 0, img->width - rx);
    rh = std::clamp(r[3], 0, img->height - ry);
  }
  uint32_t flags = a[2];
  uint32_t req_fmt = a[3] ? a[3] : img->pixel_format;
  const bool user_buf = (flags & 4u) != 0 && bd[4] != 0;

  int32_t lstride = 0;
  if (req_fmt == 0x00021808u)      lstride = ((rw * 3 + 3) & ~3); // PixelFormat24bppRGB
  else if (req_fmt == 0x00030803u) lstride = ((rw + 3) & ~3);     // PixelFormat8bppIndexed
  else                             lstride = rw * 4;              // 32bpp RGB / ARGB / PARGB

  if (img->lock_owns_buf && img->lock_buf) {
    low32_free(img->lock_buf);
    img->lock_buf = nullptr;
    img->lock_owns_buf = false;
  }

  // Fast zero-copy path only for 32bppPARGB without user buffer
  if (!user_buf && req_fmt == 0x000E200Bu) {
    bd[0] = static_cast<uint32_t>(rw);
    bd[1] = static_cast<uint32_t>(rh);
    bd[2] = static_cast<uint32_t>(img->stride);
    bd[3] = req_fmt;
    bd[4] = to32(img->scan0 + ry * img->stride + rx * 4);
    bd[5] = 0;
    img->lock_flags = 0;
    return kGdipOk;
  }

  uint8_t* lbuf = nullptr;
  if (user_buf) {
    lbuf = static_cast<uint8_t*>(p32(bd[4]));
    if (bd[2] != 0) lstride = static_cast<int32_t>(bd[2]);
    img->lock_owns_buf = false;
  } else {
    size_t bytes = static_cast<size_t>(std::max(1, lstride)) * static_cast<size_t>(std::max(1, rh));
    lbuf = static_cast<uint8_t*>(low32_calloc(1, bytes));
    if (!lbuf) return 3;
    img->lock_owns_buf = true;
  }

  // Convert internal premultiplied Cairo ARGB32 -> requested guest pixel format
  if ((flags & 1u) || !(flags & 2u)) {
    const int32_t abs_st = std::abs(lstride);
    for (int32_t y = 0; y < rh; ++y) {
      const uint8_t* sr = img->scan0 + (ry + y) * img->stride + rx * 4;
      uint8_t* dr = lbuf + (lstride < 0 ? (rh - 1 - y) * abs_st : y * abs_st);
      if (req_fmt == 0x00021808u) { // 24bpp BGR
        for (int32_t x = 0; x < rw; ++x) {
          uint32_t al = sr[x * 4 + 3];
          if (al == 255) {
            dr[x * 3 + 0] = sr[x * 4 + 0];
            dr[x * 3 + 1] = sr[x * 4 + 1];
            dr[x * 3 + 2] = sr[x * 4 + 2];
          } else if (al > 0) {
            dr[x * 3 + 0] = static_cast<uint8_t>(std::min<uint32_t>(255, (sr[x * 4 + 0] * 255 + al / 2) / al));
            dr[x * 3 + 1] = static_cast<uint8_t>(std::min<uint32_t>(255, (sr[x * 4 + 1] * 255 + al / 2) / al));
            dr[x * 3 + 2] = static_cast<uint8_t>(std::min<uint32_t>(255, (sr[x * 4 + 2] * 255 + al / 2) / al));
          } else {
            dr[x * 3 + 0] = dr[x * 3 + 1] = dr[x * 3 + 2] = 0;
          }
        }
      } else if (req_fmt == 0x00030803u) { // 8bpp
        for (int32_t x = 0; x < rw; ++x) dr[x] = sr[x * 4 + 0];
      } else if (req_fmt == 0x000E200Bu) { // 32bpp PARGB
        std::memcpy(dr, sr, static_cast<size_t>(rw) * 4);
      } else { // 32bpp ARGB / 32bpp RGB (un-premultiply)
        for (int32_t x = 0; x < rw; ++x) {
          uint32_t al = sr[x * 4 + 3];
          if (al == 255) {
            std::memcpy(dr + x * 4, sr + x * 4, 4);
          } else if (al > 0) {
            dr[x * 4 + 0] = static_cast<uint8_t>(std::min<uint32_t>(255, (sr[x * 4 + 0] * 255 + al / 2) / al));
            dr[x * 4 + 1] = static_cast<uint8_t>(std::min<uint32_t>(255, (sr[x * 4 + 1] * 255 + al / 2) / al));
            dr[x * 4 + 2] = static_cast<uint8_t>(std::min<uint32_t>(255, (sr[x * 4 + 2] * 255 + al / 2) / al));
            dr[x * 4 + 3] = (req_fmt == 0x00022009u) ? 0xFF : static_cast<uint8_t>(al);
          } else {
            dr[x * 4 + 0] = dr[x * 4 + 1] = dr[x * 4 + 2] = 0;
            dr[x * 4 + 3] = (req_fmt == 0x00022009u) ? 0xFF : 0;
          }
        }
      }
    }
  }

  img->lock_buf = lbuf;
  img->lock_x = rx; img->lock_y = ry; img->lock_w = rw; img->lock_h = rh;
  img->lock_stride = lstride;
  img->lock_flags = flags;
  img->lock_fmt = req_fmt;

  bd[0] = static_cast<uint32_t>(rw);
  bd[1] = static_cast<uint32_t>(rh);
  bd[2] = static_cast<uint32_t>(lstride);
  bd[3] = req_fmt;
  bd[4] = to32(lbuf);
  bd[5] = 0;
  return kGdipOk;
}
uint32_t gp_BitmapUnlockBits(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto it = st.images.find(a[0]); it != st.images.end()) {
    auto* img = it->second;
    if (img->lock_buf && img->scan0 && (img->lock_flags & 2u)) {
      const int32_t abs_st = std::abs(img->lock_stride);
      for (int32_t y = 0; y < img->lock_h; ++y) {
        const uint8_t* sr = img->lock_buf + (img->lock_stride < 0 ? (img->lock_h - 1 - y) * abs_st : y * abs_st);
        uint8_t* dr = img->scan0 + (img->lock_y + y) * img->stride + img->lock_x * 4;
        if (img->lock_fmt == 0x00021808u) { // 24bpp BGR -> premul BGRA (opaque)
          for (int32_t x = 0; x < img->lock_w; ++x) {
            dr[x * 4 + 0] = sr[x * 3 + 0];
            dr[x * 4 + 1] = sr[x * 3 + 1];
            dr[x * 4 + 2] = sr[x * 3 + 2];
            dr[x * 4 + 3] = 0xFF;
          }
        } else if (img->lock_fmt == 0x00030803u) {
          for (int32_t x = 0; x < img->lock_w; ++x) {
            dr[x * 4 + 0] = dr[x * 4 + 1] = dr[x * 4 + 2] = sr[x];
            dr[x * 4 + 3] = 0xFF;
          }
        } else if (img->lock_fmt == 0x000E200Bu) {
          std::memcpy(dr, sr, static_cast<size_t>(img->lock_w) * 4);
        } else if (img->lock_fmt == 0x00022009u) { // 32bpp RGB (opaque)
          for (int32_t x = 0; x < img->lock_w; ++x) {
            dr[x * 4 + 0] = sr[x * 4 + 0];
            dr[x * 4 + 1] = sr[x * 4 + 1];
            dr[x * 4 + 2] = sr[x * 4 + 2];
            dr[x * 4 + 3] = 0xFF;
          }
        } else { // 32bpp straight ARGB -> premul BGRA
          for (int32_t x = 0; x < img->lock_w; ++x) {
            uint32_t al = sr[x * 4 + 3];
            dr[x * 4 + 0] = static_cast<uint8_t>((sr[x * 4 + 0] * al + 127) / 255);
            dr[x * 4 + 1] = static_cast<uint8_t>((sr[x * 4 + 1] * al + 127) / 255);
            dr[x * 4 + 2] = static_cast<uint8_t>((sr[x * 4 + 2] * al + 127) / 255);
            dr[x * 4 + 3] = static_cast<uint8_t>(al);
          }
        }
      }
    }
    if (img->lock_owns_buf && img->lock_buf) low32_free(img->lock_buf);
    img->lock_buf = nullptr;
    img->lock_owns_buf = false;
    img->lock_flags = 0;
    if (img->surf) cairo_surface_mark_dirty(img->surf);
  }
  return kGdipOk;
}
uint32_t gp_CreateFromHDC(const uint32_t* a, cpu::Guest32Regs*) {
  // GdipCreateFromHDC(hdc, **graphics) — wrap the GDI DC's selected 32bpp DIB if present
  if (!a[1]) return 2;
  cairo_surface_t* surf = nullptr;
  {
    std::lock_guard<std::mutex> glock(gdi32_impl::gdi_mutex());
    if (auto* dc = gdi32_impl::find_gdi_dc_locked(a[0]); dc && dc->selected_bmp) {
      if (auto* obj = gdi32_impl::find_gdi_obj_locked(dc->selected_bmp);
          obj && obj->kind == gdi32_impl::GdiObjKind::Bitmap &&
          obj->bmp.bits && obj->bmp.width > 0 && obj->bmp.height > 0 && obj->bmp.bpp == 32) {
        surf = cairo_image_surface_create_for_data(
            obj->bmp.bits, CAIRO_FORMAT_ARGB32, obj->bmp.width, obj->bmp.height, obj->bmp.stride);
      }
    }
  }
  if (!surf) surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 64, 64);
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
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

uint32_t gp_SetInterpolationMode(const uint32_t* a, cpu::Guest32Regs*) {
  auto& st = state();
  std::lock_guard<std::mutex> lock(st.mtx);
  if (auto git = st.graphics.find(a[0]); git != st.graphics.end()) {
    git->second->interp_mode = static_cast<int32_t>(a[1]);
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
  reg32_custom("gdiplus.dll", "GdipSetInterpolationMode",     2, gp_SetInterpolationMode);
  reg32_custom("gdiplus.dll", "GdipSetWorldTransform",        2, gp_SetWorldTransform);

  gp::register_gdiplus_paths();
  gp::register_gdiplus_brushes();
  gp::register_gdiplus_text_img();
}

} // namespace urn::win32
