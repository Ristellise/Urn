#include "win32/wow32_bridge.hpp"
#include "wm/wm_core.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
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

} // namespace

void register_wow32_shell_comdlg() {
  reg32_custom("shell32.dll",  "ShellExecuteExW",         1, sh32_ShellExecuteExW);
  reg32_custom("shell32.dll",  "ShellExecuteA",           6, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    const char* verb   = a[1] ? static_cast<const char*>(p32(a[1])) : "";
    const char* file   = a[2] ? static_cast<const char*>(p32(a[2])) : "";
    const char* params = a[3] ? static_cast<const char*>(p32(a[3])) : "";
    const char* dir    = a[4] ? static_cast<const char*>(p32(a[4])) : "";
    URN_INFO("shell32", "ShellExecuteA(verb='%s', file='%s', params='%s', dir='%s')", verb, file, params, dir);
    if (file && *file) {
      std::string fn(file);
      std::string low = utf::ascii_lower(fn);
      if (low.ends_with(".exe") && (!*verb || utf::ascii_lower(verb) == "open")) {
        std::string full = (std::strchr(file, ':') || file[0] == '\\')
            ? fn : (Runtime::instance().vfs.current_win_dir() + "\\" + fn);
        std::vector<uint8_t> vbytes;
        if (try_read_guest_hooked_nt_file32(full, &vbytes) && vbytes.size() > 64) {
          namespace fs = std::filesystem;
          std::error_code ec;
          fs::path vdir = Runtime::instance().vfs.save_root / "_chain";
          fs::create_directories(vdir, ec);
          std::string base_name = fs::path(fn).filename().string();
          fs::path vtmp = vdir / base_name;
          if (std::ofstream ofs(vtmp, std::ios::binary | std::ios::trunc); ofs.is_open()) {
            ofs.write(reinterpret_cast<const char*>(vbytes.data()), static_cast<std::streamsize>(vbytes.size()));
            ofs.close();
            Runtime::instance().queue_chain_launch(vtmp, base_name);
          }
        }
      }
    }
    return 33;
  });
  reg32_custom("shell32.dll",  "ExtractAssociatedIconW",  3, sh32_DupIcon);
  reg32_custom("shell32.dll",  "ExtractAssociatedIconA",  3, sh32_DupIcon);
  reg32_custom("shell32.dll",  "DragQueryFileW",       4, sh32_Ret0);
  reg32_custom("shell32.dll",  "DragFinish",           1, sh32_Ret0);
  reg32_custom("shell32.dll",  "ExtractIconW",         3, sh32_Ret0);
  reg32_custom("shell32.dll",  "DuplicateIcon",        2, sh32_DupIcon);
  reg32_custom("shell32.dll",  "SHGetFileInfoW",       5, sh32_SHGetFileInfoW);
  reg32_custom("shell32.dll",  "SHGetMalloc",          1, sh32_SHGetMalloc);
  reg32_custom("shell32.dll",  "SHGetDesktopFolder",   1, sh32_SHGetDesktopFolder);
  reg32_custom("shell32.dll",  "SHBrowseForFolderW",   1, sh32_SHBrowseForFolderW);

  reg32_custom("comdlg32.dll", "GetOpenFileNameW",     1, cdlg_GetOpenFileNameW);
  reg32_custom("comdlg32.dll", "GetSaveFileNameW",     1, cdlg_GetSaveFileNameW);
  reg32_custom("comdlg32.dll", "CommDlgExtendedError", 0, cdlg_CommDlgExtendedError);

  reg32_fwd("advapi32.dll",    "GetUserNameW",         2);
  reg32_fwd("advapi32.dll",    "GetUserNameA",         2);

  reg32_custom("comctl32.dll", "PropertySheetW",       1, sh32_Ret0);
  reg32_custom("comctl32.dll", "PropertySheetA",       1, sh32_Ret0);
  reg32_custom("comctl32.dll", "InitCommonControls",   0, sh32_Ret0);
  reg32_custom("comctl32.dll", "ord_17",               0, sh32_Ret0);
  reg32_custom("comctl32.dll", "InitCommonControlsEx", 1, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1; });
}

} // namespace urn::win32
