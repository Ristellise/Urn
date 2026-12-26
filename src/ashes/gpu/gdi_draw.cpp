#include "ashes/gpu/gdi_internal.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace urn::win32::gdi32_impl {

namespace {

struct LOGFONTA32 {
  int32_t lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
  uint8_t lfItalic, lfUnderline, lfStrikeOut, lfCharSet;
  uint8_t lfOutPrecision, lfClipPrecision, lfQuality, lfPitchAndFamily;
  char    lfFaceName[32];
};

struct TEXTMETRICA32 {
  int32_t tmHeight, tmAscent, tmDescent, tmInternalLeading, tmExternalLeading;
  int32_t tmAveCharWidth, tmMaxCharWidth, tmWeight, tmOverhang;
  int32_t tmDigitizedAspectX, tmDigitizedAspectY;
  uint8_t tmFirstChar, tmLastChar, tmDefaultChar, tmBreakChar;
  uint8_t tmItalic, tmUnderlined, tmStruckOut, tmPitchAndFamily, tmCharSet;
};
static_assert(sizeof(TEXTMETRICA32) == 56);

uint32_t g_CreateFontIndirectA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const auto* la = static_cast<const LOGFONTA32*>(p32(a[0]));
  LOGFONTW32 lw{};
  std::memcpy(&lw, la, 28);
  std::u16string w = utf::ansi_to_utf16(std::string_view(la->lfFaceName, strnlen(la->lfFaceName, 32)));
  size_t c = std::min<size_t>(31, w.size());
  if (c > 0) std::memcpy(lw.lfFaceName, w.data(), c * 2);
  return gdi32_create_font_indirect_w_impl(&lw);
}

uint32_t g_CreateFontA(const uint32_t* a, cpu::Guest32Regs*) {
  LOGFONTW32 lw{};
  lw.lfHeight      = static_cast<int32_t>(a[0]);
  lw.lfWidth       = static_cast<int32_t>(a[1]);
  lw.lfEscapement  = static_cast<int32_t>(a[2]);
  lw.lfOrientation = static_cast<int32_t>(a[3]);
  lw.lfWeight      = static_cast<int32_t>(a[4]);
  lw.lfItalic      = static_cast<uint8_t>(a[5] != 0);
  lw.lfUnderline   = static_cast<uint8_t>(a[6] != 0);
  lw.lfStrikeOut   = static_cast<uint8_t>(a[7] != 0);
  lw.lfCharSet     = static_cast<uint8_t>(a[8]);
  if (a[13]) {
    std::u16string w = utf::ansi_to_utf16(static_cast<const char*>(p32(a[13])));
    size_t c = std::min<size_t>(31, w.size());
    if (c > 0) std::memcpy(lw.lfFaceName, w.data(), c * 2);
  }
  return gdi32_create_font_indirect_w_impl(&lw);
}

uint32_t g_GetTextMetricsA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  TEXTMETRICW32 tw{};
  if (!gdi32_get_text_metrics_w_impl(a[0], &tw)) return 0;
  auto* ta = static_cast<TEXTMETRICA32*>(p32(a[1]));
  std::memcpy(ta, &tw, 44);
  ta->tmFirstChar = 32; ta->tmLastChar = 255; ta->tmDefaultChar = '?'; ta->tmBreakChar = ' ';
  ta->tmItalic = tw.tmItalic; ta->tmUnderlined = tw.tmUnderlined; ta->tmStruckOut = tw.tmStruckOut;
  ta->tmPitchAndFamily = tw.tmPitchAndFamily; ta->tmCharSet = tw.tmCharSet;
  return 1;
}

uint32_t g_GetTextExtentPoint32A(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  const char* s = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  int32_t cnt = static_cast<int32_t>(a[2]);
  std::u16string w = (cnt > 0) ? utf::ansi_to_utf16(std::string_view(s, static_cast<size_t>(cnt))) : std::u16string{};
  return gdi32_get_text_extent_w_impl(a[0], w.c_str(), static_cast<int32_t>(w.size()), static_cast<int32_t*>(p32(a[3])));
}

uint32_t g_GetObjectA(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(a[0]);
  if (!o) {
    // Stock font / brush fallback
    if (a[0] >= 0x80000000u && a[2] && a[1] >= sizeof(LOGFONTA32)) {
      auto* lf = static_cast<LOGFONTA32*>(p32(a[2]));
      std::memset(lf, 0, sizeof(*lf));
      lf->lfHeight = -12; lf->lfWeight = 400; lf->lfCharSet = 128;
      std::strncpy(lf->lfFaceName, "MS UI Gothic", 31);
      return sizeof(LOGFONTA32);
    }
    return 0;
  }
  if (o->kind == GdiObjKind::Bitmap) {
    struct BITMAP32 { int32_t bmType, bmWidth, bmHeight, bmWidthBytes; uint16_t bmPlanes, bmBitsPixel; uint32_t bmBits; };
    if (!a[2]) return sizeof(BITMAP32);
    BITMAP32 bm{0, o->bmp.width, o->bmp.height, o->bmp.stride, 1, o->bmp.bpp, to32(o->bmp.bits)};
    uint32_t n = std::min<uint32_t>(a[1], sizeof(bm));
    std::memcpy(p32(a[2]), &bm, n);
    return n;
  }
  if (o->kind == GdiObjKind::Font) {
    if (!a[2]) return sizeof(LOGFONTA32);
    LOGFONTA32 lf{};
    lf.lfHeight = o->font.raw_lf_height; lf.lfWeight = o->font.weight;
    lf.lfItalic = o->font.italic ? 1 : 0; lf.lfCharSet = 128;
    std::strncpy(lf.lfFaceName, o->font.face_name.c_str(), 31);
    uint32_t n = std::min<uint32_t>(a[1], sizeof(lf));
    std::memcpy(p32(a[2]), &lf, n);
    return n;
  }
  if (o->kind == GdiObjKind::Brush || o->kind == GdiObjKind::Pen) {
    uint32_t lb[3] = {0, o->brush_color, 0};
    if (!a[2]) return 12;
    uint32_t n = std::min<uint32_t>(a[1], 12u);
    std::memcpy(p32(a[2]), lb, n);
    return n;
  }
  return 0;
}

uint32_t g_CreateBrushIndirect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = new GdiObj{GdiObjKind::Brush, {}, {}, 0x00FFFFFFu};
  if (a[0]) o->brush_color = static_cast<const uint32_t*>(p32(a[0]))[1];
  return alloc_gdi_obj(o);
}

uint32_t g_CreatePenIndirect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* o = new GdiObj{GdiObjKind::Pen, {}, {}, 0x00000000u};
  if (a[0]) o->brush_color = static_cast<const uint32_t*>(p32(a[0]))[3];
  return alloc_gdi_obj(o);
}

uint32_t g_CreatePalette(const uint32_t*, cpu::Guest32Regs*) {
  return alloc_gdi_obj(new GdiObj{GdiObjKind::Palette, {}, {}, 0});
}

uint32_t g_GetDIBits(const uint32_t* a, cpu::Guest32Regs*) {
  // int GetDIBits(hdc, hbm, start, cLines, lpvBits, lpbmi, usage)
  if (!a[5]) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(a[1]);
  if (!o || o->kind != GdiObjKind::Bitmap) return 0;
  auto* bmi = static_cast<uint32_t*>(p32(a[5]));
  if (!a[4]) {
    bmi[1] = static_cast<uint32_t>(o->bmp.width);
    bmi[2] = static_cast<uint32_t>(o->bmp.height);
    uint16_t pl = 1, bpp = o->bmp.bpp;
    std::memcpy(reinterpret_cast<uint8_t*>(bmi) + 12, &pl, 2);
    std::memcpy(reinterpret_cast<uint8_t*>(bmi) + 14, &bpp, 2);
    bmi[4] = 0; // BI_RGB
    bmi[5] = static_cast<uint32_t>(o->bmp.stride * o->bmp.height);
    return 1;
  }
  if (!o->bmp.bits) return 0;
  int32_t start = static_cast<int32_t>(a[2]);
  int32_t lines = std::min<int32_t>(static_cast<int32_t>(a[3]), std::max(0, o->bmp.height - start));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  bool bottom_up = (raw_h > 0);
  auto* dst = static_cast<uint8_t*>(p32(a[4]));
  for (int32_t y = 0; y < lines; ++y) {
    int32_t sy = bottom_up ? (o->bmp.height - 1 - (start + y)) : (start + y);
    if (sy >= 0 && sy < o->bmp.height) {
      std::memcpy(dst + y * o->bmp.stride, o->bmp.bits + sy * o->bmp.stride, static_cast<size_t>(o->bmp.stride));
    }
  }
  return static_cast<uint32_t>(lines);
}

uint32_t g_GetBitmapBits(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(a[0]);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits || !a[2]) return 0;
  size_t tot = static_cast<size_t>(o->bmp.stride) * static_cast<size_t>(o->bmp.height);
  size_t n = std::min<size_t>(tot, a[1]);
  std::memcpy(p32(a[2]), o->bmp.bits, n);
  return static_cast<uint32_t>(n);
}

uint32_t g_MoveToEx(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(a[0])) {
    if (a[3]) { auto* p = static_cast<int32_t*>(p32(a[3])); p[0] = dc->cur_x; p[1] = dc->cur_y; }
    dc->cur_x = static_cast<int32_t>(a[1]);
    dc->cur_y = static_cast<int32_t>(a[2]);
  }
  return 1;
}

uint32_t g_GetCurrentPositionEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* p = static_cast<int32_t*>(p32(a[1]));
  if (auto* dc = find_gdi_dc_locked(a[0])) { p[0] = dc->cur_x; p[1] = dc->cur_y; }
  else { p[0] = 0; p[1] = 0; }
  return 1;
}

uint32_t g_SetROP2(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(a[0])) {
    int32_t prev = dc->rop2; dc->rop2 = static_cast<int32_t>(a[1]); return static_cast<uint32_t>(prev);
  }
  return 13;
}

uint32_t g_SetStretchBltMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(a[0])) {
    int32_t prev = dc->stretch_mode; dc->stretch_mode = static_cast<int32_t>(a[1]); return static_cast<uint32_t>(prev);
  }
  return 1;
}

uint32_t g_GetPointZero(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 8);
  return 1;
}
uint32_t g_SetOrgEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) std::memset(p32(a[3]), 0, 8);
  return 1;
}
uint32_t g_GetClipBox(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* r = static_cast<int32_t*>(p32(a[1]));
    r[0] = 0; r[1] = 0; r[2] = 1024; r[3] = 768;
    std::lock_guard<std::mutex> lock(gdi_mutex());
    if (auto* dc = find_gdi_dc_locked(a[0]); dc && dc->selected_bmp) {
      if (auto* o = find_gdi_obj_locked(dc->selected_bmp); o && o->kind == GdiObjKind::Bitmap) {
        r[2] = o->bmp.width; r[3] = o->bmp.height;
      }
    }
  }
  return 2; // SIMPLEREGION
}

uint32_t g_PatBlt(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc || !dc->selected_bmp) return 1;
  auto* o = find_gdi_obj_locked(dc->selected_bmp);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 1;
  uint32_t col = 0;
  if (a[5] == 0x00FF0062u /*WHITENESS*/) col = 0x00FFFFFFu;
  else if (a[5] != 0x00000042u /*BLACKNESS*/ && dc->selected_brush) {
    if (auto* b = find_gdi_obj_locked(dc->selected_brush); b && b->kind == GdiObjKind::Brush) col = b->brush_color;
  }
  int32_t x0 = std::clamp<int32_t>(static_cast<int32_t>(a[1]), 0, o->bmp.width);
  int32_t y0 = std::clamp<int32_t>(static_cast<int32_t>(a[2]), 0, o->bmp.height);
  int32_t x1 = std::clamp<int32_t>(x0 + static_cast<int32_t>(a[3]), 0, o->bmp.width);
  int32_t y1 = std::clamp<int32_t>(y0 + static_cast<int32_t>(a[4]), 0, o->bmp.height);
  uint8_t cb = static_cast<uint8_t>((col >> 16) & 0xFF);
  uint8_t cg = static_cast<uint8_t>((col >> 8) & 0xFF);
  uint8_t cr = static_cast<uint8_t>(col & 0xFF);
  for (int32_t y = y0; y < y1; ++y) {
    int32_t row_idx = o->bmp.bottom_up ? (o->bmp.height - 1 - y) : y;
    uint8_t* base = o->bmp.bits + row_idx * o->bmp.stride;
    if (o->bmp.bpp == 32) {
      uint8_t* row = base + x0 * 4;
      for (int32_t x = x0; x < x1; ++x, row += 4) { row[0] = cb; row[1] = cg; row[2] = cr; row[3] = 0xFF; }
    } else if (o->bmp.bpp == 24) {
      uint8_t* row = base + x0 * 3;
      for (int32_t x = x0; x < x1; ++x, row += 3) { row[0] = cb; row[1] = cg; row[2] = cr; }
    } else if (o->bmp.bpp == 16) {
      uint16_t px = static_cast<uint16_t>(((cr >> 3) << 11) | ((cg >> 2) << 5) | (cb >> 3));
      uint8_t* row = base + x0 * 2;
      for (int32_t x = x0; x < x1; ++x, row += 2) std::memcpy(row, &px, 2);
    } else if (o->bmp.bpp == 8) {
      uint8_t lum = static_cast<uint8_t>((cr * 77u + cg * 150u + cb * 29u) >> 8);
      if (x1 > x0) std::memset(base + x0, lum, static_cast<size_t>(x1 - x0));
    }
  }
  return 1;
}

uint32_t g_GetROP2(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(a[0])) return static_cast<uint32_t>(dc->rop2);
  return 13u; // R2_COPYPEN
}
uint32_t g_CreateDC(const uint32_t*, cpu::Guest32Regs*) {
  // Return display screen DC (0x00DC0001) so GetDeviceCaps / font enumeration work directly.
  return 0x00DC0001u;
}
uint32_t g_CreatePen(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Pen;
  obj->brush_color = a[2];
  return alloc_gdi_obj(obj);
}
uint32_t g_GetRgnBox(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* o = find_gdi_obj_locked(a[0]); o && o->kind == GdiObjKind::Region) {
    if (a[1]) std::memcpy(p32(a[1]), o->rgn_rect, 16);
    bool empty = (o->rgn_rect[2] <= o->rgn_rect[0] || o->rgn_rect[3] <= o->rgn_rect[1]);
    return empty ? 1u : 2u;
  }
  if (a[1]) std::memset(p32(a[1]), 0, 16);
  return 1u;
}
uint32_t g_SetDIBits(const uint32_t* a, cpu::Guest32Regs*) {
  // int SetDIBits(hdc, hbm, start, cLines, lpBits, lpbmi, ColorUse)
  if (!a[4] || !a[5]) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(a[1]);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 0;
  const auto* bmi = static_cast<const uint32_t*>(p32(a[5]));
  int32_t bw = std::min(o->bmp.width, static_cast<int32_t>(bmi[1]));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  int32_t bh = std::min(o->bmp.height, std::abs(raw_h));
  uint32_t lines = std::min<uint32_t>(a[3], static_cast<uint32_t>(bh));
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  if (bpp == 32 && o->bmp.bpp == 32 && bw > 0) {
    const auto* src = static_cast<const uint8_t*>(p32(a[4]));
    for (uint32_t y = 0; y < lines; ++y) {
      int32_t drow = (raw_h > 0) ? (bh - 1 - static_cast<int32_t>(y)) : static_cast<int32_t>(y);
      if (drow >= 0 && drow < o->bmp.height) {
        std::memcpy(o->bmp.bits + drow * o->bmp.stride, src + static_cast<size_t>(y) * bw * 4,
                    static_cast<size_t>(bw) * 4);
      }
    }
  }
  return lines;
}
uint32_t g_SetBitmapBits(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[1] == 0) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(a[0]);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 0;
  size_t cap = static_cast<size_t>(o->bmp.stride) * static_cast<size_t>(o->bmp.height);
  size_t n = std::min<size_t>(a[1], cap);
  std::memcpy(o->bmp.bits, p32(a[2]), n);
  return static_cast<uint32_t>(n);
}
uint32_t g_CreateBitmapIndirect(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const auto* bm = static_cast<const int32_t*>(p32(a[0]));
  int32_t w = std::max(1, bm[1]), h = std::max(1, bm[2]);
  return gdi_create_compatible_bitmap_core(w, h);
}
uint32_t g_CreateHatchBrush(const uint32_t* a, cpu::Guest32Regs*)   { return gdi_create_solid_brush_core(a[1]); }
uint32_t g_CreatePatternBrush(const uint32_t*, cpu::Guest32Regs*)   { return gdi_create_solid_brush_core(0x00FFFFFFu); }
uint32_t g_ExtCreatePen(const uint32_t* a, cpu::Guest32Regs*)       { return gdi_create_pen_core(static_cast<int32_t>(a[0]), static_cast<int32_t>(a[1]), 0u); }
uint32_t g_GetStretchBltMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(a[0]);
  return dc ? static_cast<uint32_t>(dc->stretch_mode) : 1u;
}
uint32_t g_SetMapMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc) return 1u;
  int32_t prev = dc->map_mode;
  dc->map_mode = static_cast<int32_t>(a[1]);
  return static_cast<uint32_t>(prev);
}
uint32_t g_GetMapMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(a[0]);
  return dc ? static_cast<uint32_t>(dc->map_mode) : 1u;
}
uint32_t g_SetGraphicsMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(a[0]);
  if (!dc) return 1u;
  int32_t prev = dc->graphics_mode;
  dc->graphics_mode = static_cast<int32_t>(a[1]);
  return static_cast<uint32_t>(prev);
}
uint32_t g_GetGraphicsMode(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(a[0]);
  return dc ? static_cast<uint32_t>(dc->graphics_mode) : 1u;
}
uint32_t g_GetExtOne(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* sz = static_cast<int32_t*>(p32(a[1]));
    sz[0] = 1; sz[1] = 1;
  }
  return 1;
}
uint32_t g_GetWorldTransform(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    auto* xf = static_cast<float*>(p32(a[1]));
    xf[0] = 1.0f; xf[1] = 0.0f; xf[2] = 0.0f; xf[3] = 1.0f; xf[4] = 0.0f; xf[5] = 0.0f;
  }
  return 1;
}

uint32_t g_Ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t g_Ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t g_Ret2(const uint32_t*, cpu::Guest32Regs*) { return 2; }
uint32_t g_SelectPalette(const uint32_t* a, cpu::Guest32Regs*) { return a[1]; }

} // namespace

void register_wow32_gdi32_draw() {
  reg32_custom("gdi32.dll", "CreateFontA",                 14, g_CreateFontA);
  reg32_custom("gdi32.dll", "CreateFontIndirectA",          1, g_CreateFontIndirectA);
  reg32_custom("gdi32.dll", "GetTextMetricsA",              2, g_GetTextMetricsA);
  reg32_custom("gdi32.dll", "GetTextExtentPoint32A",        4, g_GetTextExtentPoint32A);
  reg32_custom("gdi32.dll", "GetTextExtentPointA",          4, g_GetTextExtentPoint32A);
  reg32_custom("gdi32.dll", "GetObjectA",                   3, g_GetObjectA);
  reg32_custom("gdi32.dll", "CreateDCA",                    4, g_CreateDC);
  reg32_custom("gdi32.dll", "CreateDCW",                    4, g_CreateDC);
  reg32_custom("gdi32.dll", "CreateICA",                    4, g_CreateDC);
  reg32_custom("gdi32.dll", "CreateICW",                    4, g_CreateDC);
  reg32_custom("gdi32.dll", "CreatePen",                    3, g_CreatePen);
  reg32_custom("gdi32.dll", "ExtCreatePen",                 5, g_ExtCreatePen);
  reg32_custom("gdi32.dll", "CreateBrushIndirect",          1, g_CreateBrushIndirect);
  reg32_custom("gdi32.dll", "CreateHatchBrush",             2, g_CreateHatchBrush);
  reg32_custom("gdi32.dll", "CreatePatternBrush",           1, g_CreatePatternBrush);
  reg32_custom("gdi32.dll", "CreateDIBPatternBrushPt",      2, g_CreatePatternBrush);
  reg32_custom("gdi32.dll", "SetTextCharacterExtra",        2, g_Ret0);
  reg32_custom("gdi32.dll", "GetTextCharacterExtra",        1, g_Ret0);
  reg32_custom("gdi32.dll", "CreatePenIndirect",            1, g_CreatePenIndirect);
  reg32_custom("gdi32.dll", "CreatePalette",                1, g_CreatePalette);
  reg32_custom("gdi32.dll", "CreateHalftonePalette",        1, g_CreatePalette);
  reg32_custom("gdi32.dll", "SelectPalette",                3, g_SelectPalette);
  reg32_custom("gdi32.dll", "RealizePalette",               1, g_Ret0);
  reg32_custom("gdi32.dll", "GetPaletteEntries",            4, g_Ret0);
  reg32_custom("gdi32.dll", "GetSystemPaletteEntries",      4, g_Ret0);
  reg32_custom("gdi32.dll", "UnrealizeObject",              1, g_Ret1);
  reg32_custom("gdi32.dll", "GetDIBits",                    7, g_GetDIBits);
  reg32_custom("gdi32.dll", "SetDIBits",                    7, g_SetDIBits);
  reg32_custom("gdi32.dll", "GetBitmapBits",                3, g_GetBitmapBits);
  reg32_custom("gdi32.dll", "SetBitmapBits",                3, g_SetBitmapBits);
  reg32_custom("gdi32.dll", "CreateBitmapIndirect",         1, g_CreateBitmapIndirect);
  reg32_custom("gdi32.dll", "GetDIBColorTable",             4, g_Ret0);
  reg32_custom("gdi32.dll", "SetDIBColorTable",             4, g_Ret0);
  reg32_custom("gdi32.dll", "SaveDC",                       1, g_Ret1);
  reg32_custom("gdi32.dll", "RestoreDC",                    2, g_Ret1);
  reg32_custom("gdi32.dll", "SelectClipRgn",                2, g_Ret2);
  reg32_custom("gdi32.dll", "ExtSelectClipRgn",             3, g_Ret2);
  reg32_custom("gdi32.dll", "GetClipRgn",                   2, g_Ret0);
  reg32_custom("gdi32.dll", "OffsetClipRgn",                3, g_Ret2);
  reg32_custom("gdi32.dll", "IntersectClipRect",            5, g_Ret2);
  reg32_custom("gdi32.dll", "ExcludeClipRect",              5, g_Ret2);
  reg32_custom("gdi32.dll", "GetClipBox",                   2, g_GetClipBox);
  reg32_custom("gdi32.dll", "RectVisible",                  2, g_Ret1);
  reg32_custom("gdi32.dll", "PatBlt",                       6, g_PatBlt);
  reg32_custom("gdi32.dll", "MaskBlt",                     12, g_Ret1);
  reg32_custom("gdi32.dll", "MoveToEx",                     4, g_MoveToEx);
  reg32_custom("gdi32.dll", "LineTo",                       3, g_Ret1);
  reg32_custom("gdi32.dll", "Rectangle",                    5, g_Ret1);
  reg32_custom("gdi32.dll", "RoundRect",                    7, g_Ret1);
  reg32_custom("gdi32.dll", "Ellipse",                      5, g_Ret1);
  reg32_custom("gdi32.dll", "Polyline",                     3, g_Ret1);
  reg32_custom("gdi32.dll", "Polygon",                      3, g_Ret1);
  reg32_custom("gdi32.dll", "PolyPolygon",                  4, g_Ret1);
  reg32_custom("gdi32.dll", "PolyBezier",                   3, g_Ret1);
  reg32_custom("gdi32.dll", "Arc",                          9, g_Ret1);
  reg32_custom("gdi32.dll", "Pie",                          9, g_Ret1);
  reg32_custom("gdi32.dll", "Chord",                        9, g_Ret1);
  reg32_custom("gdi32.dll", "FillRgn",                      3, g_Ret1);
  reg32_custom("gdi32.dll", "FrameRgn",                     5, g_Ret1);
  reg32_custom("gdi32.dll", "InvertRgn",                    2, g_Ret1);
  reg32_custom("gdi32.dll", "PaintRgn",                     2, g_Ret1);
  reg32_custom("gdi32.dll", "SetROP2",                      2, g_SetROP2);
  reg32_custom("gdi32.dll", "GetROP2",                      1, g_GetROP2);
  reg32_custom("gdi32.dll", "GetRgnBox",                    2, g_GetRgnBox);
  reg32_custom("gdi32.dll", "SetMapMode",                   2, g_SetMapMode);
  reg32_custom("gdi32.dll", "GetMapMode",                   1, g_GetMapMode);
  reg32_custom("gdi32.dll", "SetGraphicsMode",              2, g_SetGraphicsMode);
  reg32_custom("gdi32.dll", "GetGraphicsMode",              1, g_GetGraphicsMode);
  reg32_custom("gdi32.dll", "SetAbortProc",                 2, g_Ret1);
  reg32_custom("gdi32.dll", "StartDocA",                    2, g_Ret1);
  reg32_custom("gdi32.dll", "StartDocW",                    2, g_Ret1);
  reg32_custom("gdi32.dll", "StartPage",                    1, g_Ret1);
  reg32_custom("gdi32.dll", "EndPage",                      1, g_Ret1);
  reg32_custom("gdi32.dll", "EndDoc",                       1, g_Ret1);
  reg32_custom("gdi32.dll", "AbortDoc",                     1, g_Ret1);
  reg32_custom("gdi32.dll", "SetStretchBltMode",            2, g_SetStretchBltMode);
  reg32_custom("gdi32.dll", "GetStretchBltMode",            1, g_GetStretchBltMode);
  reg32_custom("gdi32.dll", "SetBrushOrgEx",                4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "GetBrushOrgEx",                2, g_GetPointZero);
  reg32_custom("gdi32.dll", "SetViewportOrgEx",             4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "GetViewportOrgEx",             2, g_GetPointZero);
  reg32_custom("gdi32.dll", "OffsetViewportOrgEx",          4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "SetViewportExtEx",             4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "GetViewportExtEx",             2, g_GetExtOne);
  reg32_custom("gdi32.dll", "SetWindowOrgEx",               4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "GetWindowOrgEx",               2, g_GetPointZero);
  reg32_custom("gdi32.dll", "OffsetWindowOrgEx",            4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "SetWindowExtEx",               4, g_SetOrgEx);
  reg32_custom("gdi32.dll", "GetWindowExtEx",               2, g_GetExtOne);
  reg32_custom("gdi32.dll", "DPtoLP",                       3, g_Ret1);
  reg32_custom("gdi32.dll", "LPtoDP",                       3, g_Ret1);
  reg32_custom("gdi32.dll", "GetWorldTransform",            2, g_GetWorldTransform);
  reg32_custom("gdi32.dll", "SetWorldTransform",            2, g_Ret1);
  reg32_custom("gdi32.dll", "ModifyWorldTransform",         3, g_Ret1);
  reg32_custom("gdi32.dll", "GetDCOrgEx",                   2, g_GetPointZero);
  reg32_custom("gdi32.dll", "GetCurrentPositionEx",         2, g_GetCurrentPositionEx);
  reg32_custom("gdi32.dll", "GetEnhMetaFileBits",           3, g_Ret0);
  reg32_custom("gdi32.dll", "GetEnhMetaFileHeader",         3, g_Ret0);
  reg32_custom("gdi32.dll", "GetEnhMetaFilePaletteEntries", 3, g_Ret0);
  reg32_custom("gdi32.dll", "SetEnhMetaFileBits",           2, g_Ret0);
  reg32_custom("gdi32.dll", "PlayEnhMetaFile",              3, g_Ret1);
  reg32_custom("gdi32.dll", "DeleteEnhMetaFile",            1, g_Ret1);
  reg32_custom("gdi32.dll", "CopyEnhMetaFileA",             2, g_Ret0);
  reg32_custom("gdi32.dll", "CopyEnhMetaFileW",             2, g_Ret0);
  reg32_custom("gdi32.dll", "GetWinMetaFileBits",           5, g_Ret0);
  reg32_custom("gdi32.dll", "SetWinMetaFileBits",           4, g_Ret0);
  reg32_custom("gdi32.dll", "LineDDA",                      6, g_Ret1);
}

} // namespace urn::win32::gdi32_impl
