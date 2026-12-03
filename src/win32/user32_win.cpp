#include "win32/user32_win.hpp"
#include "win32/wow32_bridge.hpp"
#include "win32/input_sdl.hpp"
#include "win32/sdl_icon_cursor.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace urn::win32 {

namespace {

constexpr int32_t kDefaultWidth  = 1280;
constexpr int32_t kDefaultHeight = 720;

struct POINT { LONG x; LONG y; };
struct RECT  { LONG left; LONG top; LONG right; LONG bottom; };

struct MSG {
  HANDLE   hwnd;
  DWORD    message;
  uint64_t wParam;
  int64_t  lParam;
  DWORD    time;
  POINT    pt;
};

struct WNDCLASSEXW {
  DWORD   cbSize;
  DWORD   style;
  void*   lpfnWndProc;
  int32_t cbClsExtra;
  int32_t cbWndExtra;
  HANDLE  hInstance;
  HANDLE  hIcon;
  HANDLE  hCursor;
  HANDLE  hbrBackground;
  LPCWSTR lpszMenuName;
  LPCWSTR lpszClassName;
  HANDLE  hIconSm;
};

struct MONITORINFOEXW {
  DWORD    cbSize;
  RECT     rcMonitor;
  RECT     rcWork;
  DWORD    dwFlags;
  char16_t szDevice[32];
};

using WndProcFn = int64_t (URN_MS_ABI *)(HANDLE hwnd, DWORD msg, uint64_t wParam, int64_t lParam);
using MonitorEnumProcFn = BOOL (URN_MS_ABI *)(HANDLE hMon, HANDLE hDC, RECT* lprc, int64_t lParam);

struct WinClass {
  std::string name;
  WndProcFn wndproc = nullptr;
};

struct WinObj {
  SDL_Window* sdl_win = nullptr;
  WndProcFn wndproc = nullptr;
  int32_t width = kDefaultWidth;
  int32_t height = kDefaultHeight;
  DWORD style = 0;
  DWORD ex_style = 0;
  int64_t user_data = 0;
  bool visible = false;
  bool enabled = true;
  std::string title;
};

std::mutex g_u32_mtx;
bool g_sdl_inited = false;
std::unordered_map<std::string, WinClass> g_classes;
std::unordered_map<HANDLE, WinObj*> g_windows;
WinObj* g_primary_win = nullptr;
int32_t g_swapchain_w = 0;
int32_t g_swapchain_h = 0;
int32_t g_cursor_show_count = 0;
bool    g_cursor_clipped = false;
std::deque<MSG> g_msg_queue;

void update_sdl_mouse_grab_locked() {
  if (!g_primary_win || !g_primary_win->sdl_win) return;
  bool want_relative = (g_cursor_show_count < 0) || g_cursor_clipped;
  SDL_SetWindowRelativeMouseMode(g_primary_win->sdl_win, want_relative);
  if (g_cursor_show_count < 0) SDL_HideCursor();
  else SDL_ShowCursor();
}

void arm_shutdown_watchdog(int code = 0) {
  static bool s_armed = false;
  if (s_armed) return;
  s_armed = true;
  std::thread([code]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    URN_INFO("user32", "Shutdown complete (exiting cleanly with code %d)", code);
    std::_Exit(code);
  }).detach();
}
const HANDLE kPrimaryMonitor = reinterpret_cast<HANDLE>(0x4D4F4E31ULL);

void ensure_sdl() {
  if (g_sdl_inited) return;
  g_sdl_inited = true;
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
    URN_WARN("user32", "SDL_Init warning: %s", SDL_GetError());
  }
}

struct DisplayMetrics {
  int32_t mon_x = 0, mon_y = 0, mon_w = 1920, mon_h = 1080;
  int32_t work_x = 0, work_y = 0, work_w = 1920, work_h = 1080;
  int32_t hz = 60;
};

DisplayMetrics query_display_metrics(SDL_Window* win = nullptr) {
  ensure_sdl();
  DisplayMetrics dm{};
#ifdef __ANDROID__
  if (win) {
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    if (pw > 0 && ph > 0) {
      dm.mon_w = dm.work_w = pw;
      dm.mon_h = dm.work_h = ph;
      dm.hz = 60;
      return dm;
    }
  }
#endif
  SDL_DisplayID did = win ? SDL_GetDisplayForWindow(win) : 0;
  if (!did) did = SDL_GetPrimaryDisplay();
  if (did) {
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(did)) {
      if (m->w > 0 && m->h > 0) { dm.mon_w = m->w; dm.mon_h = m->h; }
      if (m->refresh_rate > 1.0f) dm.hz = static_cast<int32_t>(m->refresh_rate + 0.5f);
    }
    SDL_Rect bounds{};
    if (SDL_GetDisplayBounds(did, &bounds) && bounds.w > 0 && bounds.h > 0) {
      dm.mon_x = bounds.x; dm.mon_y = bounds.y; dm.mon_w = bounds.w; dm.mon_h = bounds.h;
    }
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(did, &usable) && usable.w > 0 && usable.h > 0) {
      dm.work_x = usable.x; dm.work_y = usable.y; dm.work_w = usable.w; dm.work_h = usable.h;
    } else {
      dm.work_x = dm.mon_x; dm.work_y = dm.mon_y; dm.work_w = dm.mon_w; dm.work_h = dm.mon_h;
    }
  }
  return dm;
}

void apply_window_style_and_fullscreen(WinObj* obj, int32_t cx, int32_t cy, bool has_size) {
  if (!obj || !obj->sdl_win) return;
#ifdef __ANDROID__
  // On Android, SurfaceView dictates the exact Vulkan swapchain size; never overwrite
  // obj->width/height with smaller desktop window sizes or Unity's 3D viewport/shadows misalign!
  SDL_SetWindowFullscreen(obj->sdl_win, true);
  int pw = 0, ph = 0;
  SDL_GetWindowSizeInPixels(obj->sdl_win, &pw, &ph);
  if (pw > 0 && ph > 0) {
    obj->width = pw;
    obj->height = ph;
  }
  return;
#endif
  auto dm = query_display_metrics(obj->sdl_win);
  bool has_caption    = (obj->style & 0x00C00000u /*WS_CAPTION*/) != 0;
  bool has_thickframe = (obj->style & 0x00040000u /*WS_THICKFRAME*/) != 0;
  int32_t w = has_size ? cx : obj->width;
  int32_t h = has_size ? cy : obj->height;
  bool want_fs = (!has_caption) && (w >= dm.mon_w - 8 && h >= dm.mon_h - 8);
  bool cur_fs  = (SDL_GetWindowFlags(obj->sdl_win) & SDL_WINDOW_FULLSCREEN) != 0;

  if (want_fs) {
    SDL_SetWindowMinimumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(obj->sdl_win, 0, 0);
    if (!cur_fs) {
      URN_INFO("user32", "Entering real SDL3 fullscreen (%dx%d on monitor %dx%d)", w, h, dm.mon_w, dm.mon_h);
      SDL_SetWindowFullscreen(obj->sdl_win, true);
    }
    obj->width = dm.mon_w;
    obj->height = dm.mon_h;
    return;
  }

  if (cur_fs) {
    URN_INFO("user32", "Exiting SDL3 fullscreen -> windowed (%dx%d)", w, h);
    SDL_SetWindowFullscreen(obj->sdl_win, false);
  }
  SDL_SetWindowBordered(obj->sdl_win, has_caption);
  SDL_SetWindowResizable(obj->sdl_win, has_thickframe);
  if (has_size && w > 0 && h > 0) {
    SDL_SetWindowMinimumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowSize(obj->sdl_win, w, h);
    if (!has_thickframe) {
      SDL_SetWindowMinimumSize(obj->sdl_win, w, h);
      SDL_SetWindowMaximumSize(obj->sdl_win, w, h);
    }
  } else if (!has_thickframe && obj->width > 0 && obj->height > 0) {
    SDL_SetWindowMinimumSize(obj->sdl_win, obj->width, obj->height);
    SDL_SetWindowMaximumSize(obj->sdl_win, obj->width, obj->height);
  } else {
    SDL_SetWindowMinimumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(obj->sdl_win, 0, 0);
  }
}

URN_MS_ABI int32_t u32_GetSystemMetrics(int32_t idx) {
  auto dm = query_display_metrics(g_primary_win ? g_primary_win->sdl_win : nullptr);
  switch (idx) {
    case 0:  return dm.mon_w; // SM_CXSCREEN
    case 1:  return dm.mon_h; // SM_CYSCREEN
    case 16: return dm.work_w; // SM_CXFULLSCREEN
    case 17: return dm.work_h; // SM_CYFULLSCREEN
    case 76: return dm.mon_x; // SM_XVIRTUALSCREEN
    case 77: return dm.mon_y; // SM_YVIRTUALSCREEN
    case 78: return dm.mon_w; // SM_CXVIRTUALSCREEN
    case 79: return dm.mon_h; // SM_CYVIRTUALSCREEN
    case 80: return 1;        // SM_CMONITORS
    default: return 0;
  }
}

URN_MS_ABI WORD u32_RegisterClassExW(const WNDCLASSEXW* wc) {
  if (!wc || !wc->lpszClassName) return 0;
  std::string cname = utf::ascii_lower(
      utf::utf16_to_utf8(std::u16string_view(wc->lpszClassName, w16len(wc->lpszClassName))));
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  g_classes[cname] = WinClass{cname, reinterpret_cast<WndProcFn>(wc->lpfnWndProc)};
  return static_cast<WORD>(g_classes.size() + 0xC000);
}

URN_MS_ABI BOOL u32_UnregisterClassW(LPCWSTR name, HANDLE) {
  if (!name) return 0;
  std::string key = utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(name, w16len(name))));
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  return g_classes.erase(key) > 0 ? 1 : 0;
}

URN_MS_ABI int64_t u32_DefWindowProcW(HANDLE, DWORD msg, uint64_t, int64_t) {
  if (msg == 0x0081 || msg == 0x0001) return 1; // WM_NCCREATE / WM_CREATE
  return 0;
}

URN_MS_ABI HANDLE u32_CreateWindowExW(DWORD ex_style, LPCWSTR cls, LPCWSTR title, DWORD style,
                                      int32_t /*x*/, int32_t /*y*/, int32_t w, int32_t h,
                                      HANDLE /*parent*/, HANDLE /*menu*/, HANDLE /*inst*/, LPVOID /*param*/) {
  ensure_sdl();
  std::string cname = cls ? utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(cls, w16len(cls)))) : "";
  std::string tstr  = title ? utf::utf16_to_utf8(std::u16string_view(title, w16len(title))) : "Urn";

  int32_t win_w = (w > 0 && w < 8192) ? w : kDefaultWidth;
  int32_t win_h = (h > 0 && h < 8192) ? h : kDefaultHeight;

  auto* obj = new WinObj();
  obj->width = win_w;
  obj->height = win_h;
  obj->style = style;
  obj->ex_style = ex_style;
  obj->title = tstr;

  {
    std::lock_guard<std::mutex> lock(g_u32_mtx);
    if (auto it = g_classes.find(cname); it != g_classes.end()) {
      obj->wndproc = it->second.wndproc;
    }
    // Create a real Vulkan-capable SDL3 window for the main Unity game window
    URN_INFO("user32", "CreateWindowExW class='%s' title='%s' size=%dx%d style=0x%x",
             cname.c_str(), tstr.c_str(), win_w, win_h, style);
    if (!g_primary_win && (cname.find("unity") != std::string::npos || win_w >= 320)) {
      SDL_WindowFlags wf = SDL_WINDOW_VULKAN;
#ifdef __ANDROID__
      wf |= SDL_WINDOW_FULLSCREEN;
#else
      if (style & 0x00040000u /*WS_THICKFRAME*/) wf |= SDL_WINDOW_RESIZABLE;
#endif
      obj->sdl_win = SDL_CreateWindow(tstr.c_str(), win_w, win_h, wf);
      if (obj->sdl_win) {
#ifndef __ANDROID__
        SDL_StartTextInput(obj->sdl_win);
#endif
        apply_main_exe_window_icon(obj->sdl_win);
        apply_window_style_and_fullscreen(obj, win_w, win_h, true);
        URN_INFO("user32", "Created SDL3 Vulkan window '%s' (%dx%d) hwnd=%p",
                 tstr.c_str(), obj->width, obj->height, static_cast<void*>(obj));
      } else {
        URN_WARN("user32", "SDL_CreateWindow failed (%s), continuing headless", SDL_GetError());
      }
      g_primary_win = obj;
    }
    g_windows[obj] = obj;
  }

  if (obj->wndproc) {
    cpu::backend().call_guest64(reinterpret_cast<uint64_t>(obj->wndproc),
                                reinterpret_cast<uint64_t>(obj), 0x0001 /*WM_CREATE*/, 0, 0);
  }
  return obj;
}

URN_MS_ABI BOOL u32_DestroyWindow(HANDLE hwnd) {
  bool was_primary = false;
  {
    std::lock_guard<std::mutex> lock(g_u32_mtx);
    auto it = g_windows.find(hwnd);
    if (it == g_windows.end()) return 1;
    was_primary = (g_primary_win == it->second);
    URN_INFO("user32", "DestroyWindow(hwnd=%p, primary=%d)", hwnd, was_primary ? 1 : 0);
    if (it->second->sdl_win) SDL_DestroyWindow(it->second->sdl_win);
    if (was_primary) g_primary_win = nullptr;
    delete it->second;
    g_windows.erase(it);
  }
  if (was_primary) {
    arm_shutdown_watchdog(0);
  }
  return 1;
}

URN_MS_ABI BOOL u32_ShowWindow(HANDLE hwnd, int32_t cmd) {
  URN_INFO("user32", "ShowWindow(hwnd=%p, cmd=%d)", hwnd, cmd);
  bool gained_focus = false;
  {
    std::lock_guard<std::mutex> lock(g_u32_mtx);
    if (auto it = g_windows.find(hwnd); it != g_windows.end()) {
      bool was_vis = it->second->visible;
      it->second->visible = (cmd != 0);
      if (it->second->sdl_win) {
        if (cmd == 0) SDL_HideWindow(it->second->sdl_win);
        else SDL_ShowWindow(it->second->sdl_win);
      }
      if (!was_vis && cmd != 0 && it->second == g_primary_win) {
        gained_focus = true;
        DWORD ts = static_cast<DWORD>(SDL_GetTicks());
        g_msg_queue.push_back(MSG{hwnd, 0x001C /*WM_ACTIVATEAPP*/, 1, 0, ts, {0, 0}});
        g_msg_queue.push_back(MSG{hwnd, 0x0006 /*WM_ACTIVATE*/, 1, 0, ts, {0, 0}});
        g_msg_queue.push_back(MSG{hwnd, 0x0007 /*WM_SETFOCUS*/, 0, 0, ts, {0, 0}});
      }
    }
  }
  (void)gained_focus;
  return 1;
}

URN_MS_ABI BOOL u32_UpdateWindow(HANDLE) { return 1; }
URN_MS_ABI BOOL u32_IsWindow(HANDLE hwnd) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  return g_windows.contains(hwnd) ? 1 : 0;
}
URN_MS_ABI BOOL u32_IsWindowVisible(HANDLE hwnd) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  return (it != g_windows.end() && it->second->visible) ? 1 : 0;
}
URN_MS_ABI BOOL u32_IsIconic(HANDLE hwnd) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  if (it != g_windows.end() && it->second->sdl_win) {
    return (SDL_GetWindowFlags(it->second->sdl_win) & SDL_WINDOW_MINIMIZED) ? 1 : 0;
  }
  return 0;
}
URN_MS_ABI BOOL u32_SetForegroundWindow(HANDLE hwnd) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  if (auto it = g_windows.find(hwnd); it != g_windows.end() && it->second->sdl_win) {
    SDL_RaiseWindow(it->second->sdl_win);
  }
  return 1;
}
URN_MS_ABI HANDLE u32_GetForegroundWindow() { return g_primary_win; }
URN_MS_ABI HANDLE u32_GetActiveWindow()     { return g_primary_win; }
URN_MS_ABI HANDLE u32_GetFocus()            { return g_primary_win; }
URN_MS_ABI HANDLE u32_SetFocus(HANDLE h)    { return h; }

URN_MS_ABI BOOL u32_GetClientRect(HANDLE hwnd, RECT* rc) {
  if (!rc) return 0;
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  rc->left = 0; rc->top = 0;
  if (it != g_windows.end()) {
    if (it->second == g_primary_win && g_swapchain_w > 0 && g_swapchain_h > 0) {
      rc->right  = g_swapchain_w;
      rc->bottom = g_swapchain_h;
    } else {
      rc->right  = it->second->width;
      rc->bottom = it->second->height;
    }
  } else {
    rc->right  = kDefaultWidth;
    rc->bottom = kDefaultHeight;
  }
  return 1;
}

URN_MS_ABI BOOL u32_GetWindowRect(HANDLE hwnd, RECT* rc) { return u32_GetClientRect(hwnd, rc); }

URN_MS_ABI BOOL u32_AdjustWindowRectEx(RECT*, DWORD, BOOL, DWORD) { return 1; }

URN_MS_ABI BOOL u32_SetWindowPos(HANDLE hwnd, HANDLE, int32_t, int32_t, int32_t cx, int32_t cy, DWORD flags) {
  URN_INFO("user32", "SetWindowPos(hwnd=%p, cx=%d, cy=%d, flags=0x%x)", hwnd, cx, cy, flags);
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  if (it != g_windows.end()) {
    bool has_size = !(flags & 0x0001u /*SWP_NOSIZE*/) && cx > 0 && cy > 0;
#ifndef __ANDROID__
    if (has_size) {
      it->second->width = cx;
      it->second->height = cy;
    }
#endif
    apply_window_style_and_fullscreen(it->second, cx, cy, has_size);
  }
  return 1;
}

URN_MS_ABI int64_t u32_GetWindowLongPtrW(HANDLE hwnd, int32_t idx) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  if (idx == -16) return it->second->style;
  if (idx == -20) return it->second->ex_style;
  if (idx == -21) return it->second->user_data;
  if (idx == -4)  return reinterpret_cast<int64_t>(it->second->wndproc);
  return 0;
}

URN_MS_ABI int64_t u32_SetWindowLongPtrW(HANDLE hwnd, int32_t idx, int64_t val) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  int64_t prev = 0;
  if (idx == -16) {
    prev = it->second->style;
    it->second->style = static_cast<DWORD>(val);
    apply_window_style_and_fullscreen(it->second, it->second->width, it->second->height, false);
  }
  else if (idx == -20) { prev = it->second->ex_style; it->second->ex_style = static_cast<DWORD>(val); }
  else if (idx == -21) { prev = it->second->user_data; it->second->user_data = val; }
  else if (idx == -4)  { prev = reinterpret_cast<int64_t>(it->second->wndproc); it->second->wndproc = reinterpret_cast<WndProcFn>(val); }
  return prev;
}

URN_MS_ABI BOOL u32_EnumDisplayMonitors(HANDLE /*hdc*/, const RECT*, void* cb, int64_t lParam) {
  if (!cb) return 1;
  auto dm = query_display_metrics(g_primary_win ? g_primary_win->sdl_win : nullptr);
  RECT rc{dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(cb),
                              reinterpret_cast<uint64_t>(kPrimaryMonitor), 0,
                              reinterpret_cast<uint64_t>(&rc), static_cast<uint64_t>(lParam));
  return 1;
}

URN_MS_ABI HANDLE u32_MonitorFromWindow(HANDLE, DWORD) { return kPrimaryMonitor; }
URN_MS_ABI HANDLE u32_MonitorFromPoint(POINT, DWORD)   { return kPrimaryMonitor; }
URN_MS_ABI HANDLE u32_MonitorFromRect(const RECT*, DWORD) { return kPrimaryMonitor; }

struct MONITORINFOEXA {
  DWORD cbSize;
  RECT  rcMonitor;
  RECT  rcWork;
  DWORD dwFlags;
  char  szDevice[32];
};

URN_MS_ABI BOOL u32_GetMonitorInfoA(HANDLE, MONITORINFOEXA* info) {
  if (!info) return 0;
  auto dm = query_display_metrics(g_primary_win ? g_primary_win->sdl_win : nullptr);
  info->rcMonitor = {dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  info->rcWork    = {dm.work_x, dm.work_y, dm.work_x + dm.work_w, dm.work_y + dm.work_h};
  info->dwFlags   = 1;
  if (info->cbSize >= sizeof(MONITORINFOEXA)) {
    std::strcpy(info->szDevice, "\\\\.\\DISPLAY1");
  }
  return 1;
}

bool query_enum_display_mode(DWORD mode_num, DWORD* out_w, DWORD* out_h, DWORD* out_hz) {
  auto dm = query_display_metrics(g_primary_win ? g_primary_win->sdl_win : nullptr);
  if (mode_num == 0xFFFFFFFFu || mode_num == 0xFFFFFFFEu) {
    *out_w = static_cast<DWORD>(dm.mon_w);
    *out_h = static_cast<DWORD>(dm.mon_h);
    *out_hz = static_cast<DWORD>(dm.hz);
    return true;
  }
  std::vector<std::pair<int32_t, int32_t>> modes;
  modes.emplace_back(dm.mon_w, dm.mon_h);
  static const std::pair<int32_t, int32_t> kStd[] = {
    {3840, 2160}, {2560, 1600}, {2560, 1440}, {1920, 1200}, {1920, 1080},
    {1600, 900},  {1440, 900},  {1366, 768},  {1280, 800},  {1280, 720},
  };
  for (const auto& [sw, sh] : kStd) {
    if (sw <= dm.mon_w && sh <= dm.mon_h && (sw != dm.mon_w || sh != dm.mon_h)) {
      modes.emplace_back(sw, sh);
    }
  }
  if (mode_num >= modes.size()) return false;
  *out_w = static_cast<DWORD>(modes[mode_num].first);
  *out_h = static_cast<DWORD>(modes[mode_num].second);
  *out_hz = static_cast<DWORD>(dm.hz);
  return true;
}

URN_MS_ABI BOOL u32_EnumDisplaySettingsA(LPCSTR, DWORD mode_num, void* devmode) {
  if (!devmode) return 0;
  DWORD w = 0, h = 0, hz = 60, bpp = 32;
  if (!query_enum_display_mode(mode_num, &w, &h, &hz)) return 0;
  auto* b = static_cast<uint8_t*>(devmode);
  std::memcpy(b + 104, &bpp, 4);
  std::memcpy(b + 108, &w, 4);
  std::memcpy(b + 112, &h, 4);
  std::memcpy(b + 120, &hz, 4);
  return 1;
}

URN_MS_ABI BOOL u32_GetMonitorInfoW(HANDLE, MONITORINFOEXW* info) {
  if (!info) return 0;
  auto dm = query_display_metrics(g_primary_win ? g_primary_win->sdl_win : nullptr);
  info->rcMonitor = {dm.mon_x, dm.mon_y, dm.mon_x + dm.mon_w, dm.mon_y + dm.mon_h};
  info->rcWork    = {dm.work_x, dm.work_y, dm.work_x + dm.work_w, dm.work_y + dm.work_h};
  info->dwFlags   = 1;
  if (info->cbSize >= sizeof(MONITORINFOEXW)) {
    const char16_t dev[] = u"\\\\.\\DISPLAY1";
    std::memcpy(info->szDevice, dev, sizeof(dev));
  }
  return 1;
}

URN_MS_ABI BOOL u32_EnumDisplaySettingsW(LPCWSTR, DWORD mode_num, void* devmode) {
  if (!devmode) return 0;
  DWORD w = 0, h = 0, hz = 60, bpp = 32;
  if (!query_enum_display_mode(mode_num, &w, &h, &hz)) return 0;
  auto* b = static_cast<uint8_t*>(devmode);
  std::memcpy(b + 168, &bpp, 4);
  std::memcpy(b + 172, &w, 4);
  std::memcpy(b + 176, &h, 4);
  std::memcpy(b + 184, &hz, 4);
  return 1;
}

URN_MS_ABI BOOL u32_EnumDisplaySettingsExW(LPCWSTR dev, DWORD mode, void* dm, DWORD) {
  return u32_EnumDisplaySettingsW(dev, mode, dm);
}

URN_MS_ABI BOOL u32_PeekMessageW(MSG* msg, HANDLE, DWORD, DWORD, DWORD remove_msg) {
  ensure_sdl();
  auto& inp = live_input();
  SDL_Event ev;
  while (SDL_PollEvent(&ev)) {
    uint32_t ts = static_cast<uint32_t>(SDL_GetTicks());
    auto pack_xy = [](int32_t x, int32_t y) -> int64_t {
      return static_cast<int64_t>((static_cast<uint32_t>(y & 0xFFFF) << 16) | static_cast<uint32_t>(x & 0xFFFF));
    };
    auto mouse_wparam = [&]() -> uint64_t {
      uint64_t wp = 0;
      if (inp.keys[0x01] & 0x80) wp |= 0x0001; // MK_LBUTTON
      if (inp.keys[0x02] & 0x80) wp |= 0x0002; // MK_RBUTTON
      if (inp.keys[0x04] & 0x80) wp |= 0x0010; // MK_MBUTTON
      return wp;
    };
    auto map_sdl_mouse = [&](float mx, float my) -> std::pair<int32_t, int32_t> {
      float sx = 1.0f, sy = 1.0f;
      if (g_primary_win && g_primary_win->sdl_win) {
        int lw = 0, lh = 0;
        SDL_GetWindowSize(g_primary_win->sdl_win, &lw, &lh);
        int target_w = (g_swapchain_w > 0) ? g_swapchain_w : g_primary_win->width;
        int target_h = (g_swapchain_h > 0) ? g_swapchain_h : g_primary_win->height;
        if (lw > 0 && lh > 0 && target_w > 0 && target_h > 0) {
          sx = static_cast<float>(target_w) / static_cast<float>(lw);
          sy = static_cast<float>(target_h) / static_cast<float>(lh);
        }
      }
      return {static_cast<int32_t>(mx * sx), static_cast<int32_t>(my * sy)};
    };
    switch (ev.type) {
      case SDL_EVENT_QUIT:
      case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        g_msg_queue.push_back(MSG{g_primary_win, 0x0010 /*WM_CLOSE*/, 0, 0, ts, {inp.mouse_x, inp.mouse_y}});
        arm_shutdown_watchdog(0);
        break;
      case SDL_EVENT_MOUSE_MOTION: {
        auto [x, y] = map_sdl_mouse(ev.motion.x, ev.motion.y);
        inp.mouse_x = x;
        inp.mouse_y = y;
        g_msg_queue.push_back(MSG{g_primary_win, 0x0200 /*WM_MOUSEMOVE*/, mouse_wparam(),
                                  pack_xy(inp.mouse_x, inp.mouse_y), ts, {inp.mouse_x, inp.mouse_y}});
        int64_t rseq = push_raw_mouse_event(static_cast<int32_t>(ev.motion.xrel),
                                            static_cast<int32_t>(ev.motion.yrel), 0, 0);
        g_msg_queue.push_back(MSG{g_primary_win, 0x00FF /*WM_INPUT*/, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        break;
      }
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP: {
        bool down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        auto [x, y] = map_sdl_mouse(ev.button.x, ev.button.y);
        inp.mouse_x = x;
        inp.mouse_y = y;
        DWORD wm = 0;
        uint8_t vk = 0;
        uint16_t raw_bf = 0;
        if (ev.button.button == SDL_BUTTON_LEFT)   { vk = 0x01; wm = down ? 0x0201 : 0x0202; raw_bf = down ? 0x0001 : 0x0002; }
        if (ev.button.button == SDL_BUTTON_RIGHT)  { vk = 0x02; wm = down ? 0x0204 : 0x0205; raw_bf = down ? 0x0004 : 0x0008; }
        if (ev.button.button == SDL_BUTTON_MIDDLE) { vk = 0x04; wm = down ? 0x0207 : 0x0208; raw_bf = down ? 0x0010 : 0x0020; }
        if (vk) inp.keys[vk] = down ? 0x80 : 0x00;
        if (wm) {
          g_msg_queue.push_back(MSG{g_primary_win, wm, mouse_wparam(),
                                    pack_xy(inp.mouse_x, inp.mouse_y), ts, {inp.mouse_x, inp.mouse_y}});
          int64_t rseq = push_raw_mouse_event(0, 0, raw_bf, 0);
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FF /*WM_INPUT*/, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        }
        break;
      }
      case SDL_EVENT_MOUSE_WHEEL: {
        int16_t delta = static_cast<int16_t>(ev.wheel.y * 120.0f);
        uint64_t wp = (static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16) | mouse_wparam();
        g_msg_queue.push_back(MSG{g_primary_win, 0x020A /*WM_MOUSEWHEEL*/, wp,
                                  pack_xy(inp.mouse_x, inp.mouse_y), ts, {inp.mouse_x, inp.mouse_y}});
        int64_t rseq = push_raw_mouse_event(0, 0, 0x0400 /*RI_MOUSE_WHEEL*/, delta);
        g_msg_queue.push_back(MSG{g_primary_win, 0x00FF /*WM_INPUT*/, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        break;
      }
      case SDL_EVENT_GAMEPAD_ADDED:
      case SDL_EVENT_GAMEPAD_REMOVED: {
        xinput_refresh_gamepads();
        if (g_primary_win) {
          uint64_t gidc = (ev.type == SDL_EVENT_GAMEPAD_ADDED) ? 1ULL /*GIDC_ARRIVAL*/ : 2ULL /*GIDC_REMOVAL*/;
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FE /*WM_INPUT_DEVICE_CHANGE*/, gidc, 0x7010LL, ts, {inp.mouse_x, inp.mouse_y}});
          g_msg_queue.push_back(MSG{g_primary_win, 0x0219 /*WM_DEVICECHANGE*/, 0x0007ULL /*DBT_DEVNODES_CHANGED*/, 0, ts, {inp.mouse_x, inp.mouse_y}});
        }
        break;
      }
      case SDL_EVENT_KEY_DOWN:
      case SDL_EVENT_KEY_UP: {
        bool down = (ev.type == SDL_EVENT_KEY_DOWN);
        uint8_t vk = sdl_scancode_to_vk(ev.key.scancode);
        bool is_e0 = false;
        uint16_t ps2 = sdl_scancode_to_ps2(ev.key.scancode, &is_e0);
        if (vk) {
          inp.keys[vk] = down ? 0x80 : 0x00;
          if (vk == 0xA0 || vk == 0xA1) inp.keys[0x10] = down ? 0x80 : 0x00; // VK_SHIFT
          if (vk == 0xA2 || vk == 0xA3) inp.keys[0x11] = down ? 0x80 : 0x00; // VK_CONTROL
          if (vk == 0xA4 || vk == 0xA5) inp.keys[0x12] = down ? 0x80 : 0x00; // VK_MENU
          int64_t lp = 1 | (static_cast<int64_t>(ps2 & 0xFF) << 16) |
                       (is_e0 ? (1LL << 24) : 0LL) |
                       (down ? 0LL : ((1LL << 30) | (1LL << 31)));
          g_msg_queue.push_back(MSG{g_primary_win, down ? 0x0100u : 0x0101u, vk, lp, ts, {inp.mouse_x, inp.mouse_y}});
          if (down && (vk == 0x08 || vk == 0x09 || vk == 0x0D)) {
            g_msg_queue.push_back(MSG{g_primary_win, 0x0102u /*WM_CHAR*/, vk, lp, ts, {inp.mouse_x, inp.mouse_y}});
          }
          int64_t rseq = push_raw_key_event(vk, ps2, is_e0, down);
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FF /*WM_INPUT*/, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        }
        break;
      }
      case SDL_EVENT_TEXT_INPUT: {
        if (ev.text.text && *ev.text.text) {
          std::u16string w = utf::utf8_to_utf16(ev.text.text);
          for (char16_t ch : w) {
            g_msg_queue.push_back(MSG{g_primary_win, 0x0102u /*WM_CHAR*/, static_cast<uint64_t>(ch), 1, ts, {inp.mouse_x, inp.mouse_y}});
          }
        }
        break;
      }
      case SDL_EVENT_WINDOW_FOCUS_GAINED:
        g_msg_queue.push_back(MSG{g_primary_win, 0x001C /*WM_ACTIVATEAPP*/, 1, 0, ts, {0, 0}});
        g_msg_queue.push_back(MSG{g_primary_win, 0x0006 /*WM_ACTIVATE*/, 1, 0, ts, {0, 0}});
        g_msg_queue.push_back(MSG{g_primary_win, 0x0007 /*WM_SETFOCUS*/, 0, 0, ts, {0, 0}});
        break;
      case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        restore_default_cursor();
        break;
      case SDL_EVENT_WINDOW_FOCUS_LOST:
        restore_default_cursor();
        g_msg_queue.push_back(MSG{g_primary_win, 0x0008 /*WM_KILLFOCUS*/, 0, 0, ts, {0, 0}});
        g_msg_queue.push_back(MSG{g_primary_win, 0x0006 /*WM_ACTIVATE*/, 0, 0, ts, {0, 0}});
        g_msg_queue.push_back(MSG{g_primary_win, 0x001C /*WM_ACTIVATEAPP*/, 0, 0, ts, {0, 0}});
        break;
      case SDL_EVENT_WINDOW_RESIZED:
      case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        // Notify Unity of resize when in fullscreen OR when the game opted into WS_THICKFRAME
        if (g_primary_win) {
          bool is_fs = g_primary_win->sdl_win && (SDL_GetWindowFlags(g_primary_win->sdl_win) & SDL_WINDOW_FULLSCREEN);
          if (is_fs || (g_primary_win->style & 0x00040000u)) {
            int pw = ev.window.data1, ph = ev.window.data2;
            if (g_primary_win->sdl_win) {
              SDL_GetWindowSizeInPixels(g_primary_win->sdl_win, &pw, &ph);
            }
            if (pw > 0 && ph > 0) {
              g_primary_win->width  = pw;
              g_primary_win->height = ph;
              g_msg_queue.push_back(MSG{g_primary_win, 0x0005 /*WM_SIZE*/, 0,
                                        pack_xy(pw, ph), ts, {0, 0}});
              g_msg_queue.push_back(MSG{g_primary_win, 0x0232 /*WM_EXITSIZEMOVE*/, 0, 0, ts, {0, 0}});
            }
          }
        }
        break;
      default:
        break;
    }
  }
  // Lock-free fast-path drain of decoupled touch/virtual input queue (0 locks when idle)
  if (g_primary_win) {
    static std::vector<VirtualInputEvent> s_vbatch;
    if (drain_virtual_input_events(s_vbatch)) {
      uint32_t ts = static_cast<uint32_t>(SDL_GetTicks());
      auto v_mwp = [&]() -> uint64_t {
        uint64_t w = 0;
        if (inp.keys[0x01] & 0x80) w |= 0x0001;
        if (inp.keys[0x02] & 0x80) w |= 0x0002;
        if (inp.keys[0x04] & 0x80) w |= 0x0010;
        return w;
      };
      auto v_pxy = [](int32_t x, int32_t y) -> int64_t {
        return static_cast<int64_t>((static_cast<uint32_t>(y & 0xFFFF) << 16) | static_cast<uint32_t>(x & 0xFFFF));
      };
      for (const auto& iv : s_vbatch) {
        if (iv.kind == VirtualInputEvent::Key) {
          bool e0 = false;
          uint16_t sc = vk_to_ps2_scancode(iv.vk, &e0);
          uint8_t vk = iv.vk;
          auto set_k = [&](uint8_t k) {
            if (iv.pressed) inp.keys[k] = static_cast<uint8_t>((inp.keys[k] ^ 0x01u) | 0x80u);
            else inp.keys[k] &= static_cast<uint8_t>(~0x80u);
          };
          set_k(vk);
          if (vk == 0xA0 || vk == 0xA1) set_k(0x10);
          else if (vk == 0x10) set_k(0xA0);
          else if (vk == 0xA2 || vk == 0xA3) set_k(0x11);
          else if (vk == 0x11) set_k(0xA2);
          else if (vk == 0xA4 || vk == 0xA5) set_k(0x12);
          else if (vk == 0x12) set_k(0xA4);
          int64_t lp = 1LL | (static_cast<int64_t>(sc) << 16) | (e0 ? (1LL << 24) : 0LL)
                     | (iv.pressed ? 0LL : (3LL << 30));
          g_msg_queue.push_back(MSG{g_primary_win, iv.pressed ? 0x0100u : 0x0101u, vk, lp, ts, {inp.mouse_x, inp.mouse_y}});
          if (iv.pressed && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == 0x20 || vk == 0x0D || vk == 0x08)) {
            bool shift = (inp.keys[0x10] & 0x80) != 0;
            uint32_t ch = (vk >= 'A' && vk <= 'Z' && !shift) ? (vk + 32u) : vk;
            g_msg_queue.push_back(MSG{g_primary_win, 0x0102u, ch, lp, ts, {inp.mouse_x, inp.mouse_y}});
          }
          int64_t rseq = push_raw_key_event(vk, sc, e0, iv.pressed);
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FFu, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        } else if (iv.kind == VirtualInputEvent::MouseBtn) {
          uint8_t vk = (iv.a == 1) ? 0x01 : (iv.a == 2) ? 0x02 : 0x04;
          if (iv.pressed) inp.keys[vk] |= 0x80u; else inp.keys[vk] &= static_cast<uint8_t>(~0x80u);
          DWORD wm = (iv.a == 1) ? (iv.pressed ? 0x0201u : 0x0202u)
                   : (iv.a == 2) ? (iv.pressed ? 0x0204u : 0x0205u)
                                 : (iv.pressed ? 0x0207u : 0x0208u);
          uint16_t bf = (iv.a == 1) ? (iv.pressed ? 0x0001u : 0x0002u)
                      : (iv.a == 2) ? (iv.pressed ? 0x0004u : 0x0008u)
                                    : (iv.pressed ? 0x0010u : 0x0020u);
          g_msg_queue.push_back(MSG{g_primary_win, wm, v_mwp(),
                                    v_pxy(inp.mouse_x, inp.mouse_y), ts, {inp.mouse_x, inp.mouse_y}});
          int64_t rseq = push_raw_mouse_event(0, 0, bf, 0);
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FFu, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        } else if (iv.kind == VirtualInputEvent::MouseDelta) {
          inp.mouse_x = std::clamp(inp.mouse_x + iv.a, 0, std::max(1, g_primary_win->width - 1));
          inp.mouse_y = std::clamp(inp.mouse_y + iv.b, 0, std::max(1, g_primary_win->height - 1));
          g_msg_queue.push_back(MSG{g_primary_win, 0x0200u, v_mwp(),
                                    v_pxy(inp.mouse_x, inp.mouse_y), ts, {inp.mouse_x, inp.mouse_y}});
          int64_t rseq = push_raw_mouse_event(iv.a, iv.b, 0, 0);
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FFu, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        } else if (iv.kind == VirtualInputEvent::MouseWheel) {
          uint64_t wp = (static_cast<uint64_t>(static_cast<uint16_t>(iv.a)) << 16) | v_mwp();
          g_msg_queue.push_back(MSG{g_primary_win, 0x020Au, wp,
                                    v_pxy(inp.mouse_x, inp.mouse_y), ts, {inp.mouse_x, inp.mouse_y}});
          int64_t rseq = push_raw_mouse_event(0, 0, 0x0400u, static_cast<int16_t>(iv.a));
          g_msg_queue.push_back(MSG{g_primary_win, 0x00FFu, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
        }
      }
    }
  }
  if (g_msg_queue.empty()) return 0;
  if (msg) *msg = g_msg_queue.front();
  if (remove_msg & 1) g_msg_queue.pop_front();
  return 1;
}

URN_MS_ABI BOOL u32_GetMessageW(MSG* msg, HANDLE hwnd, DWORD msg_min, DWORD msg_max) {
  for (;;) {
    if (u32_PeekMessageW(msg, hwnd, msg_min, msg_max, 1 /*PM_REMOVE*/)) {
      return (msg && msg->message == 0x0012 /*WM_QUIT*/) ? 0 : 1;
    }
    SDL_WaitEventTimeout(nullptr, 16);
  }
}

URN_MS_ABI BOOL u32_TranslateMessage(const MSG*) { return 1; }
URN_MS_ABI int64_t u32_DispatchMessageW(const MSG* msg) {
  if (!msg) return 0;
  WndProcFn wp = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_u32_mtx);
    if (auto it = g_windows.find(msg->hwnd); it != g_windows.end()) wp = it->second->wndproc;
  }
  return wp ? static_cast<int64_t>(cpu::backend().call_guest64(
                  reinterpret_cast<uint64_t>(wp),
                  reinterpret_cast<uint64_t>(msg->hwnd),
                  static_cast<uint64_t>(msg->message),
                  msg->wParam,
                  static_cast<uint64_t>(msg->lParam))) : 0;
}

URN_MS_ABI HANDLE u32_LoadCursorW(HANDLE, LPCWSTR name) {
  uintptr_t id = reinterpret_cast<uintptr_t>(name);
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(load_system_cursor_handle(static_cast<uint32_t>(id))));
}
URN_MS_ABI HANDLE u32_LoadCursorA(HANDLE, LPCSTR name) {
  uintptr_t id = reinterpret_cast<uintptr_t>(name);
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(load_system_cursor_handle(static_cast<uint32_t>(id))));
}
URN_MS_ABI HANDLE u32_LoadIconW(HANDLE, LPCWSTR)   { return reinterpret_cast<HANDLE>(0x3002); }
URN_MS_ABI HANDLE u32_LoadIconA(HANDLE, LPCSTR)    { return reinterpret_cast<HANDLE>(0x3002); }
URN_MS_ABI HANDLE u32_LoadImageW(HANDLE, LPCWSTR, DWORD, int32_t, int32_t, DWORD) { return reinterpret_cast<HANDLE>(0x3003); }
URN_MS_ABI HANDLE u32_SetCursor(HANDLE h) {
  uint32_t prev = apply_cursor_handle(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)));
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(prev));
}
URN_MS_ABI int32_t u32_ShowCursor(BOOL bShow) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  g_cursor_show_count += bShow ? 1 : -1;
  update_sdl_mouse_grab_locked();
  return g_cursor_show_count;
}
URN_MS_ABI HANDLE u32_GetDC(HANDLE)                { return reinterpret_cast<HANDLE>(0xDC01); }
URN_MS_ABI int32_t u32_ReleaseDC(HANDLE, HANDLE)   { return 1; }
URN_MS_ABI HANDLE u32_GetDesktopWindow()           { return reinterpret_cast<HANDLE>(0xDE50); }
URN_MS_ABI BOOL u32_SetWindowTextW(HANDLE hwnd, LPCWSTR title) {
  if (!title) return 1;
  std::string t = utf::utf16_to_utf8(std::u16string_view(title, w16len(title)));
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  if (auto it = g_windows.find(hwnd); it != g_windows.end()) {
    it->second->title = t;
    if (it->second->sdl_win) SDL_SetWindowTitle(it->second->sdl_win, t.c_str());
  }
  return 1;
}
URN_MS_ABI DWORD u32_GetWindowThreadProcessId(HANDLE, DWORD* pid_out) {
  if (pid_out) *pid_out = static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueProcess);
  return static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueThread);
}
URN_MS_ABI int64_t u32_SendMessageW(HANDLE hwnd, DWORD msg, uint64_t wp, int64_t lp) {
  WndProcFn wproc = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_u32_mtx);
    if (auto it = g_windows.find(hwnd); it != g_windows.end()) wproc = it->second->wndproc;
  }
  return wproc ? static_cast<int64_t>(cpu::backend().call_guest64(
                     reinterpret_cast<uint64_t>(wproc),
                     reinterpret_cast<uint64_t>(hwnd),
                     static_cast<uint64_t>(msg),
                     wp,
                     static_cast<uint64_t>(lp))) : 0;
}
URN_MS_ABI BOOL u32_PostMessageW(HANDLE hwnd, DWORD msg, uint64_t wp, int64_t lp) {
  {
    std::lock_guard<std::mutex> lock(g_u32_mtx);
    g_msg_queue.push_back(MSG{hwnd, msg, wp, lp, 0, {0, 0}});
  }
  if (msg == 0x0010 /*WM_CLOSE*/ || msg == 0x0012 /*WM_QUIT*/) {
    arm_shutdown_watchdog(0);
  }
  return 1;
}
URN_MS_ABI void u32_PostQuitMessage(int32_t code) {
  u32_PostMessageW(g_primary_win, 0x0012 /*WM_QUIT*/, static_cast<uint64_t>(code), 0);
  arm_shutdown_watchdog(code);
}
URN_MS_ABI ULONG_PTR u32_SetTimer(HANDLE, ULONG_PTR id, DWORD, void*) { return id ? id : 1; }
URN_MS_ABI BOOL u32_KillTimer(HANDLE, ULONG_PTR) { return 1; }
URN_MS_ABI BOOL u32_ClipCursor(const RECT* rc) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  if (!rc) {
    g_cursor_clipped = false;
  } else {
    int32_t w = rc->right - rc->left;
    int32_t h = rc->bottom - rc->top;
    // Unity locks the cursor by clipping to a tiny center rect or while cursor is hidden
    g_cursor_clipped = (w <= 32 && h <= 32) || (g_cursor_show_count < 0);
  }
  update_sdl_mouse_grab_locked();
  return 1;
}
URN_MS_ABI HANDLE u32_SetCapture(HANDLE h) {
  SDL_CaptureMouse(h != nullptr);
  return h;
}
URN_MS_ABI BOOL u32_ReleaseCapture() {
  SDL_CaptureMouse(false);
  return 1;
}
URN_MS_ABI HANDLE u32_GetParent(HANDLE) { return nullptr; }
URN_MS_ABI HANDLE u32_GetAncestor(HANDLE h, DWORD) { return h; }
URN_MS_ABI BOOL   u32_IsChild(HANDLE, HANDLE) { return 0; }
URN_MS_ABI BOOL   u32_EnableWindow(HANDLE hwnd, BOOL enable) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  bool was_disabled = !it->second->enabled;
  it->second->enabled = (enable != 0);
  return was_disabled ? 1 : 0;
}
URN_MS_ABI BOOL   u32_InvalidateRect(HANDLE, const RECT*, BOOL) { return 1; }
URN_MS_ABI BOOL   u32_RedrawWindow(HANDLE, const RECT*, HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL   u32_MoveWindow(HANDLE h, int32_t x, int32_t y, int32_t w, int32_t hgt, BOOL) {
  return u32_SetWindowPos(h, nullptr, x, y, w, hgt, 0);
}
URN_MS_ABI BOOL   u32_GetWindowPlacement(HANDLE hwnd, void* wp) {
  if (!wp) return 0;
  auto* p = static_cast<uint32_t*>(wp);
  std::memset(p, 0, 44);
  p[0] = 44;
  p[2] = 1; // SW_SHOWNORMAL
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  if (auto it = g_windows.find(hwnd); it != g_windows.end()) {
    p[9] = static_cast<uint32_t>(it->second->width);
    p[10] = static_cast<uint32_t>(it->second->height);
  }
  return 1;
}
URN_MS_ABI BOOL   u32_SetWindowPlacement(HANDLE hwnd, const void* wp) {
  if (!wp) return 0;
  uint32_t cmd = static_cast<const uint32_t*>(wp)[2];
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  if (auto it = g_windows.find(hwnd); it != g_windows.end() && it->second->sdl_win) {
    if (cmd == 3) SDL_MaximizeWindow(it->second->sdl_win);
    else if (cmd == 2 || cmd == 6) SDL_MinimizeWindow(it->second->sdl_win);
    else if (cmd == 9) SDL_RestoreWindow(it->second->sdl_win);
  }
  return 1;
}
URN_MS_ABI BOOL   u32_RegisterTouchWindow(HANDLE, ULONG) { return 1; }
URN_MS_ABI BOOL   u32_UnregisterTouchWindow(HANDLE) { return 1; }
URN_MS_ABI DWORD   u32_GetMessagePos()  {
  auto& inp = live_input();
  return static_cast<DWORD>((static_cast<uint32_t>(inp.mouse_x) & 0xFFFFu) |
                            ((static_cast<uint32_t>(inp.mouse_y) & 0xFFFFu) << 16));
}
URN_MS_ABI LONG    u32_GetMessageTime() { return static_cast<LONG>(SDL_GetTicks()); }
URN_MS_ABI int64_t u32_GetMessageExtraInfo() { return 0; }
URN_MS_ABI DWORD   u32_GetDpiForWindow(HANDLE) { return 96; }
URN_MS_ABI int32_t u32_GetSystemMetricsForDpi(int32_t idx, DWORD) { return u32_GetSystemMetrics(idx); }
URN_MS_ABI BOOL    u32_AdjustWindowRectExForDpi(RECT*, DWORD, BOOL, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL    u32_EnableNonClientDpiScaling(HANDLE) { return 1; }
URN_MS_ABI BOOL    u32_SystemParametersInfoForDpi(DWORD action, DWORD, void* pvParam, DWORD, DWORD) {
  if (action == 0x0030 /*SPI_GETWORKAREA*/ && pvParam) {
    SDL_Rect r{0, 0, 1920, 1080};
    SDL_DisplayID did = SDL_GetPrimaryDisplay();
    if (did) SDL_GetDisplayUsableBounds(did, &r);
    *static_cast<RECT*>(pvParam) = RECT{r.x, r.y, r.x + r.w, r.y + r.h};
    return 1;
  }
  return 0;
}
URN_MS_ABI BOOL    u32_WaitMessage() {
  if (g_msg_queue.empty()) SDL_WaitEventTimeout(nullptr, 16);
  return 1;
}

URN_MS_ABI BOOL u32_SetWindowDisplayAffinity(HANDLE, DWORD) { return 1; }
URN_MS_ABI HANDLE gdi_GetStockObject(int32_t) { return reinterpret_cast<HANDLE>(0x6D01); }
URN_MS_ABI BOOL u32_GetCursorPos(POINT* pt) {
  if (pt) {
    auto& inp = live_input();
    pt->x = inp.mouse_x;
    pt->y = inp.mouse_y;
  }
  return 1;
}
URN_MS_ABI BOOL u32_SetCursorPos(int32_t x, int32_t y) {
  auto& inp = live_input();
  inp.mouse_x = x;
  inp.mouse_y = y;
  return 1;
}
URN_MS_ABI BOOL u32_ScreenToClient(HANDLE, POINT*) { return 1; }
URN_MS_ABI BOOL u32_ClientToScreen(HANDLE, POINT*) { return 1; }
URN_MS_ABI BOOL u32_SystemParametersInfoW(DWORD action, DWORD uiParam, void* pvParam, DWORD fWinIni) {
  return u32_SystemParametersInfoForDpi(action, uiParam, pvParam, fWinIni, 96);
}
URN_MS_ABI int32_t gdi_GetDeviceCaps(HANDLE, int32_t idx) {
  if (idx == 88 || idx == 90) return 96; // LOGPIXELSX / LOGPIXELSY
  if (idx == 116) return 60;             // VREFRESH
  return 32;
}
URN_MS_ABI int32_t u32_MessageBoxW(HANDLE, LPCWSTR text, LPCWSTR cap, DWORD) {
  std::string t = text ? utf::utf16_to_utf8(std::u16string_view(text, w16len(text))) : "";
  std::string c = cap  ? utf::utf16_to_utf8(std::u16string_view(cap, w16len(cap))) : "";
  URN_WARN("msgbox", "[%s] %s", c.c_str(), t.c_str());
  return 1; // IDOK
}

} // namespace

SDL_Window* get_sdl_window_for_hwnd(HANDLE hwnd) {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  if (auto it = g_windows.find(hwnd); it != g_windows.end() && it->second->sdl_win) {
    return it->second->sdl_win;
  }
  return g_primary_win ? g_primary_win->sdl_win : nullptr;
}

HANDLE get_primary_hwnd() {
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  return g_primary_win;
}

void notify_swapchain_size(int32_t w, int32_t h) {
  if (w <= 0 || h <= 0) return;
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  g_swapchain_w = w;
  g_swapchain_h = h;
}

void inject_mouse_move(int32_t x, int32_t y) {
  auto& inp = live_input();
  inp.mouse_x = x;
  inp.mouse_y = y;
  if (auto* w32 = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    SDL_Event ev{};
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.motion.windowID = SDL_GetWindowID(w32);
    ev.motion.x = static_cast<float>(x);
    ev.motion.y = static_cast<float>(y);
    SDL_PushEvent(&ev);
    return;
  }
  int64_t lp = static_cast<int64_t>((static_cast<uint32_t>(y & 0xFFFF) << 16) | static_cast<uint32_t>(x & 0xFFFF));
  uint64_t wp = ((inp.keys[0x01] & 0x80) ? 1ULL : 0ULL) | ((inp.keys[0x02] & 0x80) ? 2ULL : 0ULL);
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  g_msg_queue.push_back(MSG{g_primary_win, 0x0200 /*WM_MOUSEMOVE*/, wp, lp, static_cast<DWORD>(SDL_GetTicks()), {x, y}});
}

void inject_mouse_button(int button, bool down) {
  auto& inp = live_input();
  if (auto* w32 = static_cast<SDL_Window*>(get_primary_sdl_window32())) {
    SDL_Event ev{};
    ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    ev.button.windowID = SDL_GetWindowID(w32);
    ev.button.button = (button == 1) ? SDL_BUTTON_LEFT : (button == 2) ? SDL_BUTTON_RIGHT : SDL_BUTTON_MIDDLE;
    ev.button.down = down;
    ev.button.x = static_cast<float>(inp.mouse_x);
    ev.button.y = static_cast<float>(inp.mouse_y);
    SDL_PushEvent(&ev);
    return;
  }
  DWORD wm = 0;
  uint8_t vk = 0;
  if (button == 1)      { vk = 0x01; wm = down ? 0x0201u : 0x0202u; }
  else if (button == 2) { vk = 0x02; wm = down ? 0x0204u : 0x0205u; }
  else if (button == 3) { vk = 0x04; wm = down ? 0x0207u : 0x0208u; }
  if (vk) inp.keys[vk] = down ? 0x80 : 0x00;
  if (!wm) return;
  int64_t lp = static_cast<int64_t>((static_cast<uint32_t>(inp.mouse_y & 0xFFFF) << 16) |
                                    static_cast<uint32_t>(inp.mouse_x & 0xFFFF));
  uint64_t wp = ((inp.keys[0x01] & 0x80) ? 1ULL : 0ULL) | ((inp.keys[0x02] & 0x80) ? 2ULL : 0ULL);
  uint16_t raw_bf = 0;
  if (button == 1)      raw_bf = down ? 0x0001u : 0x0002u;
  else if (button == 2) raw_bf = down ? 0x0004u : 0x0008u;
  else if (button == 3) raw_bf = down ? 0x0010u : 0x0020u;
  DWORD ts = static_cast<DWORD>(SDL_GetTicks());
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  g_msg_queue.push_back(MSG{g_primary_win, wm, wp, lp, ts, {inp.mouse_x, inp.mouse_y}});
  if (raw_bf) {
    int64_t rseq = push_raw_mouse_event(0, 0, raw_bf, 0);
    g_msg_queue.push_back(MSG{g_primary_win, 0x00FF /*WM_INPUT*/, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
  }
}

void inject_key(uint8_t vk, bool down) {
  auto& inp = live_input();
  inp.keys[vk] = down ? 0x80 : 0x00;
  int64_t lp = 1 | (down ? 0LL : ((1LL << 30) | (1LL << 31)));
  DWORD ts = static_cast<DWORD>(SDL_GetTicks());
  std::lock_guard<std::mutex> lock(g_u32_mtx);
  g_msg_queue.push_back(MSG{g_primary_win, down ? 0x0100u : 0x0101u, vk, lp, ts, {inp.mouse_x, inp.mouse_y}});
  int64_t rseq = push_raw_key_event(vk, 0, false, down);
  g_msg_queue.push_back(MSG{g_primary_win, 0x00FF /*WM_INPUT*/, 0, rseq, ts, {inp.mouse_x, inp.mouse_y}});
}

void register_user32_apis(Runtime& rt) {
  auto reg = [&](const char* name, auto fn) { rt.register_api("user32.dll", name, fn); };
  reg("GetSystemMetrics",        &u32_GetSystemMetrics);
  reg("RegisterClassExW",        &u32_RegisterClassExW);
  reg("UnregisterClassW",        &u32_UnregisterClassW);
  reg("DefWindowProcW",          &u32_DefWindowProcW);
  reg("CreateWindowExW",         &u32_CreateWindowExW);
  reg("DestroyWindow",           &u32_DestroyWindow);
  reg("ShowWindow",              &u32_ShowWindow);
  reg("UpdateWindow",            &u32_UpdateWindow);
  reg("IsWindow",                &u32_IsWindow);
  reg("IsWindowVisible",         &u32_IsWindowVisible);
  reg("IsIconic",                &u32_IsIconic);
  reg("SetForegroundWindow",     &u32_SetForegroundWindow);
  reg("GetForegroundWindow",     &u32_GetForegroundWindow);
  reg("GetActiveWindow",         &u32_GetActiveWindow);
  reg("GetFocus",                &u32_GetFocus);
  reg("SetFocus",                &u32_SetFocus);
  reg("GetClientRect",           &u32_GetClientRect);
  reg("GetWindowRect",           &u32_GetWindowRect);
  reg("AdjustWindowRectEx",      &u32_AdjustWindowRectEx);
  reg("SetWindowPos",            &u32_SetWindowPos);
  reg("GetWindowLongPtrW",       &u32_GetWindowLongPtrW);
  reg("SetWindowLongPtrW",       &u32_SetWindowLongPtrW);
  reg("GetWindowLongPtrA",       &u32_GetWindowLongPtrW);
  reg("SetWindowLongPtrA",       &u32_SetWindowLongPtrW);
  reg("GetWindowLongW",          &u32_GetWindowLongPtrW);
  reg("SetWindowLongW",          &u32_SetWindowLongPtrW);
  reg("GetWindowLongA",          &u32_GetWindowLongPtrW);
  reg("SetWindowLongA",          &u32_SetWindowLongPtrW);
  reg("EnumDisplayMonitors",     &u32_EnumDisplayMonitors);
  reg("MonitorFromWindow",       &u32_MonitorFromWindow);
  reg("MonitorFromPoint",        &u32_MonitorFromPoint);
  reg("MonitorFromRect",         &u32_MonitorFromRect);
  reg("GetMonitorInfoW",         &u32_GetMonitorInfoW);
  reg("GetMonitorInfoA",         &u32_GetMonitorInfoA);
  reg("EnumDisplaySettingsW",    &u32_EnumDisplaySettingsW);
  reg("EnumDisplaySettingsExW",  &u32_EnumDisplaySettingsExW);
  reg("EnumDisplaySettingsA",    &u32_EnumDisplaySettingsA);
  reg("PeekMessageW",            &u32_PeekMessageW);
  reg("PeekMessageA",            &u32_PeekMessageW);
  reg("GetMessageW",             &u32_GetMessageW);
  reg("GetMessageA",             &u32_GetMessageW);
  reg("TranslateMessage",        &u32_TranslateMessage);
  reg("DispatchMessageW",        &u32_DispatchMessageW);
  reg("DispatchMessageA",        &u32_DispatchMessageW);
  reg("SendMessageA",            &u32_SendMessageW);
  reg("PostMessageA",            &u32_PostMessageW);
  reg("LoadCursorW",             &u32_LoadCursorW);
  reg("LoadCursorA",             &u32_LoadCursorA);
  reg("LoadIconW",               &u32_LoadIconW);
  reg("LoadIconA",               &u32_LoadIconA);
  reg("LoadImageW",              &u32_LoadImageW);
  reg("SetCursor",               &u32_SetCursor);
  reg("ShowCursor",              &u32_ShowCursor);
  reg("GetDC",                   &u32_GetDC);
  reg("ReleaseDC",               &u32_ReleaseDC);
  reg("GetDesktopWindow",        &u32_GetDesktopWindow);
  reg("SetWindowTextW",          &u32_SetWindowTextW);
  reg("GetWindowThreadProcessId",&u32_GetWindowThreadProcessId);
  reg("SendMessageW",            &u32_SendMessageW);
  reg("PostMessageW",            &u32_PostMessageW);
  reg("PostQuitMessage",         &u32_PostQuitMessage);
  reg("SetTimer",                &u32_SetTimer);
  reg("KillTimer",               &u32_KillTimer);
  reg("ClipCursor",              &u32_ClipCursor);
  reg("SetCapture",              &u32_SetCapture);
  reg("ReleaseCapture",          &u32_ReleaseCapture);
  reg("SetWindowDisplayAffinity",&u32_SetWindowDisplayAffinity);
  reg("GetParent",               &u32_GetParent);
  reg("GetAncestor",             &u32_GetAncestor);
  reg("IsChild",                 &u32_IsChild);
  reg("EnableWindow",            &u32_EnableWindow);
  reg("InvalidateRect",          &u32_InvalidateRect);
  reg("RedrawWindow",            &u32_RedrawWindow);
  reg("MoveWindow",              &u32_MoveWindow);
  reg("GetWindowPlacement",      &u32_GetWindowPlacement);
  reg("SetWindowPlacement",      &u32_SetWindowPlacement);
  reg("RegisterTouchWindow",     &u32_RegisterTouchWindow);
  reg("UnregisterTouchWindow",   &u32_UnregisterTouchWindow);
  reg("GetMessagePos",           &u32_GetMessagePos);
  reg("GetMessageTime",          &u32_GetMessageTime);
  reg("GetMessageExtraInfo",     &u32_GetMessageExtraInfo);
  reg("WaitMessage",             &u32_WaitMessage);
  reg("GetDpiForWindow",         &u32_GetDpiForWindow);
  reg("GetSystemMetricsForDpi",  &u32_GetSystemMetricsForDpi);
  reg("AdjustWindowRectExForDpi",&u32_AdjustWindowRectExForDpi);
  reg("EnableNonClientDpiScaling",&u32_EnableNonClientDpiScaling);
  reg("SystemParametersInfoForDpi",&u32_SystemParametersInfoForDpi);
  reg("GetCursorPos",            &u32_GetCursorPos);
  reg("SetCursorPos",            &u32_SetCursorPos);
  reg("ScreenToClient",          &u32_ScreenToClient);
  reg("ClientToScreen",          &u32_ClientToScreen);
  reg("SystemParametersInfoW",   &u32_SystemParametersInfoW);
  reg("MessageBoxW",             &u32_MessageBoxW);
  rt.register_api("gdi32.dll", "GetDeviceCaps",  &gdi_GetDeviceCaps);
  rt.register_api("gdi32.dll", "GetStockObject", &gdi_GetStockObject);
}

bool is_relative_mouse_mode() {
  std::lock_guard<std::mutex> lk(g_u32_mtx);
  if (!g_primary_win || !g_primary_win->sdl_win) return false;
  return SDL_GetWindowRelativeMouseMode(g_primary_win->sdl_win);
}

} // namespace urn::win32
