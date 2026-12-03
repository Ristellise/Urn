#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

std::mutex g_w32u_mtx;
std::unordered_map<uint32_t, std::vector<uint8_t>> g_clip32;
std::unordered_map<std::string, uint32_t> g_clip_fmts;
uint32_t g_next_clip_fmt = 0xC001u;
std::unordered_map<uint64_t, std::u16string> g_dlg32_text;
std::unordered_map<uint64_t, int32_t> g_dlg32_int;
std::unordered_map<uint64_t, std::vector<uint32_t>> g_scroll32;
std::unordered_map<uint32_t, uint32_t> g_parents32;
uint32_t g_comdlg_err = 0;

// ---------------------------------------------------------------------------
// 32-bit Clipboard (SDL3 + low-4GB HGLOBAL handles)
// ---------------------------------------------------------------------------
uint32_t u32_OpenClipboard(const uint32_t*, cpu::Guest32Regs*) { return 1; }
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
  auto* fmts = static_cast<const uint32_t*>(p32(a[0]));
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

// ---------------------------------------------------------------------------
// 32-bit ANSI Window / Class / Message / Property / Dialog / Display APIs
// ---------------------------------------------------------------------------
uint32_t u32_ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t alloc_temp_w16_from_ansi(uint32_t ansi32) {
  if (ansi32 < 0x10000u) return ansi32; // atom or NULL
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(ansi32)));
  auto* mem = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
  if (mem) std::memcpy(mem, w.data(), (w.size() + 1) * sizeof(char16_t));
  return to32(mem);
}

uint32_t u32_RegisterClassExA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return 0;
  // WNDCLASSEXA and WNDCLASSEXW have identical 48-byte 32-bit layout; convert lpszClassName (+40) & lpszMenuName (+36)
  auto* wca = static_cast<const uint32_t*>(p32(a[0]));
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
  return invoke_wow32_user32_w("DefWindowProcW", a, r);
}
uint32_t u32_GetWindowLongA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("GetWindowLongW", a, r);
}
uint32_t u32_SetWindowLongA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("SetWindowLongW", a, r);
}
uint32_t u32_SendMessageA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (a[1] == 0x000C /*WM_SETTEXT*/ && a[3]) {
    uint32_t tw = alloc_temp_w16_from_ansi(a[3]);
    uint32_t wa[4] = {a[0], a[1], a[2], tw};
    uint32_t res = invoke_wow32_user32_w("SendMessageW", wa, r);
    if (tw >= 0x10000u) low32_free(p32(tw));
    return res;
  }
  return invoke_wow32_user32_w("SendMessageW", a, r);
}
uint32_t u32_PeekMessageA(const uint32_t* a, cpu::Guest32Regs* r) {
  return invoke_wow32_user32_w("PeekMessageW", a, r);
}
uint32_t u32_LoadIconA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t nw = alloc_temp_w16_from_ansi(a[1]);
  uint32_t wa[2] = {a[0], nw};
  uint32_t ic = invoke_wow32_user32_w("LoadIconW", wa, r);
  if (nw >= 0x10000u) low32_free(p32(nw));
  return ic;
}
uint32_t u32_PostThreadMessage(const uint32_t* a, cpu::Guest32Regs*) {
  post_wow32_message(0, a[1], a[2], static_cast<int32_t>(a[3]));
  return 1;
}
uint32_t u32_FindWindowExW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t fa[2] = {a[2], a[3]};
  return invoke_wow32_user32_w("FindWindowW", fa, r);
}
uint32_t u32_SetParent(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  uint32_t prev = g_parents32[a[0]];
  g_parents32[a[0]] = a[1];
  return prev;
}
uint32_t u32_IsChild(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  uint32_t cur = a[1];
  for (int depth = 0; depth < 16 && cur != 0; ++depth) {
    auto it = g_parents32.find(cur);
    if (it == g_parents32.end()) break;
    if (it->second == a[0]) return 1;
    cur = it->second;
  }
  return 0;
}
uint32_t u32_FillRect(const uint32_t* a, cpu::Guest32Regs*) {
  return fill_wow32_gdi_rect(a[0], static_cast<const int32_t*>(p32(a[1])), a[2]) ? 1u : 0u;
}
uint32_t u32_GetQueueStatus(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[0] & 0xFFFFu;
  return has_wow32_queued_messages() ? ((flags << 16) | flags) : 0u;
}
uint32_t u32_ChangeDisplaySettingsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    bool fs = (a[0] != 0) && ((a[1] & 4u /*CDS_FULLSCREEN*/) != 0);
    SDL_SetWindowFullscreen(win, fs);
  }
  return 0; // DISP_CHANGE_SUCCESSFUL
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
  auto* p = static_cast<const char16_t*>(p32(a[0]));
  return (*p == 0) ? a[0] : (a[0] + 2);
}
uint32_t u32_GetDialogBaseUnits(const uint32_t*, cpu::Guest32Regs*) { return (16u << 16) | 8u; }
uint32_t u32_GetDlgCtrlID(const uint32_t* a, cpu::Guest32Regs*) { return a[0] & 0xFFFFu; }
uint32_t u32_GetDlgItem(const uint32_t* a, cpu::Guest32Regs*) { return a[0] ? ((a[0] & 0xFFFF0000u) | (a[1] & 0xFFFFu)) : 0; }
uint32_t u32_SetDlgItemTextW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  uint64_t k = (static_cast<uint64_t>(a[0]) << 32) | a[1];
  auto* ws = static_cast<LPCWSTR>(p32(a[2]));
  g_dlg32_text[k] = ws ? std::u16string(ws, w16len(ws)) : std::u16string{};
  return 1;
}
uint32_t u32_GetDlgItemTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] == 0) return 0;
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  uint64_t k = (static_cast<uint64_t>(a[0]) << 32) | a[1];
  auto it = g_dlg32_text.find(k);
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
  auto* si = static_cast<const uint32_t*>(p32(a[2]));
  std::lock_guard<std::mutex> lock(g_w32u_mtx);
  g_scroll32[(static_cast<uint64_t>(a[0]) << 32) | a[1]].assign(si, si + 7);
  return si[5]; // nPos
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
  // BOOL EnumDisplaySettingsExW(dev, iModeNum, DEVMODEW*, flags)
  if (!a[2]) return 0;
  uint32_t mode = a[1];
  if (mode != 0xFFFFFFFFu && mode != 0xFFFFFFFEu && mode > 0) return 0;
  auto* dm = static_cast<uint8_t*>(p32(a[2]));
  int w = 1920, h = 1080, hz = 60;
  if (const SDL_DisplayMode* sm = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay())) {
    w = sm->w; h = sm->h; hz = static_cast<int>(sm->refresh_rate > 0 ? sm->refresh_rate : 60);
  }
  // DEVMODEW offsets: dmBitsPerPel=104, dmPelsWidth=108, dmPelsHeight=112, dmDisplayFrequency=120
  uint32_t bpp = 32, uw = static_cast<uint32_t>(w), uh = static_cast<uint32_t>(h), uhz = static_cast<uint32_t>(hz);
  std::memcpy(dm + 104, &bpp, 4);
  std::memcpy(dm + 108, &uw, 4);
  std::memcpy(dm + 112, &uh, 4);
  std::memcpy(dm + 120, &uhz, 4);
  return 1;
}
uint32_t u32_CreateIconIndirect(const uint32_t*, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_ic{0x001C0001u};
  return s_ic.fetch_add(1);
}
uint32_t u32_GetCursor(const uint32_t*, cpu::Guest32Regs*) { return 0x00010001u; }
uint32_t u32_RegisterDeviceNotificationW(const uint32_t*, cpu::Guest32Regs*) { return 0x00D00001u; }
uint32_t u32_DialogBoxCancel(const uint32_t*, cpu::Guest32Regs*) { return 2; }
uint32_t u32_GetWindowTextLengthW(const uint32_t*, cpu::Guest32Regs*) {
  auto* w = static_cast<SDL_Window*>(get_primary_sdl_window32());
  const char* t = w ? SDL_GetWindowTitle(w) : "";
  return static_cast<uint32_t>(utf::utf8_to_utf16(t ? t : "").size());
}

// ---------------------------------------------------------------------------
// 32-bit shell32.dll (9) & comdlg32.dll (3)
// ---------------------------------------------------------------------------
struct SHELLEXECUTEINFOW32 {
  uint32_t cbSize, fMask, hwnd, lpVerb, lpFile, lpParameters, lpDirectory;
  int32_t  nShow;
  uint32_t hInstApp;
};

uint32_t sh32_ShellExecuteExW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* sei = static_cast<SHELLEXECUTEINFOW32*>(p32(a[0]));
  if (sei->lpFile) {
    auto* ws = static_cast<LPCWSTR>(p32(sei->lpFile));
    std::string f = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
    URN_INFO("shell32_32", "ShellExecuteExW('%s')", f.c_str());
    if (f.starts_with("http://") || f.starts_with("https://") || f.starts_with("mailto:")) {
      SDL_OpenURL(f.c_str());
    }
  }
  sei->hInstApp = 42;
  return 1;
}

uint32_t imalloc_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t imalloc_AddRel(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t imalloc_Alloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_malloc(a[1])); }
uint32_t imalloc_Realloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_realloc(p32(a[1]), a[2])); }
uint32_t imalloc_Free(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[1])); return 0; }
uint32_t imalloc_GetSize(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<uint32_t>(low32_msize(p32(a[1]))); }
uint32_t imalloc_DidAlloc(const uint32_t* a, cpu::Guest32Regs*) { return is_low32_ptr(p32(a[1])) ? 1u : 0u; }
uint32_t imalloc_HeapMinimize(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t sh32_SHGetMalloc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80070057u;
  static uint32_t s_obj = 0;
  if (!s_obj) {
    auto* v = static_cast<uint32_t*>(low32_calloc(9, sizeof(uint32_t)));
    struct Sp { int slot; uint32_t n; Custom32Fn f; };
    const Sp sps[] = {
      {0,3,imalloc_QI}, {1,1,imalloc_AddRel}, {2,1,imalloc_AddRel},
      {3,2,imalloc_Alloc}, {4,3,imalloc_Realloc}, {5,2,imalloc_Free},
      {6,2,imalloc_GetSize}, {7,2,imalloc_DidAlloc}, {8,1,imalloc_HeapMinimize},
    };
    for (const auto& sp : sps) {
      std::string nm = "__imalloc32_m" + std::to_string(sp.slot);
      reg32_custom("shell32.dll", nm, sp.n, sp.f);
      v[sp.slot] = to32(resolve_wow32_import("shell32.dll", nm, 0, false, true));
    }
    auto* obj = static_cast<uint32_t*>(low32_calloc(1, 4));
    *obj = to32(v);
    s_obj = to32(obj);
  }
  *static_cast<uint32_t*>(p32(a[0])) = s_obj;
  return 0;
}

uint32_t sh32_SHGetFileInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2] && a[3] >= 4) std::memset(p32(a[2]), 0, a[3]);
  return 0;
}

uint32_t sh32_SHGetDesktopFolder(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0;
  return 0x80004001u; // E_NOTIMPL
}

struct SdlDlgSync {
  std::atomic<bool> done{false};
  std::string chosen;
};

void SDLCALL on_sdl_file_dlg(void* userdata, const char* const* filelist, int) {
  auto* st = static_cast<SdlDlgSync*>(userdata);
  if (filelist && filelist[0]) st->chosen = filelist[0];
  st->done.store(true);
}

struct OPENFILENAMEW32 {
  uint32_t lStructSize, hwndOwner, hInstance, lpstrFilter, lpstrCustomFilter;
  uint32_t nMaxCustFilter, nFilterIndex, lpstrFile, nMaxFile;
};

uint32_t run_sdl_open_save_dlg(const uint32_t* a, bool is_save) {
  if (!a[0]) return 0;
  auto* ofn = static_cast<OPENFILENAMEW32*>(p32(a[0]));
  if (!ofn->lpstrFile || ofn->nMaxFile == 0) return 0;
  const char* drv = SDL_GetCurrentVideoDriver();
  if (!drv || std::strcmp(drv, "dummy") == 0 || std::strcmp(drv, "offscreen") == 0) {
    g_comdlg_err = 0;
    return 0;
  }
  SdlDlgSync sync;
  auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32());
  std::string def_dir = Runtime::instance().vfs.save_root.string();
  if (is_save) SDL_ShowSaveFileDialog(on_sdl_file_dlg, &sync, win, nullptr, 0, def_dir.c_str());
  else         SDL_ShowOpenFileDialog(on_sdl_file_dlg, &sync, win, nullptr, 0, def_dir.c_str(), false);
  while (!sync.done.load()) SDL_WaitEventTimeout(nullptr, 16);
  if (sync.chosen.empty()) { g_comdlg_err = 0; return 0; }
  std::string winp = Runtime::instance().vfs.to_win_path(sync.chosen);
  std::u16string w = utf::utf8_to_utf16(winp);
  uint32_t c = std::min<uint32_t>(static_cast<uint32_t>(w.size()), ofn->nMaxFile - 1);
  auto* dst = static_cast<char16_t*>(p32(ofn->lpstrFile));
  std::memcpy(dst, w.data(), c * 2);
  dst[c] = 0;
  g_comdlg_err = 0;
  return 1;
}

uint32_t cdlg_GetOpenFileNameW(const uint32_t* a, cpu::Guest32Regs*) { return run_sdl_open_save_dlg(a, false); }
uint32_t cdlg_GetSaveFileNameW(const uint32_t* a, cpu::Guest32Regs*) { return run_sdl_open_save_dlg(a, true); }
uint32_t cdlg_CommDlgExtendedError(const uint32_t*, cpu::Guest32Regs*) { return g_comdlg_err; }

uint32_t sh32_SHBrowseForFolderW(const uint32_t* a, cpu::Guest32Regs*) {
  const char* drv = SDL_GetCurrentVideoDriver();
  if (!a[0] || !drv || std::strcmp(drv, "dummy") == 0 || std::strcmp(drv, "offscreen") == 0) return 0;
  SdlDlgSync sync;
  auto* win = static_cast<SDL_Window*>(get_primary_sdl_window32());
  std::string def_dir = Runtime::instance().vfs.save_root.string();
  SDL_ShowOpenFolderDialog(on_sdl_file_dlg, &sync, win, def_dir.c_str(), false);
  while (!sync.done.load()) SDL_WaitEventTimeout(nullptr, 16);
  if (sync.chosen.empty()) return 0;
  auto* idl = static_cast<uint32_t*>(low32_calloc(2, 4));
  *idl = 0x0005u; // CSIDL_PERSONAL
  return to32(idl);
}

} // namespace

void register_wow32_user32_extra() {
  // Clipboard (8)
  reg32_custom("user32.dll", "OpenClipboard",              1, u32_OpenClipboard);
  reg32_custom("user32.dll", "CloseClipboard",             0, u32_CloseClipboard);
  reg32_custom("user32.dll", "EmptyClipboard",             0, u32_EmptyClipboard);
  reg32_custom("user32.dll", "IsClipboardFormatAvailable", 1, u32_IsClipboardFormatAvailable);
  reg32_custom("user32.dll", "GetClipboardData",           1, u32_GetClipboardData);
  reg32_custom("user32.dll", "SetClipboardData",           2, u32_SetClipboardData);
  reg32_custom("user32.dll", "GetPriorityClipboardFormat", 2, u32_GetPriorityClipboardFormat);
  reg32_custom("user32.dll", "RegisterClipboardFormatW",   1, u32_RegisterClipboardFormatW);

  // ANSI window/class/message APIs (14) — routed to real 32-bit SDL3/HWND window table!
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

  // Window hierarchy & properties (13)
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

  // Display / Device / Hotkey / Cursor / Icon / Caret / Scroll / Menu (18)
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

  // Dialogs (15)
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

  // shell32.dll (9)
  reg32_custom("shell32.dll", "ShellExecuteExW",           1, sh32_ShellExecuteExW);
  reg32_custom("shell32.dll", "DragQueryFileW",            4, u32_ret0);
  reg32_custom("shell32.dll", "DragFinish",                1, u32_ret0);
  reg32_custom("shell32.dll", "ExtractIconW",              3, u32_ret0);
  reg32_custom("shell32.dll", "DuplicateIcon",             2, u32_CreateIconIndirect);
  reg32_custom("shell32.dll", "SHGetFileInfoW",            5, sh32_SHGetFileInfoW);
  reg32_custom("shell32.dll", "SHGetMalloc",               1, sh32_SHGetMalloc);
  reg32_custom("shell32.dll", "SHGetDesktopFolder",        1, sh32_SHGetDesktopFolder);
  reg32_custom("shell32.dll", "SHBrowseForFolderW",        1, sh32_SHBrowseForFolderW);

  // comdlg32.dll (3) — wired to SDL3 native file dialogs!
  reg32_custom("comdlg32.dll", "GetOpenFileNameW",         1, cdlg_GetOpenFileNameW);
  reg32_custom("comdlg32.dll", "GetSaveFileNameW",         1, cdlg_GetSaveFileNameW);
  reg32_custom("comdlg32.dll", "CommDlgExtendedError",     0, cdlg_CommDlgExtendedError);
}

} // namespace urn::win32
