#include "win32/wow32_bridge.hpp"
#include "wm/wm_core.hpp"
#include "win32/lowmem32.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

void register_wow32_shell_comdlg();

namespace {

std::mutex g_w32u_mtx;
std::unordered_map<uint32_t, std::vector<uint8_t>> g_clip32;
std::unordered_map<std::string, uint32_t> g_clip_fmts;
uint32_t g_next_clip_fmt = 0xC001u;
std::unordered_map<uint64_t, std::u16string> g_dlg32_text;
std::unordered_map<uint64_t, int32_t> g_dlg32_int;
std::unordered_map<uint64_t, std::vector<uint32_t>> g_scroll32;

uint32_t u32_OpenClipboard(const uint32_t*, cpu::Guest32Regs*)  { return 1; }
uint32_t u32_CloseClipboard(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_EmptyClipboard(const uint32_t*, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  g_clip32.clear();
  SDL_SetClipboardText("");
  return 1;
}
uint32_t u32_IsClipboardFormatAvailable(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 13 || a[0] == 1) return SDL_HasClipboardText() ? 1 : 0;
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  return g_clip32.count(a[0]) ? 1 : 0;
}
uint32_t u32_GetClipboardData(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t fmt = a[0];
  if (fmt == 13 || fmt == 1) {
    char* txt = SDL_GetClipboardText();
    if (!txt) return 0;
    void* mem = nullptr;
    if (fmt == 13) {
      std::u16string w = utf::utf8_to_utf16(txt);
      mem = low32_malloc((w.size() + 1) * sizeof(char16_t));
      if (mem) std::memcpy(mem, w.data(), (w.size() + 1) * sizeof(char16_t));
    } else {
      size_t n = std::strlen(txt) + 1;
      mem = low32_malloc(n);
      if (mem) std::memcpy(mem, txt, n);
    }
    SDL_free(txt);
    return to32(mem);
  }
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  if (auto it = g_clip32.find(fmt); it != g_clip32.end() && !it->second.empty()) {
    void* mem = low32_malloc(it->second.size());
    if (mem) std::memcpy(mem, it->second.data(), it->second.size());
    return to32(mem);
  }
  return 0;
}
uint32_t u32_SetClipboardData(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t fmt = a[0], hmem = a[1];
  if (!hmem) return 0;
  if (fmt == 13) {
    auto* ws = static_cast<LPCWSTR>(p32(hmem));
    SDL_SetClipboardText(utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws))).c_str());
    return hmem;
  }
  if (fmt == 1) {
    SDL_SetClipboardText(static_cast<const char*>(p32(hmem)));
    return hmem;
  }
  size_t sz = low32_msize(p32(hmem));
  if (sz > 0) {
    std::lock_guard<std::mutex> lock(g_w32u_mtx);
    auto& v = g_clip32[fmt];
    v.resize(sz);
    std::memcpy(v.data(), p32(hmem), sz);
  }
  return hmem;
}
uint32_t u32_GetPriorityClipboardFormat(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0) return 0xFFFFFFFFu;
  const auto* fmts = static_cast<const uint32_t*>(p32(a[0]));
  for (uint32_t i = 0; i < a[1]; ++i) {
    uint32_t args[1] = {fmts[i]};
    if (u32_IsClipboardFormatAvailable(args, nullptr)) return fmts[i];
  }
  return 0xFFFFFFFFu;
}
uint32_t u32_RegisterClipboardFormatW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string nm = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto [it, ins] = g_clip_fmts.emplace(nm, g_next_clip_fmt);
  if (ins) ++g_next_clip_fmt;
  return it->second;
}

uint32_t u32_ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t alloc_temp_w16_from_ansi(uint32_t ansi32) {
  if (ansi32 < 0x10000u) return ansi32;
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(ansi32)));
  auto* mem = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
  if (mem) std::memcpy(mem, w.data(), (w.size() + 1) * sizeof(char16_t));
  return to32(mem);
}

uint32_t u32_RegisterClassExA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return 0;
  const auto* wca = static_cast<const uint32_t*>(p32(a[0]));
  auto* wcw = static_cast<uint32_t*>(low32_calloc(12, 4));
  std::memcpy(wcw, wca, 48);
  uint32_t menu_w = alloc_temp_w16_from_ansi(wca[9]);
  uint32_t cls_w  = alloc_temp_w16_from_ansi(wca[10]);
  wcw[9] = menu_w; wcw[10] = cls_w;
  uint32_t args[1] = {to32(wcw)};
  uint32_t atom = invoke_wow32_user32_w("RegisterClassExW", args, r);
  if (menu_w >= 0x10000u) low32_free(p32(menu_w));
  if (cls_w >= 0x10000u)  low32_free(p32(cls_w));
  low32_free(wcw);
  return atom;
}

uint32_t u32_UnregisterClassA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t cls_w = alloc_temp_w16_from_ansi(a[0]);
  uint32_t args[2] = {cls_w, a[1]};
  uint32_t res = invoke_wow32_user32_w("UnregisterClassW", args, r);
  if (cls_w >= 0x10000u) low32_free(p32(cls_w));
  return res;
}

uint32_t u32_CreateWindowExA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t cls_w   = alloc_temp_w16_from_ansi(a[1]);
  uint32_t title_w = alloc_temp_w16_from_ansi(a[2]);
  uint32_t wa[12];
  std::memcpy(wa, a, sizeof(wa));
  wa[1] = cls_w; wa[2] = title_w;
  uint32_t hw = invoke_wow32_user32_w("CreateWindowExW", wa, r);
  if (cls_w >= 0x10000u)   low32_free(p32(cls_w));
  if (title_w >= 0x10000u) low32_free(p32(title_w));
  return hw;
}

uint32_t u32_DefWindowProcA(const uint32_t* a, cpu::Guest32Regs* r)  { return invoke_wow32_user32_w("DefWindowProcW", a, r); }
uint32_t u32_GetWindowLongA(const uint32_t* a, cpu::Guest32Regs* r)  { return invoke_wow32_user32_w("GetWindowLongW", a, r); }
uint32_t u32_SetWindowLongA(const uint32_t* a, cpu::Guest32Regs* r)  { return invoke_wow32_user32_w("SetWindowLongW", a, r); }
uint32_t u32_PeekMessageA(const uint32_t* a, cpu::Guest32Regs* r)    { return invoke_wow32_user32_w("PeekMessageW", a, r); }
uint32_t u32_SendMessageA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (a[1] == 0x000Cu /*WM_SETTEXT*/ && a[3]) {
    uint32_t tw = alloc_temp_w16_from_ansi(a[3]);
    uint32_t wa[4] = {a[0], a[1], a[2], tw};
    uint32_t res = invoke_wow32_user32_w("SendMessageW", wa, r);
    if (tw >= 0x10000u) low32_free(p32(tw));
    return res;
  }
  return invoke_wow32_user32_w("SendMessageW", a, r);
}
uint32_t u32_LoadIconA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t nw = alloc_temp_w16_from_ansi(a[1]);
  uint32_t wa[2] = {a[0], nw};
  uint32_t ic = invoke_wow32_user32_w("LoadIconW", wa, r);
  if (nw >= 0x10000u) low32_free(p32(nw));
  return ic;
}
uint32_t u32_PostThreadMessage(const uint32_t* a, cpu::Guest32Regs*) {
  return wm::post_thread_message(a[0], a[1], a[2], static_cast<int32_t>(a[3])) ? 1u : 0u;
}
uint32_t u32_FindWindowExW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t fa[2] = {a[2], a[3]};
  return invoke_wow32_user32_w("FindWindowW", fa, r);
}
uint32_t u32_SetParent(const uint32_t* a, cpu::Guest32Regs*) { return wm::set_parent(a[0], a[1]); }
uint32_t u32_IsChild(const uint32_t* a, cpu::Guest32Regs*)   { return wm::is_child(a[0], a[1]) ? 1u : 0u; }
uint32_t u32_FillRect(const uint32_t* a, cpu::Guest32Regs*)  { return fill_wow32_gdi_rect(a[0], static_cast<const int32_t*>(p32(a[1])), a[2]) ? 1u : 0u; }
uint32_t u32_GetQueueStatus(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[0] & 0xFFFFu;
  return wm::has_queued_messages() ? ((flags << 16) | flags) : 0u;
}
uint32_t u32_ChangeDisplaySettingsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* win = wm::primary_sdl_window()) {
    SDL_SetWindowFullscreen(win, (a[0] != 0) && ((a[1] & 4u) != 0));
  }
  return 0;
}
uint32_t u32_MessageBoxA(const uint32_t* a, cpu::Guest32Regs*) {
  const char* text = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  const char* cap  = a[2] ? static_cast<const char*>(p32(a[2])) : "Urn";
  URN_INFO("user32_32", "MessageBoxA('%s': '%s')", cap, text);
  SDL_ShowSimpleMessageBox((a[3] & 0x10u) ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION, cap, text, nullptr);
  return 1;
}
uint32_t u32_GetPropA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t nw = alloc_temp_w16_from_ansi(a[1]);
  uint32_t wa[2] = {a[0], nw};
  uint32_t res = invoke_wow32_user32_w("GetPropW", wa, r);
  if (nw >= 0x10000u) low32_free(p32(nw));
  return res;
}
uint32_t u32_SetPropA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t nw = alloc_temp_w16_from_ansi(a[1]);
  uint32_t wa[3] = {a[0], nw, a[2]};
  uint32_t res = invoke_wow32_user32_w("SetPropW", wa, r);
  if (nw >= 0x10000u) low32_free(p32(nw));
  return res;
}
uint32_t u32_CharNextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const auto* p = static_cast<const char16_t*>(p32(a[0]));
  return (*p == 0) ? a[0] : (a[0] + 2);
}
uint32_t u32_GetDialogBaseUnits(const uint32_t*, cpu::Guest32Regs*) { return (16u << 16) | 8u; }
uint32_t u32_GetDlgCtrlID(const uint32_t* a, cpu::Guest32Regs*)     { return a[0] & 0xFFFFu; }
uint32_t u32_GetDlgItem(const uint32_t* a, cpu::Guest32Regs*)       { return a[0] ? ((a[0] & 0xFFFF0000u) | (a[1] & 0xFFFFu)) : 0u; }
uint32_t u32_SetDlgItemTextW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto* ws = static_cast<LPCWSTR>(p32(a[2]));
  g_dlg32_text[(static_cast<uint64_t>(a[0]) << 32) | a[1]] = ws ? std::u16string(ws, w16len(ws)) : std::u16string{};
  return 1;
}
uint32_t u32_GetDlgItemTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] == 0) return 0;
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto it = g_dlg32_text.find((static_cast<uint64_t>(a[0]) << 32) | a[1]);
  auto* dst = static_cast<char16_t*>(p32(a[2]));
  if (it == g_dlg32_text.end()) { dst[0] = 0; return 0; }
  uint32_t c = static_cast<uint32_t>(std::min<size_t>(it->second.size(), a[3] - 1));
  std::memcpy(dst, it->second.data(), c * sizeof(char16_t));
  dst[c] = 0;
  return c;
}
uint32_t u32_SetDlgItemInt(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  g_dlg32_int[(static_cast<uint64_t>(a[0]) << 32) | a[1]] = static_cast<int32_t>(a[2]);
  return 1;
}
uint32_t u32_GetDlgItemInt(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto it = g_dlg32_int.find((static_cast<uint64_t>(a[0]) << 32) | a[1]);
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = (it != g_dlg32_int.end()) ? 1u : 0u;
  return (it != g_dlg32_int.end()) ? static_cast<uint32_t>(it->second) : 0u;
}
uint32_t u32_MapDialogRect(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* r = static_cast<int32_t*>(p32(a[1]));
  r[0] *= 2; r[1] *= 2; r[2] *= 2; r[3] *= 2;
  return 1;
}
uint32_t u32_SetScrollInfo(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  const auto* si = static_cast<const uint32_t*>(p32(a[2]));
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  g_scroll32[(static_cast<uint64_t>(a[0]) << 32) | a[1]].assign(si, si + 7);
  return si[5];
}
uint32_t u32_GetScrollInfo(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto it = g_scroll32.find((static_cast<uint64_t>(a[0]) << 32) | a[1]);
  if (it == g_scroll32.end()) return 0;
  std::memcpy(p32(a[2]), it->second.data(), 28);
  return 1;
}
uint32_t u32_EnumDisplaySettingsExW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  uint32_t w = 0, h = 0, hz = 60, bpp = 32;
  if (!wm::query_enum_display_mode(a[1], &w, &h, &hz)) return 0;
  auto* dm = static_cast<uint8_t*>(p32(a[2]));
  std::memcpy(dm + 104, &bpp, 4); std::memcpy(dm + 108, &w, 4);
  std::memcpy(dm + 112, &h, 4);   std::memcpy(dm + 120, &hz, 4);
  return 1;
}
uint32_t u32_CreateIconIndirect(const uint32_t*, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_ic{0x001C0001u};
  return s_ic.fetch_add(1);
}
uint32_t u32_GetCursor(const uint32_t*, cpu::Guest32Regs*)                   { return 0x00010001u; }
uint32_t u32_RegisterDeviceNotificationW(const uint32_t*, cpu::Guest32Regs*) { return 0x00D00001u; }
uint32_t u32_DialogBoxCancel(const uint32_t*, cpu::Guest32Regs*)             { return 2; }
uint32_t u32_GetWindowTextLengthW(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(utf::utf8_to_utf16(wm::get_window_text(a[0])).size());
}

} // namespace

void register_wow32_user32_extra() {
  register_wow32_shell_comdlg();
  reg32_custom("user32.dll", "OpenClipboard",              1, u32_OpenClipboard);
  reg32_custom("user32.dll", "CloseClipboard",             0, u32_CloseClipboard);
  reg32_custom("user32.dll", "EmptyClipboard",             0, u32_EmptyClipboard);
  reg32_custom("user32.dll", "IsClipboardFormatAvailable", 1, u32_IsClipboardFormatAvailable);
  reg32_custom("user32.dll", "GetClipboardData",           1, u32_GetClipboardData);
  reg32_custom("user32.dll", "SetClipboardData",           2, u32_SetClipboardData);
  reg32_custom("user32.dll", "GetPriorityClipboardFormat", 2, u32_GetPriorityClipboardFormat);
  reg32_custom("user32.dll", "RegisterClipboardFormatW",   1, u32_RegisterClipboardFormatW);

  reg32_custom("user32.dll", "RegisterClassExA",           1, u32_RegisterClassExA);
  reg32_custom("user32.dll", "UnregisterClassA",           2, u32_UnregisterClassA);
  reg32_custom("user32.dll", "CreateWindowExA",           12, u32_CreateWindowExA);
  reg32_custom("user32.dll", "DefWindowProcA",             4, u32_DefWindowProcA);
  reg32_custom("user32.dll", "GetWindowLongA",             2, u32_GetWindowLongA);
  reg32_custom("user32.dll", "SetWindowLongA",             3, u32_SetWindowLongA);
  reg32_custom("user32.dll", "SendMessageA",               4, u32_SendMessageA);
  reg32_custom("user32.dll", "PeekMessageA",               5, u32_PeekMessageA);
  reg32_custom("user32.dll", "MessageBoxA",                4, u32_MessageBoxA);
  reg32_custom("user32.dll", "LoadIconA",                  2, u32_LoadIconA);
  reg32_fwd("user32.dll",    "MapVirtualKeyA",             2);
  reg32_fwd("user32.dll",    "RegisterWindowMessageA",     1);
  reg32_custom("user32.dll", "PostThreadMessageA",         4, u32_PostThreadMessage);
  reg32_custom("user32.dll", "PostThreadMessageW",         4, u32_PostThreadMessage);

  reg32_custom("user32.dll", "FindWindowExW",              4, u32_FindWindowExW);
  reg32_custom("user32.dll", "EnumChildWindows",           3, u32_ret1);
  reg32_custom("user32.dll", "EnumThreadWindows",          3, u32_ret1);
  reg32_custom("user32.dll", "IsChild",                    2, u32_IsChild);
  reg32_custom("user32.dll", "SetParent",                  2, u32_SetParent);
  reg32_custom("user32.dll", "GetWindowTextLengthW",       1, u32_GetWindowTextLengthW);
  reg32_custom("user32.dll", "GetPropA",                   2, u32_GetPropA);
  reg32_custom("user32.dll", "SetPropA",                   3, u32_SetPropA);
  reg32_custom("user32.dll", "LockWindowUpdate",           1, u32_ret1);
  reg32_custom("user32.dll", "InvalidateRgn",              3, u32_ret1);
  reg32_custom("user32.dll", "FillRect",                   3, u32_FillRect);
  reg32_custom("user32.dll", "GetQueueStatus",             1, u32_GetQueueStatus);
  reg32_custom("user32.dll", "GetMessageExtraInfo",        0, u32_ret0);

  reg32_custom("user32.dll", "ChangeDisplaySettingsW",     2, u32_ChangeDisplaySettingsW);
  reg32_custom("user32.dll", "EnumDisplaySettingsExW",     4, u32_EnumDisplaySettingsExW);
  reg32_custom("user32.dll", "RegisterDeviceNotificationW",3, u32_RegisterDeviceNotificationW);
  reg32_custom("user32.dll", "UnregisterDeviceNotification",1, u32_ret1);
  reg32_custom("user32.dll", "RegisterHotKey",             4, u32_ret1);
  reg32_custom("user32.dll", "UnregisterHotKey",           2, u32_ret1);
  reg32_custom("user32.dll", "CreateIconIndirect",         1, u32_CreateIconIndirect);
  reg32_custom("user32.dll", "DestroyIcon",                1, u32_ret1);
  reg32_custom("user32.dll", "GetCursor",                  0, u32_GetCursor);
  reg32_custom("user32.dll", "LoadCursorFromFileW",        1, u32_GetCursor);
  reg32_custom("user32.dll", "CreateCaret",                4, u32_ret1);
  reg32_custom("user32.dll", "DestroyCaret",               0, u32_ret1);
  reg32_custom("user32.dll", "SetCaretPos",                2, u32_ret1);
  reg32_custom("user32.dll", "GetScrollInfo",              3, u32_GetScrollInfo);
  reg32_custom("user32.dll", "SetScrollInfo",              4, u32_SetScrollInfo);
  reg32_custom("user32.dll", "GetMenuItemID",              2, u32_ret0);
  reg32_custom("user32.dll", "TrackPopupMenuEx",           6, u32_ret0);
  reg32_custom("user32.dll", "CharNextW",                  1, u32_CharNextW);

  reg32_custom("user32.dll", "CreateDialogParamW",         5, u32_ret0);
  reg32_custom("user32.dll", "CreateDialogIndirectParamW", 5, u32_ret0);
  reg32_custom("user32.dll", "DialogBoxParamW",            5, u32_DialogBoxCancel);
  reg32_custom("user32.dll", "DialogBoxIndirectParamW",    5, u32_DialogBoxCancel);
  reg32_custom("user32.dll", "EndDialog",                  2, u32_ret1);
  reg32_custom("user32.dll", "IsDialogMessageW",           2, u32_ret0);
  reg32_custom("user32.dll", "GetDialogBaseUnits",         0, u32_GetDialogBaseUnits);
  reg32_custom("user32.dll", "GetDlgCtrlID",               1, u32_GetDlgCtrlID);
  reg32_custom("user32.dll", "GetDlgItem",                 2, u32_GetDlgItem);
  reg32_custom("user32.dll", "GetDlgItemInt",              4, u32_GetDlgItemInt);
  reg32_custom("user32.dll", "SetDlgItemInt",              4, u32_SetDlgItemInt);
  reg32_custom("user32.dll", "GetDlgItemTextW",            4, u32_GetDlgItemTextW);
  reg32_custom("user32.dll", "SetDlgItemTextW",            3, u32_SetDlgItemTextW);
  reg32_custom("user32.dll", "SendDlgItemMessageW",        5, u32_ret0);
  reg32_custom("user32.dll", "MapDialogRect",              2, u32_MapDialogRect);
}

} // namespace urn::win32
