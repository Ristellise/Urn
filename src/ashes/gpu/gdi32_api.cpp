#include "ashes/gpu/gdi_internal.hpp"
#include "runtime/runtime.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>

namespace urn::win32 {

namespace {

using namespace gdi32_impl;

inline uint32_t h32(HANDLE h) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)); }
inline HANDLE   to_h(uint32_t id) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id)); }

URN_MS_ABI HANDLE  g64_CreateCompatibleDC(HANDLE) { return to_h(gdi_create_compatible_dc_core()); }
URN_MS_ABI HANDLE  g64_CreateDC(const void*, const void*, const void*, const void*) { return to_h(0x00DC0001u); }
URN_MS_ABI BOOL    g64_DeleteDC(HANDLE hdc) { return gdi_delete_dc_core(h32(hdc)) ? 1 : 0; }
URN_MS_ABI int32_t g64_GetDeviceCaps(HANDLE hdc, int32_t idx) { return gdi_get_device_caps_core(h32(hdc), idx); }
URN_MS_ABI HANDLE  g64_GetStockObject(int32_t idx) { return to_h(gdi_get_stock_object_core(idx)); }
URN_MS_ABI HANDLE  g64_SelectObject(HANDLE hdc, HANDLE obj) { return to_h(gdi_select_object_core(h32(hdc), h32(obj))); }
URN_MS_ABI BOOL    g64_DeleteObject(HANDLE obj) { return gdi_delete_object_core(h32(obj)) ? 1 : 0; }
URN_MS_ABI HANDLE  g64_GetCurrentObject(HANDLE hdc, DWORD type) { return to_h(gdi_get_current_object_core(h32(hdc), type)); }
URN_MS_ABI DWORD   g64_GetObjectType(HANDLE h) { return gdi_get_object_type_core(h32(h)); }
URN_MS_ABI HANDLE  g64_CreateSolidBrush(DWORD color) { return to_h(gdi_create_solid_brush_core(color)); }
URN_MS_ABI HANDLE  g64_CreatePen(int32_t st, int32_t w, DWORD c) { return to_h(gdi_create_pen_core(st, w, c)); }
URN_MS_ABI HANDLE  g64_CreateRectRgn(int32_t l, int32_t t, int32_t r, int32_t b) { return to_h(gdi_create_rect_rgn_core(l, t, r, b)); }
URN_MS_ABI HANDLE  g64_CreateCompatibleBitmap(HANDLE, int32_t w, int32_t h) { return to_h(gdi_create_compatible_bitmap_core(w, h)); }
URN_MS_ABI HANDLE  g64_CreateBitmap(int32_t w, int32_t h, uint32_t planes, uint32_t bpp, const void* bits) {
  return to_h(gdi_create_bitmap_core(w, h, planes, bpp, static_cast<const uint8_t*>(bits)));
}
URN_MS_ABI HANDLE  g64_CreateDIBSection(HANDLE, const uint32_t* bmi, DWORD, void** ppvBits, HANDLE, DWORD) {
  uint8_t* bits = nullptr;
  uint32_t h = gdi_create_dib_section_core(bmi, &bits);
  if (h && ppvBits) *ppvBits = bits;
  return to_h(h);
}
URN_MS_ABI int32_t g64_SetBkMode(HANDLE hdc, int32_t m) { return gdi_set_bk_mode_core(h32(hdc), m); }
URN_MS_ABI int32_t g64_GetBkMode(HANDLE hdc) { return gdi_get_bk_mode_core(h32(hdc)); }
URN_MS_ABI DWORD   g64_SetTextColor(HANDLE hdc, DWORD c) { return gdi_set_text_color_core(h32(hdc), c); }
URN_MS_ABI DWORD   g64_GetTextColor(HANDLE hdc) { return gdi_get_text_color_core(h32(hdc)); }
URN_MS_ABI DWORD   g64_SetBkColor(HANDLE hdc, DWORD c) { return gdi_set_bk_color_core(h32(hdc), c); }
URN_MS_ABI DWORD   g64_GetBkColor(HANDLE hdc) { return gdi_get_bk_color_core(h32(hdc)); }
URN_MS_ABI DWORD   g64_SetTextAlign(HANDLE hdc, DWORD a) { return gdi_set_text_align_core(h32(hdc), a); }
URN_MS_ABI DWORD   g64_GetTextAlign(HANDLE hdc) { return gdi_get_text_align_core(h32(hdc)); }
URN_MS_ABI BOOL    g64_BitBlt(HANDLE d, int32_t dx, int32_t dy, int32_t w, int32_t h, HANDLE s, int32_t sx, int32_t sy, DWORD) {
  return gdi_bitblt_core(h32(d), dx, dy, w, h, h32(s), sx, sy) ? 1 : 0;
}
URN_MS_ABI BOOL    g64_AlphaBlend(HANDLE d, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                                  HANDLE s, int32_t sx, int32_t sy, int32_t sw, int32_t sh, DWORD bf) {
  return gdi_alpha_blend_core(h32(d), dx, dy, dw, dh, h32(s), sx, sy, sw, sh, bf) ? 1 : 0;
}
URN_MS_ABI HANDLE  g64_CreateFontIndirectW(const LOGFONTW32* lf) {
  return to_h(gdi32_create_font_indirect_w_impl(lf));
}
URN_MS_ABI HANDLE  g64_CreateFontIndirectA(const uint8_t* lfa) {
  if (!lfa) return nullptr;
  LOGFONTW32 lf{};
  std::memcpy(&lf, lfa, 28);
  std::u16string w = utf::ansi_to_utf16(reinterpret_cast<const char*>(lfa + 28));
  size_t n = std::min<size_t>(31, w.size());
  std::memcpy(lf.lfFaceName, w.data(), n * 2);
  return to_h(gdi32_create_font_indirect_w_impl(&lf));
}
URN_MS_ABI BOOL    g64_GetTextMetricsW(HANDLE hdc, TEXTMETRICW32* tm) {
  return static_cast<BOOL>(gdi32_get_text_metrics_w_impl(h32(hdc), tm));
}
URN_MS_ABI BOOL    g64_GetTextExtentPoint32W(HANDLE hdc, LPCWSTR s, int32_t c, int32_t* wh) {
  return static_cast<BOOL>(gdi32_get_text_extent_w_impl(h32(hdc), s, c, wh));
}
URN_MS_ABI BOOL    g64_GetTextExtentPoint32A(HANDLE hdc, LPCSTR s, int32_t c, int32_t* wh) {
  if (!s) return 0;
  std::string sub = (c > 0) ? std::string(s, static_cast<size_t>(c)) : std::string(s);
  std::u16string w = utf::ansi_to_utf16(sub);
  return static_cast<BOOL>(gdi32_get_text_extent_w_impl(h32(hdc), w.c_str(), static_cast<int32_t>(w.size()), wh));
}
URN_MS_ABI int32_t g64_GetTextFaceW(HANDLE hdc, int32_t cch, LPWSTR out) {
  return static_cast<int32_t>(gdi32_get_text_face_w_impl(h32(hdc), cch, out));
}
URN_MS_ABI int32_t g64_AddFontResourceExW(LPCWSTR path, DWORD, void*) {
  return static_cast<int32_t>(gdi32_add_font_file_w_impl(path));
}
URN_MS_ABI int32_t g64_AddFontResourceW(LPCWSTR path) {
  return static_cast<int32_t>(gdi32_add_font_file_w_impl(path));
}
URN_MS_ABI int32_t g64_AddFontResourceA(LPCSTR path) {
  if (!path) return 0;
  std::u16string w = utf::ansi_to_utf16(path);
  return static_cast<int32_t>(gdi32_add_font_file_w_impl(w.c_str()));
}
URN_MS_ABI int32_t g64_AddFontResourceExA(LPCSTR path, DWORD, void*) {
  return g64_AddFontResourceA(path);
}
URN_MS_ABI HANDLE g64_CreateFontW(int32_t h, int32_t w, int32_t esc, int32_t ori, int32_t wt,
                                  DWORD it, DWORD ul, DWORD so, DWORD cs, DWORD op, DWORD cp,
                                  DWORD q, DWORD pf, LPCWSTR face) {
  LOGFONTW32 lf{};
  lf.lfHeight = h; lf.lfWidth = w; lf.lfEscapement = esc; lf.lfOrientation = ori;
  lf.lfWeight = wt; lf.lfItalic = static_cast<uint8_t>(it); lf.lfUnderline = static_cast<uint8_t>(ul);
  lf.lfStrikeOut = static_cast<uint8_t>(so); lf.lfCharSet = static_cast<uint8_t>(cs);
  lf.lfOutPrecision = static_cast<uint8_t>(op); lf.lfClipPrecision = static_cast<uint8_t>(cp);
  lf.lfQuality = static_cast<uint8_t>(q); lf.lfPitchAndFamily = static_cast<uint8_t>(pf);
  if (face) {
    for (int i = 0; i < 31 && face[i]; ++i) lf.lfFaceName[i] = face[i];
  }
  return to_h(gdi32_create_font_indirect_w_impl(&lf));
}
URN_MS_ABI HANDLE g64_CreateFontA(int32_t h, int32_t w, int32_t esc, int32_t ori, int32_t wt,
                                  DWORD it, DWORD ul, DWORD so, DWORD cs, DWORD op, DWORD cp,
                                  DWORD q, DWORD pf, LPCSTR face) {
  std::u16string wf = face ? utf::ansi_to_utf16(face) : std::u16string{};
  return g64_CreateFontW(h, w, esc, ori, wt, it, ul, so, cs, op, cp, q, pf, face ? wf.c_str() : nullptr);
}
URN_MS_ABI HANDLE g64_CreateBrushIndirect(const uint32_t* lb) {
  return to_h(gdi_create_solid_brush_core(lb ? lb[1] : 0x00FFFFFFu));
}
URN_MS_ABI HANDLE g64_CreatePenIndirect(const uint32_t* lp) {
  return to_h(gdi_create_pen_core(lp ? static_cast<int32_t>(lp[0]) : 0,
                                  lp ? static_cast<int32_t>(lp[1]) : 1,
                                  lp ? lp[3] : 0));
}
URN_MS_ABI HANDLE g64_CreateRectRgnIndirect(const int32_t* r) {
  return r ? to_h(gdi_create_rect_rgn_core(r[0], r[1], r[2], r[3])) : to_h(gdi_create_rect_rgn_core(0, 0, 0, 0));
}
URN_MS_ABI BOOL g64_SetRectRgn(HANDLE hrgn, int32_t l, int32_t t, int32_t r, int32_t b) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* o = find_gdi_obj_locked(h32(hrgn)); o && o->kind == GdiObjKind::Region) {
    o->rgn_rect[0] = l; o->rgn_rect[1] = t; o->rgn_rect[2] = r; o->rgn_rect[3] = b;
    return 1;
  }
  return 0;
}
URN_MS_ABI int32_t g64_OffsetRgn(HANDLE hrgn, int32_t dx, int32_t dy) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* o = find_gdi_obj_locked(h32(hrgn)); o && o->kind == GdiObjKind::Region) {
    o->rgn_rect[0] += dx; o->rgn_rect[2] += dx; o->rgn_rect[1] += dy; o->rgn_rect[3] += dy;
    return 2;
  }
  return 1;
}
URN_MS_ABI BOOL g64_PtInRegion(HANDLE hrgn, int32_t x, int32_t y) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* o = find_gdi_obj_locked(h32(hrgn)); o && o->kind == GdiObjKind::Region) {
    return (x >= o->rgn_rect[0] && x < o->rgn_rect[2] && y >= o->rgn_rect[1] && y < o->rgn_rect[3]) ? 1 : 0;
  }
  return 0;
}
URN_MS_ABI BOOL g64_RectInRegion(HANDLE hrgn, const int32_t* r) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  if (auto* o = find_gdi_obj_locked(h32(hrgn)); o && o->kind == GdiObjKind::Region && r) {
    return (r[0] < o->rgn_rect[2] && r[2] > o->rgn_rect[0] && r[1] < o->rgn_rect[3] && r[3] > o->rgn_rect[1]) ? 1 : 0;
  }
  return 0;
}
URN_MS_ABI int32_t g64_CombineRgn(HANDLE dst, HANDLE s1, HANDLE s2, int32_t) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* od = find_gdi_obj_locked(h32(dst));
  auto* o1 = find_gdi_obj_locked(h32(s1));
  auto* o2 = find_gdi_obj_locked(h32(s2));
  if (od && od->kind == GdiObjKind::Region && o1 && o1->kind == GdiObjKind::Region) {
    std::memcpy(od->rgn_rect, o1->rgn_rect, sizeof(od->rgn_rect));
    if (o2 && o2->kind == GdiObjKind::Region) {
      od->rgn_rect[0] = std::min(od->rgn_rect[0], o2->rgn_rect[0]);
      od->rgn_rect[1] = std::min(od->rgn_rect[1], o2->rgn_rect[1]);
      od->rgn_rect[2] = std::max(od->rgn_rect[2], o2->rgn_rect[2]);
      od->rgn_rect[3] = std::max(od->rgn_rect[3], o2->rgn_rect[3]);
    }
    return 2;
  }
  return 1;
}
URN_MS_ABI int32_t g64_GetTextFaceA(HANDLE hdc, int32_t cch, LPSTR out) {
  char16_t tmp[128]{};
  (void)gdi32_get_text_face_w_impl(h32(hdc), 128, tmp);
  std::string u8 = utf::wstr_to_utf8(tmp);
  if (!out || cch <= 0) return static_cast<int32_t>(u8.size() + 1);
  size_t copy = std::min<size_t>(u8.size(), static_cast<size_t>(cch - 1));
  std::memcpy(out, u8.data(), copy);
  out[copy] = '\0';
  return static_cast<int32_t>(copy);
}
URN_MS_ABI BOOL g64_StretchBlt(HANDLE d, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                               HANDLE s, int32_t sx, int32_t sy, int32_t sw, int32_t sh, DWORD) {
  return gdi_alpha_blend_core(h32(d), dx, dy, dw, dh, h32(s), sx, sy, sw, sh, 0x00FF0000u) ? 1 : 0;
}
URN_MS_ABI int32_t g64_SaveDC(HANDLE) { return 1; }
URN_MS_ABI BOOL g64_RestoreDC(HANDLE, int32_t) { return 1; }
URN_MS_ABI int32_t g64_SetMapMode(HANDLE, int32_t) { return 1; /*MM_TEXT*/ }
URN_MS_ABI int32_t g64_GetMapMode(HANDLE) { return 1; }
URN_MS_ABI BOOL g64_GetOrgEx(HANDLE, int32_t* pt) { if (pt) { pt[0] = 0; pt[1] = 0; } return 1; }
URN_MS_ABI BOOL g64_SetOrgEx(HANDLE, int32_t, int32_t, int32_t* pt) { if (pt) { pt[0] = 0; pt[1] = 0; } return 1; }
URN_MS_ABI int32_t g64_SetStretchBltMode(HANDLE hdc, int32_t m) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(h32(hdc));
  if (!dc) return 1;
  int32_t prev = dc->stretch_mode;
  dc->stretch_mode = m;
  return prev;
}
URN_MS_ABI int32_t g64_GetStretchBltMode(HANDLE hdc) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(h32(hdc));
  return dc ? dc->stretch_mode : 1;
}
URN_MS_ABI int32_t g64_SetROP2(HANDLE hdc, int32_t m) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(h32(hdc));
  if (!dc) return 13;
  int32_t prev = dc->rop2;
  dc->rop2 = m;
  return prev;
}
URN_MS_ABI int32_t g64_GetROP2(HANDLE hdc) {
  std::lock_guard<std::mutex> lock(gdi_mutex());
  auto* dc = find_gdi_dc_locked(h32(hdc));
  return dc ? dc->rop2 : 13;
}
URN_MS_ABI BOOL    g64_GdiFlush() { flush_pending_gdi_present(); return 1; }
URN_MS_ABI BOOL    g64_Ret1() { return 1; }

} // namespace

void register_gdi32_apis(Runtime& rt) {
  auto reg = [&](const char* name, auto fn) { rt.register_api("gdi32.dll", name, fn); };
  reg("CreateCompatibleDC",     &g64_CreateCompatibleDC);
  reg("CreateDCW",              &g64_CreateDC);
  reg("CreateDCA",              &g64_CreateDC);
  reg("CreateICW",              &g64_CreateDC);
  reg("CreateICA",              &g64_CreateDC);
  reg("DeleteDC",               &g64_DeleteDC);
  reg("GetDeviceCaps",          &g64_GetDeviceCaps);
  reg("GetStockObject",         &g64_GetStockObject);
  reg("SelectObject",           &g64_SelectObject);
  reg("DeleteObject",           &g64_DeleteObject);
  reg("GetCurrentObject",       &g64_GetCurrentObject);
  reg("GetObjectType",          &g64_GetObjectType);
  reg("CreateSolidBrush",       &g64_CreateSolidBrush);
  reg("CreateBrushIndirect",    &g64_CreateBrushIndirect);
  reg("CreatePen",              &g64_CreatePen);
  reg("CreatePenIndirect",      &g64_CreatePenIndirect);
  reg("CreateRectRgn",          &g64_CreateRectRgn);
  reg("CreateEllipticRgn",      &g64_CreateRectRgn);
  reg("CreateRectRgnIndirect",  &g64_CreateRectRgnIndirect);
  reg("SetRectRgn",             &g64_SetRectRgn);
  reg("OffsetRgn",              &g64_OffsetRgn);
  reg("PtInRegion",             &g64_PtInRegion);
  reg("RectInRegion",           &g64_RectInRegion);
  reg("CombineRgn",             &g64_CombineRgn);
  reg("SelectClipRgn",          &g64_Ret1);
  reg("IntersectClipRect",      &g64_Ret1);
  reg("ExcludeClipRect",        &g64_Ret1);
  reg("CreateCompatibleBitmap", &g64_CreateCompatibleBitmap);
  reg("CreateBitmap",           &g64_CreateBitmap);
  reg("CreateDIBSection",       &g64_CreateDIBSection);
  reg("SetBkMode",              &g64_SetBkMode);
  reg("GetBkMode",              &g64_GetBkMode);
  reg("SetTextColor",           &g64_SetTextColor);
  reg("GetTextColor",           &g64_GetTextColor);
  reg("SetBkColor",             &g64_SetBkColor);
  reg("GetBkColor",             &g64_GetBkColor);
  reg("SetTextAlign",           &g64_SetTextAlign);
  reg("GetTextAlign",           &g64_GetTextAlign);
  reg("BitBlt",                 &g64_BitBlt);
  reg("StretchBlt",             &g64_StretchBlt);
  reg("PatBlt",                 &g64_Ret1);
  reg("SaveDC",                 &g64_SaveDC);
  reg("RestoreDC",              &g64_RestoreDC);
  reg("SetMapMode",             &g64_SetMapMode);
  reg("GetMapMode",             &g64_GetMapMode);
  reg("SetViewportOrgEx",       &g64_SetOrgEx);
  reg("GetViewportOrgEx",       &g64_GetOrgEx);
  reg("SetWindowOrgEx",         &g64_SetOrgEx);
  reg("GetWindowOrgEx",         &g64_GetOrgEx);
  reg("SetStretchBltMode",      &g64_SetStretchBltMode);
  reg("GetStretchBltMode",      &g64_GetStretchBltMode);
  reg("SetROP2",                &g64_SetROP2);
  reg("GetROP2",                &g64_GetROP2);
  reg("SetPolyFillMode",        &g64_Ret1);
  reg("GetPolyFillMode",        &g64_Ret1);
  reg("DPtoLP",                 &g64_Ret1);
  reg("LPtoDP",                 &g64_Ret1);
  reg("CreateFontW",            &g64_CreateFontW);
  reg("CreateFontA",            &g64_CreateFontA);
  reg("CreateFontIndirectW",    &g64_CreateFontIndirectW);
  reg("CreateFontIndirectA",    &g64_CreateFontIndirectA);
  reg("GetTextMetricsW",        &g64_GetTextMetricsW);
  reg("GetTextExtentPoint32W",  &g64_GetTextExtentPoint32W);
  reg("GetTextExtentPointW",    &g64_GetTextExtentPoint32W);
  reg("GetTextExtentPoint32A",  &g64_GetTextExtentPoint32A);
  reg("GetTextExtentPointA",    &g64_GetTextExtentPoint32A);
  reg("GetTextFaceW",           &g64_GetTextFaceW);
  reg("GetTextFaceA",           &g64_GetTextFaceA);
  reg("AddFontResourceW",       &g64_AddFontResourceW);
  reg("AddFontResourceA",       &g64_AddFontResourceA);
  reg("AddFontResourceExW",     &g64_AddFontResourceExW);
  reg("AddFontResourceExA",     &g64_AddFontResourceExA);
  reg("RemoveFontResourceW",    &g64_Ret1);
  reg("RemoveFontResourceA",    &g64_Ret1);
  reg("RemoveFontResourceExW",  &g64_Ret1);
  reg("RemoveFontResourceExA",  &g64_Ret1);
  reg("StartDocW",              &g64_Ret1);
  reg("StartDocA",              &g64_Ret1);
  reg("EndDoc",                 &g64_Ret1);
  reg("StartPage",              &g64_Ret1);
  reg("EndPage",                &g64_Ret1);
  reg("AbortDoc",               &g64_Ret1);
  reg("GdiFlush",               &g64_GdiFlush);

  reg("LineDDA",                &g64_Ret1);
  rt.register_api("msimg32.dll", "AlphaBlend",     &g64_AlphaBlend);
  rt.register_api("msimg32.dll", "TransparentBlt", &g64_BitBlt);
  rt.register_api("msimg32.dll", "GradientFill",   &g64_Ret1);

  gdi32_impl::register_gdi32_font(rt);
  gdi32_impl::register_gdi32_draw(rt);
  gdi32_impl::register_gdi32_core_extra(rt);
}

} // namespace urn::win32
