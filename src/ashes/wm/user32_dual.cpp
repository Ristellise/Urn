// Dual-ABI Win32 user32.dll surface: Rects, Menus, Properties, Scrollbars, Caret, Accelerators,
// Icons, SysColors, Text/Dialog/MDI/Touch/Class/Window/Clipboard/String helpers.
#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "omg64/bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "ashes/input/input_sdl.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace urn::win32 {

bool fill_wow32_gdi_rect(uint32_t hdc, const int32_t* rect4, uint32_t hbrush);

namespace {

inline uint32_t h32(HANDLE h) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)); }
inline HANDLE   to_h(uint32_t id) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id)); }
struct RECT { int32_t left, top, right, bottom; };

// ---------------------------------------------------------------------------
// Rect geometry
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL u_SetRect(RECT* r, int32_t l, int32_t t, int32_t ri, int32_t b) {
  if (!r) return 0;
  r->left = l; r->top = t; r->right = ri; r->bottom = b;
  return 1;
}
URN_MS_ABI BOOL u_SetRectEmpty(RECT* r) {
  if (!r) return 0;
  std::memset(r, 0, sizeof(*r));
  return 1;
}
URN_MS_ABI BOOL u_InflateRect(RECT* r, int32_t dx, int32_t dy) {
  if (!r) return 0;
  r->left -= dx; r->right += dx; r->top -= dy; r->bottom += dy;
  return 1;
}
URN_MS_ABI BOOL u_IntersectRect(RECT* dst, const RECT* s1, const RECT* s2) {
  if (!dst || !s1 || !s2) return 0;
  dst->left = std::max(s1->left, s2->left); dst->top = std::max(s1->top, s2->top);
  dst->right = std::min(s1->right, s2->right); dst->bottom = std::min(s1->bottom, s2->bottom);
  if (dst->left >= dst->right || dst->top >= dst->bottom) { std::memset(dst, 0, sizeof(*dst)); return 0; }
  return 1;
}
URN_MS_ABI BOOL u_UnionRect(RECT* dst, const RECT* s1, const RECT* s2) {
  if (!dst || !s1 || !s2) return 0;
  dst->left = std::min(s1->left, s2->left); dst->top = std::min(s1->top, s2->top);
  dst->right = std::max(s1->right, s2->right); dst->bottom = std::max(s1->bottom, s2->bottom);
  return (dst->left < dst->right && dst->top < dst->bottom) ? 1 : 0;
}
URN_MS_ABI BOOL u_IsRectEmpty(const RECT* r) {
  return (!r || r->left >= r->right || r->top >= r->bottom) ? 1 : 0;
}
URN_MS_ABI BOOL u_EqualRect(const RECT* r1, const RECT* r2) {
  return (r1 && r2 && r1->left == r2->left && r1->top == r2->top &&
          r1->right == r2->right && r1->bottom == r2->bottom) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// System colors, drawing, window geometry/text/props/scrollbars
// ---------------------------------------------------------------------------
URN_MS_ABI DWORD u_GetSysColor(int32_t idx) {
  switch (idx) {
    case 0:  return 0x00C8D0D4u; // COLOR_SCROLLBAR
    case 1:  return 0x00804E00u; // COLOR_BACKGROUND
    case 4:  return 0x00F0F0F0u; // COLOR_MENU
    case 5:  return 0x00FFFFFFu; // COLOR_WINDOW
    case 7:
    case 8:  return 0x00000000u; // COLOR_WINDOWTEXT
    case 13: return 0x00D77800u; // COLOR_HIGHLIGHT
    case 14: return 0x00FFFFFFu; // COLOR_HIGHLIGHTTEXT
    case 15: return 0x00F0F0F0u; // COLOR_BTNFACE
    case 16: return 0x00A0A0A0u; // COLOR_BTNSHADOW
    case 18: return 0x00000000u; // COLOR_BTNTEXT
    default: return 0x00F0F0F0u;
  }
}
URN_MS_ABI HANDLE u_GetSysColorBrush(int32_t idx) {
  return to_h(static_cast<uint32_t>((idx & 0x1F) + 1));
}
URN_MS_ABI int32_t u_FillRect(HANDLE hdc, const RECT* rc, HANDLE hbr) {
  if (!rc) return 0;
  int32_t r4[4] = {rc->left, rc->top, rc->right, rc->bottom};
  return fill_wow32_gdi_rect(h32(hdc), r4, h32(hbr)) ? 1 : 0;
}
URN_MS_ABI int32_t u_DrawTextW(HANDLE, LPCWSTR str, int32_t cnt, RECT* rc, uint32_t fmt) {
  if (rc && (fmt & 0x0400u /*DT_CALCRECT*/)) {
    size_t n = str ? ((cnt < 0) ? w16len(str) : static_cast<size_t>(cnt)) : 0;
    rc->right = rc->left + static_cast<int32_t>(n * 8);
    rc->bottom = rc->top + 16;
  }
  return 16;
}
URN_MS_ABI int32_t u_DrawTextA(HANDLE hdc, LPCSTR str, int32_t cnt, RECT* rc, uint32_t fmt) {
  std::u16string w;
  if (str) w = (cnt < 0) ? utf::ansi_to_utf16(str) : utf::ansi_to_utf16(std::string_view(str, static_cast<size_t>(cnt)));
  return u_DrawTextW(hdc, w.c_str(), static_cast<int32_t>(w.size()), rc, fmt);
}
URN_MS_ABI int32_t u_MapWindowPoints(HANDLE from, HANDLE to, int32_t* pts, uint32_t count) {
  if (!pts || count == 0) return 0;
  int32_t fx = 0, fy = 0, tx = 0, ty = 0;
  if (from) wm::get_window_screen_origin(h32(from), &fx, &fy);
  if (to)   wm::get_window_screen_origin(h32(to), &tx, &ty);
  int32_t dx = fx - tx, dy = fy - ty;
  for (uint32_t i = 0; i < count; ++i) { pts[i * 2] += dx; pts[i * 2 + 1] += dy; }
  return static_cast<int32_t>((static_cast<uint32_t>(dy & 0xFFFF) << 16) | static_cast<uint32_t>(dx & 0xFFFF));
}

URN_MS_ABI int32_t u_GetWindowTextW(HANDLE hwnd, LPWSTR buf, int32_t max_c) {
  std::u16string t = utf::utf8_to_utf16(wm::get_window_text(h32(hwnd)));
  if (!buf || max_c <= 0) return static_cast<int32_t>(t.size());
  size_t c = std::min<size_t>(t.size(), static_cast<size_t>(max_c - 1));
  if (c > 0) std::memcpy(buf, t.data(), c * 2);
  buf[c] = 0;
  return static_cast<int32_t>(c);
}
URN_MS_ABI int32_t u_GetWindowTextA(HANDLE hwnd, LPSTR buf, int32_t max_c) {
  std::string t = wm::get_window_text(h32(hwnd));
  if (!buf || max_c <= 0) return static_cast<int32_t>(t.size());
  size_t c = std::min<size_t>(t.size(), static_cast<size_t>(max_c - 1));
  if (c > 0) std::memcpy(buf, t.data(), c);
  buf[c] = '\0';
  return static_cast<int32_t>(c);
}
URN_MS_ABI int32_t u_GetWindowTextLengthW(HANDLE hwnd) {
  return static_cast<int32_t>(utf::utf8_to_utf16(wm::get_window_text(h32(hwnd))).size());
}
URN_MS_ABI int32_t u_GetWindowTextLengthA(HANDLE hwnd) {
  return static_cast<int32_t>(wm::get_window_text(h32(hwnd)).size());
}
URN_MS_ABI BOOL u_SetWindowTextA(HANDLE hwnd, LPCSTR text) {
  return wm::set_window_text(h32(hwnd), text ? utf::ansi_to_utf8(text) : std::string{}) ? 1 : 0;
}

static std::string prop_key_w(LPCWSTR p) {
  uintptr_t v = reinterpret_cast<uintptr_t>(p);
  if (v < 0x10000u) return "#" + std::to_string(v);
  return utf::wstr_to_utf8(p);
}
static std::string prop_key_a(LPCSTR p) {
  uintptr_t v = reinterpret_cast<uintptr_t>(p);
  if (v < 0x10000u) return "#" + std::to_string(v);
  return utf::ansi_to_utf8(p);
}
URN_MS_ABI HANDLE u_GetPropW(HANDLE hwnd, LPCWSTR p) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(wm::get_prop(h32(hwnd), prop_key_w(p)))); }
URN_MS_ABI HANDLE u_GetPropA(HANDLE hwnd, LPCSTR  p) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(wm::get_prop(h32(hwnd), prop_key_a(p)))); }
URN_MS_ABI BOOL   u_SetPropW(HANDLE hwnd, LPCWSTR p, HANDLE d) { wm::set_prop(h32(hwnd), prop_key_w(p), reinterpret_cast<uint64_t>(d)); return 1; }
URN_MS_ABI BOOL   u_SetPropA(HANDLE hwnd, LPCSTR  p, HANDLE d) { wm::set_prop(h32(hwnd), prop_key_a(p), reinterpret_cast<uint64_t>(d)); return 1; }
URN_MS_ABI HANDLE u_RemovePropW(HANDLE hwnd, LPCWSTR p) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(wm::remove_prop(h32(hwnd), prop_key_w(p)))); }
URN_MS_ABI HANDLE u_RemovePropA(HANDLE hwnd, LPCSTR  p) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(wm::remove_prop(h32(hwnd), prop_key_a(p)))); }

URN_MS_ABI HANDLE u_GetMenu(HANDLE hwnd) { return to_h(static_cast<uint32_t>(wm::get_prop(h32(hwnd), "__urn_hmenu"))); }
URN_MS_ABI BOOL   u_SetMenu(HANDLE hwnd, HANDLE hmenu) { wm::set_prop(h32(hwnd), "__urn_hmenu", h32(hmenu)); return 1; }
URN_MS_ABI HANDLE u_GetSystemMenu(HANDLE, BOOL) { return to_h(0x00004001u); }
URN_MS_ABI HANDLE u_CreateMenu() { return to_h(0x00004002u); }
URN_MS_ABI HANDLE u_CreatePopupMenu() { return to_h(0x00004003u); }
URN_MS_ABI HANDLE u_LoadMenuA(HANDLE, LPCSTR) { return to_h(0x00004002u); }

URN_MS_ABI HANDLE u_BeginDeferWindowPos(int32_t) { return to_h(0x0D9F0001u); }
URN_MS_ABI HANDLE u_DeferWindowPos(HANDLE hdwp, HANDLE hwnd, HANDLE, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags) {
  wm::set_window_pos(h32(hwnd), x, y, cx, cy, flags);
  return hdwp ? hdwp : to_h(0x0D9F0001u);
}
URN_MS_ABI BOOL   u_GetUpdateRect(HANDLE, RECT* rc, BOOL) { if (rc) std::memset(rc, 0, sizeof(*rc)); return 0; }
URN_MS_ABI BOOL   u_CloseWindow(HANDLE hwnd) { return wm::show_window(h32(hwnd), 6 /*SW_MINIMIZE*/) ? 1 : 0; }
URN_MS_ABI BOOL   u_BringWindowToTop(HANDLE hwnd) { wm::set_focus_hwnd(h32(hwnd)); return 1; }
URN_MS_ABI HANDLE u_SetActiveWindow(HANDLE hwnd) { uint32_t p = wm::get_focus_hwnd(); wm::set_focus_hwnd(h32(hwnd)); return to_h(p); }
URN_MS_ABI HANDLE u_GetCapture() { return to_h(wm::get_capture_hwnd()); }
URN_MS_ABI HANDLE u_GetCursor() { return to_h(0x00010001u); }
URN_MS_ABI BOOL   u_GetCursorInfo(uint32_t* ci) {
  if (!ci) return 0;
  ci[1] = 1u;
  if (ci[0] >= 24) { // 64-bit CURSORINFO: cbSize(0), flags(4), hCursor(8, 8B), pt(16, 8B)
    uint64_t hc = 0x10001ULL;
    std::memcpy(reinterpret_cast<uint8_t*>(ci) + 8, &hc, 8);
    int32_t pt[2]{};
    wm::get_cursor_screen_pos(&pt[0], &pt[1]);
    std::memcpy(reinterpret_cast<uint8_t*>(ci) + 16, pt, 8);
  }
  return 1;
}
URN_MS_ABI HANDLE u_GetWindowDC(HANDLE hwnd) {
  uint32_t h = h32(hwnd);
  return to_h(h ? (0x00E00000u | (h & 0x000FFFFFu)) : 0x00DC0001u);
}
URN_MS_ABI HANDLE u_GetDCEx(HANDLE hwnd, HANDLE, DWORD) { return u_GetWindowDC(hwnd); }
URN_MS_ABI HANDLE u_GetLastActivePopup(HANDLE hwnd) { return hwnd; }
URN_MS_ABI HANDLE u_SetParent(HANDLE child, HANDLE parent) {
  uint32_t prev = wm::get_parent(h32(child));
  wm::set_parent(h32(child), h32(parent));
  return to_h(prev);
}
URN_MS_ABI HANDLE u_FindWindowExW(HANDLE, HANDLE, LPCWSTR cls, LPCWSTR) {
  if (!cls) return nullptr;
  return to_h(wm::find_window_by_class(utf::ascii_lower(utf::wstr_to_utf8(cls))));
}
URN_MS_ABI HANDLE u_ChildWindowFromPoint(HANDLE parent, uint64_t) { return parent; }
URN_MS_ABI BOOL   u_IsWindowEnabled(HANDLE hwnd) { return wm::is_window_enabled(h32(hwnd)) ? 1 : 0; }
URN_MS_ABI BOOL   u_IsWindowUnicode(HANDLE) { return 1; }
URN_MS_ABI BOOL   u_IsZoomed(HANDLE hwnd) { return wm::is_window_zoomed(h32(hwnd)) ? 1 : 0; }
URN_MS_ABI uint32_t u_GetClassLongW(HANDLE hwnd, int32_t idx) { return static_cast<uint32_t>(wm::get_window_long_ptr(h32(hwnd), idx)); }
URN_MS_ABI uint32_t u_SetClassLong(HANDLE hwnd, int32_t idx, int32_t val) { return static_cast<uint32_t>(wm::set_window_long_ptr(h32(hwnd), idx, val)); }
URN_MS_ABI BOOL   u_GetClassInfo(HANDLE, const void*, void* out) {
  if (out) std::memset(out, 0, 40);
  return 0;
}

// Scrollbars
URN_MS_ABI BOOL u_GetScrollInfo(HANDLE, int32_t, uint32_t* si) {
  if (si && si[0] >= 28) { si[2] = 0; si[3] = 100; si[4] = 10; si[5] = 0; si[6] = 0; }
  return 1;
}
URN_MS_ABI int32_t u_SetScrollInfo(HANDLE, int32_t, const uint32_t* si, BOOL) {
  return (si && si[0] >= 28) ? static_cast<int32_t>(si[5]) : 0;
}
URN_MS_ABI BOOL u_GetScrollRange(HANDLE, int32_t, int32_t* mn, int32_t* mx) {
  if (mn) *mn = 0;
  if (mx) *mx = 100;
  return 1;
}

// Keyboard / Text / Dialog / printf
URN_MS_ABI int32_t u_GetKeyboardType(int32_t t) { return (t == 0) ? 4 : (t == 2) ? 12 : 0; }
URN_MS_ABI int32_t u_GetKeyNameTextA(int32_t lparam, LPSTR buf, int32_t max_c) {
  if (!buf || max_c <= 0) return 0;
  const char* kn = ps2_lparam_to_key_name(static_cast<uint32_t>(lparam));
  if (!kn) kn = "Key";
  size_t c = std::min<size_t>(std::strlen(kn), static_cast<size_t>(max_c - 1));
  std::memcpy(buf, kn, c);
  buf[c] = '\0';
  return static_cast<int32_t>(c);
}
URN_MS_ABI int32_t u_GetKeyboardLayoutList(int32_t n, HANDLE* out) {
  if (n > 0 && out) out[0] = to_h(0x04110411u);
  return 1;
}
URN_MS_ABI HANDLE u_GetKbdLayoutA(LPCSTR, uint32_t) { return to_h(0x04110411u); }
URN_MS_ABI HANDLE u_ActivateKbdLayout(HANDLE, uint32_t) { return to_h(0x04110411u); }
URN_MS_ABI int16_t u_VkKeyScanW(uint16_t ch) {
  if (ch >= 'a' && ch <= 'z') return static_cast<int16_t>(ch - 'a' + 'A');
  if (ch >= 'A' && ch <= 'Z') return static_cast<int16_t>(ch | 0x0100);
  return static_cast<int16_t>(ch & 0xFFu);
}
URN_MS_ABI DWORD u_CharLowerBuffA(LPSTR s, DWORD n) {
  if (s) for (DWORD i = 0; i < n; ++i) s[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
  return n;
}
URN_MS_ABI DWORD u_CharLowerBuffW(LPWSTR s, DWORD n) {
  if (s) for (DWORD i = 0; i < n; ++i) if (s[i] >= u'A' && s[i] <= u'Z') s[i] = static_cast<char16_t>(s[i] + 32);
  return n;
}
URN_MS_ABI DWORD u_CharUpperBuffW(LPWSTR s, DWORD n) {
  if (s) for (DWORD i = 0; i < n; ++i) if (s[i] >= u'a' && s[i] <= u'z') s[i] = static_cast<char16_t>(s[i] - 32);
  return n;
}
URN_MS_ABI BOOL u_CharToOemA(LPCSTR src, LPSTR dst) {
  if (src && dst) std::strcpy(dst, src);
  return 1;
}
URN_MS_ABI BOOL u_PostThreadMessage(DWORD tid, uint32_t msg, HANDLE wp, HANDLE lp) {
  wm::post_thread_message(tid, msg, reinterpret_cast<uint64_t>(wp), reinterpret_cast<int64_t>(lp));
  return 1;
}
URN_MS_ABI DWORD u_GetQueueStatus(uint32_t flags) {
  return wm::has_queued_messages() ? ((flags & 0xFFFFu) | ((flags & 0xFFFFu) << 16)) : 0u;
}
URN_MS_ABI int32_t u_GetPriorityClipboardFormat(const uint32_t* fmts, int32_t cnt) {
  return (fmts && cnt > 0) ? -1 : 0;
}
URN_MS_ABI int32_t u_GetDialogBaseUnits() { return (16 << 16) | 8; }
URN_MS_ABI BOOL u_MapDialogRect(HANDLE, RECT* rc) {
  if (!rc) return 0;
  rc->left = (rc->left * 8) / 4; rc->right = (rc->right * 8) / 4;
  rc->top = (rc->top * 16) / 8; rc->bottom = (rc->bottom * 16) / 8;
  return 1;
}
std::mutex g_dlg_txt_mtx;
std::unordered_map<uint64_t, std::string> g_dlg_txt;
static uint64_t dlg_key(uint32_t h, int32_t id) { return (static_cast<uint64_t>(h) << 32) | static_cast<uint32_t>(id); }

URN_MS_ABI uint32_t u_GetDlgItemInt(HANDLE hwnd, int32_t id, BOOL* ok, BOOL is_signed) {
  std::string s;
  { std::lock_guard<std::mutex> lk(g_dlg_txt_mtx); if (auto it = g_dlg_txt.find(dlg_key(h32(hwnd), id)); it != g_dlg_txt.end()) s = it->second; }
  char* end = nullptr;
  long v = std::strtol(s.c_str(), &end, 10);
  if (ok) *ok = (end != s.c_str()) ? 1 : 0;
  return is_signed ? static_cast<uint32_t>(static_cast<int32_t>(v)) : static_cast<uint32_t>(v);
}
URN_MS_ABI BOOL u_SetDlgItemInt(HANDLE hwnd, int32_t id, uint32_t val, BOOL is_signed) {
  char buf[32];
  if (is_signed) std::snprintf(buf, sizeof(buf), "%d", static_cast<int32_t>(val));
  else std::snprintf(buf, sizeof(buf), "%u", val);
  { std::lock_guard<std::mutex> lk(g_dlg_txt_mtx); g_dlg_txt[dlg_key(h32(hwnd), id)] = buf; }
  return 1;
}
URN_MS_ABI uint32_t u_GetDlgItemTextW(HANDLE hwnd, int32_t id, LPWSTR buf, int32_t max_c) {
  std::string s;
  { std::lock_guard<std::mutex> lk(g_dlg_txt_mtx); if (auto it = g_dlg_txt.find(dlg_key(h32(hwnd), id)); it != g_dlg_txt.end()) s = it->second; }
  std::u16string w = utf::utf8_to_utf16(s);
  if (!buf || max_c <= 0) return 0;
  size_t c = std::min<size_t>(w.size(), static_cast<size_t>(max_c - 1));
  if (c > 0) std::memcpy(buf, w.data(), c * 2);
  buf[c] = 0;
  return static_cast<uint32_t>(c);
}
URN_MS_ABI uint32_t u_GetDlgItemTextA(HANDLE hwnd, int32_t id, LPSTR buf, int32_t max_c) {
  std::string s;
  { std::lock_guard<std::mutex> lk(g_dlg_txt_mtx); if (auto it = g_dlg_txt.find(dlg_key(h32(hwnd), id)); it != g_dlg_txt.end()) s = it->second; }
  if (!buf || max_c <= 0) return 0;
  size_t c = std::min<size_t>(s.size(), static_cast<size_t>(max_c - 1));
  if (c > 0) std::memcpy(buf, s.data(), c);
  buf[c] = '\0';
  return static_cast<uint32_t>(c);
}
URN_MS_ABI int64_t u_SendDlgItemMessageA(HANDLE hwnd, int32_t id, uint32_t msg, uint64_t wp, int64_t lp) {
  return wm::dlg_send_item_message(h32(hwnd), id, msg, static_cast<uint32_t>(wp), static_cast<int32_t>(lp));
}
URN_MS_ABI int32_t u_LoadStringA(HANDLE hmod, uint32_t id, LPSTR buf, int32_t max_c) {
  if (!buf || max_c <= 0) return 0;
  buf[0] = '\0';
  uint32_t bundle = (id >> 4) + 1;
  uint32_t idx    = id & 0xFu;
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (!find_pe_rsrc_data(hmod, 6 /*RT_STRING*/, bundle, &data, &sz)) return 0;
  size_t off = 0;
  for (uint32_t i = 0; i <= idx && off + 2 <= sz; ++i) {
    uint16_t cch = 0;
    std::memcpy(&cch, data + off, 2);
    off += 2;
    if (off + static_cast<size_t>(cch) * 2 > sz) return 0;
    if (i == idx) {
      std::string u8 = utf::utf16_to_utf8(std::u16string_view(reinterpret_cast<const char16_t*>(data + off), cch));
      size_t n = std::min<size_t>(u8.size(), static_cast<size_t>(max_c - 1));
      std::memcpy(buf, u8.data(), n);
      buf[n] = '\0';
      return static_cast<int32_t>(n);
    }
    off += static_cast<size_t>(cch) * 2;
  }
  return 0;
}
URN_MS_ABI int32_t u_wvsprintfA64(LPSTR dst, LPCSTR fmt, const uint64_t* va) {
  if (!dst || !fmt) return 0;
  std::string out;
  out.reserve(128);
  size_t arg_idx = 0;
  auto next_arg = [&]() -> uint64_t { return va ? va[arg_idx++] : 0ULL; };
  for (const char* p = fmt; *p && out.size() < 1023; ) {
    if (*p != '%') { out.push_back(*p++); continue; }
    const char* start = p++;
    if (*p == '%') { out.push_back('%'); ++p; continue; }
    while (*p == '-' || *p == '+' || *p == ' ' || *p == '0' || *p == '#') ++p;
    while (*p >= '0' && *p <= '9') ++p;
    if (*p == '.') { ++p; while (*p >= '0' && *p <= '9') ++p; }
    bool is_long = false, is_short = false, is_i64 = false;
    if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { is_i64 = true; p += 3; }
    else if (p[0] == 'l' && p[1] == 'l') { is_i64 = true; p += 2; }
    else if (*p == 'l') { is_long = true; ++p; }
    else if (*p == 'h') { is_short = true; ++p; }
    char spec = *p ? *p++ : '\0';
    if (!spec) break;
    std::string sub(start, p);
    char tmp[256]{};
    uint64_t v = next_arg();
    if (spec == 's' || spec == 'S') {
      bool wide = (spec == 'S' && !is_short) || (spec == 's' && is_long);
      if (!v) out += "(null)";
      else if (wide) out += utf::utf16_to_utf8(reinterpret_cast<LPCWSTR>(v));
      else out += reinterpret_cast<const char*>(v);
    } else if (spec == 'c' || spec == 'C') {
      out.push_back(static_cast<char>(v & 0xFF));
    } else if (spec == 'd' || spec == 'i') {
      if (is_i64) std::snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(v));
      else std::snprintf(tmp, sizeof(tmp), sub.c_str(), static_cast<int>(v));
      out += tmp;
    } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
      if (is_i64) std::snprintf(tmp, sizeof(tmp), (spec == 'u') ? "%llu" : (spec == 'X') ? "%llX" : "%llx", static_cast<unsigned long long>(v));
      else std::snprintf(tmp, sizeof(tmp), sub.c_str(), static_cast<unsigned int>(v));
      out += tmp;
    } else if (spec == 'p') {
      std::snprintf(tmp, sizeof(tmp), "%016llX", static_cast<unsigned long long>(v));
      out += tmp;
    } else {
      out.push_back(spec);
    }
  }
  size_t n = std::min<size_t>(out.size(), 1023);
  std::memcpy(dst, out.data(), n);
  dst[n] = '\0';
  return static_cast<int32_t>(n);
}

URN_MS_ABI int32_t u_wvsprintfW64(LPWSTR dst, LPCWSTR fmt, const uint64_t* va) {
  if (!dst || !fmt) return 0;
  std::u16string out;
  out.reserve(128);
  size_t arg_idx = 0;
  auto next_arg = [&]() -> uint64_t { return va ? va[arg_idx++] : 0ULL; };
  for (const char16_t* p = fmt; *p && out.size() < 1023; ) {
    if (*p != u'%') { out.push_back(*p++); continue; }
    const char16_t* start = p++;
    if (*p == u'%') { out.push_back(u'%'); ++p; continue; }
    while (*p == u'-' || *p == u'+' || *p == u' ' || *p == u'0' || *p == u'#') ++p;
    while (*p >= u'0' && *p <= u'9') ++p;
    if (*p == u'.') { ++p; while (*p >= u'0' && *p <= u'9') ++p; }
    bool is_short = false, is_i64 = false;
    if (p[0] == u'I' && p[1] == u'6' && p[2] == u'4') { is_i64 = true; p += 3; }
    else if (p[0] == u'l' && p[1] == u'l') { is_i64 = true; p += 2; }
    else if (*p == u'l') { ++p; }
    else if (*p == u'h') { is_short = true; ++p; }
    char16_t spec = *p ? *p++ : 0;
    if (!spec) break;
    std::string sub;
    for (const char16_t* q = start; q < p; ++q) sub.push_back(static_cast<char>(*q & 0x7F));
    char tmp[256]{};
    uint64_t v = next_arg();
    if (spec == u's' || spec == u'S') {
      bool ansi = (spec == u'S') || is_short;
      if (!v) out += u"(null)";
      else if (ansi) out += utf::ansi_to_utf16(reinterpret_cast<const char*>(v));
      else out += reinterpret_cast<LPCWSTR>(v);
    } else if (spec == u'c' || spec == u'C') {
      out.push_back(static_cast<char16_t>(v & 0xFFFF));
    } else if (spec == u'd' || spec == u'i') {
      if (is_i64) std::snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(v));
      else std::snprintf(tmp, sizeof(tmp), sub.c_str(), static_cast<int>(v));
      out += utf::utf8_to_utf16(tmp);
    } else if (spec == u'u' || spec == u'x' || spec == u'X' || spec == u'o') {
      if (is_i64) std::snprintf(tmp, sizeof(tmp), (spec == u'u') ? "%llu" : (spec == u'X') ? "%llX" : "%llx", static_cast<unsigned long long>(v));
      else std::snprintf(tmp, sizeof(tmp), sub.c_str(), static_cast<unsigned int>(v));
      out += utf::utf8_to_utf16(tmp);
    } else if (spec == u'p') {
      std::snprintf(tmp, sizeof(tmp), "%016llX", static_cast<unsigned long long>(v));
      out += utf::utf8_to_utf16(tmp);
    } else {
      out.push_back(spec);
    }
  }
  size_t n = std::min<size_t>(out.size(), 1023);
  std::memcpy(dst, out.data(), n * sizeof(char16_t));
  dst[n] = 0;
  return static_cast<int32_t>(n);
}

URN_MS_ABI int32_t u_wsprintfA64(LPSTR dst, LPCSTR fmt, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  uint64_t va[4] = {a0, a1, a2, a3};
  return u_wvsprintfA64(dst, fmt, va);
}
URN_MS_ABI int32_t u_wsprintfW64(LPWSTR dst, LPCWSTR fmt, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  uint64_t va[4] = {a0, a1, a2, a3};
  return u_wvsprintfW64(dst, fmt, va);
}
URN_MS_ABI BOOL u_GetIconInfo(HANDLE, void* pinfo) {
  if (pinfo) std::memset(pinfo, 0, 32);
  return 0;
}
URN_MS_ABI HANDLE u_NextFakeIcon(HANDLE, HANDLE) {
  static std::atomic<uint32_t> s_id{0x001E0001u};
  return to_h(s_id.fetch_add(1));
}
URN_MS_ABI HANDLE u_CreateIcon(HANDLE, int32_t, int32_t, BYTE, BYTE, const void*, const void*) {
  return u_NextFakeIcon(nullptr, nullptr);
}
URN_MS_ABI HANDLE u_LoadImageA(HANDLE, LPCSTR, uint32_t, int32_t, int32_t, uint32_t) { return to_h(0x00003003u); }
URN_MS_ABI HANDLE u_Accel10(HANDLE, LPCWSTR) { return to_h(0x00003010u); }
URN_MS_ABI HANDLE u_Accel11(const void*, int32_t) { return to_h(0x00003011u); }

// Exact-arity helpers
URN_MS_ABI uint32_t u_r0_0() { return 0; }
URN_MS_ABI uint32_t u_r0_1(HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r0_2(HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r0_3(HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r0_4(HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r0_5(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r0_6(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r0_10(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI uint32_t u_r1_0() { return 1; }
URN_MS_ABI uint32_t u_r1_1(HANDLE) { return 1; }
URN_MS_ABI uint32_t u_r1_2(HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t u_r1_3(HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t u_r1_4(HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t u_r1_5(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t u_r1_8(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI uint32_t u_r1_9(HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE, HANDLE) { return 1; }

} // namespace

void register_user32_dual_apis(Runtime& rt) {
  auto reg = [&](const char* name, auto fn) { rt.register_api("user32.dll", name, fn); };

  // Rect geometry
  rt.register_api_both<&u_SetRect>("user32.dll",       "SetRect");
  rt.register_api_both<&u_SetRectEmpty>("user32.dll",  "SetRectEmpty");
  rt.register_api_both<&u_InflateRect>("user32.dll",   "InflateRect");
  rt.register_api_both<&u_IntersectRect>("user32.dll", "IntersectRect");
  rt.register_api_both<&u_UnionRect>("user32.dll",     "UnionRect");
  rt.register_api_both<&u_IsRectEmpty>("user32.dll",   "IsRectEmpty");
  rt.register_api_both<&u_EqualRect>("user32.dll",     "EqualRect");

  // Drawing / SysColor / Text / Window
  reg("GetSysColor",               &u_GetSysColor);
  reg("GetSysColorBrush",          &u_GetSysColorBrush);
  reg("FillRect",                  &u_FillRect);
  reg("FrameRect",                 &u_r1_3);
  reg("InvertRect",                &u_r1_2);
  reg("DrawEdge",                  &u_r1_4);
  reg("DrawFocusRect",             &u_r1_2);
  reg("DrawFrameControl",          &u_r1_4);
  reg("DrawIcon",                  &u_r1_4);
  reg("DrawIconEx",                &u_r1_9);
  reg("DrawTextW",                 &u_DrawTextW);
  reg("DrawTextA",                 &u_DrawTextA);
  reg("MapWindowPoints",           &u_MapWindowPoints);
  reg("GetWindowTextW",            &u_GetWindowTextW);
  reg("GetWindowTextA",            &u_GetWindowTextA);
  reg("GetWindowTextLengthW",      &u_GetWindowTextLengthW);
  reg("GetWindowTextLengthA",      &u_GetWindowTextLengthA);
  reg("SetWindowTextA",            &u_SetWindowTextA);
  reg("GetPropW",                  &u_GetPropW);
  reg("GetPropA",                  &u_GetPropA);
  reg("SetPropW",                  &u_SetPropW);
  reg("SetPropA",                  &u_SetPropA);
  reg("RemovePropW",               &u_RemovePropW);
  reg("RemovePropA",               &u_RemovePropA);

  // Menus
  reg("GetMenu",                   &u_GetMenu);
  reg("SetMenu",                   &u_SetMenu);
  reg("GetSystemMenu",             &u_GetSystemMenu);
  reg("CreateMenu",                &u_CreateMenu);
  reg("CreatePopupMenu",           &u_CreatePopupMenu);
  reg("LoadMenuA",                 &u_LoadMenuA);
  reg("DestroyMenu",               &u_r1_1);
  reg("DrawMenuBar",               &u_r1_1);
  reg("EnableMenuItem",            &u_r0_3);
  reg("AppendMenuA",               &u_r1_4);
  reg("ModifyMenuA",               &u_r1_5);
  reg("InsertMenuW",               &u_r1_5);
  reg("InsertMenuA",               &u_r1_5);
  reg("InsertMenuItemW",           &u_r1_4);
  reg("InsertMenuItemA",           &u_r1_4);
  reg("SetMenuItemInfoW",          &u_r1_4);
  reg("SetMenuItemInfoA",          &u_r1_4);
  reg("GetMenuItemInfoW",          &u_r0_4);
  reg("GetMenuItemInfoA",          &u_r0_4);
  reg("GetMenuItemCount",          &u_r0_1);
  reg("GetMenuItemID",             &u_r0_2);
  reg("GetMenuState",              &u_r0_3);
  reg("GetMenuStringW",            &u_r0_5);
  reg("GetMenuStringA",            &u_r0_5);
  reg("GetSubMenu",                &u_r0_2);
  reg("RemoveMenu",                &u_r1_3);
  reg("DeleteMenu",                &u_r1_3);
  reg("CheckMenuItem",             &u_r0_3);
  reg("CheckMenuRadioItem",        &u_r1_5);
  reg("TrackPopupMenu",            &u_r0_6);
  reg("TrackPopupMenuEx",          &u_r0_6);

  // Window management / Class / DC / Touch / DeferWindowPos
  reg("BeginDeferWindowPos",       &u_BeginDeferWindowPos);
  reg("DeferWindowPos",            &u_DeferWindowPos);
  reg("EndDeferWindowPos",         &u_r1_1);
  reg("GetUpdateRect",             &u_GetUpdateRect);
  reg("CloseWindow",               &u_CloseWindow);
  reg("OpenIcon",                  &u_r1_1);
  reg("AnimateWindow",             &u_r1_3);
  reg("BringWindowToTop",          &u_BringWindowToTop);
  reg("SetActiveWindow",           &u_SetActiveWindow);
  reg("GetCapture",                &u_GetCapture);
  reg("GetCursor",                 &u_GetCursor);
  reg("GetCursorInfo",             &u_GetCursorInfo);
  reg("GetWindowDC",               &u_GetWindowDC);
  reg("GetDCEx",                   &u_GetDCEx);
  reg("GetShellWindow",            &u_r0_0);
  reg("GetLastActivePopup",        &u_GetLastActivePopup);
  reg("SetParent",                 &u_SetParent);
  reg("FindWindowExW",             &u_FindWindowExW);
  reg("ChildWindowFromPoint",      &u_ChildWindowFromPoint);
  reg("IsWindowEnabled",           &u_IsWindowEnabled);
  reg("IsWindowUnicode",           &u_IsWindowUnicode);
  reg("IsZoomed",                  &u_IsZoomed);
  reg("GetClassLongW",             &u_GetClassLongW);
  rt.register_api_both<&u_GetClassLongW>("user32.dll", "GetClassLongA");
  rt.register_api_both<&u_r1_2>("user32.dll",          "ExitWindowsEx");
  rt.register_api_both<&u_r1_3>("user32.dll",          "AttachThreadInput");
  rt.register_api_both<&u_r1_8>("user32.dll",          "TabbedTextOutA");
  reg("SetClassLongW",             &u_SetClassLong);
  reg("SetClassLongA",             &u_SetClassLong);
  reg("GetClassInfoW",             &u_GetClassInfo);
  reg("GetClassInfoA",             &u_GetClassInfo);
  reg("EnumChildWindows",          &u_r1_3);
  reg("EnumThreadWindows",         &u_r1_3);
  reg("InvalidateRgn",             &u_r1_3);
  reg("LockWindowUpdate",          &u_r1_1);
  reg("ScrollWindow",              &u_r1_5);
  reg("ScrollWindowEx",            &u_r1_8);
  reg("ShowOwnedPopups",           &u_r1_2);
  reg("SetLayeredWindowAttributes",&u_r1_4);
  reg("SwapMouseButton",           &u_r0_1);
  reg("GetUserObjectSecurity",     &u_r0_5);
  reg("IsTouchWindow",             &u_r0_2);
  reg("GetTouchInputInfo",         &u_r0_4);
  reg("CloseTouchInputHandle",     &u_r1_1);

  // Scrollbars
  reg("GetScrollInfo",             &u_GetScrollInfo);
  reg("SetScrollInfo",             &u_SetScrollInfo);
  reg("GetScrollPos",              &u_r0_2);
  reg("SetScrollPos",              &u_r0_4);
  reg("GetScrollRange",            &u_GetScrollRange);
  reg("SetScrollRange",            &u_r1_5);
  reg("ShowScrollBar",             &u_r1_3);
  reg("EnableScrollBar",           &u_r1_3);

  // Accelerators / Caret / Icons / Keyboard / Clipboard / Dialogs / MDI / Strings
  reg("LoadAcceleratorsW",         &u_Accel10);
  reg("LoadAcceleratorsA",         &u_Accel10);
  reg("CreateAcceleratorTableW",   &u_Accel11);
  reg("DestroyAcceleratorTable",   &u_r1_1);
  reg("TranslateAcceleratorW",     &u_r0_3);
  reg("TranslateAcceleratorA",     &u_r0_3);
  reg("CreateCaret",               &u_r1_4);
  reg("DestroyCaret",              &u_r1_0);
  reg("SetCaretPos",               &u_r1_2);
  reg("CreateIcon",                &u_CreateIcon);
  reg("GetIconInfo",               &u_GetIconInfo);
  reg("LoadBitmapA",               &u_NextFakeIcon);
  reg("LoadCursorFromFileA",       &u_GetCursor);
  reg("LoadCursorFromFileW",       &u_GetCursor);
  reg("LoadImageA",                &u_LoadImageA);
  reg("LoadStringA",               &u_LoadStringA);
  reg("GetKeyboardType",           &u_GetKeyboardType);
  reg("GetKeyNameTextA",           &u_GetKeyNameTextA);
  reg("GetKeyboardLayoutList",     &u_GetKeyboardLayoutList);
  reg("LoadKeyboardLayoutA",       &u_GetKbdLayoutA);
  reg("ActivateKeyboardLayout",    &u_ActivateKbdLayout);
  reg("SetKeyboardState",          &u_r1_1);
  reg("VkKeyScanW",                &u_VkKeyScanW);
  reg("RegisterHotKey",            &u_r1_4);
  reg("UnregisterHotKey",          &u_r1_2);
  reg("PostThreadMessageW",        &u_PostThreadMessage);
  reg("PostThreadMessageA",        &u_PostThreadMessage);
  reg("GetQueueStatus",            &u_GetQueueStatus);
  reg("EnumClipboardFormats",      &u_r0_1);
  reg("GetPriorityClipboardFormat",&u_GetPriorityClipboardFormat);
  reg("CharLowerBuffA",            &u_CharLowerBuffA);
  reg("CharLowerBuffW",            &u_CharLowerBuffW);
  reg("CharUpperBuffW",            &u_CharUpperBuffW);
  reg("CharToOemA",                &u_CharToOemA);
  reg("OemToCharA",                &u_CharToOemA);
  reg("GetDialogBaseUnits",        &u_GetDialogBaseUnits);
  reg("MapDialogRect",             &u_MapDialogRect);
  reg("GetDlgItemInt",             &u_GetDlgItemInt);
  reg("SetDlgItemInt",             &u_SetDlgItemInt);
  reg("GetDlgItemTextW",           &u_GetDlgItemTextW);
  reg("GetDlgItemTextA",           &u_GetDlgItemTextA);
  reg("SendDlgItemMessageA",       &u_SendDlgItemMessageA);
  reg("IsDialogMessageW",          &u_r0_2);
  reg("IsDialogMessageA",          &u_r0_2);
  reg("CreateDialogParamW",        &u_r0_5);
  reg("CreateDialogParamA",        &u_r0_5);
  reg("CreateDialogIndirectParamW",&u_r0_5);
  reg("CreateDialogIndirectParamA",&u_r0_5);
  reg("DefFrameProcW",             &u_r0_5);
  reg("DefFrameProcA",             &u_r0_5);
  reg("DefMDIChildProcW",          &u_r0_4);
  reg("DefMDIChildProcA",          &u_r0_4);
  reg("CreateMDIWindowW",          &u_r0_10);
  reg("TranslateMDISysAccel",      &u_r0_2);
  reg("WinHelpA",                  &u_r1_4);
  reg("WINNLSEnableIME",           &u_r1_2);
  reg("wsprintfA",                 &u_wsprintfA64);
  reg("wsprintfW",                 &u_wsprintfW64);
  reg("wvsprintfA",                &u_wvsprintfA64);
  reg("wvsprintfW",                &u_wvsprintfW64);
}

} // namespace urn::win32
