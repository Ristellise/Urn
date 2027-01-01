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

URN_MS_ABI HANDLE g_CreateFontIndirectA(const LOGFONTA32* la) {
  if (!la) return nullptr;
  LOGFONTW32 lw{};
  std::memcpy(&lw, la, 28);
  std::u16string w = utf::ansi_to_utf16(std::string_view(la->lfFaceName, strnlen(la->lfFaceName, 32)));
  size_t c = std::min<size_t>(31, w.size());
  if (c > 0) std::memcpy(lw.lfFaceName, w.data(), c * 2);
  return gdi_to_h(gdi32_create_font_indirect_w_impl(&lw));
}

URN_MS_ABI HANDLE g_CreateFontA(int32_t h, int32_t w, int32_t esc, int32_t ori, int32_t wt,
                                DWORD ital, DWORD und, DWORD strike, DWORD cs,
                                DWORD, DWORD, DWORD, DWORD, LPCSTR face) {
  LOGFONTW32 lw{};
  lw.lfHeight      = h;
  lw.lfWidth       = w;
  lw.lfEscapement  = esc;
  lw.lfOrientation = ori;
  lw.lfWeight      = wt;
  lw.lfItalic      = static_cast<uint8_t>(ital != 0);
  lw.lfUnderline   = static_cast<uint8_t>(und != 0);
  lw.lfStrikeOut   = static_cast<uint8_t>(strike != 0);
  lw.lfCharSet     = static_cast<uint8_t>(cs);
  if (face) {
    std::u16string wf = utf::ansi_to_utf16(face);
    size_t c = std::min<size_t>(31, wf.size());
    if (c > 0) std::memcpy(lw.lfFaceName, wf.data(), c * 2);
  }
  return gdi_to_h(gdi32_create_font_indirect_w_impl(&lw));
}

URN_MS_ABI BOOL g_GetTextMetricsA(HANDLE hdc, TEXTMETRICA32* ta) {
  if (!ta) return 0;
  TEXTMETRICW32 tw{};
  if (!gdi32_get_text_metrics_w_impl(gdi_h32(hdc), &tw)) return 0;
  std::memcpy(ta, &tw, 44);
  ta->tmFirstChar = 32; ta->tmLastChar = 255; ta->tmDefaultChar = '?'; ta->tmBreakChar = ' ';
  ta->tmItalic = tw.tmItalic; ta->tmUnderlined = tw.tmUnderlined; ta->tmStruckOut = tw.tmStruckOut;
  ta->tmPitchAndFamily = tw.tmPitchAndFamily; ta->tmCharSet = tw.tmCharSet;
  return 1;
}

URN_MS_ABI BOOL g_GetTextExtentPoint32A(HANDLE hdc, LPCSTR s, int32_t cnt, int32_t* out_wh) {
  if (!out_wh) return 0;
  std::u16string w = (s && cnt > 0) ? utf::ansi_to_utf16(std::string_view(s, static_cast<size_t>(cnt))) : std::u16string{};
  return static_cast<BOOL>(gdi32_get_text_extent_w_impl(gdi_h32(hdc), w.c_str(), static_cast<int32_t>(w.size()), out_wh));
}

uint32_t get_object_a_impl(uint32_t hobj, uint32_t cb, void* dst, bool is32) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(hobj);
  if (!o) {
    if (hobj >= 0x80000000u && dst && cb >= sizeof(LOGFONTA32)) {
      auto* lf = static_cast<LOGFONTA32*>(dst);
      std::memset(lf, 0, sizeof(*lf));
      lf->lfHeight = -12; lf->lfWeight = 400; lf->lfCharSet = 128;
      std::strncpy(lf->lfFaceName, "MS UI Gothic", 31);
      return sizeof(LOGFONTA32);
    }
    return 0;
  }
  if (o->kind == GdiObjKind::Bitmap) {
    if (is32) {
      struct BITMAP32 { int32_t bmType, bmWidth, bmHeight, bmWidthBytes; uint16_t bmPlanes, bmBitsPixel; uint32_t bmBits; };
      if (!dst) return sizeof(BITMAP32);
      BITMAP32 bm{0, o->bmp.width, o->bmp.height, o->bmp.stride, 1, o->bmp.bpp, to32(o->bmp.bits)};
      uint32_t n = std::min<uint32_t>(cb, sizeof(bm));
      std::memcpy(dst, &bm, n);
      return n;
    } else {
      struct BITMAP64 { int32_t bmType, bmWidth, bmHeight, bmWidthBytes; uint16_t bmPlanes, bmBitsPixel; uint32_t pad; void* bmBits; };
      if (!dst) return sizeof(BITMAP64);
      BITMAP64 bm{0, o->bmp.width, o->bmp.height, o->bmp.stride, 1, o->bmp.bpp, 0, o->bmp.bits};
      uint32_t n = std::min<uint32_t>(cb, sizeof(bm));
      std::memcpy(dst, &bm, n);
      return n;
    }
  }
  if (o->kind == GdiObjKind::Font) {
    if (!dst) return sizeof(LOGFONTA32);
    LOGFONTA32 lf{};
    lf.lfHeight = o->font.raw_lf_height; lf.lfWeight = o->font.weight;
    lf.lfItalic = o->font.italic ? 1 : 0; lf.lfCharSet = 128;
    std::strncpy(lf.lfFaceName, o->font.face_name.c_str(), 31);
    uint32_t n = std::min<uint32_t>(cb, sizeof(lf));
    std::memcpy(dst, &lf, n);
    return n;
  }
  if (o->kind == GdiObjKind::Brush || o->kind == GdiObjKind::Pen) {
    uint32_t lb[3] = {0, o->brush_color, 0};
    if (!dst) return 12;
    uint32_t n = std::min<uint32_t>(cb, 12u);
    std::memcpy(dst, lb, n);
    return n;
  }
  return 0;
}
URN_MS_ABI int32_t g_GetObjectA(HANDLE h, int32_t cb, void* dst) {
  return static_cast<int32_t>(get_object_a_impl(gdi_h32(h), static_cast<uint32_t>(cb), dst, false));
}
uint32_t g32_GetObjectA(const uint32_t* a, cpu::Guest32Regs*) {
  return get_object_a_impl(a[0], a[1], p32(a[2]), true);
}

URN_MS_ABI HANDLE g_CreateBrushIndirect(const uint32_t* lb) {
  auto* o = new GdiObj{GdiObjKind::Brush, {}, {}, 0x00FFFFFFu};
  if (lb) o->brush_color = lb[1];
  return gdi_to_h(alloc_gdi_obj(o));
}

URN_MS_ABI HANDLE g_CreatePenIndirect(const uint32_t* lp) {
  auto* o = new GdiObj{GdiObjKind::Pen, {}, {}, 0x00000000u};
  if (lp) o->brush_color = lp[3];
  return gdi_to_h(alloc_gdi_obj(o));
}

URN_MS_ABI HANDLE g_CreatePalette(const void*) {
  return gdi_to_h(alloc_gdi_obj(new GdiObj{GdiObjKind::Palette, {}, {}, 0}));
}

URN_MS_ABI int32_t g_GetDIBits(HANDLE /*hdc*/, HANDLE hbm, uint32_t start, uint32_t cLines,
                               void* lpvBits, uint32_t* bmi, uint32_t /*usage*/) {
  if (!bmi) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(gdi_h32(hbm));
  if (!o || o->kind != GdiObjKind::Bitmap) return 0;
  if (!lpvBits) {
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
  int32_t st_i = static_cast<int32_t>(start);
  int32_t lines = std::min<int32_t>(static_cast<int32_t>(cLines), std::max(0, o->bmp.height - st_i));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  bool bottom_up = (raw_h > 0);
  auto* dst = static_cast<uint8_t*>(lpvBits);
  for (int32_t y = 0; y < lines; ++y) {
    int32_t sy = bottom_up ? (o->bmp.height - 1 - (st_i + y)) : (st_i + y);
    if (sy >= 0 && sy < o->bmp.height) {
      std::memcpy(dst + y * o->bmp.stride, o->bmp.bits + sy * o->bmp.stride, static_cast<size_t>(o->bmp.stride));
    }
  }
  return lines;
}

URN_MS_ABI int32_t g_GetBitmapBits(HANDLE hbm, int32_t cb, void* dst) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(gdi_h32(hbm));
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits || !dst || cb <= 0) return 0;
  size_t tot = static_cast<size_t>(o->bmp.stride) * static_cast<size_t>(o->bmp.height);
  size_t n = std::min<size_t>(tot, static_cast<size_t>(cb));
  std::memcpy(dst, o->bmp.bits, n);
  return static_cast<int32_t>(n);
}

URN_MS_ABI BOOL g_MoveToEx(HANDLE hdc, int32_t x, int32_t y, int32_t* pt) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc))) {
    if (pt) { pt[0] = dc->cur_x; pt[1] = dc->cur_y; }
    dc->cur_x = x;
    dc->cur_y = y;
  }
  return 1;
}

URN_MS_ABI BOOL g_GetCurrentPositionEx(HANDLE hdc, int32_t* pt) {
  if (!pt) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc))) { pt[0] = dc->cur_x; pt[1] = dc->cur_y; }
  else { pt[0] = 0; pt[1] = 0; }
  return 1;
}

URN_MS_ABI int32_t g_SetROP2(HANDLE hdc, int32_t mode) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc))) {
    int32_t prev = dc->rop2; dc->rop2 = mode; return prev;
  }
  return 13;
}

URN_MS_ABI int32_t g_SetStretchBltMode(HANDLE hdc, int32_t mode) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc))) {
    int32_t prev = dc->stretch_mode; dc->stretch_mode = mode; return prev;
  }
  return 1;
}

URN_MS_ABI BOOL g_GetPointZero(HANDLE, int32_t* pt) {
  if (pt) { pt[0] = 0; pt[1] = 0; }
  return 1;
}
URN_MS_ABI BOOL g_SetOrgEx(HANDLE, int32_t, int32_t, int32_t* pt) {
  if (pt) { pt[0] = 0; pt[1] = 0; }
  return 1;
}
URN_MS_ABI int32_t g_GetClipBox(HANDLE hdc, int32_t* r) {
  if (r) {
    r[0] = 0; r[1] = 0; r[2] = 1024; r[3] = 768;
    std::lock_guard<std::mutex> lock(gdi_mutex());
    if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc)); dc && dc->selected_bmp) {
      if (auto* o = find_gdi_obj_locked(dc->selected_bmp); o && o->kind == GdiObjKind::Bitmap) {
        r[2] = o->bmp.width; r[3] = o->bmp.height;
      }
    }
  }
  return 2; // SIMPLEREGION
}

URN_MS_ABI BOOL g_PatBlt(HANDLE hdc, int32_t rx, int32_t ry, int32_t rw, int32_t rh, DWORD rop) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  if (!dc || !dc->selected_bmp) return 1;
  auto* o = find_gdi_obj_locked(dc->selected_bmp);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 1;
  uint32_t col = 0x00FFFFFFu;
  if (rop == 0x00FF0062u /*WHITENESS*/) col = 0x00FFFFFFu;
  else if (rop == 0x00000042u /*BLACKNESS*/) col = 0x00000000u;
  else if (dc->selected_brush == 0x006D0006u /*NULL_BRUSH*/) return 1;
  else if (dc->selected_brush >= 0x006D0001u && dc->selected_brush <= 0x006D0005u) {
    static constexpr uint32_t kStockBr[5] = {0x00FFFFFFu, 0x00C0C0C0u, 0x00808080u, 0x00404040u, 0x00000000u};
    col = kStockBr[dc->selected_brush - 0x006D0001u];
  } else if (dc->selected_brush) {
    if (auto* b = find_gdi_obj_locked(dc->selected_brush); b && b->kind == GdiObjKind::Brush) col = b->brush_color;
  }
  int32_t x0 = std::clamp<int32_t>(rx, 0, o->bmp.width);
  int32_t y0 = std::clamp<int32_t>(ry, 0, o->bmp.height);
  int32_t x1 = std::clamp<int32_t>(rx + rw, 0, o->bmp.width);
  int32_t y1 = std::clamp<int32_t>(ry + rh, 0, o->bmp.height);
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

URN_MS_ABI BOOL g_Rectangle(HANDLE hdc, int32_t left, int32_t top, int32_t right, int32_t bottom) {
  if (left > right) std::swap(left, right);
  if (top > bottom) std::swap(top, bottom);
  if (right <= left || bottom <= top) return 1;
  g_PatBlt(hdc, left, top, right - left, bottom - top, 0x00F00021u /*PATCOPY*/);
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  if (!dc || !dc->selected_bmp || dc->selected_pen == 0x006D0009u /*NULL_PEN*/) return 1;
  auto* o = find_gdi_obj_locked(dc->selected_bmp);
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 1;
  uint32_t pcol = 0x00000000u; // default BLACK_PEN
  if (dc->selected_pen == 0x006D0007u /*WHITE_PEN*/) pcol = 0x00FFFFFFu;
  else if (dc->selected_pen && dc->selected_pen != 0x006D0008u) {
    if (auto* p = find_gdi_obj_locked(dc->selected_pen); p && p->kind == GdiObjKind::Pen) pcol = p->brush_color;
  }
  const auto& b = o->bmp;
  uint8_t pb = static_cast<uint8_t>((pcol >> 16) & 0xFF);
  uint8_t pg = static_cast<uint8_t>((pcol >> 8) & 0xFF);
  uint8_t pr = static_cast<uint8_t>(pcol & 0xFF);
  auto put_px = [&](int32_t x, int32_t y) {
    if (x < 0 || x >= b.width || y < 0 || y >= b.height) return;
    int32_t r = b.bottom_up ? (b.height - 1 - y) : y;
    uint8_t* base = b.bits + static_cast<size_t>(r) * b.stride;
    if (b.bpp == 32) {
      uint8_t* px = base + x * 4; px[0] = pb; px[1] = pg; px[2] = pr; px[3] = 0xFF;
    } else if (b.bpp == 24) {
      uint8_t* px = base + x * 3; px[0] = pb; px[1] = pg; px[2] = pr;
    }
  };
  for (int32_t x = left; x < right; ++x) { put_px(x, top); put_px(x, bottom - 1); }
  for (int32_t y = top; y < bottom; ++y) { put_px(left, y); put_px(right - 1, y); }
  return 1;
}

URN_MS_ABI int32_t g_GetROP2(HANDLE hdc) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* dc = find_gdi_dc_locked(gdi_h32(hdc))) return dc->rop2;
  return 13; // R2_COPYPEN
}
URN_MS_ABI HANDLE g_CreateDC(const void*, const void*, const void*, const void*) {
  return gdi_to_h(0x00DC0001u);
}
URN_MS_ABI HANDLE g_CreatePen(int32_t /*style*/, int32_t /*width*/, uint32_t color) {
  auto* obj = new GdiObj{};
  obj->kind = GdiObjKind::Pen;
  obj->brush_color = color;
  return gdi_to_h(alloc_gdi_obj(obj));
}
URN_MS_ABI int32_t g_GetRgnBox(HANDLE hrgn, int32_t* out_r) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* o = find_gdi_obj_locked(gdi_h32(hrgn)); o && o->kind == GdiObjKind::Region) {
    if (out_r) std::memcpy(out_r, o->rgn_rect, 16);
    bool empty = (o->rgn_rect[2] <= o->rgn_rect[0] || o->rgn_rect[3] <= o->rgn_rect[1]);
    return empty ? 1 : 2;
  }
  if (out_r) std::memset(out_r, 0, 16);
  return 1;
}
URN_MS_ABI int32_t g_SetDIBits(HANDLE /*hdc*/, HANDLE hbm, uint32_t /*start*/, uint32_t cLines,
                               const void* lpBits, const uint32_t* bmi, uint32_t /*usage*/) {
  if (!lpBits || !bmi) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(gdi_h32(hbm));
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 0;
  int32_t bw = std::min(o->bmp.width, static_cast<int32_t>(bmi[1]));
  int32_t raw_h = static_cast<int32_t>(bmi[2]);
  int32_t bh = std::min(o->bmp.height, std::abs(raw_h));
  uint32_t lines = std::min<uint32_t>(cLines, static_cast<uint32_t>(bh));
  uint16_t bpp = static_cast<uint16_t>(bmi[3] >> 16);
  if (bpp == 32 && o->bmp.bpp == 32 && bw > 0) {
    const auto* src = static_cast<const uint8_t*>(lpBits);
    for (uint32_t y = 0; y < lines; ++y) {
      int32_t drow = (raw_h > 0) ? (bh - 1 - static_cast<int32_t>(y)) : static_cast<int32_t>(y);
      if (drow >= 0 && drow < o->bmp.height) {
        std::memcpy(o->bmp.bits + drow * o->bmp.stride, src + static_cast<size_t>(y) * bw * 4,
                    static_cast<size_t>(bw) * 4);
      }
    }
  }
  return static_cast<int32_t>(lines);
}
URN_MS_ABI int32_t g_SetBitmapBits(HANDLE hbm, uint32_t cb, const void* src) {
  if (!src || cb == 0) return 0;
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* o = find_gdi_obj_locked(gdi_h32(hbm));
  if (!o || o->kind != GdiObjKind::Bitmap || !o->bmp.bits) return 0;
  size_t cap = static_cast<size_t>(o->bmp.stride) * static_cast<size_t>(o->bmp.height);
  size_t n = std::min<size_t>(cb, cap);
  std::memcpy(o->bmp.bits, src, n);
  return static_cast<int32_t>(n);
}
URN_MS_ABI HANDLE g_CreateBitmapIndirect(const int32_t* bm) {
  if (!bm) return nullptr;
  return gdi_to_h(gdi_create_compatible_bitmap_core(std::max(1, bm[1]), std::max(1, bm[2])));
}
URN_MS_ABI HANDLE g_CreateHatchBrush(int32_t, uint32_t color) { return gdi_to_h(gdi_create_solid_brush_core(color)); }
URN_MS_ABI BOOL g_GetICMProfileW(HANDLE /*hdc*/, DWORD* lpcbName, LPWSTR /*lpszFilename*/) {
  if (lpcbName) *lpcbName = 0;
  cpu::set_last_error(2u /*ERROR_FILE_NOT_FOUND*/);
  return 0;
}
URN_MS_ABI HANDLE g_CreatePatternBrush(HANDLE) { return gdi_to_h(gdi_create_solid_brush_core(0x00FFFFFFu)); }
URN_MS_ABI HANDLE g_CreateDIBPatternBrushPt(const void*, uint32_t) { return gdi_to_h(gdi_create_solid_brush_core(0x00FFFFFFu)); }
URN_MS_ABI HANDLE g_ExtCreatePen(DWORD style, DWORD width, const void*, DWORD, const void*) {
  return gdi_to_h(gdi_create_pen_core(static_cast<int32_t>(style), static_cast<int32_t>(width), 0u));
}
URN_MS_ABI int32_t g_GetStretchBltMode(HANDLE hdc) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  return dc ? dc->stretch_mode : 1;
}
URN_MS_ABI int32_t g_SetMapMode(HANDLE hdc, int32_t mode) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  if (!dc) return 1;
  int32_t prev = dc->map_mode;
  dc->map_mode = mode;
  return prev;
}
URN_MS_ABI int32_t g_GetMapMode(HANDLE hdc) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  return dc ? dc->map_mode : 1;
}
URN_MS_ABI int32_t g_SetGraphicsMode(HANDLE hdc, int32_t mode) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  if (!dc) return 1;
  int32_t prev = dc->graphics_mode;
  dc->graphics_mode = mode;
  return prev;
}
URN_MS_ABI int32_t g_GetGraphicsMode(HANDLE hdc) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(gdi_h32(hdc));
  return dc ? dc->graphics_mode : 1;
}
URN_MS_ABI BOOL g_GetExtOne(HANDLE, int32_t* sz) {
  if (sz) { sz[0] = 1; sz[1] = 1; }
  return 1;
}
URN_MS_ABI BOOL g_GetWorldTransform(HANDLE, float* xf) {
  if (xf) { xf[0] = 1.0f; xf[1] = 0.0f; xf[2] = 0.0f; xf[3] = 1.0f; xf[4] = 0.0f; xf[5] = 0.0f; }
  return 1;
}
URN_MS_ABI HANDLE g_SelectPalette(HANDLE, HANDLE hpal, BOOL) { return hpal; }

// Exact-arity dual-ABI stub helpers (so x86-32 stdcall stack pop counts match Win32Metadata!)
URN_MS_ABI uint32_t g_r0_1(HANDLE) { return 0; }
URN_MS_ABI uint32_t g_r0_2(HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t g_r0_3(HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t g_r0_4(HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t g_r0_5(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI HANDLE   g_hp_2(HANDLE, HANDLE) { return nullptr; }
URN_MS_ABI uint32_t g_r1_1(HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_2(HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_3(HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_4(HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_5(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_6(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_7(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_9(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r1_12(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t g_r2_2(HANDLE, HANDLE) { return 2; }
URN_MS_ABI uint32_t g_r2_3(HANDLE, HANDLE, HANDLE) { return 2; }
URN_MS_ABI uint32_t g_r2_5(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 2; }

} // namespace

void register_gdi32_draw(Runtime& rt) {
  rt.register_api_both<&g_CreateFontA>("gdi32.dll",                 "CreateFontA");
  rt.register_api_both<&g_CreateFontIndirectA>("gdi32.dll",         "CreateFontIndirectA");
  rt.register_api_both<&g_GetTextMetricsA>("gdi32.dll",             "GetTextMetricsA");
  rt.register_api_both<&g_GetTextExtentPoint32A>("gdi32.dll",       "GetTextExtentPoint32A");
  rt.register_api_both<&g_GetTextExtentPoint32A>("gdi32.dll",       "GetTextExtentPointA");
  rt.register_api_with_32("gdi32.dll", "GetObjectA",                &g_GetObjectA, 3, g32_GetObjectA);
  rt.register_api_both<&g_CreateDC>("gdi32.dll",                    "CreateDCA");
  rt.register_api_both<&g_CreateDC>("gdi32.dll",                    "CreateDCW");
  rt.register_api_both<&g_CreateDC>("gdi32.dll",                    "CreateICA");
  rt.register_api_both<&g_CreateDC>("gdi32.dll",                    "CreateICW");
  rt.register_api_both<&g_CreatePen>("gdi32.dll",                   "CreatePen");
  rt.register_api_both<&g_ExtCreatePen>("gdi32.dll",                "ExtCreatePen");
  rt.register_api_both<&g_CreateBrushIndirect>("gdi32.dll",         "CreateBrushIndirect");
  rt.register_api_both<&g_CreateHatchBrush>("gdi32.dll",            "CreateHatchBrush");
  rt.register_api_both<&g_CreatePatternBrush>("gdi32.dll",          "CreatePatternBrush");
  rt.register_api_both<&g_CreateDIBPatternBrushPt>("gdi32.dll",     "CreateDIBPatternBrushPt");
  rt.register_api_both<&g_r0_2>("gdi32.dll",                        "SetTextCharacterExtra");
  rt.register_api_both<&g_r0_1>("gdi32.dll",                        "GetTextCharacterExtra");
  rt.register_api_both<&g_CreatePenIndirect>("gdi32.dll",           "CreatePenIndirect");
  rt.register_api_both<&g_CreatePalette>("gdi32.dll",               "CreatePalette");
  rt.register_api_both<&g_CreatePalette>("gdi32.dll",               "CreateHalftonePalette");
  rt.register_api_both<&g_SelectPalette>("gdi32.dll",               "SelectPalette");
  rt.register_api_both<&g_r0_1>("gdi32.dll",                        "RealizePalette");
  rt.register_api_both<&g_r0_4>("gdi32.dll",                        "GetPaletteEntries");
  rt.register_api_both<&g_r0_4>("gdi32.dll",                        "GetSystemPaletteEntries");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "UnrealizeObject");
  rt.register_api_both<&g_GetDIBits>("gdi32.dll",                   "GetDIBits");
  rt.register_api_both<&g_SetDIBits>("gdi32.dll",                   "SetDIBits");
  rt.register_api_both<&g_GetBitmapBits>("gdi32.dll",               "GetBitmapBits");
  rt.register_api_both<&g_SetBitmapBits>("gdi32.dll",               "SetBitmapBits");
  rt.register_api_both<&g_CreateBitmapIndirect>("gdi32.dll",        "CreateBitmapIndirect");
  rt.register_api_both<&g_r0_4>("gdi32.dll",                        "GetDIBColorTable");
  rt.register_api_both<&g_r0_4>("gdi32.dll",                        "SetDIBColorTable");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "SaveDC");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "RestoreDC");
  rt.register_api_both<&g_r2_2>("gdi32.dll",                        "SelectClipRgn");
  rt.register_api_both<&g_r2_3>("gdi32.dll",                        "ExtSelectClipRgn");
  rt.register_api_both<&g_r0_2>("gdi32.dll",                        "GetClipRgn");
  rt.register_api_both<&g_r2_3>("gdi32.dll",                        "OffsetClipRgn");
  rt.register_api_both<&g_r2_5>("gdi32.dll",                        "IntersectClipRect");
  rt.register_api_both<&g_r2_5>("gdi32.dll",                        "ExcludeClipRect");
  rt.register_api_both<&g_GetClipBox>("gdi32.dll",                  "GetClipBox");
  rt.register_api_both<&g_GetICMProfileW>("gdi32.dll",              "GetICMProfileW");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "RectVisible");
  rt.register_api_both<&g_PatBlt>("gdi32.dll",                      "PatBlt");
  rt.register_api_both<&g_r1_12>("gdi32.dll",                       "MaskBlt");
  rt.register_api_both<&g_MoveToEx>("gdi32.dll",                    "MoveToEx");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "LineTo");
  rt.register_api_both<&g_Rectangle>("gdi32.dll",                   "Rectangle");
  rt.register_api_both<&g_r1_7>("gdi32.dll",                        "RoundRect");
  rt.register_api_both<&g_r1_5>("gdi32.dll",                        "Ellipse");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "Polyline");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "Polygon");
  rt.register_api_both<&g_r1_4>("gdi32.dll",                        "PolyPolygon");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "PolyBezier");
  rt.register_api_both<&g_r1_9>("gdi32.dll",                        "Arc");
  rt.register_api_both<&g_r1_9>("gdi32.dll",                        "Pie");
  rt.register_api_both<&g_r1_9>("gdi32.dll",                        "Chord");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "FillRgn");
  rt.register_api_both<&g_r1_5>("gdi32.dll",                        "FrameRgn");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "InvertRgn");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "PaintRgn");
  rt.register_api_both<&g_SetROP2>("gdi32.dll",                     "SetROP2");
  rt.register_api_both<&g_GetROP2>("gdi32.dll",                     "GetROP2");
  rt.register_api_both<&g_GetRgnBox>("gdi32.dll",                   "GetRgnBox");
  rt.register_api_both<&g_SetMapMode>("gdi32.dll",                  "SetMapMode");
  rt.register_api_both<&g_GetMapMode>("gdi32.dll",                  "GetMapMode");
  rt.register_api_both<&g_SetGraphicsMode>("gdi32.dll",             "SetGraphicsMode");
  rt.register_api_both<&g_GetGraphicsMode>("gdi32.dll",             "GetGraphicsMode");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "SetPolyFillMode");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "GetPolyFillMode");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "SetAbortProc");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "StartDocA");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "StartDocW");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "StartPage");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "EndPage");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "EndDoc");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "AbortDoc");
  rt.register_api_both<&g_SetStretchBltMode>("gdi32.dll",           "SetStretchBltMode");
  rt.register_api_both<&g_GetStretchBltMode>("gdi32.dll",           "GetStretchBltMode");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "SetBrushOrgEx");
  rt.register_api_both<&g_GetPointZero>("gdi32.dll",                "GetBrushOrgEx");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "SetViewportOrgEx");
  rt.register_api_both<&g_GetPointZero>("gdi32.dll",                "GetViewportOrgEx");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "OffsetViewportOrgEx");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "SetViewportExtEx");
  rt.register_api_both<&g_GetExtOne>("gdi32.dll",                   "GetViewportExtEx");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "SetWindowOrgEx");
  rt.register_api_both<&g_GetPointZero>("gdi32.dll",                "GetWindowOrgEx");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "OffsetWindowOrgEx");
  rt.register_api_both<&g_SetOrgEx>("gdi32.dll",                    "SetWindowExtEx");
  rt.register_api_both<&g_GetExtOne>("gdi32.dll",                   "GetWindowExtEx");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "DPtoLP");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "LPtoDP");
  rt.register_api_both<&g_GetWorldTransform>("gdi32.dll",           "GetWorldTransform");
  rt.register_api_both<&g_r1_2>("gdi32.dll",                        "SetWorldTransform");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "ModifyWorldTransform");
  rt.register_api_both<&g_GetPointZero>("gdi32.dll",                "GetDCOrgEx");
  rt.register_api_both<&g_GetCurrentPositionEx>("gdi32.dll",        "GetCurrentPositionEx");
  rt.register_api_both<&g_r0_3>("gdi32.dll",                        "GetEnhMetaFileBits");
  rt.register_api_both<&g_r0_3>("gdi32.dll",                        "GetEnhMetaFileHeader");
  rt.register_api_both<&g_r0_3>("gdi32.dll",                        "GetEnhMetaFilePaletteEntries");
  rt.register_api_both<&g_r0_2>("gdi32.dll",                        "SetEnhMetaFileBits");
  rt.register_api_both<&g_r1_3>("gdi32.dll",                        "PlayEnhMetaFile");
  rt.register_api_both<&g_r1_1>("gdi32.dll",                        "DeleteEnhMetaFile");
  rt.register_api_both<&g_hp_2>("gdi32.dll",                        "CopyEnhMetaFileA");
  rt.register_api_both<&g_hp_2>("gdi32.dll",                        "CopyEnhMetaFileW");
  rt.register_api_both<&g_r0_5>("gdi32.dll",                        "GetWinMetaFileBits");
  rt.register_api_both<&g_r0_4>("gdi32.dll",                        "SetWinMetaFileBits");
  rt.register_api_both<&g_r1_6>("gdi32.dll",                        "LineDDA");
}

} // namespace urn::win32::gdi32_impl
