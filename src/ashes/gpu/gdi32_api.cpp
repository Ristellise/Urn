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
  reg("CreatePen",              &g64_CreatePen);
  reg("CreateRectRgn",          &g64_CreateRectRgn);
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
  reg("CreateFontIndirectW",    &g64_CreateFontIndirectW);
  reg("CreateFontIndirectA",    &g64_CreateFontIndirectA);
  reg("GetTextMetricsW",        &g64_GetTextMetricsW);
  reg("GetTextExtentPoint32W",  &g64_GetTextExtentPoint32W);
  reg("GetTextExtentPointW",    &g64_GetTextExtentPoint32W);
  reg("GetTextExtentPoint32A",  &g64_GetTextExtentPoint32A);
  reg("GetTextExtentPointA",    &g64_GetTextExtentPoint32A);
  reg("GetTextFaceW",           &g64_GetTextFaceW);
  reg("AddFontResourceW",       &g64_AddFontResourceW);
  reg("AddFontResourceExW",     &g64_AddFontResourceExW);
  reg("RemoveFontResourceW",    &g64_Ret1);
  reg("RemoveFontResourceExW",  &g64_Ret1);
  reg("GdiFlush",               &g64_GdiFlush);

  reg("LineDDA",                &g64_Ret1);
  rt.register_api("msimg32.dll", "AlphaBlend",     &g64_AlphaBlend);
  rt.register_api("msimg32.dll", "TransparentBlt", &g64_BitBlt);
  rt.register_api("msimg32.dll", "GradientFill",   &g64_Ret1);
}

} // namespace urn::win32
