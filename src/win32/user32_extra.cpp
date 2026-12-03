#include "win32/win32_types.hpp"
#include "win32/runtime.hpp"
#include "win32/user32_win.hpp"
#include "win32/input_sdl.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;
using HWND = HANDLE;

struct Rect32 { int32_t left, top, right, bottom; };
struct Point32 { int32_t x, y; };

std::mutex g_u32ex_mtx;
std::unordered_map<uint32_t, std::vector<uint8_t>> g_clip_custom;
std::unordered_map<std::string, uint32_t> g_reg_msgs;
uint32_t g_next_reg_msg = 0xC000u;
void* g_clip_last_hglobal = nullptr;
std::unordered_map<uint64_t, std::u16string> g_dlg_texts;

// ---------------------------------------------------------------------------
// Clipboard (real SDL_GetClipboardText / SDL_SetClipboardText)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL u32_OpenClipboard(HWND) { return 1; }
URN_MS_ABI BOOL u32_CloseClipboard() { return 1; }

URN_MS_ABI BOOL u32_EmptyClipboard() {
  std::lock_guard<std::mutex> lock(g_u32ex_mtx);
  g_clip_custom.clear();
  SDL_SetClipboardText("");
  return 1;
}

URN_MS_ABI BOOL u32_IsClipboardFormatAvailable(uint32_t fmt) {
  if (fmt == 13 /*CF_UNICODETEXT*/ || fmt == 1 /*CF_TEXT*/) {
    return SDL_HasClipboardText() ? 1 : 0;
  }
  std::lock_guard<std::mutex> lock(g_u32ex_mtx);
  return g_clip_custom.count(fmt) ? 1 : 0;
}

URN_MS_ABI HANDLE u32_GetClipboardData(uint32_t fmt) {
  std::lock_guard<std::mutex> lock(g_u32ex_mtx);
  if (fmt == 13 /*CF_UNICODETEXT*/ || fmt == 1 /*CF_TEXT*/) {
    char* txt = SDL_GetClipboardText();
    if (!txt) return nullptr;
    if (g_clip_last_hglobal) { std::free(g_clip_last_hglobal); g_clip_last_hglobal = nullptr; }
    if (fmt == 13) {
      std::u16string w = utf::utf8_to_utf16(txt);
      g_clip_last_hglobal = std::malloc((w.size() + 1) * sizeof(char16_t));
      std::memcpy(g_clip_last_hglobal, w.data(), (w.size() + 1) * sizeof(char16_t));
    } else {
      size_t n = std::strlen(txt) + 1;
      g_clip_last_hglobal = std::malloc(n);
      std::memcpy(g_clip_last_hglobal, txt, n);
    }
    SDL_free(txt);
    return g_clip_last_hglobal;
  }
  if (auto it = g_clip_custom.find(fmt); it != g_clip_custom.end() && !it->second.empty()) {
    return it->second.data();
  }
  return nullptr;
}

URN_MS_ABI HANDLE u32_SetClipboardData(uint32_t fmt, HANDLE hMem) {
  if (!hMem) return nullptr;
  if (fmt == 13 /*CF_UNICODETEXT*/) {
    auto* ws = static_cast<LPCWSTR>(hMem);
    std::string u8 = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
    SDL_SetClipboardText(u8.c_str());
    return hMem;
  }
  if (fmt == 1 /*CF_TEXT*/) {
    SDL_SetClipboardText(static_cast<const char*>(hMem));
    return hMem;
  }
  return hMem;
}

// ---------------------------------------------------------------------------
// Rect & Geometry
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL u32_CopyRect(Rect32* dst, const Rect32* src) {
  if (!dst || !src) return 0;
  *dst = *src;
  return 1;
}
URN_MS_ABI BOOL u32_OffsetRect(Rect32* r, int32_t dx, int32_t dy) {
  if (!r) return 0;
  r->left += dx; r->right += dx; r->top += dy; r->bottom += dy;
  return 1;
}
URN_MS_ABI BOOL u32_PtInRect(const Rect32* r, uint64_t pt_packed) {
  if (!r) return 0;
  int32_t x = static_cast<int32_t>(pt_packed & 0xFFFFFFFFu);
  int32_t y = static_cast<int32_t>(pt_packed >> 32);
  return (x >= r->left && x < r->right && y >= r->top && y < r->bottom) ? 1 : 0;
}
URN_MS_ABI BOOL u32_ValidateRect(HWND, const Rect32*) { return 1; }

// ---------------------------------------------------------------------------
// Misc Window / Cursor / Focus / Message / Dialog APIs
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL u32_DestroyCursor(HANDLE) { return 1; }
URN_MS_ABI BOOL u32_DestroyIcon(HANDLE) { return 1; }
URN_MS_ABI BOOL u32_AllowSetForegroundWindow(DWORD) { return 1; }
URN_MS_ABI BOOL u32_DragDetect(HWND, uint64_t) { return 0; }
URN_MS_ABI uint32_t u32_GetCaretBlinkTime() { return 530; }

URN_MS_ABI BOOL u32_EnumWindows(void* cb_ptr, int64_t lparam) {
  if (!cb_ptr) return 0;
  using Cb = BOOL (URN_MS_ABI*)(HWND, int64_t);
  auto cb = reinterpret_cast<Cb>(cb_ptr);
  HWND hw = get_primary_hwnd();
  if (hw) cb(hw, lparam);
  return 1;
}

URN_MS_ABI int32_t u32_GetKeyNameTextW(int32_t lparam, LPWSTR out, int32_t n) {
  if (!out || n <= 0) return 0;
  const char* kn = ps2_lparam_to_key_name(static_cast<uint32_t>(lparam));
  char tmp[32];
  if (!kn) {
    uint32_t sc = (static_cast<uint32_t>(lparam) >> 16) & 0x1FFu;
    std::snprintf(tmp, sizeof(tmp), "Key_%u", sc);
    kn = tmp;
  }
  std::u16string w = utf::utf8_to_utf16(kn);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(w.size()), n - 1);
  std::memcpy(out, w.data(), static_cast<size_t>(copy) * sizeof(char16_t));
  out[copy] = 0;
  return copy;
}

URN_MS_ABI BOOL u32_GetKeyboardLayoutNameW(LPWSTR out) {
  if (!out) return 0;
  const char16_t kUs[] = u"00000409";
  std::memcpy(out, kUs, sizeof(kUs));
  return 1;
}

URN_MS_ABI HANDLE u32_GetThreadDesktop(DWORD) { return reinterpret_cast<HANDLE>(0x00DE0001ULL); }

URN_MS_ABI BOOL u32_GetUserObjectInformationA(HANDLE, int32_t idx, void* info, DWORD len, DWORD* needed) {
  if (idx == 2 /*UOI_NAME*/ || idx == 3 /*UOI_TYPE*/) {
    const char* s = (idx == 2) ? "Default" : "Desktop";
    DWORD need = static_cast<DWORD>(std::strlen(s) + 1);
    if (needed) *needed = need;
    if (!info || len < need) return 0;
    std::memcpy(info, s, need);
    return 1;
  }
  if (info && len >= 12) std::memset(info, 0, 12);
  if (needed) *needed = 12;
  return 1;
}

URN_MS_ABI int32_t u32_MessageBoxA(HWND, LPCSTR text, LPCSTR caption, uint32_t type) {
  URN_INFO("user32", "MessageBoxA('%s': '%s')", caption ? caption : "", text ? text : "");
  SDL_ShowSimpleMessageBox((type & 0x10u) ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION,
                            caption ? caption : "Urn", text ? text : "", nullptr);
  return 1; // IDOK
}

URN_MS_ABI DWORD u32_MsgWaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all,
                                               DWORD ms, DWORD /*wake_mask*/) {
  SDL_Event ev{};
  if (SDL_PollEvent(&ev)) {
    SDL_PushEvent(&ev);
    return count; // WAIT_OBJECT_0 + count (message available)
  }
  if (count > 0 && handles) {
    using WaitFn = DWORD (URN_MS_ABI*)(DWORD, const HANDLE*, BOOL, DWORD);
    if (auto* m = Runtime::instance().find_loaded_module("kernel32.dll")) {
      if (auto fn = reinterpret_cast<WaitFn>(Runtime::instance().get_proc_address(m, "WaitForMultipleObjects", 0, false, false))) {
        return fn(count, handles, wait_all, std::min<DWORD>(ms, 16u));
      }
    }
  }
  return 0x00000102u; // WAIT_TIMEOUT
}

URN_MS_ABI uint16_t u32_RegisterClassW(const void* wc) {
  if (!wc) return 0;
  static std::atomic<uint16_t> s_atom{0xC100u};
  return s_atom.fetch_add(1);
}

URN_MS_ABI uint32_t u32_RegisterWindowMessageA(LPCSTR name) {
  if (!name) return 0;
  std::lock_guard<std::mutex> lock(g_u32ex_mtx);
  auto [it, ins] = g_reg_msgs.emplace(name, g_next_reg_msg);
  if (ins) ++g_next_reg_msg;
  return it->second;
}

URN_MS_ABI int64_t u32_SendMessageTimeoutA(HWND hwnd, uint32_t msg, uint64_t wp, int64_t lp,
                                           uint32_t, uint32_t, uint64_t* res) {
  using Fn = int64_t (URN_MS_ABI*)(HWND, uint32_t, uint64_t, int64_t);
  int64_t r = 0;
  if (auto* m = Runtime::instance().find_loaded_module("user32.dll")) {
    if (auto fn = reinterpret_cast<Fn>(Runtime::instance().get_proc_address(m, "SendMessageW", 0, false, false))) {
      r = fn(hwnd, msg, wp, lp);
    }
  }
  if (res) *res = static_cast<uint64_t>(r);
  return 1;
}

URN_MS_ABI int64_t u32_DialogBoxParamW(HMODULE, LPCWSTR, HWND, void*, int64_t) { return 2; /* IDCANCEL */ }
URN_MS_ABI BOOL    u32_EndDialog(HWND, int64_t) { return 1; }
URN_MS_ABI int64_t u32_SendDlgItemMessageW(HWND, int32_t, uint32_t, uint64_t, int64_t) { return 0; }
URN_MS_ABI BOOL    u32_SetDlgItemTextW(HWND hwnd, int32_t id, LPCWSTR text) {
  std::lock_guard<std::mutex> lock(g_u32ex_mtx);
  uint64_t key = (reinterpret_cast<uintptr_t>(hwnd) << 16) ^ static_cast<uint32_t>(id);
  g_dlg_texts[key] = text ? std::u16string(text, w16len(text)) : std::u16string{};
  return 1;
}
URN_MS_ABI BOOL u32_SetDlgItemTextA(HWND hwnd, int32_t id, LPCSTR text) {
  std::u16string w = text ? utf::utf8_to_utf16(text) : std::u16string{};
  return u32_SetDlgItemTextW(hwnd, id, w.c_str());
}

// ---------------------------------------------------------------------------
// shell32.dll!SHFileOperationW (real std::filesystem copy/move/delete/rename)
// ---------------------------------------------------------------------------
struct SHFILEOPSTRUCTW64 {
  HWND    hwnd;
  uint32_t wFunc; // 1=MOVE, 2=COPY, 3=DELETE, 4=RENAME
  LPCWSTR pFrom;
  LPCWSTR pTo;
  uint16_t fFlags;
  BOOL    fAnyOperationsAborted;
  void*   hNameMappings;
  LPCWSTR lpszProgressTitle;
};

URN_MS_ABI int32_t sh32_SHFileOperationW(SHFILEOPSTRUCTW64* op) {
  if (!op || !op->pFrom) return 1;
  op->fAnyOperationsAborted = 0;
  std::vector<std::string> srcs;
  const char16_t* p = op->pFrom;
  while (*p) {
    size_t len = w16len(p);
    srcs.push_back(utf::utf16_to_utf8(std::u16string_view(p, len)));
    p += len + 1;
  }
  std::string dst_str;
  if (op->pTo && *op->pTo) {
    dst_str = utf::utf16_to_utf8(std::u16string_view(op->pTo, w16len(op->pTo)));
  }
  std::error_code ec;
  for (const auto& s : srcs) {
    fs::path hs = Runtime::instance().vfs.to_host_path(s, false);
    if (op->wFunc == 3 /*FO_DELETE*/) {
      fs::remove_all(hs, ec);
    } else if ((op->wFunc == 1 /*FO_MOVE*/ || op->wFunc == 4 /*FO_RENAME*/) && !dst_str.empty()) {
      fs::path hd = Runtime::instance().vfs.to_host_path(dst_str, true);
      fs::rename(hs, hd, ec);
      if (ec) {
        ec.clear();
        fs::copy(hs, hd, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::remove_all(hs, ec);
      }
    } else if (op->wFunc == 2 /*FO_COPY*/ && !dst_str.empty()) {
      fs::path hd = Runtime::instance().vfs.to_host_path(dst_str, true);
      fs::copy(hs, hd, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    }
  }
  return ec ? 1 : 0;
}

// ---------------------------------------------------------------------------
// imm32.dll (4 functions)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL imm_AssociateContextEx(HWND, HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL imm_GetConversionStatus(HANDLE, DWORD* conv, DWORD* sent) {
  if (conv) *conv = 0;
  if (sent) *sent = 0;
  return 1;
}
URN_MS_ABI BOOL imm_NotifyIME(HANDLE, DWORD, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL imm_SetCompositionStringW(HANDLE, DWORD, LPCVOID, DWORD, LPCVOID, DWORD) { return 1; }

} // namespace

void register_user32_extra(Runtime& rt) {
  rt.register_api("user32.dll",  "OpenClipboard",              reinterpret_cast<void*>(&u32_OpenClipboard));
  rt.register_api("user32.dll",  "CloseClipboard",             reinterpret_cast<void*>(&u32_CloseClipboard));
  rt.register_api("user32.dll",  "EmptyClipboard",             reinterpret_cast<void*>(&u32_EmptyClipboard));
  rt.register_api("user32.dll",  "IsClipboardFormatAvailable", reinterpret_cast<void*>(&u32_IsClipboardFormatAvailable));
  rt.register_api("user32.dll",  "GetClipboardData",           reinterpret_cast<void*>(&u32_GetClipboardData));
  rt.register_api("user32.dll",  "SetClipboardData",           reinterpret_cast<void*>(&u32_SetClipboardData));
  rt.register_api("user32.dll",  "CopyRect",                   reinterpret_cast<void*>(&u32_CopyRect));
  rt.register_api("user32.dll",  "OffsetRect",                 reinterpret_cast<void*>(&u32_OffsetRect));
  rt.register_api("user32.dll",  "PtInRect",                   reinterpret_cast<void*>(&u32_PtInRect));
  rt.register_api("user32.dll",  "ValidateRect",               reinterpret_cast<void*>(&u32_ValidateRect));
  rt.register_api("user32.dll",  "DestroyCursor",              reinterpret_cast<void*>(&u32_DestroyCursor));
  rt.register_api("user32.dll",  "DestroyIcon",                reinterpret_cast<void*>(&u32_DestroyIcon));
  rt.register_api("user32.dll",  "AllowSetForegroundWindow",   reinterpret_cast<void*>(&u32_AllowSetForegroundWindow));
  rt.register_api("user32.dll",  "DragDetect",                 reinterpret_cast<void*>(&u32_DragDetect));
  rt.register_api("user32.dll",  "EnumWindows",                reinterpret_cast<void*>(&u32_EnumWindows));
  rt.register_api("user32.dll",  "GetCaretBlinkTime",          reinterpret_cast<void*>(&u32_GetCaretBlinkTime));
  rt.register_api("user32.dll",  "GetKeyNameTextW",            reinterpret_cast<void*>(&u32_GetKeyNameTextW));
  rt.register_api("user32.dll",  "GetKeyboardLayoutNameW",     reinterpret_cast<void*>(&u32_GetKeyboardLayoutNameW));
  rt.register_api("user32.dll",  "GetThreadDesktop",           reinterpret_cast<void*>(&u32_GetThreadDesktop));
  rt.register_api("user32.dll",  "GetUserObjectInformationA",  reinterpret_cast<void*>(&u32_GetUserObjectInformationA));
  rt.register_api("user32.dll",  "MessageBoxA",                reinterpret_cast<void*>(&u32_MessageBoxA));
  rt.register_api("user32.dll",  "MsgWaitForMultipleObjects",  reinterpret_cast<void*>(&u32_MsgWaitForMultipleObjects));
  rt.register_api("user32.dll",  "RegisterClassW",             reinterpret_cast<void*>(&u32_RegisterClassW));
  rt.register_api("user32.dll",  "RegisterWindowMessageA",     reinterpret_cast<void*>(&u32_RegisterWindowMessageA));
  rt.register_api("user32.dll",  "SendMessageTimeoutA",        reinterpret_cast<void*>(&u32_SendMessageTimeoutA));
  rt.register_api("user32.dll",  "DialogBoxParamW",            reinterpret_cast<void*>(&u32_DialogBoxParamW));
  rt.register_api("user32.dll",  "EndDialog",                  reinterpret_cast<void*>(&u32_EndDialog));
  rt.register_api("user32.dll",  "SendDlgItemMessageW",        reinterpret_cast<void*>(&u32_SendDlgItemMessageW));
  rt.register_api("user32.dll",  "SetDlgItemTextA",            reinterpret_cast<void*>(&u32_SetDlgItemTextA));
  rt.register_api("user32.dll",  "SetDlgItemTextW",            reinterpret_cast<void*>(&u32_SetDlgItemTextW));
  rt.register_api("shell32.dll", "SHFileOperationW",           reinterpret_cast<void*>(&sh32_SHFileOperationW));
  rt.register_api("imm32.dll",   "ImmAssociateContextEx",      reinterpret_cast<void*>(&imm_AssociateContextEx));
  rt.register_api("imm32.dll",   "ImmGetConversionStatus",     reinterpret_cast<void*>(&imm_GetConversionStatus));
  rt.register_api("imm32.dll",   "ImmNotifyIME",               reinterpret_cast<void*>(&imm_NotifyIME));
  rt.register_api("imm32.dll",   "ImmSetCompositionStringW",   reinterpret_cast<void*>(&imm_SetCompositionStringW));
}

} // namespace urn::win32
