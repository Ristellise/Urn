#include "omg64/bridge.hpp"
#include "ashes/wm/user32_win.hpp"
#include "ashes/wm/wm_core.hpp"
#include "ashes/input/input_sdl.hpp"
#include "ashes/wm/sdl_icon_cursor.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace urn::win32 {

namespace {

const HANDLE kPrimaryMonitor = reinterpret_cast<HANDLE>(0x00010001ULL);

struct RECT { int32_t left, top, right, bottom; };
struct POINT { int32_t x, y; };

struct WNDCLASSEXW {
  uint32_t cbSize, style;
  void* lpfnWndProc;
  int32_t cbClsExtra, cbWndExtra;
  HANDLE hInstance, hIcon, hCursor, hbrBackground;
  LPCWSTR lpszMenuName, lpszClassName;
  HANDLE hIconSm;
};

struct WNDCLASSEXA {
  uint32_t cbSize, style;
  void* lpfnWndProc;
  int32_t cbClsExtra, cbWndExtra;
  HANDLE hInstance, hIcon, hCursor, hbrBackground;
  LPCSTR lpszMenuName, lpszClassName;
  HANDLE hIconSm;
};

struct WNDCLASSW_64 {
  uint32_t style;
  void* lpfnWndProc;
  int32_t cbClsExtra, cbWndExtra;
  HANDLE hInstance, hIcon, hCursor, hbrBackground;
  LPCWSTR lpszMenuName, lpszClassName;
};

struct WNDCLASSA_64 {
  uint32_t style;
  void* lpfnWndProc;
  int32_t cbClsExtra, cbWndExtra;
  HANDLE hInstance, hIcon, hCursor, hbrBackground;
  LPCSTR lpszMenuName, lpszClassName;
};

struct MSG64 {
  HANDLE hwnd;
  DWORD message, pad0;
  uint64_t wParam;
  int64_t lParam;
  DWORD time;
  POINT pt;
  DWORD lPrivate;
};

struct MONITORINFOEXW {
  DWORD cbSize;
  RECT rcMonitor, rcWork;
  DWORD dwFlags;
  char16_t szDevice[32];
};

struct MONITORINFOEXA {
  DWORD cbSize;
  RECT rcMonitor, rcWork;
  DWORD dwFlags;
  char szDevice[32];
};

uint32_t hw32(HANDLE h) { return wm::handle_to_hwnd(h); }
HANDLE   hw64(uint32_t id) { return wm::hwnd_to_handle(id); }

URN_MS_ABI int32_t u32_GetSystemMetrics(int32_t idx) { return wm::get_system_metric(idx); }

URN_MS_ABI WORD u32_RegisterClassExW(const WNDCLASSEXW* wc) {
  if (!wc || !wc->lpszClassName) return 0;
  std::string cname = utf::wstr_to_lower_utf8(wc->lpszClassName);
  return wm::register_window_class(cname, reinterpret_cast<uint64_t>(wc->lpfnWndProc), /*is_32bit=*/false);
}

URN_MS_ABI WORD u32_RegisterClassExA(const WNDCLASSEXA* wc) {
  if (!wc || !wc->lpszClassName) return 0;
  std::string cname = utf::ascii_lower(utf::ansi_to_utf8(wc->lpszClassName));
  return wm::register_window_class(cname, reinterpret_cast<uint64_t>(wc->lpfnWndProc), /*is_32bit=*/false);
}

URN_MS_ABI WORD u32_RegisterClassW(const WNDCLASSW_64* wc) {
  if (!wc || !wc->lpszClassName) return 0;
  std::string cname = utf::wstr_to_lower_utf8(wc->lpszClassName);
  return wm::register_window_class(cname, reinterpret_cast<uint64_t>(wc->lpfnWndProc), /*is_32bit=*/false);
}

URN_MS_ABI WORD u32_RegisterClassA(const WNDCLASSA_64* wc) {
  if (!wc || !wc->lpszClassName) return 0;
  std::string cname = utf::ascii_lower(utf::ansi_to_utf8(wc->lpszClassName));
  return wm::register_window_class(cname, reinterpret_cast<uint64_t>(wc->lpfnWndProc), /*is_32bit=*/false);
}

URN_MS_ABI BOOL u32_GetClassInfoExW(HANDLE hinst, LPCWSTR cls, WNDCLASSEXW* out) {
  if (!cls || !out) return 0;
  std::string cname;
  if (reinterpret_cast<uintptr_t>(cls) < 0x10000ULL) {
    cname = wm::resolve_atom_class_name(static_cast<uint16_t>(reinterpret_cast<uintptr_t>(cls)));
  } else {
    cname = utf::wstr_to_lower_utf8(cls);
  }
  uint64_t wp = 0;
  if (!wm::get_window_class_info(cname, &wp)) return 0;
  uint32_t sz = out->cbSize ? out->cbSize : sizeof(WNDCLASSEXW);
  std::memset(out, 0, sizeof(WNDCLASSEXW));
  out->cbSize = sz;
  out->lpfnWndProc = reinterpret_cast<void*>(wp);
  out->hInstance = hinst;
  out->lpszClassName = cls;
  return 1;
}

URN_MS_ABI BOOL u32_GetClassInfoExA(HANDLE hinst, LPCSTR cls, WNDCLASSEXA* out) {
  if (!cls || !out) return 0;
  std::string cname;
  if (reinterpret_cast<uintptr_t>(cls) < 0x10000ULL) {
    cname = wm::resolve_atom_class_name(static_cast<uint16_t>(reinterpret_cast<uintptr_t>(cls)));
  } else {
    cname = utf::ascii_lower(utf::ansi_to_utf8(cls));
  }
  uint64_t wp = 0;
  if (!wm::get_window_class_info(cname, &wp)) return 0;
  uint32_t sz = out->cbSize ? out->cbSize : sizeof(WNDCLASSEXA);
  std::memset(out, 0, sizeof(WNDCLASSEXA));
  out->cbSize = sz;
  out->lpfnWndProc = reinterpret_cast<void*>(wp);
  out->hInstance = hinst;
  out->lpszClassName = cls;
  return 1;
}

URN_MS_ABI BOOL u32_UnregisterClassW(LPCWSTR name, HANDLE) {
  if (!name) return 1;
  std::string cname = utf::wstr_to_lower_utf8(name);
  wm::unregister_window_class(cname);
  return 1;
}

URN_MS_ABI BOOL u32_UnregisterClassA(LPCSTR name, HANDLE) {
  if (!name) return 1;
  std::string cname = utf::ascii_lower(utf::ansi_to_utf8(name));
  wm::unregister_window_class(cname);
  return 1;
}

URN_MS_ABI int64_t u32_DefWindowProcW(HANDLE hwnd, DWORD msg, uint64_t wp, int64_t lp) {
  return wm::def_window_proc(hw32(hwnd), msg, wp, lp);
}

URN_MS_ABI int64_t u32_CallWindowProcW(void* prev, HANDLE hwnd, DWORD msg, uint64_t wp, int64_t lp) {
  if (!prev) return wm::def_window_proc(hw32(hwnd), msg, wp, lp);
  return static_cast<int64_t>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(prev), reinterpret_cast<uint64_t>(hwnd),
      static_cast<uint64_t>(msg), wp, static_cast<uint64_t>(lp)));
}

URN_MS_ABI HANDLE u32_CreateWindowExW(DWORD ex_style, LPCWSTR cls, LPCWSTR title, DWORD style,
                                      int32_t x, int32_t y, int32_t w, int32_t h,
                                      HANDLE parent, HANDLE menu, HANDLE inst, LPVOID param) {
  wm::WindowCreateSpec spec{};
  spec.is_32bit = false;
  spec.ex_style = ex_style;
  if (reinterpret_cast<uintptr_t>(cls) != 0 && reinterpret_cast<uintptr_t>(cls) < 0x10000ULL) {
    spec.class_lower = wm::resolve_atom_class_name(static_cast<uint16_t>(reinterpret_cast<uintptr_t>(cls)));
  } else if (cls) {
    spec.class_lower = utf::wstr_to_lower_utf8(cls);
  }
  spec.title_utf8 = title ? utf::wstr_to_utf8(title) : "Urn";
  spec.style = style;
  spec.x = x; spec.y = y; spec.width = w; spec.height = h;
  spec.parent_hwnd  = hw32(parent);
  spec.menu         = reinterpret_cast<uint64_t>(menu);
  spec.hinstance    = reinterpret_cast<uint64_t>(inst);
  spec.create_param = reinterpret_cast<uint64_t>(param);
  spec.raw_class64  = reinterpret_cast<uint64_t>(cls);
  spec.raw_title64  = reinterpret_cast<uint64_t>(title);
  return hw64(wm::create_window(spec));
}

URN_MS_ABI HANDLE u32_CreateWindowExA(DWORD ex_style, LPCSTR cls, LPCSTR title, DWORD style,
                                      int32_t x, int32_t y, int32_t w, int32_t h,
                                      HANDLE parent, HANDLE menu, HANDLE inst, LPVOID param) {
  wm::WindowCreateSpec spec{};
  spec.is_32bit = false;
  spec.ex_style = ex_style;
  if (reinterpret_cast<uintptr_t>(cls) != 0 && reinterpret_cast<uintptr_t>(cls) < 0x10000ULL) {
    spec.class_lower = wm::resolve_atom_class_name(static_cast<uint16_t>(reinterpret_cast<uintptr_t>(cls)));
  } else if (cls) {
    spec.class_lower = utf::ascii_lower(utf::ansi_to_utf8(cls));
  }
  spec.title_utf8 = title ? utf::ansi_to_utf8(title) : "Urn";
  spec.style = style;
  spec.x = x; spec.y = y; spec.width = w; spec.height = h;
  spec.parent_hwnd  = hw32(parent);
  spec.menu         = reinterpret_cast<uint64_t>(menu);
  spec.hinstance    = reinterpret_cast<uint64_t>(inst);
  spec.create_param = reinterpret_cast<uint64_t>(param);
  spec.raw_class64  = reinterpret_cast<uint64_t>(cls);
  spec.raw_title64  = reinterpret_cast<uint64_t>(title);
  return hw64(wm::create_window(spec));
}

URN_MS_ABI LPWSTR u32_CharNextW(LPCWSTR s) {
  if (!s) return nullptr;
  return const_cast<LPWSTR>(*s ? (s + 1) : s);
}
URN_MS_ABI LPSTR u32_CharNextA(LPCSTR s) {
  if (!s) return nullptr;
  if (!*s) return const_cast<LPSTR>(s);
  uint8_t c = static_cast<uint8_t>(*s);
  // Advance past Shift-JIS lead byte if present
  if (((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) && s[1] != 0) {
    return const_cast<LPSTR>(s + 2);
  }
  return const_cast<LPSTR>(s + 1);
}
URN_MS_ABI LPWSTR u32_CharPrevW(LPCWSTR start, LPCWSTR cur) {
  return const_cast<LPWSTR>((cur && start && cur > start) ? (cur - 1) : start);
}
URN_MS_ABI LPSTR u32_CharPrevA(LPCSTR start, LPCSTR cur) {
  return const_cast<LPSTR>((cur && start && cur > start) ? (cur - 1) : start);
}
URN_MS_ABI HANDLE u32_GetProcessWindowStation() { return reinterpret_cast<HANDLE>(0x00020001ULL); }
URN_MS_ABI HANDLE u32_CreateWindowStationW(LPCWSTR, DWORD, DWORD, void*) { return reinterpret_cast<HANDLE>(0x00020002ULL); }
URN_MS_ABI BOOL   u32_CloseWindowStation(HANDLE) { return 1; }
URN_MS_ABI BOOL   u32_SetProcessWindowStation(HANDLE) { return 1; }
URN_MS_ABI HANDLE u32_CreateDesktopW(LPCWSTR, LPCWSTR, void*, DWORD, DWORD, void*) { return reinterpret_cast<HANDLE>(0x00DE0002ULL); }
URN_MS_ABI BOOL   u32_CloseDesktop(HANDLE) { return 1; }
URN_MS_ABI BOOL u32_GetUserObjectInformationW(HANDLE, int32_t idx, void* info, DWORD len, DWORD* needed) {
  if (idx == 1 /*UOI_FLAGS*/) {
    if (needed) *needed = 12;
    if (info && len >= 12) {
      auto* d = static_cast<DWORD*>(info);
      d[0] = 0; d[1] = 0; d[2] = 1 /*WSF_VISIBLE*/;
      return 1;
    }
    return 0;
  }
  const char16_t name[] = u"WinSta0";
  if (needed) *needed = sizeof(name);
  if (info && len >= sizeof(name)) { std::memcpy(info, name, sizeof(name)); return 1; }
  return 0;
}
URN_MS_ABI BOOL u32_GetUserObjectInformationA(HANDLE, int32_t idx, void* info, DWORD len, DWORD* needed) {
  if (idx == 1) return u32_GetUserObjectInformationW(nullptr, idx, info, len, needed);
  const char name[] = "WinSta0";
  if (needed) *needed = sizeof(name);
  if (info && len >= sizeof(name)) { std::memcpy(info, name, sizeof(name)); return 1; }
  return 0;
}

URN_MS_ABI BOOL u32_DestroyWindow(HANDLE h)          { wm::destroy_window(hw32(h)); return 1; }
URN_MS_ABI BOOL u32_ShowWindow(HANDLE h, int32_t c)  { wm::show_window(hw32(h), c); return 1; }
URN_MS_ABI BOOL u32_UpdateWindow(HANDLE h)           { wm::update_window_now(hw32(h)); return 1; }
URN_MS_ABI BOOL u32_IsWindow(HANDLE h)               { return wm::is_window(hw32(h)) ? 1 : 0; }
URN_MS_ABI BOOL u32_IsWindowVisible(HANDLE h)        { return wm::is_window_visible(hw32(h)) ? 1 : 0; }
URN_MS_ABI BOOL u32_IsIconic(HANDLE h)               { return wm::is_window_iconic(hw32(h)) ? 1 : 0; }
URN_MS_ABI BOOL u32_SetForegroundWindow(HANDLE h)    { wm::set_focus_hwnd(hw32(h)); return 1; }
URN_MS_ABI HANDLE u32_GetForegroundWindow()          { return hw64(wm::get_focus_hwnd()); }
URN_MS_ABI HANDLE u32_GetActiveWindow()              { return hw64(wm::get_focus_hwnd()); }
URN_MS_ABI HANDLE u32_GetFocus()                     { return hw64(wm::get_focus_hwnd()); }
URN_MS_ABI HANDLE u32_SetFocus(HANDLE h)             { return hw64(wm::set_focus_hwnd(hw32(h))); }

URN_MS_ABI BOOL u32_GetClientRect(HANDLE hwnd, RECT* rc) {
  if (!rc) return 0;
  int32_t w = 1280, h = 720;
  wm::get_client_rect(hw32(hwnd), &w, &h);
  *rc = RECT{0, 0, w, h};
  return 1;
}
URN_MS_ABI BOOL u32_GetWindowRect(HANDLE h, RECT* rc) {
  if (!rc) return 0;
  wm::get_window_rect(hw32(h), &rc->left, &rc->top, &rc->right, &rc->bottom);
  return 1;
}
URN_MS_ABI BOOL u32_AdjustWindowRectEx(RECT*, DWORD, BOOL, DWORD) { return 1; }

URN_MS_ABI BOOL u32_SetWindowPos(HANDLE h, HANDLE, int32_t x, int32_t y, int32_t cx, int32_t cy, DWORD flags) {
  wm::set_window_pos(hw32(h), x, y, cx, cy, flags);
  return 1;
}
URN_MS_ABI int64_t u32_GetWindowLongPtrW(HANDLE h, int32_t idx) {
  return wm::get_window_long_ptr(hw32(h), idx);
}
URN_MS_ABI int64_t u32_SetWindowLongPtrW(HANDLE h, int32_t idx, int64_t val) {
  return wm::set_window_long_ptr(hw32(h), idx, val);
}

URN_MS_ABI BOOL u32_EnumDisplayMonitors(HANDLE, const RECT*, void* cb, int64_t lParam) {
  if (!cb) return 1;
  auto dm = wm::query_display_metrics();
  RECT rc{dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb),
                              reinterpret_cast<uint64_t>(kPrimaryMonitor), 0,
                              reinterpret_cast<uint64_t>(&rc), static_cast<uint64_t>(lParam));
  return 1;
}
URN_MS_ABI HANDLE u32_MonitorFromWindow(HANDLE, DWORD)    { return kPrimaryMonitor; }
URN_MS_ABI HANDLE u32_MonitorFromPoint(POINT, DWORD)      { return kPrimaryMonitor; }
URN_MS_ABI HANDLE u32_MonitorFromRect(const RECT*, DWORD) { return kPrimaryMonitor; }

URN_MS_ABI BOOL u32_GetMonitorInfoA(HANDLE, MONITORINFOEXA* info) {
  if (!info) return 0;
  auto dm = wm::query_display_metrics();
  info->rcMonitor = {dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  info->rcWork    = {dm.work_x, dm.work_y, dm.work_x + dm.work_w, dm.work_y + dm.work_h};
  info->dwFlags   = 1;
  if (info->cbSize >= sizeof(MONITORINFOEXA)) std::strcpy(info->szDevice, "\\\\.\\DISPLAY1");
  return 1;
}
URN_MS_ABI BOOL u32_GetMonitorInfoW(HANDLE, MONITORINFOEXW* info) {
  if (!info) return 0;
  auto dm = wm::query_display_metrics();
  info->rcMonitor = {dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  info->rcWork    = {dm.work_x, dm.work_y, dm.work_x + dm.work_w, dm.work_y + dm.work_h};
  info->dwFlags   = 1;
  if (info->cbSize >= sizeof(MONITORINFOEXW)) {
    const char16_t dev[] = u"\\\\.\\DISPLAY1";
    std::memcpy(info->szDevice, dev, sizeof(dev));
  }
  return 1;
}

URN_MS_ABI BOOL u32_EnumDisplaySettingsA(LPCSTR, DWORD mode_num, void* devmode) {
  if (!devmode) return 0;
  uint32_t w = 0, h = 0, hz = 60, bpp = 32;
  if (!wm::query_enum_display_mode(mode_num, &w, &h, &hz)) return 0;
  auto* b = static_cast<uint8_t*>(devmode);
  std::memcpy(b + 104, &bpp, 4); std::memcpy(b + 108, &w, 4);
  std::memcpy(b + 112, &h, 4);   std::memcpy(b + 120, &hz, 4);
  return 1;
}
URN_MS_ABI BOOL u32_EnumDisplaySettingsW(LPCWSTR, DWORD mode_num, void* devmode) {
  if (!devmode) return 0;
  uint32_t w = 0, h = 0, hz = 60, bpp = 32;
  if (!wm::query_enum_display_mode(mode_num, &w, &h, &hz)) return 0;
  auto* b = static_cast<uint8_t*>(devmode);
  std::memcpy(b + 168, &bpp, 4); std::memcpy(b + 172, &w, 4);
  std::memcpy(b + 176, &h, 4);   std::memcpy(b + 184, &hz, 4);
  return 1;
}
URN_MS_ABI BOOL u32_EnumDisplaySettingsExW(LPCWSTR d, DWORD m, void* dm, DWORD) {
  return u32_EnumDisplaySettingsW(d, m, dm);
}

void to_msg64(const wm::UnifiedMsg& u, MSG64* out) {
  if (!out) return;
  out->hwnd = hw64(u.hwnd);
  out->message = u.message;
  out->pad0 = 0;
  out->wParam = u.wParam;
  out->lParam = u.lParam;
  out->time = u.time;
  out->pt = {u.pt_x, u.pt_y};
  out->lPrivate = 0;
}

URN_MS_ABI BOOL u32_PeekMessageW(MSG64* msg, HANDLE hwnd, DWORD fmin, DWORD fmax, DWORD rem) {
  wm::UnifiedMsg um{};
  if (!wm::peek_message(&um, hw32(hwnd), fmin, fmax, rem)) return 0;
  to_msg64(um, msg);
  return 1;
}
URN_MS_ABI BOOL u32_GetMessageW(MSG64* msg, HANDLE hwnd, DWORD fmin, DWORD fmax) {
  wm::UnifiedMsg um{};
  bool cont = wm::get_message(&um, hw32(hwnd), fmin, fmax);
  to_msg64(um, msg);
  return cont ? 1 : 0;
}
URN_MS_ABI BOOL u32_TranslateMessage(const MSG64*) { return 1; }
URN_MS_ABI int64_t u32_DispatchMessageW(const MSG64* msg) {
  if (!msg) return 0;
  wm::UnifiedMsg um{hw32(msg->hwnd), msg->message, msg->wParam, msg->lParam, msg->time, msg->pt.x, msg->pt.y};
  return wm::dispatch_message(um, /*is_32bit_caller=*/false);
}

URN_MS_ABI HANDLE u32_LoadCursorW(HANDLE, LPCWSTR name) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(
      load_system_cursor_handle(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(name)))));
}
URN_MS_ABI HANDLE u32_LoadCursorA(HANDLE, LPCSTR name) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(
      load_system_cursor_handle(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(name)))));
}
URN_MS_ABI HANDLE u32_LoadIconW(HANDLE, LPCWSTR) { return reinterpret_cast<HANDLE>(0x3002); }
URN_MS_ABI HANDLE u32_LoadIconA(HANDLE, LPCSTR)  { return reinterpret_cast<HANDLE>(0x3002); }
URN_MS_ABI HANDLE u32_LoadImageW(HANDLE, LPCWSTR, DWORD, int32_t, int32_t, DWORD) { return reinterpret_cast<HANDLE>(0x3003); }
URN_MS_ABI HANDLE u32_SetCursor(HANDLE h) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(
      apply_cursor_handle(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)))));
}
URN_MS_ABI int32_t u32_ShowCursor(BOOL bShow)   { return wm::show_cursor(bShow != 0); }
URN_MS_ABI HANDLE u32_GetDC(HANDLE h)           { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(make_window_dc32(hw32(h)))); }
URN_MS_ABI int32_t u32_ReleaseDC(HANDLE, HANDLE){ return 1; }
URN_MS_ABI HANDLE u32_GetDesktopWindow()        { return reinterpret_cast<HANDLE>(0xDE50); }

URN_MS_ABI BOOL u32_SetWindowTextW(HANDLE hwnd, LPCWSTR title) {
  if (!title) return 1;
  std::string s = utf::wstr_to_utf8(title);
  if (!wm::set_window_text(hw32(hwnd), s) && !s.empty()) {
    wm::dlg_note_control_text(hw32(hwnd), s);
  }
  return 1;
}
URN_MS_ABI DWORD u32_GetWindowThreadProcessId(HANDLE hwnd, DWORD* pid_out) {
  if (pid_out) *pid_out = static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueProcess);
  return wm::get_window_owner_tid(hw32(hwnd));
}

URN_MS_ABI int64_t u32_SendMessageW(HANDLE h, DWORD m, uint64_t wp, int64_t lp) {
  return wm::send_message(hw32(h), m, wp, lp);
}
URN_MS_ABI BOOL u32_PostMessageW(HANDLE h, DWORD m, uint64_t wp, int64_t lp) {
  wm::post_message(hw32(h), m, wp, lp);
  if (m == 0x0012u /*WM_QUIT*/) wm::arm_exit_watchdog(0);
  return 1;
}
URN_MS_ABI void u32_PostQuitMessage(int32_t code) {
  wm::post_quit_message(code);
  wm::arm_exit_watchdog(code);
}
URN_MS_ABI ULONG_PTR u32_SetTimer(HANDLE h, ULONG_PTR id, DWORD ms, void* cb) {
  return wm::set_timer(hw32(h), id, ms, reinterpret_cast<uint64_t>(cb), /*is_32bit=*/false);
}
URN_MS_ABI BOOL u32_KillTimer(HANDLE h, ULONG_PTR id) {
  return wm::kill_timer(hw32(h), id) ? 1 : 0;
}

URN_MS_ABI BOOL u32_ClipCursor(const RECT* rc) {
  wm::clip_cursor(rc ? &rc->left : nullptr);
  return 1;
}
URN_MS_ABI BOOL u32_GetClipCursor(RECT* rc) {
  if (!rc) return 0;
  auto dm = wm::query_display_metrics();
  rc->left = dm.mon_x; rc->top = dm.mon_y;
  rc->right = dm.mon_x + dm.mon_w; rc->bottom = dm.mon_y + dm.mon_h;
  return 1;
}
URN_MS_ABI HANDLE u32_SetCapture(HANDLE h)  { return hw64(wm::set_capture_hwnd(hw32(h))); }
URN_MS_ABI BOOL u32_ReleaseCapture()        { wm::release_capture_hwnd(); return 1; }
URN_MS_ABI HANDLE u32_GetParent(HANDLE h)   { return hw64(wm::get_parent(hw32(h))); }
URN_MS_ABI HANDLE u32_GetAncestor(HANDLE h, DWORD) { return h; }
URN_MS_ABI BOOL u32_IsChild(HANDLE p, HANDLE c)    { return wm::is_child(hw32(p), hw32(c)) ? 1 : 0; }
URN_MS_ABI BOOL u32_EnableWindow(HANDLE h, BOOL e) { return wm::enable_window(hw32(h), e != 0) ? 1 : 0; }
URN_MS_ABI BOOL u32_InvalidateRect(HANDLE h, const RECT*, BOOL) {
  wm::invalidate_window(hw32(h));
  return 1;
}
URN_MS_ABI BOOL u32_RedrawWindow(HANDLE h, const RECT*, HANDLE, DWORD flags) {
  wm::invalidate_window(hw32(h));
  if (flags & 0x0100u /*RDW_UPDATENOW*/) wm::update_window_now(hw32(h));
  return 1;
}
URN_MS_ABI BOOL u32_MoveWindow(HANDLE h, int32_t x, int32_t y, int32_t w, int32_t hgt, BOOL) {
  return u32_SetWindowPos(h, nullptr, x, y, w, hgt, 0);
}
URN_MS_ABI BOOL u32_GetWindowPlacement(HANDLE h, void* wp) {
  return wm::get_window_placement(hw32(h), static_cast<uint32_t*>(wp)) ? 1 : 0;
}
URN_MS_ABI BOOL u32_SetWindowPlacement(HANDLE h, const void* wp) {
  return wm::set_window_placement(hw32(h), static_cast<const uint32_t*>(wp)) ? 1 : 0;
}

URN_MS_ABI BOOL u32_RegisterTouchWindow(HANDLE, ULONG) { return 1; }
URN_MS_ABI BOOL u32_UnregisterTouchWindow(HANDLE)      { return 1; }
URN_MS_ABI DWORD u32_GetMessagePos() {
  int32_t x = 0, y = 0;
  wm::get_cursor_screen_pos(&x, &y);
  return static_cast<DWORD>((static_cast<uint32_t>(x) & 0xFFFFu) |
                            ((static_cast<uint32_t>(y) & 0xFFFFu) << 16));
}
URN_MS_ABI LONG u32_GetMessageTime()        { return static_cast<LONG>(urn::win_tick_ms32()); }
URN_MS_ABI int64_t u32_GetMessageExtraInfo(){ return 0; }
URN_MS_ABI DWORD u32_GetDpiForWindow(HANDLE){ return 96; }
URN_MS_ABI int32_t u32_GetSystemMetricsForDpi(int32_t i, DWORD) { return wm::get_system_metric(i); }
URN_MS_ABI BOOL u32_AdjustWindowRectExForDpi(RECT*, DWORD, BOOL, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL u32_EnableNonClientDpiScaling(HANDLE) { return 1; }
URN_MS_ABI BOOL u32_SystemParametersInfoForDpi(DWORD action, DWORD, void* pvParam, DWORD, DWORD) {
  if (action == 0x0030u /*SPI_GETWORKAREA*/ && pvParam) {
    auto dm = wm::query_display_metrics();
    *static_cast<RECT*>(pvParam) = RECT{dm.work_x, dm.work_y, dm.work_x + dm.work_w, dm.work_y + dm.work_h};
    return 1;
  }
  if (action == 0x0046u /*SPI_SETMESSAGETIME*/) return 1;
  if (action == 0x0047u /*SPI_GETMESSAGETIME*/ && pvParam) {
    *static_cast<uint32_t*>(pvParam) = urn::win_tick_ms32();
    return 1;
  }
  return 0;
}
URN_MS_ABI BOOL u32_WaitMessage() { wm::wait_message(); return 1; }
URN_MS_ABI BOOL u32_SetWindowDisplayAffinity(HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL u32_GetCursorPos(POINT* pt) {
  if (pt) wm::get_cursor_screen_pos(&pt->x, &pt->y);
  return 1;
}
URN_MS_ABI BOOL u32_SetCursorPos(int32_t x, int32_t y) {
  wm::set_cursor_screen_pos(x, y);
  return 1;
}
URN_MS_ABI BOOL u32_ScreenToClient(HANDLE h, POINT* pt) {
  if (!pt) return 0;
  int32_t ox = 0, oy = 0;
  wm::get_window_screen_origin(hw32(h), &ox, &oy);
  pt->x -= ox;
  pt->y -= oy;
  return 1;
}
URN_MS_ABI BOOL u32_ClientToScreen(HANDLE h, POINT* pt) {
  if (!pt) return 0;
  int32_t ox = 0, oy = 0;
  wm::get_window_screen_origin(hw32(h), &ox, &oy);
  pt->x += ox;
  pt->y += oy;
  return 1;
}
URN_MS_ABI BOOL u32_SystemParametersInfoW(DWORD a, DWORD u, void* p, DWORD f) {
  return u32_SystemParametersInfoForDpi(a, u, p, f, 96);
}
URN_MS_ABI int32_t u32_MessageBoxW(HANDLE hwnd, LPCWSTR text, LPCWSTR cap, DWORD type) {
  std::string t = utf::wstr_to_utf8(text);
  std::string c = utf::wstr_to_utf8(cap);
  return wm::show_message_box(wm::handle_to_hwnd(hwnd), t, c, type);
}

URN_MS_ABI int32_t u32_MessageBoxExW(HANDLE hwnd, LPCWSTR text, LPCWSTR cap, DWORD type, uint16_t /*lang*/) {
  return u32_MessageBoxW(hwnd, text, cap, type);
}

struct MSGBOXPARAMSW_U {
  uint32_t cbSize, pad0;
  HANDLE hwndOwner, hInstance;
  LPCWSTR lpszText, lpszCaption;
  DWORD dwStyle;
};
URN_MS_ABI int32_t u32_MessageBoxIndirectW(const MSGBOXPARAMSW_U* p) {
  return p ? u32_MessageBoxW(p->hwndOwner, p->lpszText, p->lpszCaption, p->dwStyle) : 1;
}

URN_MS_ABI BOOL u32_AdjustWindowRect(RECT* rc, DWORD, BOOL) { return rc ? 1 : 0; }

struct WINDOWINFO_U {
  DWORD cbSize;
  RECT rcWindow, rcClient;
  DWORD dwStyle, dwExStyle, dwWindowStatus;
  uint32_t cxWindowBorders, cyWindowBorders;
  WORD atomWindowType, wCreatorVersion;
};
URN_MS_ABI BOOL u32_GetWindowInfo(HANDLE hwnd, WINDOWINFO_U* pwi) {
  if (!pwi) return 0;
  std::memset(pwi, 0, sizeof(*pwi));
  pwi->cbSize = sizeof(*pwi);
  int32_t w = 1280, h = 720;
  wm::get_client_rect(hw32(hwnd), &w, &h);
  pwi->rcWindow = {0, 0, w, h};
  pwi->rcClient = {0, 0, w, h};
  pwi->dwStyle = static_cast<DWORD>(wm::get_window_long_ptr(hw32(hwnd), -16));
  pwi->dwWindowStatus = 1;
  return 1;
}

URN_MS_ABI HANDLE u32_GetTopWindow(HANDLE hwnd) {
  return hwnd ? nullptr : hw64(wm::primary_hwnd());
}
URN_MS_ABI HANDLE u32_GetWindow(HANDLE hwnd, uint32_t cmd) {
  if (cmd == 5 /*GW_CHILD*/ && !hwnd) return hw64(wm::primary_hwnd());
  return nullptr;
}
URN_MS_ABI intptr_t u32_SendMessageTimeoutW(HANDLE hwnd, uint32_t msg, uintptr_t wp, intptr_t lp,
                                            uint32_t, uint32_t, ULONG_PTR* res_out) {
  intptr_t r = u32_SendMessageW(hwnd, msg, wp, lp);
  if (res_out) *res_out = static_cast<ULONG_PTR>(r);
  return 1;
}
URN_MS_ABI DWORD u32_WaitForInputIdle(HANDLE, DWORD) { return 0; }
URN_MS_ABI HANDLE u32_FindWindowW(LPCWSTR cls, LPCWSTR /*title*/) {
  if (!cls) return nullptr;
  uint32_t h = wm::find_window_by_class(utf::wstr_to_lower_utf8(cls));
  return h ? hw64(h) : nullptr;
}
URN_MS_ABI HANDLE u32_FindWindowA(LPCSTR cls, LPCSTR /*title*/) {
  if (!cls) return nullptr;
  uint32_t h = wm::find_window_by_class(utf::ascii_lower(utf::ansi_to_utf8(cls)));
  return h ? hw64(h) : nullptr;
}
URN_MS_ABI int32_t u32_LoadStringW(HANDLE hmod, uint32_t id, LPWSTR buf, int32_t buf_max) {
  if (!buf || buf_max < 0) return 0;
  if (buf_max > 0) buf[0] = 0;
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
      if (buf_max == 0) {
        const void* ptr = data + off;
        std::memcpy(buf, &ptr, sizeof(void*));
        return static_cast<int32_t>(cch);
      }
      int32_t n = std::min<int32_t>(static_cast<int32_t>(cch), buf_max - 1);
      if (n > 0) std::memcpy(buf, data + off, static_cast<size_t>(n) * 2);
      buf[n] = 0;
      return n;
    }
    off += static_cast<size_t>(cch) * 2;
  }
  return 0;
}
URN_MS_ABI uint32_t u32_GetDpiForSystem() { return 96u; }
URN_MS_ABI HANDLE   u32_GetThreadDpiAwarenessContext() { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)); }
URN_MS_ABI HANDLE   u32_SetThreadDpiAwarenessContext(HANDLE) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)); }
URN_MS_ABI int32_t  u32_GetAwarenessFromDpiAwarenessContext(HANDLE) { return 2; /*DPI_AWARENESS_PER_MONITOR_AWARE*/ }
URN_MS_ABI BOOL     u32_AreDpiAwarenessContextsEqual(HANDLE a, HANDLE b) { return (a == b) ? 1 : 0; }
URN_MS_ABI BOOL     u32_UpdateLayeredWindow(HANDLE, HANDLE, const void*, const void*, HANDLE, const void*, DWORD, const void*, DWORD) { return 1; }
URN_MS_ABI int32_t u32_GetClassNameW(HANDLE hwnd, LPWSTR buf, int32_t max_count) {
  if (!buf || max_count <= 0) return 0;
  std::string cls = wm::get_window_class_name(hw32(hwnd));
  if (cls.empty()) cls = "UnityWndClass";
  std::u16string w = utf::utf8_to_utf16(cls);
  int32_t n = std::min<int32_t>(static_cast<int32_t>(w.size()), max_count - 1);
  if (n > 0) std::memcpy(buf, w.data(), static_cast<size_t>(n) * sizeof(char16_t));
  buf[n] = 0;
  return n;
}
URN_MS_ABI int32_t u32_GetClassNameA(HANDLE hwnd, LPSTR buf, int32_t max_count) {
  if (!buf || max_count <= 0) return 0;
  std::string cls = wm::get_window_class_name(hw32(hwnd));
  if (cls.empty()) cls = "UnityWndClass";
  int32_t n = std::min<int32_t>(static_cast<int32_t>(cls.size()), max_count - 1);
  if (n > 0) std::memcpy(buf, cls.data(), static_cast<size_t>(n));
  buf[n] = '\0';
  return n;
}

URN_MS_ABI BOOL u32_SystemParametersInfoA(DWORD a, DWORD u, void* p, DWORD f) {
  return u32_SystemParametersInfoForDpi(a, u, p, f, 96);
}

URN_MS_ABI int32_t u32_SetWindowRgn(HANDLE hwnd, HANDLE /*hrgn*/, BOOL /*redraw*/) {
  int32_t w = 0, h = 0;
  wm::get_client_rect(hw32(hwnd), &w, &h);
  return 1;
}

URN_MS_ABI int32_t u32_GetWindowRgn(HANDLE hwnd, HANDLE /*hrgn*/) {
  int32_t w = 0, h = 0;
  wm::get_client_rect(hw32(hwnd), &w, &h);
  return 2; // SIMPLEREGION
}

URN_MS_ABI HANDLE u32_WindowFromDC(HANDLE hdc) {
  uint32_t hdc32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hdc));
  if (hdc32 == 0x00DC0001u) return hw64(wm::primary_hwnd());
  if ((hdc32 & 0xFFF00000u) == 0x00E00000u) {
    return hw64(0x00100000u | (hdc32 & 0x000FFFFFu));
  }
  return nullptr;
}

URN_MS_ABI HANDLE u32_WindowFromPoint(uint64_t packed_point) {
  // Win64 passes 8-byte POINT { LONG x; LONG y; } packed in one 64-bit register (x = low 32, y = high 32)
  int32_t x = static_cast<int32_t>(packed_point & 0xFFFFFFFFu);
  int32_t y = static_cast<int32_t>(packed_point >> 32);
  uint32_t prim = wm::primary_hwnd();
  int32_t l = 0, t = 0, r = 0, b = 0;
  if (prim && wm::get_window_rect(prim, &l, &t, &r, &b) && x >= l && x < r && y >= t && y < b) {
    return hw64(prim);
  }
  return nullptr;
}

URN_MS_ABI HANDLE u32_CreateIconFromResourceEx(const void* /*pbIcon*/, DWORD /*icon_size*/, BOOL /*fIcon*/,
                                               DWORD /*dwVer*/, int32_t /*cx*/, int32_t /*cy*/, DWORD /*flags*/) {
  static std::atomic<uintptr_t> next{0x5100};
  return reinterpret_cast<HANDLE>(next.fetch_add(0x10));
}

URN_MS_ABI HANDLE u32_CreateIconFromResource(const void* pbIcon, DWORD icon_size, BOOL fIcon, DWORD dwVer) {
  return u32_CreateIconFromResourceEx(pbIcon, icon_size, fIcon, dwVer, 0, 0, 0);
}

URN_MS_ABI HANDLE u32_CreateIconIndirect(const void* iconinfo) {
  if (!iconinfo) return nullptr;
  static std::atomic<uintptr_t> next{0x5300};
  return reinterpret_cast<HANDLE>(next.fetch_add(0x10));
}

URN_MS_ABI uint32_t u32_RegisterClipboardFormatA(LPCSTR name) {
  if (!name || !name[0]) return 0;
  static std::mutex mtx;
  static std::unordered_map<std::string, uint32_t> formats;
  static uint32_t next_id = 0xC000;
  std::lock_guard<std::mutex> lk(mtx);
  std::string key(name);
  for (char& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  auto it = formats.find(key);
  if (it != formats.end()) return it->second;
  uint32_t id = next_id++;
  formats.emplace(std::move(key), id);
  return id;
}

URN_MS_ABI uint32_t u32_RegisterClipboardFormatW(LPCWSTR name) {
  if (!name) return 0;
  std::string narrow = utf::wstr_to_utf8(name);
  return u32_RegisterClipboardFormatA(narrow.c_str());
}

URN_MS_ABI HANDLE u32_SetWindowsHookExA(int32_t /*type*/, void* /*proc*/, HANDLE /*module*/, DWORD /*thread_id*/) {
  static std::atomic<uintptr_t> next{0x7100};
  return reinterpret_cast<HANDLE>(next.fetch_add(0x10));
}

URN_MS_ABI HANDLE u32_SetWindowsHookExW(int32_t /*type*/, void* /*proc*/, HANDLE /*module*/, DWORD /*thread_id*/) {
  static std::atomic<uintptr_t> next{0x7200};
  return reinterpret_cast<HANDLE>(next.fetch_add(0x10));
}

URN_MS_ABI BOOL u32_UnhookWindowsHookEx(HANDLE /*hook*/) { return 1; }
URN_MS_ABI BOOL u32_SetProcessDpiAwarenessContext(HANDLE /*ctx*/) { return 1; }
URN_MS_ABI BOOL u32_SetProcessDPIAware() { return 1; }
URN_MS_ABI HANDLE u32_CallNextHookEx(HANDLE /*hook*/, int32_t /*code*/, HANDLE /*wparam*/, HANDLE /*lparam*/) { return nullptr; }

} // namespace

SDL_Window* get_sdl_window_for_hwnd(HANDLE hwnd) { return wm::sdl_window_for_hwnd(hw32(hwnd)); }
HANDLE      get_primary_hwnd()                   { return hw64(wm::primary_hwnd()); }
void        notify_swapchain_size(int32_t w, int32_t h) { wm::notify_swapchain_size(w, h); }
void        inject_mouse_move(int32_t x, int32_t y)     { wm::inject_tas_mouse_move(x, y); }
void        inject_mouse_button(int b, bool down)       { wm::inject_tas_mouse_button(b, down); }
void        inject_key(uint8_t vk, bool down)           { wm::inject_tas_key(vk, down); }
bool        is_relative_mouse_mode()                    { return wm::is_relative_mouse_active(); }

static uint32_t w32_GetWindowLongPtr(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::get_window_long_ptr(a[0], static_cast<int32_t>(a[1])));
}
static uint32_t w32_SetWindowLongPtr(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(wm::set_window_long_ptr(a[0], static_cast<int32_t>(a[1]), static_cast<int32_t>(a[2])));
}
static uint32_t w32_MessageBoxIndirectW(const uint32_t*, cpu::Guest32Regs*) { return 1; }

void register_user32_apis(Runtime& rt) {
  auto reg = [&](const char* name, auto fn) { rt.register_api("user32.dll", name, fn); };
  reg("GetSystemMetrics",          &u32_GetSystemMetrics);
  reg("RegisterClassExW",          &u32_RegisterClassExW);
  reg("RegisterClassExA",          &u32_RegisterClassExA);
  reg("RegisterClassW",            &u32_RegisterClassW);
  reg("RegisterClassA",            &u32_RegisterClassA);
  reg("GetClassInfoExW",           &u32_GetClassInfoExW);
  reg("GetClassInfoExA",           &u32_GetClassInfoExA);
  reg("UnregisterClassW",          &u32_UnregisterClassW);
  reg("UnregisterClassA",          &u32_UnregisterClassA);
  reg("DefWindowProcW",            &u32_DefWindowProcW);
  reg("DefWindowProcA",            &u32_DefWindowProcW);
  reg("CallWindowProcW",           &u32_CallWindowProcW);
  reg("CallWindowProcA",           &u32_CallWindowProcW);
  reg("CreateWindowExW",           &u32_CreateWindowExW);
  reg("CreateWindowExA",           &u32_CreateWindowExA);
  reg("CharNextW",                 &u32_CharNextW);
  reg("CharNextA",                 &u32_CharNextA);
  reg("CharPrevW",                 &u32_CharPrevW);
  rt.register_api_both<&u32_CharPrevA>("user32.dll", "CharPrevA");
  rt.register_api_both("user32.dll", "GetProcessWindowStation", &u32_GetProcessWindowStation);
  rt.register_api_both("user32.dll", "CreateWindowStationW",    &u32_CreateWindowStationW);
  rt.register_api_both("user32.dll", "CloseWindowStation",      &u32_CloseWindowStation);
  rt.register_api_both("user32.dll", "SetProcessWindowStation", &u32_SetProcessWindowStation);
  rt.register_api_both("user32.dll", "CreateDesktopW",          &u32_CreateDesktopW);
  rt.register_api_both("user32.dll", "CloseDesktop",            &u32_CloseDesktop);
  reg("GetUserObjectInformationW", &u32_GetUserObjectInformationW);
  reg("GetUserObjectInformationA", &u32_GetUserObjectInformationA);
  reg("DestroyWindow",             &u32_DestroyWindow);
  reg("ShowWindow",                &u32_ShowWindow);
  reg("UpdateWindow",              &u32_UpdateWindow);
  reg("IsWindow",                  &u32_IsWindow);
  reg("IsWindowVisible",           &u32_IsWindowVisible);
  reg("IsIconic",                  &u32_IsIconic);
  reg("SetForegroundWindow",       &u32_SetForegroundWindow);
  reg("GetForegroundWindow",       &u32_GetForegroundWindow);
  reg("GetActiveWindow",           &u32_GetActiveWindow);
  reg("GetFocus",                  &u32_GetFocus);
  reg("SetFocus",                  &u32_SetFocus);
  reg("GetClientRect",             &u32_GetClientRect);
  reg("GetWindowRect",             &u32_GetWindowRect);
  reg("AdjustWindowRectEx",        &u32_AdjustWindowRectEx);
  reg("SetWindowPos",              &u32_SetWindowPos);
  rt.register_api_with_32("user32.dll", "GetWindowLongPtrW", &u32_GetWindowLongPtrW, 2, w32_GetWindowLongPtr);
  rt.register_api_with_32("user32.dll", "SetWindowLongPtrW", &u32_SetWindowLongPtrW, 3, w32_SetWindowLongPtr);
  rt.register_api_with_32("user32.dll", "GetWindowLongPtrA", &u32_GetWindowLongPtrW, 2, w32_GetWindowLongPtr);
  rt.register_api_with_32("user32.dll", "SetWindowLongPtrA", &u32_SetWindowLongPtrW, 3, w32_SetWindowLongPtr);
  reg("GetWindowLongW",            &u32_GetWindowLongPtrW);
  reg("SetWindowLongW",            &u32_SetWindowLongPtrW);
  reg("GetWindowLongA",            &u32_GetWindowLongPtrW);
  reg("SetWindowLongA",            &u32_SetWindowLongPtrW);
  reg("EnumDisplayMonitors",       &u32_EnumDisplayMonitors);
  reg("MonitorFromWindow",         &u32_MonitorFromWindow);
  reg("MonitorFromPoint",          &u32_MonitorFromPoint);
  reg("MonitorFromRect",           &u32_MonitorFromRect);
  reg("GetMonitorInfoW",           &u32_GetMonitorInfoW);
  reg("GetMonitorInfoA",           &u32_GetMonitorInfoA);
  reg("EnumDisplaySettingsW",      &u32_EnumDisplaySettingsW);
  reg("EnumDisplaySettingsExW",    &u32_EnumDisplaySettingsExW);
  reg("EnumDisplaySettingsA",      &u32_EnumDisplaySettingsA);
  reg("PeekMessageW",              &u32_PeekMessageW);
  reg("PeekMessageA",              &u32_PeekMessageW);
  reg("GetMessageW",               &u32_GetMessageW);
  reg("GetMessageA",               &u32_GetMessageW);
  reg("TranslateMessage",          &u32_TranslateMessage);
  reg("DispatchMessageW",          &u32_DispatchMessageW);
  reg("DispatchMessageA",          &u32_DispatchMessageW);
  reg("SendMessageA",              &u32_SendMessageW);
  reg("PostMessageA",              &u32_PostMessageW);
  reg("LoadCursorW",               &u32_LoadCursorW);
  reg("LoadCursorA",               &u32_LoadCursorA);
  reg("LoadIconW",                 &u32_LoadIconW);
  reg("LoadIconA",                 &u32_LoadIconA);
  reg("LoadImageW",                &u32_LoadImageW);
  reg("SetCursor",                 &u32_SetCursor);
  reg("ShowCursor",                &u32_ShowCursor);
  reg("GetDC",                     &u32_GetDC);
  reg("ReleaseDC",                 &u32_ReleaseDC);
  reg("GetDesktopWindow",          &u32_GetDesktopWindow);
  reg("SetWindowTextW",            &u32_SetWindowTextW);
  reg("GetWindowThreadProcessId",  &u32_GetWindowThreadProcessId);
  reg("SendMessageW",              &u32_SendMessageW);
  reg("PostMessageW",              &u32_PostMessageW);
  reg("PostQuitMessage",           &u32_PostQuitMessage);
  reg("SetTimer",                  &u32_SetTimer);
  reg("KillTimer",                 &u32_KillTimer);
  rt.register_api_both<&u32_ClipCursor>("user32.dll",               "ClipCursor");
  rt.register_api_both<&u32_GetClipCursor>("user32.dll",            "GetClipCursor");
  reg("SetCapture",                &u32_SetCapture);
  reg("ReleaseCapture",            &u32_ReleaseCapture);
  rt.register_api_both<&u32_SetWindowDisplayAffinity>("user32.dll", "SetWindowDisplayAffinity");
  reg("GetParent",                 &u32_GetParent);
  rt.register_api_both<&u32_GetAncestor>("user32.dll",              "GetAncestor");
  reg("IsChild",                   &u32_IsChild);
  reg("EnableWindow",              &u32_EnableWindow);
  reg("InvalidateRect",            &u32_InvalidateRect);
  reg("RedrawWindow",              &u32_RedrawWindow);
  reg("MoveWindow",                &u32_MoveWindow);
  reg("GetWindowPlacement",        &u32_GetWindowPlacement);
  reg("SetWindowPlacement",        &u32_SetWindowPlacement);
  reg("RegisterTouchWindow",       &u32_RegisterTouchWindow);
  reg("UnregisterTouchWindow",     &u32_UnregisterTouchWindow);
  reg("GetMessagePos",             &u32_GetMessagePos);
  reg("GetMessageTime",            &u32_GetMessageTime);
  reg("GetMessageExtraInfo",       &u32_GetMessageExtraInfo);
  reg("WaitMessage",               &u32_WaitMessage);
  rt.register_api_both<&u32_GetDpiForWindow>("user32.dll",           "GetDpiForWindow");
  rt.register_api_both<&u32_GetSystemMetricsForDpi>("user32.dll",    "GetSystemMetricsForDpi");
  rt.register_api_both<&u32_AdjustWindowRectExForDpi>("user32.dll",  "AdjustWindowRectExForDpi");
  rt.register_api_both<&u32_EnableNonClientDpiScaling>("user32.dll", "EnableNonClientDpiScaling");
  rt.register_api_both<&u32_SystemParametersInfoForDpi>("user32.dll","SystemParametersInfoForDpi");
  reg("GetCursorPos",              &u32_GetCursorPos);
  reg("SetCursorPos",              &u32_SetCursorPos);
  reg("ScreenToClient",            &u32_ScreenToClient);
  reg("ClientToScreen",            &u32_ClientToScreen);
  reg("SystemParametersInfoW",     &u32_SystemParametersInfoW);
  reg("SystemParametersInfoA",     &u32_SystemParametersInfoA);
  rt.register_api_both("user32.dll", "SetWindowRgn",              &u32_SetWindowRgn);
  rt.register_api_both("user32.dll", "GetWindowRgn",              &u32_GetWindowRgn);
  rt.register_api_both("user32.dll", "WindowFromDC",              &u32_WindowFromDC);
  reg("WindowFromPoint",           &u32_WindowFromPoint);
  rt.register_api_both("user32.dll", "CreateIconFromResourceEx",  &u32_CreateIconFromResourceEx);
  rt.register_api_both("user32.dll", "CreateIconFromResource",    &u32_CreateIconFromResource);
  rt.register_api_both("user32.dll", "CreateIconIndirect",        &u32_CreateIconIndirect);
  rt.register_api_both("user32.dll", "RegisterClipboardFormatA",  &u32_RegisterClipboardFormatA);
  rt.register_api_both("user32.dll", "RegisterClipboardFormatW",  &u32_RegisterClipboardFormatW);
  rt.register_api_both("user32.dll", "SetWindowsHookExA",         &u32_SetWindowsHookExA);
  rt.register_api_both("user32.dll", "SetWindowsHookExW",         &u32_SetWindowsHookExW);
  rt.register_api_both("user32.dll", "UnhookWindowsHookEx",       &u32_UnhookWindowsHookEx);
  rt.register_api_both("user32.dll", "CallNextHookEx",            &u32_CallNextHookEx);
  reg("MessageBoxW",               &u32_MessageBoxW);
  reg("MessageBoxExW",             &u32_MessageBoxExW);
  rt.register_api_with_32("user32.dll", "MessageBoxIndirectW",       &u32_MessageBoxIndirectW, 1, w32_MessageBoxIndirectW);
  reg("AdjustWindowRect",          &u32_AdjustWindowRect);
  rt.register_api_both<&u32_GetWindowInfo>("user32.dll",             "GetWindowInfo");
  reg("GetTopWindow",              &u32_GetTopWindow);
  reg("GetWindow",                 &u32_GetWindow);
  reg("SendMessageTimeoutW",       &u32_SendMessageTimeoutW);
  reg("WaitForInputIdle",          &u32_WaitForInputIdle);
  reg("FindWindowW",               &u32_FindWindowW);
  reg("FindWindowA",               &u32_FindWindowA);
  reg("LoadStringW",               &u32_LoadStringW);
  rt.register_api_both("user32.dll", "GetDpiForSystem",                     &u32_GetDpiForSystem);
  rt.register_api_both("user32.dll", "GetThreadDpiAwarenessContext",        &u32_GetThreadDpiAwarenessContext);
  rt.register_api_both("user32.dll", "SetThreadDpiAwarenessContext",        &u32_SetThreadDpiAwarenessContext);
  rt.register_api_both("user32.dll", "GetAwarenessFromDpiAwarenessContext", &u32_GetAwarenessFromDpiAwarenessContext);
  rt.register_api_both("user32.dll", "AreDpiAwarenessContextsEqual",        &u32_AreDpiAwarenessContextsEqual);
  rt.register_api_both("user32.dll", "UpdateLayeredWindow",                 &u32_UpdateLayeredWindow);
  reg("GetClassNameW",             &u32_GetClassNameW);
  reg("GetClassNameA",             &u32_GetClassNameA);
  rt.register_api_both("user32.dll", "SetProcessDpiAwarenessContext", &u32_SetProcessDpiAwarenessContext);
  rt.register_api_both("user32.dll", "SetProcessDPIAware",            &u32_SetProcessDPIAware);
}

} // namespace urn::win32
