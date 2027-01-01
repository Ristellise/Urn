#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "ashes/wm/user32_win.hpp"
#include "ashes/input/input_sdl.hpp"
#include "ashes/wm/wm_core.hpp"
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
    std::string u8 = utf::wstr_to_utf8(ws);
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
uint32_t w32_DragDetect(const uint32_t*, cpu::Guest32Regs*) { return 0; }
URN_MS_ABI uint32_t u32_GetCaretBlinkTime() { return 530; }

URN_MS_ABI BOOL u32_EnumWindows(void* cb_ptr, int64_t lparam) {
  if (!cb_ptr) return 0;
  wm::enum_all_windows(/*is_32bit=*/false, reinterpret_cast<uint64_t>(cb_ptr), static_cast<uint64_t>(lparam));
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

URN_MS_ABI int32_t u32_MessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, uint32_t type) {
  std::string cap = caption ? utf::ansi_to_utf8(caption) : "";
  std::string txt = text ? utf::ansi_to_utf8(text) : "";
  return wm::show_message_box(wm::handle_to_hwnd(hwnd), txt, cap, type);
}

URN_MS_ABI int32_t u32_MessageBoxExA(HWND hwnd, LPCSTR text, LPCSTR caption, uint32_t type, uint16_t /*lang*/) {
  return u32_MessageBoxA(hwnd, text, caption, type);
}

URN_MS_ABI DWORD u32_MsgWaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all,
                                               DWORD ms, DWORD /*wake_mask*/) {
  return wm::msg_wait_multiple(count, const_cast<void* const*>(handles), wait_all != 0, ms);
}

URN_MS_ABI DWORD u32_MsgWaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, DWORD ms,
                                                 DWORD /*wake_mask*/, DWORD flags) {
  return wm::msg_wait_multiple(count, const_cast<void* const*>(handles), (flags & 1u) != 0, ms);
}

URN_MS_ABI uint16_t u32_RegisterClassW(const void* wc_raw) {
  if (!wc_raw) return 0;
  struct WNDCLASSW64 {
    uint32_t style, pad0;
    void* lpfnWndProc;
    int32_t cbClsExtra, cbWndExtra;
    HANDLE hInstance, hIcon, hCursor, hbrBackground;
    LPCWSTR lpszMenuName, lpszClassName;
  };
  const auto* wc = static_cast<const WNDCLASSW64*>(wc_raw);
  if (!wc->lpszClassName) return 0;
  std::string cname = utf::wstr_to_lower_utf8(wc->lpszClassName);
  return wm::register_window_class(cname, reinterpret_cast<uint64_t>(wc->lpfnWndProc), /*is_32bit=*/false);
}

URN_MS_ABI uint32_t u32_RegisterWindowMessageA(LPCSTR name) {
  return name ? wm::register_window_message(name) : 0;
}

URN_MS_ABI uint32_t u32_RegisterWindowMessageW(LPCWSTR name) {
  if (!name) return 0;
  return wm::register_window_message(utf::wstr_to_utf8(name));
}

URN_MS_ABI int64_t u32_SendMessageTimeoutA(HWND hwnd, uint32_t msg, uint64_t wp, int64_t lp,
                                           uint32_t, uint32_t, uint64_t* res) {
  using Fn = int64_t (URN_MS_ABI*)(HWND, uint32_t, uint64_t, int64_t);
  int64_t r = 0;
  if (auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("user32.dll", "SendMessageW"))) {
    r = fn(hwnd, msg, wp, lp);
  }
  if (res) *res = static_cast<uint64_t>(r);
  return 1;
}

URN_MS_ABI int64_t u32_DialogBoxParamW(HMODULE, LPCWSTR, HWND parent, void* dlgproc, int64_t init) {
  return wm::run_modal_dialog(wm::handle_to_hwnd(parent), reinterpret_cast<uint64_t>(dlgproc), init, false);
}
URN_MS_ABI BOOL    u32_EndDialog(HWND hdlg, int64_t res) {
  return wm::end_modal_dialog(wm::handle_to_hwnd(hdlg), res) ? 1 : 0;
}
URN_MS_ABI int64_t u32_SendDlgItemMessageW(HWND hdlg, int32_t id, uint32_t msg, uint64_t wp, int64_t lp) {
  return wm::dlg_send_item_message(wm::handle_to_hwnd(hdlg), id, msg, wp, lp);
}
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
    dst_str = utf::wstr_to_utf8(op->pTo);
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

uint32_t w32_SHFileOperationW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 1;
#pragma pack(push, 1)
  struct SHFILEOPSTRUCTW32 {
    uint32_t hwnd, wFunc, pFrom, pTo;
    uint16_t fFlags;
    int32_t  fAnyOperationsAborted;
    uint32_t hNameMappings, lpszProgressTitle;
  };
#pragma pack(pop)
  auto* op32 = static_cast<SHFILEOPSTRUCTW32*>(p32(a[0]));
  SHFILEOPSTRUCTW64 op64{};
  op64.wFunc  = op32->wFunc;
  op64.pFrom  = static_cast<LPCWSTR>(p32(op32->pFrom));
  op64.pTo    = static_cast<LPCWSTR>(p32(op32->pTo));
  op64.fFlags = op32->fFlags;
  int32_t rc = sh32_SHFileOperationW(&op64);
  op32->fAnyOperationsAborted = op64.fAnyOperationsAborted;
  return static_cast<uint32_t>(rc);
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

URN_MS_ABI int64_t u32_DialogBoxParamA(HANDLE, LPCSTR, HANDLE parent, void* dlgproc, int64_t init_param) {
  return wm::run_modal_dialog(wm::handle_to_hwnd(parent), reinterpret_cast<uint64_t>(dlgproc), init_param, /*is_32bit=*/false);
}
URN_MS_ABI int64_t u32_DialogBoxIndirectParamW(HANDLE, const void*, HANDLE parent, void* dlgproc, int64_t init_param) {
  return wm::run_modal_dialog(wm::handle_to_hwnd(parent), reinterpret_cast<uint64_t>(dlgproc), init_param, /*is_32bit=*/false);
}
URN_MS_ABI HANDLE u32_GetDlgItem(HANDLE hdlg, int32_t id) {
  uint32_t h = wm::handle_to_hwnd(hdlg);
  return h ? wm::hwnd_to_handle((h & 0xFFFF0000u) | (static_cast<uint32_t>(id) & 0xFFFFu)) : nullptr;
}
URN_MS_ABI int32_t u32_GetDlgCtrlID(HANDLE hctrl) { return static_cast<int32_t>(wm::handle_to_hwnd(hctrl) & 0xFFFFu); }
URN_MS_ABI BOOL u32_CheckDlgButton(HANDLE hdlg, int32_t id, uint32_t state) {
  return wm::dlg_check_button(wm::handle_to_hwnd(hdlg), id, state) ? 1 : 0;
}
URN_MS_ABI uint32_t u32_IsDlgButtonChecked(HANDLE hdlg, int32_t id) {
  return wm::dlg_is_button_checked(wm::handle_to_hwnd(hdlg), id);
}
URN_MS_ABI BOOL u32_CheckRadioButton(HANDLE hdlg, int32_t first_id, int32_t last_id, int32_t check_id) {
  return wm::dlg_check_radio_button(wm::handle_to_hwnd(hdlg), first_id, last_id, check_id) ? 1 : 0;
}
URN_MS_ABI int32_t u32_ChangeDisplaySettings(void*, DWORD) { return 0; /*DISP_CHANGE_SUCCESSFUL*/ }
URN_MS_ABI int32_t u32_ChangeDisplaySettingsEx(const void*, void*, HANDLE, DWORD, void*) { return 0; }
URN_MS_ABI LPSTR u32_CharLowerA(LPSTR s) {
  uintptr_t v = reinterpret_cast<uintptr_t>(s);
  if (v < 0x10000ULL) return reinterpret_cast<LPSTR>(static_cast<uintptr_t>(std::tolower(static_cast<unsigned char>(v))));
  for (char* p = s; *p; ++p) *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
  return s;
}
URN_MS_ABI LPSTR u32_CharUpperA(LPSTR s) {
  uintptr_t v = reinterpret_cast<uintptr_t>(s);
  if (v < 0x10000ULL) return reinterpret_cast<LPSTR>(static_cast<uintptr_t>(std::toupper(static_cast<unsigned char>(v))));
  for (char* p = s; *p; ++p) *p = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
  return s;
}
URN_MS_ABI LPWSTR u32_CharLowerW(LPWSTR s) {
  uintptr_t v = reinterpret_cast<uintptr_t>(s);
  if (v < 0x10000ULL) return reinterpret_cast<LPWSTR>((v >= 'A' && v <= 'Z') ? (v + 32) : v);
  for (char16_t* p = s; *p; ++p) if (*p >= u'A' && *p <= u'Z') *p = static_cast<char16_t>(*p + 32);
  return s;
}
URN_MS_ABI LPWSTR u32_CharUpperW(LPWSTR s) {
  uintptr_t v = reinterpret_cast<uintptr_t>(s);
  if (v < 0x10000ULL) return reinterpret_cast<LPWSTR>((v >= 'a' && v <= 'z') ? (v - 32) : v);
  for (char16_t* p = s; *p; ++p) if (*p >= u'a' && *p <= u'z') *p = static_cast<char16_t>(*p - 32);
  return s;
}
URN_MS_ABI HANDLE u32_BeginPaint(HANDLE hwnd, void* lpPaint) {
  if (lpPaint) {
    std::memset(lpPaint, 0, 72);
    int32_t w = 1280, h = 720;
    wm::get_client_rect(wm::handle_to_hwnd(hwnd), &w, &h);
    auto* p = static_cast<uint8_t*>(lpPaint);
    uint64_t hdc = 0x00DC0001ULL;
    std::memcpy(p + 0, &hdc, 8);
    int32_t rc[4] = {0, 0, w, h};
    std::memcpy(p + 12, rc, 16);
  }
  return reinterpret_cast<HANDLE>(0x00DC0001ULL);
}
URN_MS_ABI BOOL u32_EndPaint(HANDLE, const void*) { return 1; }

} // namespace

void register_user32_extra(Runtime& rt) {
  rt.register_api("user32.dll",  "OpenClipboard",              &u32_OpenClipboard);
  rt.register_api("user32.dll",  "CloseClipboard",             &u32_CloseClipboard);
  rt.register_api("user32.dll",  "EmptyClipboard",             &u32_EmptyClipboard);
  rt.register_api("user32.dll",  "IsClipboardFormatAvailable", &u32_IsClipboardFormatAvailable);
  rt.register_api("user32.dll",  "GetClipboardData",           &u32_GetClipboardData);
  rt.register_api("user32.dll",  "SetClipboardData",           &u32_SetClipboardData);
  rt.register_api("user32.dll",  "CopyRect",                   &u32_CopyRect);
  rt.register_api("user32.dll",  "OffsetRect",                 &u32_OffsetRect);
  rt.register_api("user32.dll",  "PtInRect",                   &u32_PtInRect);
  rt.register_api("user32.dll",  "ValidateRect",               &u32_ValidateRect);
  rt.register_api_both("user32.dll", "DestroyCursor",            &u32_DestroyCursor);
  rt.register_api_both("user32.dll", "DestroyIcon",              &u32_DestroyIcon);
  rt.register_api_both("user32.dll", "AllowSetForegroundWindow", &u32_AllowSetForegroundWindow);
  rt.register_api_with_32("user32.dll", "DragDetect", &u32_DragDetect, 3, w32_DragDetect);
  rt.register_api("user32.dll",  "EnumWindows",                &u32_EnumWindows);
  rt.register_api_both("user32.dll", "GetCaretBlinkTime",        &u32_GetCaretBlinkTime);
  rt.register_api("user32.dll",  "GetKeyNameTextW",            &u32_GetKeyNameTextW);
  rt.register_api_both("user32.dll", "GetKeyboardLayoutNameW",   &u32_GetKeyboardLayoutNameW);
  rt.register_api_both("user32.dll", "GetThreadDesktop",       &u32_GetThreadDesktop);
  rt.register_api("user32.dll",  "GetUserObjectInformationA",  &u32_GetUserObjectInformationA);
  rt.register_api("user32.dll",  "MessageBoxA",                &u32_MessageBoxA);
  rt.register_api("user32.dll",  "MessageBoxExA",              &u32_MessageBoxExA);
  rt.register_api("user32.dll",  "MsgWaitForMultipleObjects",   &u32_MsgWaitForMultipleObjects);
  rt.register_api("user32.dll",  "MsgWaitForMultipleObjectsEx", &u32_MsgWaitForMultipleObjectsEx);
  rt.register_api("user32.dll",  "RegisterClassW",              &u32_RegisterClassW);
  rt.register_api("user32.dll",  "RegisterWindowMessageA",      &u32_RegisterWindowMessageA);
  rt.register_api("user32.dll",  "RegisterWindowMessageW",      &u32_RegisterWindowMessageW);
  rt.register_api("user32.dll",  "SendMessageTimeoutA",        &u32_SendMessageTimeoutA);
  rt.register_api("user32.dll",  "DialogBoxParamW",            &u32_DialogBoxParamW);
  rt.register_api("user32.dll",  "DialogBoxParamA",            &u32_DialogBoxParamA);
  rt.register_api("user32.dll",  "DialogBoxIndirectParamW",    &u32_DialogBoxIndirectParamW);
  rt.register_api("user32.dll",  "DialogBoxIndirectParamA",    &u32_DialogBoxIndirectParamW);
  rt.register_api("user32.dll",  "EndDialog",                  &u32_EndDialog);
  rt.register_api("user32.dll",  "GetDlgItem",                 &u32_GetDlgItem);
  rt.register_api("user32.dll",  "GetDlgCtrlID",               &u32_GetDlgCtrlID);
  rt.register_api("user32.dll",  "CheckDlgButton",             &u32_CheckDlgButton);
  rt.register_api("user32.dll",  "IsDlgButtonChecked",         &u32_IsDlgButtonChecked);
  rt.register_api("user32.dll",  "CheckRadioButton",           &u32_CheckRadioButton);
  rt.register_api("user32.dll",  "ChangeDisplaySettingsA",     &u32_ChangeDisplaySettings);
  rt.register_api("user32.dll",  "ChangeDisplaySettingsW",     &u32_ChangeDisplaySettings);
  rt.register_api("user32.dll",  "ChangeDisplaySettingsExA",   &u32_ChangeDisplaySettingsEx);
  rt.register_api("user32.dll",  "ChangeDisplaySettingsExW",   &u32_ChangeDisplaySettingsEx);
  rt.register_api("user32.dll",  "CharLowerA",                 &u32_CharLowerA);
  rt.register_api("user32.dll",  "CharUpperA",                 &u32_CharUpperA);
  rt.register_api("user32.dll",  "CharLowerW",                 &u32_CharLowerW);
  rt.register_api("user32.dll",  "CharUpperW",                 &u32_CharUpperW);
  rt.register_api("user32.dll",  "BeginPaint",                 &u32_BeginPaint);
  rt.register_api("user32.dll",  "EndPaint",                   &u32_EndPaint);
  rt.register_api("user32.dll",  "SendDlgItemMessageW",        &u32_SendDlgItemMessageW);
  rt.register_api("user32.dll",  "SetDlgItemTextA",            &u32_SetDlgItemTextA);
  rt.register_api("user32.dll",  "SetDlgItemTextW",            &u32_SetDlgItemTextW);
  rt.register_api_with_32("shell32.dll", "SHFileOperationW",        &sh32_SHFileOperationW, 1, w32_SHFileOperationW);
  rt.register_api_both("imm32.dll",      "ImmAssociateContextEx",   &imm_AssociateContextEx);
  rt.register_api_both("imm32.dll",      "ImmGetConversionStatus",  &imm_GetConversionStatus);
  rt.register_api_both("imm32.dll",      "ImmNotifyIME",            &imm_NotifyIME);
  rt.register_api_both("imm32.dll",      "ImmSetCompositionStringW",&imm_SetCompositionStringW);
}

} // namespace urn::win32
