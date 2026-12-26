#include "runtime/wow32_bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "ashes/input/input_sdl.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace urn::win32 {

namespace {

struct RECT32 { int32_t left, top, right, bottom; };

uint32_t r_SetRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[0]));
  if (!r) return 0;
  *r = RECT32{static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]),
              static_cast<int32_t>(a[3]), static_cast<int32_t>(a[4])};
  return 1;
}
uint32_t r_OffsetRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[0]));
  if (!r) return 0;
  int32_t dx = static_cast<int32_t>(a[1]), dy = static_cast<int32_t>(a[2]);
  r->left += dx; r->right += dx; r->top += dy; r->bottom += dy;
  return 1;
}
uint32_t r_InflateRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[0]));
  if (!r) return 0;
  int32_t dx = static_cast<int32_t>(a[1]), dy = static_cast<int32_t>(a[2]);
  r->left -= dx; r->right += dx; r->top -= dy; r->bottom += dy;
  return 1;
}
uint32_t r_IntersectRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<RECT32*>(p32(a[0]));
  const auto* s1 = static_cast<const RECT32*>(p32(a[1]));
  const auto* s2 = static_cast<const RECT32*>(p32(a[2]));
  if (!dst || !s1 || !s2) return 0;
  dst->left   = std::max(s1->left, s2->left);
  dst->top    = std::max(s1->top, s2->top);
  dst->right  = std::min(s1->right, s2->right);
  dst->bottom = std::min(s1->bottom, s2->bottom);
  if (dst->left >= dst->right || dst->top >= dst->bottom) {
    *dst = RECT32{0, 0, 0, 0};
    return 0;
  }
  return 1;
}
uint32_t r_UnionRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<RECT32*>(p32(a[0]));
  const auto* s1 = static_cast<const RECT32*>(p32(a[1]));
  const auto* s2 = static_cast<const RECT32*>(p32(a[2]));
  if (!dst || !s1 || !s2) return 0;
  dst->left   = std::min(s1->left, s2->left);
  dst->top    = std::min(s1->top, s2->top);
  dst->right  = std::max(s1->right, s2->right);
  dst->bottom = std::max(s1->bottom, s2->bottom);
  return (dst->left < dst->right && dst->top < dst->bottom) ? 1u : 0u;
}
uint32_t r_IsRectEmpty(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* r = static_cast<const RECT32*>(p32(a[0]));
  return (!r || r->left >= r->right || r->top >= r->bottom) ? 1u : 0u;
}
uint32_t r_EqualRect(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* r1 = static_cast<const RECT32*>(p32(a[0]));
  const auto* r2 = static_cast<const RECT32*>(p32(a[1]));
  return (r1 && r2 && r1->left == r2->left && r1->top == r2->top &&
          r1->right == r2->right && r1->bottom == r2->bottom) ? 1u : 0u;
}
uint32_t r_CopyRect(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::memcpy(p32(a[0]), p32(a[1]), sizeof(RECT32));
  return 1;
}
uint32_t r_PtInRect(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* r = static_cast<const RECT32*>(p32(a[0]));
  if (!r) return 0;
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  return (x >= r->left && x < r->right && y >= r->top && y < r->bottom) ? 1u : 0u;
}

uint32_t m_LoadStringW(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hinst = a[0], uid = a[1], buf32 = a[2];
  int32_t cch_max = static_cast<int32_t>(a[3]);
  const uint8_t* blk = nullptr;
  uint32_t blk_sz = 0;
  if (!find_pe_rsrc_data(hinst, 6 /*RT_STRING*/, (uid / 16u) + 1u, &blk, &blk_sz)) return 0;
  uint32_t idx = uid & 15u;
  size_t off = 0;
  for (uint32_t i = 0; i <= idx; ++i) {
    if (off + 2 > blk_sz) return 0;
    uint16_t len = 0;
    std::memcpy(&len, blk + off, 2);
    off += 2;
    if (off + static_cast<size_t>(len) * 2 > blk_sz) return 0;
    if (i == idx) {
      if (len == 0) return 0;
      if (cch_max == 0 && buf32) {
        *static_cast<uint32_t*>(p32(buf32)) = to32(blk + off);
        return len;
      }
      if (!buf32 || cch_max <= 0) return 0;
      int32_t copy = std::min<int32_t>(cch_max - 1, len);
      if (copy > 0) std::memcpy(p32(buf32), blk + off, static_cast<size_t>(copy) * 2);
      static_cast<char16_t*>(p32(buf32))[copy] = 0;
      return static_cast<uint32_t>(copy);
    }
    off += static_cast<size_t>(len) * 2;
  }
  return 0;
}

uint32_t m_GetKeyNameTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  const char* kn = ps2_lparam_to_key_name(a[0]);
  char tmp[32];
  if (!kn) {
    std::snprintf(tmp, sizeof(tmp), "Key_%u", (a[0] >> 16) & 0x1FFu);
    kn = tmp;
  }
  std::u16string w = utf::utf8_to_utf16(kn);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(p32(a[1]), w.data(), static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[1]))[copy] = 0;
  return static_cast<uint32_t>(copy);
}

uint32_t m_MonitorFromWindow(const uint32_t*, cpu::Guest32Regs*) { return 0x00010001u; }
uint32_t m_GetMonitorInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* mi = static_cast<uint32_t*>(p32(a[1]));
  if (!mi) return 0;
  auto dm = wm::query_display_metrics();
  uint32_t sz = mi[0];
  std::memset(mi, 0, sz);
  mi[0] = sz;
  mi[1] = static_cast<uint32_t>(dm.mon_x);  mi[2] = static_cast<uint32_t>(dm.mon_y);
  mi[3] = static_cast<uint32_t>(dm.mon_x + dm.mon_w); mi[4] = static_cast<uint32_t>(dm.mon_y + dm.mon_h);
  mi[5] = static_cast<uint32_t>(dm.work_x); mi[6] = static_cast<uint32_t>(dm.work_y);
  mi[7] = static_cast<uint32_t>(dm.work_x + dm.work_w); mi[8] = static_cast<uint32_t>(dm.work_y + dm.work_h);
  mi[9] = 1;
  return 1;
}

uint32_t m_EnumDisplayMonitors(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 1;
  auto dm = wm::query_display_metrics();
  auto* rc = static_cast<RECT32*>(low32_calloc(1, sizeof(RECT32)));
  *rc = RECT32{dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  uint32_t cb_args[4] = {0x00010001u, 0, to32(rc), a[3]};
  cpu::call_guest32(a[2], cb_args, 4);
  low32_free(rc);
  return 1;
}

uint32_t m_EnumDisplaySettingsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  uint32_t w = 0, h = 0, hz = 60, bpp = 32;
  if (!wm::query_enum_display_mode(a[1], &w, &h, &hz)) return 0;
  auto* dm = static_cast<uint8_t*>(p32(a[2]));
  uint16_t sz = 220;
  std::memset(dm, 0, sz);
  std::memcpy(dm + 68, &sz, 2);
  uint32_t fields = 0x001C0000u | 0x00400000u;
  std::memcpy(dm + 72,  &fields, 4);
  std::memcpy(dm + 168, &bpp, 4);
  std::memcpy(dm + 172, &w, 4);
  std::memcpy(dm + 176, &h, 4);
  std::memcpy(dm + 184, &hz, 4);
  return 1;
}

uint32_t m_EnumDisplaySettingsA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  uint32_t w = 0, h = 0, hz = 60, bpp = 32;
  if (!wm::query_enum_display_mode(a[1], &w, &h, &hz)) return 0;
  auto* dm = static_cast<uint8_t*>(p32(a[2]));
  uint16_t sz = 156;
  std::memset(dm, 0, sz);
  std::memcpy(dm + 36,  &sz, 2);
  uint32_t fields = 0x001C0000u | 0x00400000u;
  std::memcpy(dm + 40,  &fields, 4);
  std::memcpy(dm + 104, &bpp, 4);
  std::memcpy(dm + 108, &w, 4);
  std::memcpy(dm + 112, &h, 4);
  std::memcpy(dm + 120, &hz, 4);
  return 1;
}

uint32_t m_BeginDeferWindowPos(const uint32_t*, cpu::Guest32Regs*) { return 0x0D9F0001u; }
uint32_t m_DeferWindowPos(const uint32_t* a, cpu::Guest32Regs*) {
  // HDWP DeferWindowPos(HDWP hWinPosInfo, HWND hWnd, HWND hWndInsertAfter, int x, int y, int cx, int cy, UINT uFlags)
  wm::set_window_pos(a[1], static_cast<int32_t>(a[3]), static_cast<int32_t>(a[4]),
                     static_cast<int32_t>(a[5]), static_cast<int32_t>(a[6]), a[7]);
  return a[0] ? a[0] : 0x0D9F0001u;
}
uint32_t m_GetUpdateRect(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 16);
  return 0;
}

uint32_t m_SystemParametersInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 0x0030u /*SPI_GETWORKAREA*/ && a[2]) {
    auto dm = wm::query_display_metrics();
    *static_cast<RECT32*>(p32(a[2])) = RECT32{dm.work_x, dm.work_y, dm.work_x + dm.work_w, dm.work_y + dm.work_h};
    return 1;
  }
  return 0;
}

uint32_t m_GetMenu(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::get_prop(a[0], "__urn_hmenu"));
}
uint32_t m_SetMenu(const uint32_t* a, cpu::Guest32Regs*) {
  wm::set_prop(a[0], "__urn_hmenu", a[1]);
  return 1;
}
uint32_t r_SetRectEmpty(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::memset(p32(a[0]), 0, 16);
  return 1;
}
uint32_t m_Ret0(const uint32_t*, cpu::Guest32Regs*)      { return 0; }
uint32_t m_Ret1(const uint32_t*, cpu::Guest32Regs*)      { return 1; }
uint32_t m_DblClick(const uint32_t*, cpu::Guest32Regs*)  { return 500; }
uint32_t m_SysMenu(const uint32_t*, cpu::Guest32Regs*)   { return 0x00004001u; }
uint32_t m_Menu(const uint32_t*, cpu::Guest32Regs*)      { return 0x00004002u; }
uint32_t m_PopupMenu(const uint32_t*, cpu::Guest32Regs*) { return 0x00004003u; }
uint32_t m_Accel10(const uint32_t*, cpu::Guest32Regs*)   { return 0x00003010u; }
uint32_t m_Accel11(const uint32_t*, cpu::Guest32Regs*)   { return 0x00003011u; }

} // namespace

void register_wow32_user32_rect_menu() {
  reg32_custom("user32.dll", "SetRect",                  5, r_SetRect);
  reg32_custom("user32.dll", "SetRectEmpty",             1, r_SetRectEmpty);
  reg32_custom("user32.dll", "OffsetRect",               3, r_OffsetRect);
  reg32_custom("user32.dll", "InflateRect",              3, r_InflateRect);
  reg32_custom("user32.dll", "IntersectRect",            3, r_IntersectRect);
  reg32_custom("user32.dll", "UnionRect",                3, r_UnionRect);
  reg32_custom("user32.dll", "IsRectEmpty",              1, r_IsRectEmpty);
  reg32_custom("user32.dll", "EqualRect",                2, r_EqualRect);
  reg32_custom("user32.dll", "CopyRect",                 2, r_CopyRect);
  reg32_custom("user32.dll", "PtInRect",                 3, r_PtInRect);
  reg32_custom("user32.dll", "AdjustWindowRect",         3, m_Ret1);
  reg32_custom("user32.dll", "AdjustWindowRectEx",       4, m_Ret1);
  reg32_custom("user32.dll", "GetDoubleClickTime",       0, m_DblClick);
  reg32_custom("user32.dll", "LoadStringW",              4, m_LoadStringW);
  reg32_custom("user32.dll", "GetKeyNameTextW",          3, m_GetKeyNameTextW);
  reg32_custom("user32.dll", "LoadAcceleratorsW",        2, m_Accel10);
  reg32_custom("user32.dll", "LoadAcceleratorsA",        2, m_Accel10);
  reg32_custom("user32.dll", "CreateAcceleratorTableW",  2, m_Accel11);
  reg32_custom("user32.dll", "DestroyAcceleratorTable",  1, m_Ret1);
  reg32_custom("user32.dll", "TranslateAcceleratorW",    3, m_Ret0);
  reg32_custom("user32.dll", "TranslateAcceleratorA",    3, m_Ret0);
  reg32_custom("user32.dll", "LoadMenuA",                2, m_Menu);
  reg32_custom("user32.dll", "AppendMenuA",              4, m_Ret1);
  reg32_custom("user32.dll", "ModifyMenuA",              5, m_Ret1);
  reg32_custom("user32.dll", "LoadImageA",               6, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0x00003003u; });
  reg32_custom("user32.dll", "OpenIcon",                 1, m_Ret1);
  reg32_custom("user32.dll", "ValidateRect",             2, m_Ret1);
  reg32_custom("user32.dll", "ChangeDisplaySettingsExA", 5, m_Ret0);
  reg32_custom("user32.dll", "ChangeDisplaySettingsExW", 5, m_Ret0);
  reg32_custom("user32.dll", "SendMessageTimeoutA",      7, [](const uint32_t* a, cpu::Guest32Regs* r) -> uint32_t {
    uint32_t res = invoke_wow32_user32_w("SendMessageA", a, r);
    if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = res;
    return 1u;
  });
  reg32_custom("user32.dll", "SendMessageTimeoutW",      7, [](const uint32_t* a, cpu::Guest32Regs* r) -> uint32_t {
    uint32_t res = invoke_wow32_user32_w("SendMessageW", a, r);
    if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = res;
    return 1u;
  });
  reg32_custom("user32.dll", "RegisterTouchWindow",      2, m_Ret1);
  reg32_custom("user32.dll", "UnregisterTouchWindow",    1, m_Ret1);
  reg32_custom("user32.dll", "IsTouchWindow",            2, m_Ret0);
  reg32_custom("user32.dll", "GetTouchInputInfo",        4, m_Ret0);
  reg32_custom("user32.dll", "CloseTouchInputHandle",    1, m_Ret1);
  reg32_custom("user32.dll", "MonitorFromWindow",        2, m_MonitorFromWindow);
  reg32_custom("user32.dll", "MonitorFromRect",          2, m_MonitorFromWindow);
  reg32_custom("user32.dll", "MonitorFromPoint",         3, m_MonitorFromWindow);
  reg32_custom("user32.dll", "GetMonitorInfoW",          2, m_GetMonitorInfoW);
  reg32_custom("user32.dll", "EnumDisplayMonitors",      4, m_EnumDisplayMonitors);
  reg32_custom("user32.dll", "EnumDisplaySettingsW",     3, m_EnumDisplaySettingsW);
  reg32_custom("user32.dll", "EnumDisplaySettingsA",     3, m_EnumDisplaySettingsA);
  reg32_custom("user32.dll", "ChangeDisplaySettingsA",   2, m_Ret0);
  reg32_custom("user32.dll", "BeginDeferWindowPos",      1, m_BeginDeferWindowPos);
  reg32_custom("user32.dll", "DeferWindowPos",           8, m_DeferWindowPos);
  reg32_custom("user32.dll", "EndDeferWindowPos",        1, m_Ret1);
  reg32_custom("user32.dll", "GetUpdateRect",            3, m_GetUpdateRect);
  reg32_custom("user32.dll", "DrawFocusRect",            2, m_Ret1);
  reg32_custom("user32.dll", "InvertRect",               2, m_Ret1);
  reg32_custom("user32.dll", "ScrollWindowEx",           8, m_Ret1);
  reg32_custom("user32.dll", "EnumClipboardFormats",     1, m_Ret0);
  reg32_custom("user32.dll", "SystemParametersInfoW",    4, m_SystemParametersInfoW);
  reg32_custom("user32.dll", "GetMenu",                  1, m_GetMenu);
  reg32_custom("user32.dll", "SetMenu",                  2, m_SetMenu);
  reg32_custom("user32.dll", "DestroyMenu",              1, m_Ret1);
  reg32_custom("user32.dll", "GetSystemMenu",            2, m_SysMenu);
  reg32_custom("user32.dll", "EnableMenuItem",           3, m_Ret0);
  reg32_custom("user32.dll", "CreateMenu",               0, m_Menu);
  reg32_custom("user32.dll", "DrawMenuBar",              1, m_Ret1);
  reg32_custom("user32.dll", "CreatePopupMenu",          0, m_PopupMenu);
  reg32_custom("user32.dll", "InsertMenuItemW",          4, m_Ret1);
  reg32_custom("user32.dll", "InsertMenuW",              5, m_Ret1);
  reg32_custom("user32.dll", "SetMenuItemInfoW",         4, m_Ret1);
  reg32_custom("user32.dll", "GetMenuItemCount",         1, m_Ret0);
  reg32_custom("user32.dll", "RemoveMenu",               3, m_Ret1);
  reg32_custom("user32.dll", "DeleteMenu",               3, m_Ret1);
  reg32_custom("user32.dll", "CheckMenuItem",            3, m_Ret0);
  reg32_custom("user32.dll", "CheckMenuRadioItem",       5, m_Ret1);
  reg32_custom("user32.dll", "GetSubMenu",               2, m_Ret0);
  reg32_custom("user32.dll", "GetMenuItemInfoW",         4, m_Ret0);

  reg32_fwd("user32.dll",    "TrackMouseEvent",          1);
  reg32_fwd("user32.dll",    "MapVirtualKeyW",           2);
  reg32_fwd("user32.dll",    "MapVirtualKeyExW",         3);
  reg32_fwd("user32.dll",    "GetKeyboardLayout",        1);
  reg32_fwd("user32.dll",    "ToUnicodeEx",              7);
  reg32_fwd("user32.dll",    "ToUnicode",                6);
  reg32_fwd("user32.dll",    "ToAscii",                  5);

  reg32_fwd("dwmapi.dll",    "DwmIsCompositionEnabled",  1);
  reg32_fwd("dwmapi.dll",    "DwmFlush",                 0);
  reg32_fwd("dwmapi.dll",    "DwmGetWindowAttribute",    4);
  reg32_fwd("dwmapi.dll",    "DwmSetWindowAttribute",    4);

  reg32_fwd("imm32.dll",     "ImmGetContext",            1);
  reg32_fwd("imm32.dll",     "ImmReleaseContext",        2);
  reg32_fwd("imm32.dll",     "ImmAssociateContext",      2);
  reg32_fwd("imm32.dll",     "ImmSetOpenStatus",         2);
  reg32_fwd("imm32.dll",     "ImmGetOpenStatus",         1);
  reg32_fwd("imm32.dll",     "ImmSetCompositionWindow",  2);
  reg32_fwd("imm32.dll",     "ImmNotifyIME",             4);
  reg32_custom("imm32.dll",  "ImmAssociateContextEx",    3, m_Ret1);
  reg32_custom("imm32.dll",  "ImmGetConversionStatus",   3, m_Ret0);
  reg32_custom("imm32.dll",  "ImmSetConversionStatus",   3, m_Ret1);
  reg32_custom("imm32.dll",  "ImmSetCompositionFontW",   2, m_Ret1);
  reg32_custom("imm32.dll",  "ImmSetCompositionFontA",   2, m_Ret1);
  reg32_custom("imm32.dll",  "ImmGetCompositionStringW", 4, m_Ret0);
  reg32_custom("imm32.dll",  "ImmGetCompositionStringA", 4, m_Ret0);
  reg32_custom("imm32.dll",  "ImmIsIME",                 1, m_Ret0);
}

} // namespace urn::win32
