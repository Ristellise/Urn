#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <cairo/cairo.h>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

// Gdiplus Status: 0 = Ok, 2 = InvalidParameter
constexpr uint32_t kGdipOk = 0;

float f32(uint32_t bits) {
  float v = 0.0f;
  std::memcpy(&v, &bits, 4);
  return v;
}

void set_cairo_argb(cairo_t* cr, uint32_t argb) {
  double a = ((argb >> 24) & 0xFFu) / 255.0;
  double r = ((argb >> 16) & 0xFFu) / 255.0;
  double g = ((argb >> 8)  & 0xFFu) / 255.0;
  double b = ( argb        & 0xFFu) / 255.0;
  cairo_set_source_rgba(cr, r, g, b, a);
}

struct GpImageObj {
  cairo_surface_t* surf = nullptr;
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint8_t* scan0 = nullptr;
  bool owns_scan0 = false;
};

struct GpGraphicsObj {
  cairo_t* cr = nullptr;
  GpImageObj* target = nullptr;
};

struct GpBrushObj {
  uint32_t argb = 0xFFFFFFFFu;
};

struct GpPenObj {
  uint32_t argb = 0xFFFFFFFFu;
  float width = 1.0f;
};

struct GpMatrixObj {
  cairo_matrix_t m;
};

struct GpPathCmd {
  uint8_t kind; // 0=move, 1=line, 2=curve, 3=close, 4=rect, 5=ellipse
  float x1, y1, x2, y2, x3, y3;
};

struct GpPathObj {
  std::vector<GpPathCmd> cmds;
  bool has_cur = false;
};

struct GpFontFamilyObj {
  std::string name;
};

struct GpFontObj {
  std::string family;
  float size = 16.0f;
  int32_t style = 0;
};

struct GpStringFormatObj {
  uint32_t flags = 0;
  int32_t align = 0;
  int32_t line_align = 0;
};

struct GpRegionObj {
  float x = 0, y = 0, w = 0, h = 0;
  bool empty = true;
};

struct GpFontCollectionObj {
  std::vector<std::string> families;
};

std::mutex g_gp_mtx;
uint32_t g_next_gp = 0x00600100u;
std::unordered_map<uint32_t, GpImageObj*>          g_gp_images;
std::unordered_map<uint32_t, GpGraphicsObj*>       g_gp_graphics;
std::unordered_map<uint32_t, GpBrushObj*>          g_gp_brushes;
std::unordered_map<uint32_t, GpPenObj*>            g_gp_pens;
std::unordered_map<uint32_t, GpMatrixObj*>         g_gp_matrices;
std::unordered_map<uint32_t, GpPathObj*>           g_gp_paths;
std::unordered_map<uint32_t, GpFontFamilyObj*>     g_gp_families;
std::unordered_map<uint32_t, GpFontObj*>           g_gp_fonts;
std::unordered_map<uint32_t, GpStringFormatObj*>   g_gp_sfs;
std::unordered_map<uint32_t, GpRegionObj*>         g_gp_regions;
std::unordered_map<uint32_t, GpFontCollectionObj*> g_gp_fcolls;

uint32_t gp_GdiplusStartup(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x6D100001u;
  return kGdipOk;
}
uint32_t gp_GdiplusShutdown(const uint32_t*, cpu::Guest32Regs*) { return kGdipOk; }
uint32_t gp_GdipAlloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_malloc(a[0])); }
uint32_t gp_GdipFree(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[0])); return 0; }

uint32_t gp_CreateBitmapFromScan0(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t w = static_cast<int32_t>(a[0]), h = static_cast<int32_t>(a[1]);
  int32_t stride = static_cast<int32_t>(a[2]);
  uint8_t* scan0 = static_cast<uint8_t*>(p32(a[4]));
  if (w <= 0 || h <= 0 || !a[5]) return 2;
  if (stride == 0) stride = w * 4;
  bool owns = false;
  if (!scan0) {
    scan0 = static_cast<uint8_t*>(low32_calloc(1, static_cast<size_t>(std::abs(stride)) * static_cast<size_t>(h)));
    owns = true;
  }
  auto* img = new GpImageObj{};
  img->width = w; img->height = h; img->stride = stride; img->scan0 = scan0; img->owns_scan0 = owns;
  if (stride > 0) {
    img->surf = cairo_image_surface_create_for_data(scan0, CAIRO_FORMAT_ARGB32, w, h, stride);
  } else {
    // Bottom-up DIB: allocate Cairo top-down surface and sync when needed
    img->surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
  }
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_images[id] = img;
  *static_cast<uint32_t*>(p32(a[5])) = id;
  return kGdipOk;
}

uint32_t gp_DisposeImage(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_images.find(a[0]); it != g_gp_images.end()) {
    if (it->second->surf) cairo_surface_destroy(it->second->surf);
    if (it->second->owns_scan0) low32_free(it->second->scan0);
    delete it->second;
    g_gp_images.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_GetImageGraphicsContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto it = g_gp_images.find(a[0]);
  if (it == g_gp_images.end() || !it->second->surf) return 2;
  auto* g = new GpGraphicsObj{cairo_create(it->second->surf), it->second};
  uint32_t id = g_next_gp++;
  g_gp_graphics[id] = g;
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteGraphics(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_graphics.find(a[0]); it != g_gp_graphics.end()) {
    if (it->second->cr) {
      if (it->second->target && it->second->target->surf) cairo_surface_flush(it->second->target->surf);
      cairo_destroy(it->second->cr);
    }
    delete it->second;
    g_gp_graphics.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_GraphicsClear(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto it = g_gp_graphics.find(a[0]);
  if (it == g_gp_graphics.end() || !it->second->cr) return 2;
  cairo_save(it->second->cr);
  cairo_set_operator(it->second->cr, CAIRO_OPERATOR_SOURCE);
  set_cairo_argb(it->second->cr, a[1]);
  cairo_paint(it->second->cr);
  cairo_restore(it->second->cr);
  return kGdipOk;
}

uint32_t gp_CreateSolidFill(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_brushes[id] = new GpBrushObj{a[0]};
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteBrush(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_brushes.find(a[0]); it != g_gp_brushes.end()) {
    delete it->second;
    g_gp_brushes.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreatePen1(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_pens[id] = new GpPenObj{a[0], f32(a[1])};
  *static_cast<uint32_t*>(p32(a[3])) = id;
  return kGdipOk;
}

uint32_t gp_DeletePen(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_pens.find(a[0]); it != g_gp_pens.end()) {
    delete it->second;
    g_gp_pens.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreateMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  auto* m = new GpMatrixObj{};
  cairo_matrix_init_identity(&m->m);
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_matrices[id] = m;
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_CreateMatrix2(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[6]) return 2;
  auto* m = new GpMatrixObj{};
  cairo_matrix_init(&m->m, f32(a[0]), f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]));
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_matrices[id] = m;
  *static_cast<uint32_t*>(p32(a[6])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteMatrix(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_matrices.find(a[0]); it != g_gp_matrices.end()) {
    delete it->second;
    g_gp_matrices.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreatePath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_paths[id] = new GpPathObj{};
  *static_cast<uint32_t*>(p32(a[1])) = id;
  return kGdipOk;
}

uint32_t gp_DeletePath(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_paths.find(a[0]); it != g_gp_paths.end()) {
    delete it->second;
    g_gp_paths.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreateRegion(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_regions[id] = new GpRegionObj{};
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteRegion(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_regions.find(a[0]); it != g_gp_regions.end()) {
    delete it->second;
    g_gp_regions.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreateFontFamilyFromName(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 2;
  std::string nm = a[0] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))) : "sans-serif";
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_families[id] = new GpFontFamilyObj{std::move(nm)};
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteFontFamily(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_families.find(a[0]); it != g_gp_families.end()) {
    delete it->second;
    g_gp_families.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreateFont(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[4]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  std::string fam = "sans-serif";
  if (auto it = g_gp_families.find(a[0]); it != g_gp_families.end()) fam = it->second->name;
  uint32_t id = g_next_gp++;
  g_gp_fonts[id] = new GpFontObj{fam, f32(a[1]), static_cast<int32_t>(a[2])};
  *static_cast<uint32_t*>(p32(a[4])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteFont(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_fonts.find(a[0]); it != g_gp_fonts.end()) {
    delete it->second;
    g_gp_fonts.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_CreateStringFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_sfs[id] = new GpStringFormatObj{a[0], 0, 0};
  *static_cast<uint32_t*>(p32(a[2])) = id;
  return kGdipOk;
}

uint32_t gp_DeleteStringFormat(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_sfs.find(a[0]); it != g_gp_sfs.end()) {
    delete it->second;
    g_gp_sfs.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_NewPrivateFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 2;
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  uint32_t id = g_next_gp++;
  g_gp_fcolls[id] = new GpFontCollectionObj{};
  *static_cast<uint32_t*>(p32(a[0])) = id;
  return kGdipOk;
}

uint32_t gp_DeletePrivateFontCollection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return kGdipOk;
  uint32_t id = *static_cast<uint32_t*>(p32(a[0]));
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  if (auto it = g_gp_fcolls.find(id); it != g_gp_fcolls.end()) {
    delete it->second;
    g_gp_fcolls.erase(it);
  }
  return kGdipOk;
}

uint32_t gp_GetImageWidth(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto it = g_gp_images.find(a[0]);
  if (it == g_gp_images.end() || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(it->second->width);
  return kGdipOk;
}

uint32_t gp_GetImageHeight(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto it = g_gp_images.find(a[0]);
  if (it == g_gp_images.end() || !a[1]) return 2;
  *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(it->second->height);
  return kGdipOk;
}

uint32_t gp_FillRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto git = g_gp_graphics.find(a[0]);
  auto bit = g_gp_brushes.find(a[1]);
  if (git == g_gp_graphics.end() || bit == g_gp_brushes.end()) return 2;
  set_cairo_argb(git->second->cr, bit->second->argb);
  cairo_rectangle(git->second->cr, f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]));
  cairo_fill(git->second->cr);
  return kGdipOk;
}

uint32_t gp_DrawRectangle(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto git = g_gp_graphics.find(a[0]);
  auto pit = g_gp_pens.find(a[1]);
  if (git == g_gp_graphics.end() || pit == g_gp_pens.end()) return 2;
  set_cairo_argb(git->second->cr, pit->second->argb);
  cairo_set_line_width(git->second->cr, pit->second->width);
  cairo_rectangle(git->second->cr, f32(a[2]), f32(a[3]), f32(a[4]), f32(a[5]));
  cairo_stroke(git->second->cr);
  return kGdipOk;
}

uint32_t gp_SetSmoothingMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto git = g_gp_graphics.find(a[0]);
  if (git != g_gp_graphics.end() && git->second->cr) {
    cairo_set_antialias(git->second->cr, (a[1] == 2 || a[1] == 4) ? CAIRO_ANTIALIAS_BEST : CAIRO_ANTIALIAS_NONE);
  }
  return kGdipOk;
}

uint32_t gp_SetCompositingMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto git = g_gp_graphics.find(a[0]);
  if (git != g_gp_graphics.end() && git->second->cr) {
    cairo_set_operator(git->second->cr, (a[1] == 1) ? CAIRO_OPERATOR_SOURCE : CAIRO_OPERATOR_OVER);
  }
  return kGdipOk;
}

uint32_t gp_SetWorldTransform(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_gp_mtx);
  auto git = g_gp_graphics.find(a[0]);
  auto mit = g_gp_matrices.find(a[1]);
  if (git != g_gp_graphics.end() && mit != g_gp_matrices.end()) {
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
  reg32_custom("gdiplus.dll", "GdipFillRectangle",            6, gp_FillRectangle);
  reg32_custom("gdiplus.dll", "GdipDrawRectangle",            6, gp_DrawRectangle);
  reg32_custom("gdiplus.dll", "GdipSetSmoothingMode",         2, gp_SetSmoothingMode);
  reg32_custom("gdiplus.dll", "GdipSetCompositingMode",       2, gp_SetCompositingMode);
  reg32_custom("gdiplus.dll", "GdipSetWorldTransform",        2, gp_SetWorldTransform);
}

} // namespace urn::win32
