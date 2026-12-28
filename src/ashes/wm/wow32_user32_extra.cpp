#include "runtime/wow32_bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "tools/tas_driver.hpp"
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

void register_wow32_user32_ansi();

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
    SDL_SetClipboardText(utf::wstr_to_utf8(ws).c_str());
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
  std::string nm = utf::wstr_to_utf8(ws);
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto [it, ins] = g_clip_fmts.emplace(nm, g_next_clip_fmt);
  if (ins) ++g_next_clip_fmt;
  return it->second;
}

uint32_t u32_ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t alloc_temp_w16_from_ansi(uint32_t ansi32) {
  if (ansi32 < 0x10000u) return ansi32;
  std::u16string w = utf::ansi_to_utf16(static_cast<const char*>(p32(ansi32)));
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

uint32_t u32_DefWindowProcA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (a[1] == 0x000Cu /*WM_SETTEXT*/) {
    wm::set_window_text(a[0], a[3] ? utf::ansi_to_utf8(static_cast<const char*>(p32(a[3]))) : "");
    return 1;
  }
  if (a[1] == 0x000Du /*WM_GETTEXT*/) {
    if (!a[3] || static_cast<int32_t>(a[2]) <= 0 || !wm::is_window(a[0])) return 0;
    std::string s = wm::get_window_text(a[0]);
    int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(s.size()));
    if (copy > 0) std::memcpy(p32(a[3]), s.data(), static_cast<size_t>(copy));
    static_cast<char*>(p32(a[3]))[copy] = '\0';
    return static_cast<uint32_t>(copy);
  }
  if (a[1] == 0x000Eu /*WM_GETTEXTLENGTH*/) {
    return static_cast<uint32_t>(wm::get_window_text(a[0]).size());
  }
  return invoke_wow32_user32_w("DefWindowProcW", a, r);
}
uint32_t u32_GetWindowLongA(const uint32_t* a, cpu::Guest32Regs* r)  { return invoke_wow32_user32_w("GetWindowLongW", a, r); }
uint32_t u32_SetWindowLongA(const uint32_t* a, cpu::Guest32Regs* r)  { return invoke_wow32_user32_w("SetWindowLongW", a, r); }
uint32_t u32_PeekMessageA(const uint32_t* a, cpu::Guest32Regs* r)    { return invoke_wow32_user32_w("PeekMessageW", a, r); }
uint32_t u32_GetMessageA(const uint32_t* a, cpu::Guest32Regs* r)     { return invoke_wow32_user32_w("GetMessageW", a, r); }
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
  std::string text = a[1] ? utf::ansi_to_utf8(static_cast<const char*>(p32(a[1]))) : "";
  std::string cap  = a[2] ? utf::ansi_to_utf8(static_cast<const char*>(p32(a[2]))) : "";
  return static_cast<uint32_t>(wm::show_message_box(a[0], text, cap, a[3]));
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
uint32_t u32_CharNextA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const auto* p = static_cast<const uint8_t*>(p32(a[0]));
  if (*p == 0) return a[0];
  bool lead = (*p >= 0x81 && *p <= 0x9F) || (*p >= 0xE0 && *p <= 0xFC);
  return (lead && p[1] != 0) ? (a[0] + 2) : (a[0] + 1);
}
uint32_t u32_GetKeyboardType(const uint32_t* a, cpu::Guest32Regs*) {
  return (a[0] == 0) ? 4u : (a[0] == 2) ? 12u : 0u;
}
uint32_t u32_CharPrevW(const uint32_t* a, cpu::Guest32Regs*) {
  return (a[1] > a[0]) ? (a[1] - 2u) : a[0];
}
uint32_t u32_SetWindowTextA(const uint32_t* a, cpu::Guest32Regs*) {
  std::string s = a[1] ? utf::ansi_to_utf8(static_cast<const char*>(p32(a[1]))) : "";
  if (!wm::set_window_text(a[0], s) && !s.empty()) {
    URN_INFO("user32", "DialogControl SetWindowTextA(hwnd=0x%x): %s", a[0], s.c_str());
    wm::dlg_note_control_text(a[0], s);
  }
  return 1;
}
uint32_t u32_LoadStringA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || static_cast<int32_t>(a[3]) <= 0) return 0;
  auto* dst = static_cast<char*>(p32(a[2]));
  dst[0] = 0;
  uint32_t bundle = (a[1] >> 4) + 1;
  uint32_t idx    = a[1] & 0xFu;
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (!find_pe_rsrc_data(a[0], 6 /*RT_STRING*/, bundle, &data, &sz)) return 0;
  size_t off = 0;
  for (uint32_t i = 0; i <= idx && off + 2 <= sz; ++i) {
    uint16_t cch = 0;
    std::memcpy(&cch, data + off, 2);
    off += 2;
    if (off + static_cast<size_t>(cch) * 2 > sz) return 0;
    if (i == idx) {
      std::string u8 = utf::utf16_to_utf8(std::u16string_view(reinterpret_cast<const char16_t*>(data + off), cch));
      size_t n = std::min<size_t>(u8.size(), a[3] - 1);
      std::memcpy(dst, u8.data(), n);
      dst[n] = 0;
      return static_cast<uint32_t>(n);
    }
    off += static_cast<size_t>(cch) * 2;
  }
  return 0;
}
uint32_t u32_SetDlgItemTextA(const uint32_t* a, cpu::Guest32Regs*) {
  std::string u8 = a[2] ? utf::ansi_to_utf8(static_cast<const char*>(p32(a[2]))) : "";
  {
    std::lock_guard<std::mutex> lock(g_w32u_mtx);
    g_dlg32_text[(static_cast<uint64_t>(a[0]) << 32) | a[1]] = utf::utf8_to_utf16(u8);
  }
  wm::dlg_note_control_text((a[0] & 0xFFFF0000u) | (a[1] & 0xFFFFu), u8);
  return 1;
}
uint32_t u32_GetDlgItemTextA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] == 0) return 0;
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  auto it = g_dlg32_text.find((static_cast<uint64_t>(a[0]) << 32) | a[1]);
  auto* dst = static_cast<char*>(p32(a[2]));
  if (it == g_dlg32_text.end()) { dst[0] = 0; return 0; }
  std::string u8 = utf::utf16_to_utf8(it->second);
  uint32_t c = static_cast<uint32_t>(std::min<size_t>(u8.size(), a[3] - 1));
  std::memcpy(dst, u8.data(), c);
  dst[c] = 0;
  return c;
}
uint32_t u32_GetDialogBaseUnits(const uint32_t*, cpu::Guest32Regs*) { return (16u << 16) | 8u; }
uint32_t u32_GetDlgCtrlID(const uint32_t* a, cpu::Guest32Regs*)     { return a[0] & 0xFFFFu; }
uint32_t u32_GetDlgItem(const uint32_t* a, cpu::Guest32Regs*)       { return a[0] ? ((a[0] & 0xFFFF0000u) | (a[1] & 0xFFFFu)) : 0u; }
uint32_t u32_SetDlgItemTextW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* ws = static_cast<LPCWSTR>(p32(a[2]));
  std::u16string u16 = ws ? std::u16string(ws, w16len(ws)) : std::u16string{};
  {
    std::lock_guard<std::mutex> lock(g_w32u_mtx);
    g_dlg32_text[(static_cast<uint64_t>(a[0]) << 32) | a[1]] = u16;
  }
  wm::dlg_note_control_text((a[0] & 0xFFFF0000u) | (a[1] & 0xFFFFu), utf::utf16_to_utf8(u16));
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
uint32_t u32_GetWindowTextLengthW(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(utf::utf8_to_utf16(wm::get_window_text(a[0])).size());
}

std::u16string format_wsprintf32(std::u16string_view fmt, bool fmt_is_wide, const uint32_t* va) {
  std::u16string out;
  out.reserve(fmt.size() + 32);
  size_t vi = 0, i = 0;
  while (i < fmt.size()) {
    if (fmt[i] != u'%') { out.push_back(fmt[i++]); continue; }
    ++i;
    if (i < fmt.size() && fmt[i] == u'%') { out.push_back(u'%'); ++i; continue; }
    bool left_align = false, zero_pad = false;
    while (i < fmt.size() && (fmt[i] == u'-' || fmt[i] == u'0' || fmt[i] == u'+' || fmt[i] == u' ' || fmt[i] == u'#')) {
      if (fmt[i] == u'-') left_align = true;
      else if (fmt[i] == u'0') zero_pad = true;
      ++i;
    }
    int width = 0, prec = -1;
    if (i < fmt.size() && fmt[i] == u'*') { width = static_cast<int32_t>(va[vi++]); ++i; }
    else while (i < fmt.size() && fmt[i] >= u'0' && fmt[i] <= u'9') { width = width * 10 + (fmt[i++] - u'0'); }
    if (width < 0) { left_align = true; width = -width; }
    if (i < fmt.size() && fmt[i] == u'.') {
      ++i; prec = 0;
      if (i < fmt.size() && fmt[i] == u'*') { prec = static_cast<int32_t>(va[vi++]); ++i; }
      else while (i < fmt.size() && fmt[i] >= u'0' && fmt[i] <= u'9') { prec = prec * 10 + (fmt[i++] - u'0'); }
    }
    int mod = 0; // 1 = 'h', 2 = 'l', 3 = 'I64'/'ll'
    if (i < fmt.size() && fmt[i] == u'h') { mod = 1; ++i; }
    else if (i < fmt.size() && fmt[i] == u'l') {
      mod = 2; ++i;
      if (i < fmt.size() && fmt[i] == u'l') { mod = 3; ++i; }
    } else if (i + 2 < fmt.size() && fmt[i] == u'I' && fmt[i + 1] == u'6' && fmt[i + 2] == u'4') {
      mod = 3; i += 3;
    }
    if (i >= fmt.size()) break;
    char16_t sp = fmt[i++];
    std::u16string seg;
    if (sp == u's' || sp == u'S') {
      uint32_t p = va[vi++];
      bool arg_wide = (sp == u's') ? fmt_is_wide : !fmt_is_wide;
      if (mod == 1) arg_wide = false;
      else if (mod >= 2) arg_wide = true;
      if (!p) {
        seg = u"(null)";
      } else if (arg_wide) {
        const auto* ws = static_cast<LPCWSTR>(p32(p));
        size_t n = (prec >= 0) ? std::min<size_t>(w16len(ws), static_cast<size_t>(prec)) : w16len(ws);
        seg.assign(ws, n);
      } else {
        const char* as = static_cast<const char*>(p32(p));
        size_t n = (prec >= 0) ? std::min<size_t>(std::strlen(as), static_cast<size_t>(prec)) : std::strlen(as);
        seg = utf::ansi_to_utf16(std::string_view(as, n));
      }
    } else if (sp == u'c' || sp == u'C') {
      uint32_t ch = va[vi++];
      seg.push_back(static_cast<char16_t>(ch & 0xFFFFu));
    } else {
      char nbuf[64]{};
      if (mod == 3) {
        uint64_t v64 = static_cast<uint64_t>(va[vi]) | (static_cast<uint64_t>(va[vi + 1]) << 32);
        vi += 2;
        if (sp == u'd' || sp == u'i') std::snprintf(nbuf, sizeof(nbuf), "%lld", static_cast<long long>(v64));
        else if (sp == u'x') std::snprintf(nbuf, sizeof(nbuf), "%llx", static_cast<unsigned long long>(v64));
        else if (sp == u'X') std::snprintf(nbuf, sizeof(nbuf), "%llX", static_cast<unsigned long long>(v64));
        else std::snprintf(nbuf, sizeof(nbuf), "%llu", static_cast<unsigned long long>(v64));
      } else {
        uint32_t v = va[vi++];
        if (sp == u'd' || sp == u'i') std::snprintf(nbuf, sizeof(nbuf), "%d", static_cast<int32_t>(v));
        else if (sp == u'x') std::snprintf(nbuf, sizeof(nbuf), "%x", v);
        else if (sp == u'X' || sp == u'p') std::snprintf(nbuf, sizeof(nbuf), sp == u'p' ? "%08X" : "%X", v);
        else std::snprintf(nbuf, sizeof(nbuf), "%u", v);
      }
      seg = utf::utf8_to_utf16(nbuf);
    }
    char16_t pad_ch = (zero_pad && !left_align && sp != u's' && sp != u'S' && sp != u'c' && sp != u'C') ? u'0' : u' ';
    if (static_cast<int>(seg.size()) < width) {
      size_t pad_n = static_cast<size_t>(width) - seg.size();
      if (left_align) seg.append(pad_n, u' ');
      else if (pad_ch == u'0' && !seg.empty() && seg[0] == u'-') seg.insert(1, pad_n, u'0');
      else seg.insert(0, pad_n, pad_ch);
    }
    out.append(seg);
  }
  if (out.size() > 1024) out.resize(1024); // Win32 wsprintf 1024-char cap
  return out;
}

uint32_t u32_wvsprintfW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  auto* dst = static_cast<char16_t*>(p32(a[0]));
  const auto* fmt = static_cast<LPCWSTR>(p32(a[1]));
  const auto* va  = static_cast<const uint32_t*>(p32(a[2]));
  std::u16string res = format_wsprintf32(std::u16string_view(fmt, w16len(fmt)), true, va);
  std::memcpy(dst, res.data(), res.size() * sizeof(char16_t));
  dst[res.size()] = 0;
  return static_cast<uint32_t>(res.size());
}
uint32_t u32_wsprintfW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t wa[3] = {a[0], a[1], to32(&a[2])};
  return u32_wvsprintfW(wa, r);
}
// Byte-preserving ANSI formatter (never mangles Shift-JIS / CP932 bytes through UTF-8!)
std::string format_wsprintf32_a(std::string_view fmt, const uint32_t* va) {
  std::string out;
  out.reserve(fmt.size() + 64);
  size_t i = 0, vi = 0;
  while (i < fmt.size()) {
    if (fmt[i] != '%') { out.push_back(fmt[i++]); continue; }
    ++i;
    if (i < fmt.size() && fmt[i] == '%') { out.push_back('%'); ++i; continue; }
    bool left_align = false, zero_pad = false;
    while (i < fmt.size() && (fmt[i] == '-' || fmt[i] == '0' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#')) {
      if (fmt[i] == '-') left_align = true;
      else if (fmt[i] == '0') zero_pad = true;
      ++i;
    }
    int width = 0, prec = -1;
    if (i < fmt.size() && fmt[i] == '*') { width = static_cast<int32_t>(va[vi++]); ++i; }
    else while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt[i++] - '0'); }
    if (width < 0) { left_align = true; width = -width; }
    if (i < fmt.size() && fmt[i] == '.') {
      ++i; prec = 0;
      if (i < fmt.size() && fmt[i] == '*') { prec = static_cast<int32_t>(va[vi++]); ++i; }
      else while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') { prec = prec * 10 + (fmt[i++] - '0'); }
    }
    int mod = 0;
    if (i < fmt.size() && fmt[i] == 'h') { mod = 1; ++i; }
    else if (i < fmt.size() && fmt[i] == 'l') {
      mod = 2; ++i;
      if (i < fmt.size() && fmt[i] == 'l') { mod = 3; ++i; }
    } else if (i + 2 < fmt.size() && fmt[i] == 'I' && fmt[i + 1] == '6' && fmt[i + 2] == '4') {
      mod = 3; i += 3;
    }
    if (i >= fmt.size()) break;
    char sp = fmt[i++];
    std::string seg;
    if (sp == 's' || sp == 'S') {
      uint32_t p = va[vi++];
      bool arg_wide = (sp == 'S');
      if (mod == 1) arg_wide = false;
      else if (mod >= 2) arg_wide = true;
      if (!p) {
        seg = "(null)";
      } else if (arg_wide) {
        const auto* ws = static_cast<LPCWSTR>(p32(p));
        size_t n = (prec >= 0) ? std::min<size_t>(w16len(ws), static_cast<size_t>(prec)) : w16len(ws);
        seg = utf::utf16_to_utf8(std::u16string_view(ws, n));
      } else {
        const char* as = static_cast<const char*>(p32(p));
        size_t n = (prec >= 0) ? std::min<size_t>(std::strlen(as), static_cast<size_t>(prec)) : std::strlen(as);
        seg.assign(as, n);
      }
    } else if (sp == 'c' || sp == 'C') {
      uint32_t ch = va[vi++];
      seg.push_back(static_cast<char>(ch & 0xFFu));
    } else {
      char nbuf[64]{};
      if (mod == 3) {
        uint64_t v64 = static_cast<uint64_t>(va[vi]) | (static_cast<uint64_t>(va[vi + 1]) << 32);
        vi += 2;
        if (sp == 'd' || sp == 'i') std::snprintf(nbuf, sizeof(nbuf), "%lld", static_cast<long long>(v64));
        else if (sp == 'x') std::snprintf(nbuf, sizeof(nbuf), "%llx", static_cast<unsigned long long>(v64));
        else if (sp == 'X') std::snprintf(nbuf, sizeof(nbuf), "%llX", static_cast<unsigned long long>(v64));
        else std::snprintf(nbuf, sizeof(nbuf), "%llu", static_cast<unsigned long long>(v64));
      } else {
        uint32_t v = va[vi++];
        if (sp == 'd' || sp == 'i') std::snprintf(nbuf, sizeof(nbuf), "%d", static_cast<int32_t>(v));
        else if (sp == 'x') std::snprintf(nbuf, sizeof(nbuf), "%x", v);
        else if (sp == 'X' || sp == 'p') std::snprintf(nbuf, sizeof(nbuf), sp == 'p' ? "%08X" : "%X", v);
        else std::snprintf(nbuf, sizeof(nbuf), "%u", v);
      }
      seg = nbuf;
    }
    char pad_ch = (zero_pad && !left_align && sp != 's' && sp != 'S' && sp != 'c' && sp != 'C') ? '0' : ' ';
    if (static_cast<int>(seg.size()) < width) {
      size_t pad_n = static_cast<size_t>(width) - seg.size();
      if (left_align) seg.append(pad_n, ' ');
      else if (pad_ch == '0' && !seg.empty() && seg[0] == '-') seg.insert(1, pad_n, '0');
      else seg.insert(0, pad_n, pad_ch);
    }
    out.append(seg);
  }
  if (out.size() > 1024) out.resize(1024);
  return out;
}

uint32_t u32_wvsprintfA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  auto* dst = static_cast<char*>(p32(a[0]));
  const char* fmt = static_cast<const char*>(p32(a[1]));
  const auto* va  = static_cast<const uint32_t*>(p32(a[2]));
  std::string res = format_wsprintf32_a(fmt, va);
  std::memcpy(dst, res.data(), res.size());
  dst[res.size()] = 0;
  return static_cast<uint32_t>(res.size());
}
uint32_t u32_wsprintfA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t wa[3] = {a[0], a[1], to32(&a[2])};
  return u32_wvsprintfA(wa, r);
}

} // namespace

void register_wow32_user32_extra() {
  register_wow32_user32_ansi();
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
  reg32_custom("user32.dll", "GetMessageA",                4, u32_GetMessageA);
  reg32_custom("user32.dll", "MessageBoxA",                4, u32_MessageBoxA);
  reg32_custom("user32.dll", "MessageBoxExA",              5, u32_MessageBoxA);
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
  reg32_custom("user32.dll", "GetWindowTextLengthA",       1, u32_GetWindowTextLengthW);
  reg32_custom("user32.dll", "CloseWindow",                1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return wm::show_window(a[0], 6 /*SW_MINIMIZE*/) ? 1u : 0u;
  });
  reg32_custom("user32.dll", "GetCursorInfo",              1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (!a[0]) return 0u;
    auto* ci = static_cast<uint32_t*>(p32(a[0]));
    ci[1] = 1u; // CURSOR_SHOWING
    ci[2] = 0x10001u;
    using Fn = BOOL (URN_MS_ABI*)(int32_t*);
    int32_t pt[2]{};
    if (auto fn = reinterpret_cast<Fn>(dll_host64("user32.dll", "GetCursorPos"))) fn(pt);
    ci[3] = static_cast<uint32_t>(pt[0]);
    ci[4] = static_cast<uint32_t>(pt[1]);
    return 1u;
  });
  reg32_custom("user32.dll", "GetShellWindow",             0, u32_ret0);
  reg32_custom("user32.dll", "GetUserObjectSecurity",      5, u32_ret0);
  reg32_custom("user32.dll", "SwapMouseButton",            1, u32_ret0);
  reg32_custom("user32.dll", "WaitForInputIdle",           2, u32_ret0);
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
  reg32_custom("user32.dll", "CharPrevW",                  2, u32_CharPrevW);
  reg32_custom("user32.dll", "SetKeyboardState",           1, u32_ret1);
  reg32_custom("user32.dll", "CharNextA",                  1, u32_CharNextA);
  reg32_custom("user32.dll", "GetKeyboardType",            1, u32_GetKeyboardType);
  reg32_custom("user32.dll", "LoadStringA",                4, u32_LoadStringA);
  reg32_custom("user32.dll", "SetWindowTextA",             2, u32_SetWindowTextA);
  reg32_custom("user32.dll", "DialogBoxIndirectParamA",    5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return static_cast<uint32_t>(wm::run_modal_dialog(a[2], a[3], static_cast<int32_t>(a[4]), true));
  });
  reg32_custom("user32.dll", "GetDlgItemTextA",            4, u32_GetDlgItemTextA);
  reg32_custom("user32.dll", "SetDlgItemTextA",            3, u32_SetDlgItemTextA);

  reg32_custom("user32.dll", "CreateDialogParamW",         5, u32_ret0);
  reg32_custom("user32.dll", "CreateDialogParamA",         5, u32_ret0);
  reg32_custom("user32.dll", "CreateDialogIndirectParamW", 5, u32_ret0);
  reg32_custom("user32.dll", "CreateDialogIndirectParamA", 5, u32_ret0);
  reg32_custom("user32.dll", "SendInput",                  3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return a[0];
  });
  reg32_custom("user32.dll", "DialogBoxParamW",            5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return static_cast<uint32_t>(wm::run_modal_dialog(a[2], a[3], static_cast<int32_t>(a[4]), true));
  });
  reg32_custom("user32.dll", "DialogBoxIndirectParamW",    5, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return static_cast<uint32_t>(wm::run_modal_dialog(a[2], a[3], static_cast<int32_t>(a[4]), true));
  });
  reg32_custom("user32.dll", "EndDialog",                  2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return wm::end_modal_dialog(a[0], static_cast<int32_t>(a[1])) ? 1u : 0u;
  });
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
  reg32_custom("user32.dll", "wsprintfW",                  0, u32_wsprintfW);  // WINAPIV (__cdecl)
  reg32_custom("user32.dll", "wsprintfA",                  0, u32_wsprintfA);  // WINAPIV (__cdecl)
  reg32_custom("user32.dll", "wvsprintfW",                 3, u32_wvsprintfW);
  reg32_custom("user32.dll", "wvsprintfA",                 3, u32_wvsprintfA);
  reg32_fwd("user32.dll",    "GetUserObjectInformationA",  5);
  reg32_fwd("user32.dll",    "GetUserObjectInformationW",  5);
}

} // namespace urn::win32
