#include "runtime/wow32_bridge.hpp"
#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>

namespace urn::win32 {

namespace {

uint32_t g_comdlg_err = 0;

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
uint32_t imalloc_AddRel(const uint32_t*, cpu::Guest32Regs*)       { return 1; }
uint32_t imalloc_Alloc(const uint32_t* a, cpu::Guest32Regs*)      { return to32(low32_malloc(a[1])); }
uint32_t imalloc_Realloc(const uint32_t* a, cpu::Guest32Regs*)    { return to32(low32_realloc(p32(a[1]), a[2])); }
uint32_t imalloc_Free(const uint32_t* a, cpu::Guest32Regs*)       { low32_free(p32(a[1])); return 0; }
uint32_t imalloc_GetSize(const uint32_t* a, cpu::Guest32Regs*)    { return static_cast<uint32_t>(low32_msize(p32(a[1]))); }
uint32_t imalloc_DidAlloc(const uint32_t* a, cpu::Guest32Regs*)   { return is_low32_ptr(p32(a[1])) ? 1u : 0u; }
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
  return 0x80004001u;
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
  SDL_Window* win = wm::primary_sdl_window();
  std::string def_dir = Runtime::instance().vfs.save_root.string();
  if (is_save) SDL_ShowSaveFileDialog(on_sdl_file_dlg, &sync, win, nullptr, 0, def_dir.c_str());
  else         SDL_ShowOpenFileDialog(on_sdl_file_dlg, &sync, win, nullptr, 0, def_dir.c_str(), false);
  while (!sync.done.load()) SDL_WaitEventTimeout(nullptr, 16);
  if (sync.chosen.empty()) { g_comdlg_err = 0; return 0; }
  std::u16string w = utf::utf8_to_utf16(Runtime::instance().vfs.to_win_path(sync.chosen));
  uint32_t c = std::min<uint32_t>(static_cast<uint32_t>(w.size()), ofn->nMaxFile - 1);
  auto* dst = static_cast<char16_t*>(p32(ofn->lpstrFile));
  std::memcpy(dst, w.data(), c * 2);
  dst[c] = 0;
  g_comdlg_err = 0;
  return 1;
}

uint32_t cdlg_GetOpenFileNameW(const uint32_t* a, cpu::Guest32Regs*)     { return run_sdl_open_save_dlg(a, false); }
uint32_t cdlg_GetSaveFileNameW(const uint32_t* a, cpu::Guest32Regs*)     { return run_sdl_open_save_dlg(a, true); }
uint32_t cdlg_CommDlgExtendedError(const uint32_t*, cpu::Guest32Regs*)   { return g_comdlg_err; }

uint32_t sh32_SHBrowseForFolderW(const uint32_t* a, cpu::Guest32Regs*) {
  const char* drv = SDL_GetCurrentVideoDriver();
  if (!a[0] || !drv || std::strcmp(drv, "dummy") == 0 || std::strcmp(drv, "offscreen") == 0) return 0;
  SdlDlgSync sync;
  SDL_Window* win = wm::primary_sdl_window();
  std::string def_dir = Runtime::instance().vfs.save_root.string();
  SDL_ShowOpenFolderDialog(on_sdl_file_dlg, &sync, win, def_dir.c_str(), false);
  while (!sync.done.load()) SDL_WaitEventTimeout(nullptr, 16);
  if (sync.chosen.empty()) return 0;
  auto* idl = static_cast<uint32_t*>(low32_calloc(2, 4));
  *idl = 0x0005u;
  return to32(idl);
}

uint32_t sh32_Ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t sh32_DupIcon(const uint32_t*, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_ic{0x001D0001u};
  return s_ic.fetch_add(1);
}

uint32_t sh32_CommandLineToArgvW(const uint32_t* a, cpu::Guest32Regs*) {
  std::u16string cmd = a[0] ? std::u16string(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))
                            : u"C:\\Game\\Game.exe";
  std::vector<std::u16string> args;
  for (size_t i = 0; i < cmd.size();) {
    while (i < cmd.size() && (cmd[i] == u' ' || cmd[i] == u'\t')) ++i;
    if (i >= cmd.size()) break;
    std::u16string tok;
    bool in_q = false;
    while (i < cmd.size()) {
      char16_t c = cmd[i++];
      if (c == u'"') { in_q = !in_q; continue; }
      if (!in_q && (c == u' ' || c == u'\t')) break;
      tok.push_back(c);
    }
    args.push_back(std::move(tok));
  }
  if (args.empty()) args.push_back(u"C:\\Game\\Game.exe");
  size_t ptr_bytes = (args.size() + 1) * sizeof(uint32_t), str_chars = 0;
  for (const auto& s : args) str_chars += s.size() + 1;
  auto* blk = static_cast<uint8_t*>(low32_calloc(1, ptr_bytes + str_chars * sizeof(char16_t)));
  auto* argv = reinterpret_cast<uint32_t*>(blk);
  auto* dst = reinterpret_cast<char16_t*>(blk + ptr_bytes);
  for (size_t k = 0; k < args.size(); ++k) {
    argv[k] = to32(dst);
    std::memcpy(dst, args[k].data(), args[k].size() * sizeof(char16_t));
    dst[args[k].size()] = 0;
    dst += args[k].size() + 1;
  }
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>(args.size());
  return to32(blk);
}

uint32_t sh32_SHGetKnownFolderPath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80070057u;
  const auto* g = static_cast<const uint32_t*>(p32(a[0]));
  std::string win_path = "C:\\Users\\urn\\AppData\\Local";
  if (g) {
    if (g[0] == 0x3EB685DBu) win_path = "C:\\Users\\urn\\AppData\\Roaming";
    else if (g[0] == 0xA520A1A4u) win_path = "C:\\Users\\urn\\AppData\\LocalLow";
    else if (g[0] == 0xFDD39AD0u) win_path = "C:\\Users\\urn\\Documents";
    else if (g[0] == 0xFD228CB7u) win_path = "C:\\Windows\\Fonts";
  }
  std::u16string w = utf::utf8_to_utf16(win_path);
  auto* out = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
  std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
  *static_cast<uint32_t*>(p32(a[3])) = to32(out);
  return 0;
}

uint32_t sh32_SHGetSpecialFolderLocation(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* idl = static_cast<uint32_t*>(low32_calloc(2, sizeof(uint32_t)));
  idl[0] = 0x5049444Cu; idl[1] = a[1];
  *static_cast<uint32_t*>(p32(a[2])) = to32(idl);
  return 0;
}

uint32_t sh32_SHGetPathFromIDListW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  const auto* idl = static_cast<const uint32_t*>(p32(a[0]));
  int32_t csidl = (idl[0] == 0x5049444Cu) ? static_cast<int32_t>(idl[1]) : 0x05;
  using Fn = LONG (URN_MS_ABI *)(HANDLE, int32_t, HANDLE, DWORD, LPWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("shell32.dll", "SHGetFolderPathW"));
  return (fn && fn(nullptr, csidl, nullptr, 0, static_cast<LPWSTR>(p32(a[1]))) == 0) ? 1u : 0u;
}

uint32_t sh32_SHGetPathFromIDListA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0] || !a[1]) return 0;
  char16_t wbuf[260]{};
  void* low = low32_malloc(sizeof(wbuf));
  if (!low) return 0;
  std::memset(low, 0, sizeof(wbuf));
  uint32_t wa[2] = {a[0], to32(low)};
  uint32_t ok = sh32_SHGetPathFromIDListW(wa, r);
  if (ok) {
    const auto* ws = static_cast<const char16_t*>(low);
    size_t len = 0;
    while (len < 259 && ws[len]) ++len;
    std::string u8 = utf::utf16_to_utf8(std::u16string_view(ws, len));
    std::memcpy(p32(a[1]), u8.c_str(), std::min<size_t>(u8.size() + 1, 260));
  }
  low32_free(low);
  return ok;
}
uint32_t sh32_ShellExecuteExA(const uint32_t* a, cpu::Guest32Regs*) {
  // SHELLEXECUTEINFOA32: [0]=cbSize, [1]=fMask, [2]=hwnd, [3]=lpVerb, [4]=lpFile, [5]=lpParams, [6]=lpDir, [7]=nShow, [8]=hInstApp
  if (!a[0]) return 0;
  auto* sei = static_cast<uint32_t*>(p32(a[0]));
  using Fn = uint32_t (URN_MS_ABI*)(void*, const char*, const char*, const char*, const char*, int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("shell32.dll", "ShellExecuteA"));
  uint32_t r = fn ? fn(p32(sei[2]), static_cast<const char*>(p32(sei[3])), static_cast<const char*>(p32(sei[4])),
                       static_cast<const char*>(p32(sei[5])), static_cast<const char*>(p32(sei[6])),
                       static_cast<int32_t>(sei[7])) : 33u;
  sei[8] = r;
  return r > 32u ? 1u : 0u;
}
uint32_t cdlg_GetFileTitleA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0xFFFFu;
  const char* s = static_cast<const char*>(p32(a[0]));
  const char* base = s;
  for (const char* p = s; *p; ++p) if (*p == '\\' || *p == '/') base = p + 1;
  uint32_t n = static_cast<uint32_t>(std::strlen(base));
  if (!a[1] || a[2] == 0) return n + 1u;
  uint32_t copy = std::min<uint32_t>(a[2] - 1u, n);
  if (copy > 0) std::memcpy(p32(a[1]), base, copy);
  static_cast<char*>(p32(a[1]))[copy] = '\0';
  return 0u;
}

} // namespace

void register_wow32_shell_comdlg() {
  reg32_custom("shell32.dll",  "CommandLineToArgvW",         2, sh32_CommandLineToArgvW);
  reg32_custom("shell32.dll",  "SHGetKnownFolderPath",       4, sh32_SHGetKnownFolderPath);
  reg32_fwd("shell32.dll",     "SHGetSpecialFolderPathW",    4);
  reg32_fwd("shell32.dll",     "SHGetSpecialFolderPathA",    4);
  reg32_custom("shell32.dll",  "SHGetSpecialFolderLocation", 3, sh32_SHGetSpecialFolderLocation);
  reg32_custom("shell32.dll",  "SHGetPathFromIDListW",       2, sh32_SHGetPathFromIDListW);
  reg32_custom("shell32.dll",  "SHGetPathFromIDListA",       2, sh32_SHGetPathFromIDListA);
  reg32_custom("shell32.dll",  "SHChangeNotify",             4, sh32_Ret0);
  reg32_fwd("shell32.dll",     "SHCreateDirectoryExW",       3);
  reg32_custom("shell32.dll",  "DragAcceptFiles",            2, sh32_Ret0);
  reg32_fwd("shell32.dll",     "SHGetFolderPathW",           5);
  reg32_fwd("shell32.dll",     "SHGetFolderPathA",           5);
  reg32_fwd("shell32.dll",     "ShellExecuteW",              6);
  reg32_custom("shell32.dll",  "ShellExecuteExW",         1, sh32_ShellExecuteExW);
  reg32_custom("shell32.dll",  "ShellExecuteExA",         1, sh32_ShellExecuteExA);
  reg32_fwd("shell32.dll",     "ShellExecuteA",           6);
  reg32_custom("shell32.dll",  "FindExecutableA",         3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 2u; });
  reg32_custom("shell32.dll",  "FindExecutableW",         3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 2u; });
  reg32_custom("shell32.dll",  "Shell_NotifyIconA",       2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("shell32.dll",  "Shell_NotifyIconW",       2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
  reg32_custom("shell32.dll",  "ExtractAssociatedIconW",  3, sh32_DupIcon);
  reg32_custom("shell32.dll",  "ExtractAssociatedIconA",  3, sh32_DupIcon);
  reg32_custom("shell32.dll",  "DragQueryFileW",       4, sh32_Ret0);
  reg32_custom("shell32.dll",  "DragQueryFileA",       4, sh32_Ret0);
  reg32_custom("shell32.dll",  "DragFinish",           1, sh32_Ret0);
  reg32_custom("shell32.dll",  "ExtractIconW",         3, sh32_Ret0);
  reg32_custom("shell32.dll",  "DuplicateIcon",        2, sh32_DupIcon);
  reg32_custom("shell32.dll",  "SHGetFileInfoW",       5, sh32_SHGetFileInfoW);
  reg32_custom("shell32.dll",  "SHGetMalloc",          1, sh32_SHGetMalloc);
  reg32_custom("shell32.dll",  "SHGetDesktopFolder",   1, sh32_SHGetDesktopFolder);
  reg32_custom("shell32.dll",  "SHBrowseForFolderW",   1, sh32_SHBrowseForFolderW);

  reg32_custom("comdlg32.dll", "GetOpenFileNameW",     1, cdlg_GetOpenFileNameW);
  reg32_custom("comdlg32.dll", "GetOpenFileNameA",     1, sh32_Ret0);
  reg32_custom("comdlg32.dll", "GetSaveFileNameW",     1, cdlg_GetSaveFileNameW);
  reg32_custom("comdlg32.dll", "GetSaveFileNameA",     1, sh32_Ret0);
  reg32_custom("comdlg32.dll", "GetFileTitleA",        3, cdlg_GetFileTitleA);
  reg32_custom("comdlg32.dll", "CommDlgExtendedError", 0, cdlg_CommDlgExtendedError);

  reg32_custom("comctl32.dll", "ImageList_GetIcon",    3, sh32_DupIcon);
  reg32_custom("comctl32.dll", "CreatePropertySheetPageA", 1, sh32_DupIcon);
  reg32_custom("comctl32.dll", "CreatePropertySheetPageW", 1, sh32_DupIcon);
  reg32_custom("comctl32.dll", "PropertySheetW",       1, sh32_Ret0);
  reg32_custom("comctl32.dll", "PropertySheetA",       1, sh32_Ret0);
  reg32_custom("comctl32.dll", "InitCommonControls",   0, sh32_Ret0);
  reg32_custom("comctl32.dll", "ord_17",               0, sh32_Ret0);
  reg32_custom("comctl32.dll", "ord_16",               12, sh32_Ret0);
  reg32_custom("comctl32.dll", "CreateUpDownControl",  12, sh32_Ret0);
  reg32_custom("comctl32.dll", "InitCommonControlsEx", 1, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1; });
}

} // namespace urn::win32
