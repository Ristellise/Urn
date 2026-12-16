#include "runtime/wow32_bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>

namespace urn::win32 {

namespace {

uint32_t alloc_w16_from_a(uint32_t p) {
  if (p < 0x10000u) return p;
  std::u16string w = utf::ansi_to_utf16(static_cast<const char*>(p32(p)));
  void* m = low32_malloc((w.size() + 1) * 2);
  if (m) std::memcpy(m, w.data(), (w.size() + 1) * 2);
  return to32(m);
}

uint32_t ua_RegisterClassA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const auto* wc = static_cast<const uint32_t*>(p32(a[0]));
  // WNDCLASSA: [0]style [1]wndproc [2]cbCls [3]cbWnd [4]hInst [5]hIcon [6]hCursor [7]hbrBg [8]menu [9]className
  if (!wc[9]) return 0;
  std::string cls = (wc[9] >= 0x10000u) ? utf::ascii_lower(utf::ansi_to_utf8(static_cast<const char*>(p32(wc[9]))))
                                        : ("#" + std::to_string(wc[9]));
  return wm::register_window_class(cls, wc[1], true);
}

uint32_t ua_FindWindowA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t cw = alloc_w16_from_a(a[0]), tw = alloc_w16_from_a(a[1]);
  uint32_t wa[2] = {cw, tw};
  uint32_t res = invoke_wow32_user32_w("FindWindowW", wa, r);
  if (cw >= 0x10000u) low32_free(p32(cw));
  if (tw >= 0x10000u) low32_free(p32(tw));
  return res;
}

uint32_t ua_GetWindowTextA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  std::string s = wm::get_window_text(a[0]);
  uint32_t n = static_cast<uint32_t>(std::min<size_t>(s.size(), a[2] - 1));
  auto* dst = static_cast<char*>(p32(a[1]));
  if (n > 0) std::memcpy(dst, s.data(), n);
  dst[n] = '\0';
  return n;
}

uint32_t ua_PostMessageA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("PostMessageW", a, r);
}
uint32_t ua_DispatchMessageA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("DispatchMessageW", a, r);
}
uint32_t ua_CallWindowProcA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("CallWindowProcW", a, r);
}
uint32_t ua_SystemParametersInfoA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("SystemParametersInfoW", a, r);
}
uint32_t ua_GetClassNameA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  std::string cls = wm::get_window_class_name(a[0]);
  uint32_t n = static_cast<uint32_t>(std::min<size_t>(cls.size(), a[2] - 1));
  auto* dst = static_cast<char*>(p32(a[1]));
  if (n > 0) std::memcpy(dst, cls.data(), n);
  dst[n] = '\0';
  return n;
}
uint32_t ua_GetClassInfoA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  std::string cls = (a[1] >= 0x10000u) ? utf::ascii_lower(static_cast<const char*>(p32(a[1])))
                                       : ("#" + std::to_string(a[1]));
  uint64_t wp = 0;
  if (!wm::get_window_class_info(cls, &wp)) return 0;
  if (a[2]) {
    auto* wc = static_cast<uint32_t*>(p32(a[2]));
    std::memset(wc, 0, 40);
    wc[1] = static_cast<uint32_t>(wp);
    wc[4] = a[0];
    wc[9] = a[1];
  }
  return 1;
}
uint32_t ua_RegisterClipboardFormatA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t w = alloc_w16_from_a(a[0]);
  uint32_t wa[1] = {w};
  uint32_t res = invoke_wow32_user32_w("RegisterClipboardFormatW", wa, r);
  if (w >= 0x10000u) low32_free(p32(w));
  return res;
}
uint32_t ua_RemovePropA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t w = alloc_w16_from_a(a[1]);
  uint32_t wa[2] = {a[0], w};
  uint32_t res = invoke_wow32_user32_w("RemovePropW", wa, r);
  if (w >= 0x10000u) low32_free(p32(w));
  return res;
}
uint32_t ua_GetKeyNameTextA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  void* wb = low32_calloc(a[2] + 1, 2);
  uint32_t wa[3] = {a[0], to32(wb), a[2]};
  uint32_t wn = invoke_wow32_user32_w("GetKeyNameTextW", wa, r);
  std::string u8 = utf::utf16_to_utf8(std::u16string_view(static_cast<const char16_t*>(wb), wn));
  low32_free(wb);
  uint32_t n = static_cast<uint32_t>(std::min<size_t>(u8.size(), a[2] - 1));
  std::memcpy(p32(a[1]), u8.data(), n);
  static_cast<char*>(p32(a[1]))[n] = '\0';
  return n;
}

uint32_t ua_CharUpperA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] < 0x10000u) return static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(a[0])));
  for (auto* p = static_cast<char*>(p32(a[0])); *p; ++p) *p = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
  return a[0];
}
uint32_t ua_CharLowerA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] < 0x10000u) return static_cast<uint32_t>(std::tolower(static_cast<unsigned char>(a[0])));
  for (auto* p = static_cast<char*>(p32(a[0])); *p; ++p) *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
  return a[0];
}
uint32_t ua_CharLowerBuffA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* p = static_cast<char*>(p32(a[0]));
  for (uint32_t i = 0; i < a[1]; ++i) p[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(p[i])));
  return a[1];
}
uint32_t ua_CharUpperW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] < 0x10000u) {
    char16_t c = static_cast<char16_t>(a[0]);
    return (c >= 'a' && c <= 'z') ? static_cast<uint32_t>(c - 32) : a[0];
  }
  for (auto* p = static_cast<char16_t*>(p32(a[0])); *p; ++p) if (*p >= 'a' && *p <= 'z') *p = static_cast<char16_t>(*p - 32);
  return a[0];
}
uint32_t ua_CharLowerW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] < 0x10000u) {
    char16_t c = static_cast<char16_t>(a[0]);
    return (c >= 'A' && c <= 'Z') ? static_cast<uint32_t>(c + 32) : a[0];
  }
  for (auto* p = static_cast<char16_t*>(p32(a[0])); *p; ++p) if (*p >= 'A' && *p <= 'Z') *p = static_cast<char16_t>(*p + 32);
  return a[0];
}
uint32_t ua_CharUpperBuffW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* p = static_cast<char16_t*>(p32(a[0]));
  for (uint32_t i = 0; i < a[1]; ++i) if (p[i] >= 'a' && p[i] <= 'z') p[i] = static_cast<char16_t>(p[i] - 32);
  return a[1];
}
uint32_t ua_CharLowerBuffW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* p = static_cast<char16_t*>(p32(a[0]));
  for (uint32_t i = 0; i < a[1]; ++i) if (p[i] >= 'A' && p[i] <= 'Z') p[i] = static_cast<char16_t>(p[i] + 32);
  return a[1];
}
uint32_t ua_CopyStrA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[0] != a[1]) std::strcpy(static_cast<char*>(p32(a[1])), static_cast<const char*>(p32(a[0])));
  return 1;
}

uint32_t ua_DrawText(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3] && (a[4] & 0x400u /*DT_CALCRECT*/)) {
    auto* r = static_cast<int32_t*>(p32(a[3]));
    r[2] = std::max(r[2], r[0] + 64);
    r[3] = r[1] + 16;
  }
  return 16;
}
uint32_t ua_GetIconInfo(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  std::memset(p32(a[1]), 0, 20);
  *static_cast<uint32_t*>(p32(a[1])) = 1;
  return 1;
}
uint32_t ua_GetKeyboardLayoutList(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] > 0 && a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0x04110411u;
  return 1;
}
uint32_t ua_GetDCEx(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ga[1] = {a[0]};
  return invoke_wow32_user32_w("GetDC", ga, r);
}
uint32_t ua_DefFrameProc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::def_window_proc(a[0], a[2], a[3], static_cast<int32_t>(a[4])));
}
uint32_t ua_DefMDIChildProc(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::def_window_proc(a[0], a[1], a[2], static_cast<int32_t>(a[3])));
}

uint32_t ua_Ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ua_Ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t ua_NextHandle(const uint32_t*, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_h{0x00410001u};
  return s_h.fetch_add(1);
}
uint32_t ua_VkKeyScanW(const uint32_t* a, cpu::Guest32Regs*) {
  uint16_t ch = static_cast<uint16_t>(a[0] & 0xFFFFu);
  if (ch >= 'a' && ch <= 'z') return static_cast<uint32_t>(ch - 32);
  if (ch >= 'A' && ch <= 'Z') return 0x0100u | ch;
  return ch;
}
uint32_t ua_GetScrollRange(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = 0;
  if (a[3]) *static_cast<int32_t*>(p32(a[3])) = 100;
  return 1;
}
uint32_t ua_GetKbdLayout(const uint32_t*, cpu::Guest32Regs*) { return 0x04110411u; }
uint32_t ua_ImageListIconSize(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = 16;
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = 16;
  return 1;
}

} // namespace

void register_wow32_user32_ansi() {
  reg32_custom("user32.dll", "RegisterClassA",           1, ua_RegisterClassA);
  reg32_custom("user32.dll", "FindWindowA",              2, ua_FindWindowA);
  reg32_custom("user32.dll", "GetWindowTextA",           3, ua_GetWindowTextA);
  reg32_custom("user32.dll", "PostMessageA",             4, ua_PostMessageA);
  reg32_custom("user32.dll", "DispatchMessageA",         1, ua_DispatchMessageA);
  reg32_custom("user32.dll", "CallWindowProcA",          5, ua_CallWindowProcA);
  reg32_custom("user32.dll", "SystemParametersInfoA",    4, ua_SystemParametersInfoA);
  reg32_custom("user32.dll", "LoadCursorA",              2, ua_NextHandle);
  reg32_custom("user32.dll", "LoadBitmapA",              2, ua_NextHandle);
  reg32_custom("user32.dll", "GetClassInfoA",            3, ua_GetClassInfoA);
  reg32_custom("user32.dll", "GetClassNameA",            3, ua_GetClassNameA);
  reg32_custom("user32.dll", "SetClassLongA",            3, ua_Ret0);
  reg32_custom("user32.dll", "IsWindowUnicode",          1, ua_Ret0);
  reg32_custom("user32.dll", "CharUpperA",               1, ua_CharUpperA);
  reg32_custom("user32.dll", "CharLowerA",               1, ua_CharLowerA);
  reg32_custom("user32.dll", "CharLowerBuffA",           2, ua_CharLowerBuffA);
  reg32_custom("user32.dll", "CharUpperW",               1, ua_CharUpperW);
  reg32_custom("user32.dll", "CharLowerW",               1, ua_CharLowerW);
  reg32_custom("user32.dll", "CharUpperBuffW",           2, ua_CharUpperBuffW);
  reg32_custom("user32.dll", "CharLowerBuffW",           2, ua_CharLowerBuffW);
  reg32_custom("user32.dll", "CharToOemA",               2, ua_CopyStrA);
  reg32_custom("user32.dll", "OemToCharA",               2, ua_CopyStrA);
  reg32_custom("user32.dll", "GetTopWindow",             1, ua_Ret0);
  reg32_custom("user32.dll", "DrawTextA",                5, ua_DrawText);
  reg32_custom("user32.dll", "DrawTextW",                5, ua_DrawText);
  reg32_custom("user32.dll", "GetIconInfo",              2, ua_GetIconInfo);
  reg32_custom("user32.dll", "DrawIcon",                 4, ua_Ret1);
  reg32_custom("user32.dll", "DrawIconEx",               9, ua_Ret1);
  reg32_custom("user32.dll", "CreateIcon",               7, ua_NextHandle);
  reg32_custom("user32.dll", "DestroyCursor",            1, ua_Ret1);
  reg32_custom("user32.dll", "SetWindowsHookExA",        4, ua_NextHandle);
  reg32_custom("user32.dll", "SetWindowsHookExW",        4, ua_NextHandle);
  reg32_custom("user32.dll", "UnhookWindowsHookEx",      1, ua_Ret1);
  reg32_custom("user32.dll", "CallNextHookEx",           4, ua_Ret0);
  reg32_custom("user32.dll", "RegisterClipboardFormatA", 1, ua_RegisterClipboardFormatA);
  reg32_custom("user32.dll", "RemovePropA",              2, ua_RemovePropA);
  reg32_custom("user32.dll", "TrackPopupMenu",           7, ua_Ret0);
  reg32_custom("user32.dll", "GetMenuItemInfoA",         4, ua_Ret0);
  reg32_custom("user32.dll", "SetMenuItemInfoA",         4, ua_Ret1);
  reg32_custom("user32.dll", "InsertMenuA",              5, ua_Ret1);
  reg32_custom("user32.dll", "InsertMenuItemA",          4, ua_Ret1);
  reg32_custom("user32.dll", "GetMenuState",             3, ua_Ret0);
  reg32_custom("user32.dll", "GetMenuStringA",           5, ua_Ret0);
  reg32_custom("user32.dll", "GetMenuStringW",           5, ua_Ret0);
  reg32_custom("user32.dll", "SetScrollPos",             4, ua_Ret0);
  reg32_custom("user32.dll", "SetScrollRange",           5, ua_Ret1);
  reg32_custom("user32.dll", "GetScrollPos",             2, ua_Ret0);
  reg32_custom("user32.dll", "GetScrollRange",           4, ua_GetScrollRange);
  reg32_custom("user32.dll", "ShowScrollBar",            3, ua_Ret1);
  reg32_custom("user32.dll", "EnableScrollBar",          3, ua_Ret1);
  reg32_custom("user32.dll", "ScrollWindow",             5, ua_Ret1);
  reg32_custom("user32.dll", "GetKeyNameTextA",          3, ua_GetKeyNameTextA);
  reg32_custom("user32.dll", "VkKeyScanW",               1, ua_VkKeyScanW);
  reg32_custom("user32.dll", "GetKeyboardLayoutList",    2, ua_GetKeyboardLayoutList);
  reg32_custom("user32.dll", "LoadKeyboardLayoutA",      2, ua_GetKbdLayout);
  reg32_custom("user32.dll", "ActivateKeyboardLayout",   2, ua_GetKbdLayout);
  reg32_custom("user32.dll", "GetDCEx",                  3, ua_GetDCEx);
  reg32_custom("user32.dll", "FrameRect",                3, ua_Ret1);
  reg32_custom("user32.dll", "DrawFrameControl",         4, ua_Ret1);
  reg32_custom("user32.dll", "DrawEdge",                 4, ua_Ret1);
  reg32_custom("user32.dll", "ChildWindowFromPoint",     3, ua_Ret0);
  reg32_custom("user32.dll", "ShowOwnedPopups",          2, ua_Ret1);
  reg32_custom("user32.dll", "IsDialogMessageA",         2, ua_Ret0);
  reg32_custom("user32.dll", "UpdateLayeredWindow",      9, ua_Ret1);
  reg32_custom("user32.dll", "SetLayeredWindowAttributes",4, ua_Ret1);
  reg32_custom("user32.dll", "AnimateWindow",            3, ua_Ret1);
  reg32_custom("user32.dll", "GetMonitorInfoA",          2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (!a[1]) return 0;
    auto dm = wm::query_display_metrics();
    auto* m = static_cast<int32_t*>(p32(a[1]));
    uint32_t cb = static_cast<uint32_t>(m[0]);
    m[1] = dm.mon_x;  m[2] = dm.mon_y;  m[3] = dm.mon_x + dm.mon_w;  m[4] = dm.mon_y + dm.mon_h;
    m[5] = dm.work_x; m[6] = dm.work_y; m[7] = dm.work_x + dm.work_w; m[8] = dm.work_y + dm.work_h;
    m[9] = 1;
    if (cb >= 72) std::strncpy(reinterpret_cast<char*>(m + 10), "\\\\.\\DISPLAY1", 31);
    return 1;
  });
  reg32_custom("user32.dll", "TranslateMDISysAccel",     2, ua_Ret0);
  reg32_custom("user32.dll", "DefFrameProcA",            5, ua_DefFrameProc);
  reg32_custom("user32.dll", "DefFrameProcW",            5, ua_DefFrameProc);
  reg32_custom("user32.dll", "DefMDIChildProcA",         4, ua_DefMDIChildProc);
  reg32_custom("user32.dll", "DefMDIChildProcW",         4, ua_DefMDIChildProc);
  reg32_custom("user32.dll", "CreateMDIWindowW",        10, ua_Ret0);
  reg32_custom("user32.dll", "WinHelpA",                 4, ua_Ret1);
  reg32_custom("user32.dll", "LoadCursorFromFileA",      1, ua_NextHandle);
  reg32_custom("user32.dll", "CheckDlgButton",           3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return wm::dlg_check_button(a[0], static_cast<int32_t>(a[1]), a[2]) ? 1u : 0u;
  });
  reg32_custom("user32.dll", "CheckRadioButton",         4, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return wm::dlg_check_radio_button(a[0], static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3])) ? 1u : 0u;
  });
  reg32_custom("user32.dll", "IsDlgButtonChecked",       2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return wm::dlg_is_button_checked(a[0], static_cast<int32_t>(a[1]));
  });
  reg32_custom("user32.dll", "CreateDialogParamA",       5, ua_Ret0);
  reg32_custom("user32.dll", "DialogBoxParamA",          5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return static_cast<uint32_t>(wm::run_modal_dialog(a[2], a[3], static_cast<int32_t>(a[4]), true));
  });
  reg32_custom("user32.dll", "SendDlgItemMessageA",      5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return static_cast<uint32_t>(wm::dlg_send_item_message(a[0], static_cast<int32_t>(a[1]), a[2], a[3], static_cast<int32_t>(a[4])));
  });
  reg32_custom("user32.dll", "WINNLSEnableIME",          2, ua_Ret1);
  reg32_custom("imm32.dll",  "ImmGetDefaultIMEWnd",      1, ua_Ret0);
  reg32_custom("wininet.dll","InternetAttemptConnect",   1, ua_Ret0);

  reg32_custom("comctl32.dll", "ImageList_Create",            5, ua_NextHandle);
  reg32_custom("comctl32.dll", "ImageList_Destroy",           1, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_GetImageCount",     1, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_Add",               3, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_ReplaceIcon",       3, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_SetBkColor",        2, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_GetBkColor",        1, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_Draw",              6, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_Replace",           4, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_DrawEx",           10, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_Remove",            2, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_BeginDrag",         4, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_EndDrag",           0, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_DragEnter",         3, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_DragLeave",         1, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_DragMove",          2, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_SetDragCursorImage",4, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_DragShowNolock",    1, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_GetDragImage",      2, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_Read",              1, ua_Ret0);
  reg32_custom("comctl32.dll", "ImageList_Write",             2, ua_Ret1);
  reg32_custom("comctl32.dll", "ImageList_GetIconSize",       3, ua_ImageListIconSize);
  reg32_custom("comctl32.dll", "ImageList_SetIconSize",       3, ua_Ret1);
}

} // namespace urn::win32
