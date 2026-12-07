#include "wm/wm_core.hpp"
#include "kernel/object_table.hpp"

#include "cpu/exec_backend.hpp"
#include "runtime/lowmem32.hpp"
#include "wm/sdl_icon_cursor.hpp"
#include "common/log.hpp"

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace urn::win32 {
void mark_gdi_scene_dirty();
void destroy_gdi_window_surface(uint32_t hwnd);
}

namespace urn::wm {

namespace {

struct WindowClassEntry {
  std::string name;
  uint64_t wndproc = 0;
  bool is_32bit = false;
  uint16_t atom = 0;
};

struct WindowObj {
  uint32_t hwnd = 0;
  uint32_t owner_tid = 0;
  uint32_t parent_hwnd = 0;
  bool is_32bit = false;
  std::string class_lower;
  std::string title;
  uint64_t wndproc = 0;
  uint32_t style = 0;
  uint32_t ex_style = 0;
  int32_t x = 0, y = 0;
  bool pos_explicit = false;
  uint64_t z_order = 0;
  int32_t width = 1280, height = 720;
  int32_t normal_w = 1280, normal_h = 720;
  int64_t user_data = 0;
  bool visible = false;
  bool enabled = true;
  bool zoomed = false;
  bool iconic = false;
  bool needs_paint = false;
  SDL_Window* sdl_win = nullptr;
  std::unordered_map<int32_t, int64_t> longs;
  std::unordered_map<std::string, uint64_t> props;
};

struct CREATESTRUCTW32 {
  uint32_t lpCreateParams, hInstance, hMenu, hwndParent;
  int32_t cy, cx, y, x, style;
  uint32_t lpszName, lpszClass, dwExStyle;
};

std::mutex g_wm_mtx;
uint32_t g_next_hwnd = 0x00100100u;
uint64_t g_z_counter = 1;
uint16_t g_next_atom = 0xC100u;

std::unordered_map<std::string, WindowClassEntry> g_classes;
std::unordered_map<uint16_t, std::string> g_atoms;
std::unordered_map<uint32_t, WindowObj*> g_windows;

WindowObj* g_primary_win = nullptr;
int32_t g_swapchain_w = 0, g_swapchain_h = 0;
uint32_t g_focus_hwnd = 0;
uint32_t g_capture_hwnd = 0;
int32_t g_cursor_show_count = 0;
bool g_cursor_clipped = false;

uint32_t current_win_tid() {
  return static_cast<uint32_t>(cpu::current_teb()->ClientIdUniqueThread);
}

void update_mouse_grab_locked() {
  if (!g_primary_win || !g_primary_win->sdl_win) return;
  bool hidden = (g_cursor_show_count < 0);
  bool want_rel = hidden && g_cursor_clipped;
  SDL_SetWindowRelativeMouseMode(g_primary_win->sdl_win, want_rel);
  if (hidden) SDL_HideCursor();
  else SDL_ShowCursor();
}

void apply_window_geometry_locked(WindowObj* obj, int32_t cx, int32_t cy, bool has_size) {
  if (!obj || !obj->sdl_win) return;
#ifdef __ANDROID__
  SDL_SetWindowFullscreen(obj->sdl_win, true);
  if (!obj->is_32bit) {
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(obj->sdl_win, &pw, &ph);
    if (pw > 0 && ph > 0) {
      obj->width = pw;
      obj->height = ph;
    }
  } else if (has_size && cx > 0 && cy > 0) {
    obj->width = cx;
    obj->height = cy;
  }
  return;
#else
  auto dm = query_display_metrics(obj->sdl_win);
  // In Win32, WS_OVERLAPPED (non-WS_POPUP top-level) always has a titlebar/border;
  // only WS_POPUP (0x80000000) without WS_CAPTION (0x00C00000) is borderless!
  bool has_caption = ((obj->style & 0x80000000u) == 0) || ((obj->style & 0x00C00000u) != 0);
  bool has_thick   = (obj->style & 0x00040000u) != 0;
  int32_t w = has_size ? cx : obj->width;
  int32_t h = has_size ? cy : obj->height;
  bool want_fs = (!has_caption) && (w >= dm.mon_w - 8 && h >= dm.mon_h - 8);
  bool cur_fs  = (SDL_GetWindowFlags(obj->sdl_win) & SDL_WINDOW_FULLSCREEN) != 0;

  if (want_fs) {
    SDL_SetWindowMinimumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(obj->sdl_win, 0, 0);
    if (!cur_fs) SDL_SetWindowFullscreen(obj->sdl_win, true);
    obj->width = dm.mon_w;
    obj->height = dm.mon_h;
    return;
  }
  if (cur_fs) SDL_SetWindowFullscreen(obj->sdl_win, false);
  SDL_SetWindowBordered(obj->sdl_win, has_caption);
  SDL_SetWindowResizable(obj->sdl_win, has_thick);
  if (has_size && w > 0 && h > 0) {
    SDL_SetWindowMinimumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(obj->sdl_win, 0, 0);
    SDL_SetWindowSize(obj->sdl_win, w, h);
    if (!has_thick) {
      SDL_SetWindowMinimumSize(obj->sdl_win, w, h);
      SDL_SetWindowMaximumSize(obj->sdl_win, w, h);
    }
  }
#endif
}

} // namespace

void wake_sdl_event_loop() {
  if (SDL_WasInit(SDL_INIT_EVENTS)) {
    SDL_Event wake{};
    wake.type = SDL_EVENT_USER;
    SDL_PushEvent(&wake);
  }
}

void ensure_sdl_video() {
  static std::once_flag s_once;
  std::call_once(s_once, []() {
    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
      URN_WARN("wm", "SDL_Init(VIDEO|EVENTS|GAMEPAD) failed (%s), falling back to EVENTS", SDL_GetError());
      SDL_Init(SDL_INIT_EVENTS);
    }
    kernel::set_sdl_wake_hook(&wake_sdl_event_loop);
  });
}

void arm_exit_watchdog(int exit_code) {
  static std::atomic<bool> s_armed{false};
  if (s_armed.exchange(true)) return;
  std::thread([exit_code]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    std::_Exit(exit_code);
  }).detach();
}

uint16_t register_window_class(std::string_view class_lower, uint64_t wndproc_va, bool is_32bit) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  std::string key(class_lower);
  if (auto it = g_classes.find(key); it != g_classes.end()) {
    it->second.wndproc = wndproc_va;
    it->second.is_32bit = is_32bit;
    return it->second.atom;
  }
  uint16_t atom = g_next_atom++;
  g_classes[key] = WindowClassEntry{key, wndproc_va, is_32bit, atom};
  g_atoms[atom] = key;
  return atom;
}

bool unregister_window_class(std::string_view class_lower) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_classes.erase(std::string(class_lower)) > 0;
}

bool get_window_class_info(std::string_view class_lower, uint64_t* out_wndproc) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_classes.find(std::string(class_lower));
  if (it == g_classes.end()) return false;
  if (out_wndproc) *out_wndproc = it->second.wndproc;
  return true;
}

std::string resolve_atom_class_name(uint16_t atom) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_atoms.find(atom);
  return (it != g_atoms.end()) ? it->second : std::string{};
}

int64_t invoke_wndproc(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
  uint64_t proc = 0;
  bool is32 = false;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    auto it = g_windows.find(hwnd);
    if (it != g_windows.end()) {
      proc = it->second->wndproc;
      is32 = it->second->is_32bit;
    }
  }
  if (!proc) return 0;
  if (is32) {
    uint32_t args[4] = {hwnd, msg, static_cast<uint32_t>(wp), static_cast<uint32_t>(lp)};
    return static_cast<int32_t>(cpu::backend().call_guest32(static_cast<uint32_t>(proc), args, 4));
  }
  return static_cast<int64_t>(cpu::backend().call_guest64(
      proc, reinterpret_cast<uint64_t>(hwnd_to_handle(hwnd)), msg, wp, static_cast<uint64_t>(lp)));
}

namespace {

bool is_primary_candidate_class(std::string_view cls, int32_t w, int32_t h) {
  if (cls == "tvpmainwindow" || cls == "ttvpwindowform" || cls.find("unity") != std::string_view::npos) {
    return true;
  }
  if (w < 160 || h < 120) return false;
  return cls.find("application") == std::string_view::npos &&
         cls.find("queuewindow") == std::string_view::npos &&
         cls.find("timerwindow") == std::string_view::npos &&
         cls.find("utilwindow")  == std::string_view::npos &&
         cls != "ttvpmainform";
}

bool is_effectively_visible_locked(const WindowObj* obj) {
  const WindowObj* cur = obj;
  for (int depth = 0; cur && depth < 16; ++depth) {
    if (!cur->visible) return false;
    // Only WS_CHILD (0x40000000) windows inherit parent visibility;
    // owned top-level popup/overlapped windows (e.g. VCL TForms owned by hidden TApplication) do not!
    if ((cur->style & 0x40000000u) == 0 || cur->parent_hwnd == 0) return true;
    auto pit = g_windows.find(cur->parent_hwnd);
    if (pit == g_windows.end()) return false;
    cur = pit->second;
  }
  return false;
}

} // namespace

uint32_t create_window(const WindowCreateSpec& spec) {
  ensure_sdl_video();
  const int32_t kUseDef = static_cast<int32_t>(0x80000000u);
  int32_t w = (spec.width == kUseDef || spec.width < 0 || spec.width >= 16384) ? 1280 : spec.width;
  int32_t h = (spec.height == kUseDef || spec.height < 0 || spec.height >= 16384) ? 720 : spec.height;

  auto* obj = new WindowObj();
  obj->owner_tid   = current_win_tid();
  obj->parent_hwnd = spec.parent_hwnd;
  obj->is_32bit    = spec.is_32bit;
  obj->class_lower = spec.class_lower;
  obj->title       = spec.title_utf8.empty() ? "Urn" : spec.title_utf8;
  obj->style       = spec.style;
  obj->ex_style    = spec.ex_style;
  obj->visible     = (spec.style & 0x10000000u) != 0;
  obj->needs_paint = obj->visible;
  obj->x            = (spec.x == kUseDef) ? 0 : spec.x;
  obj->y            = (spec.y == kUseDef) ? 0 : spec.y;
  obj->pos_explicit = (spec.x != kUseDef && spec.y != kUseDef);
  obj->width        = w;
  obj->height       = h;
  obj->normal_w     = w;
  obj->normal_h     = h;

  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    obj->hwnd = g_next_hwnd++;
    obj->z_order = ++g_z_counter;
    if (auto it = g_classes.find(obj->class_lower); it != g_classes.end()) {
      obj->wndproc = it->second.wndproc;
    }
    g_windows[obj->hwnd] = obj;

    bool eligible_primary = !g_primary_win && ((spec.style & 0x40000000u) == 0) &&
                            is_primary_candidate_class(obj->class_lower, w, h);

    if (eligible_primary) {
      int init_w = (w >= 160 && h >= 120) ? w : 1280;
      int init_h = (w >= 160 && h >= 120) ? h : 720;
      SDL_WindowFlags wf = SDL_WINDOW_VULKAN;
#ifdef __ANDROID__
      wf |= SDL_WINDOW_FULLSCREEN;
#else
      if (!obj->visible) wf |= SDL_WINDOW_HIDDEN;
      if (spec.style & 0x00040000u) wf |= SDL_WINDOW_RESIZABLE;
#endif
      obj->sdl_win = SDL_CreateWindow(obj->title.c_str(), init_w, init_h, wf);
      if (obj->sdl_win) {
#ifndef __ANDROID__
        if (!spec.is_32bit) SDL_StartTextInput(obj->sdl_win);
#endif
        win32::apply_main_exe_window_icon(obj->sdl_win);
        if (w >= 160 && h >= 120) {
          apply_window_geometry_locked(obj, w, h, true);
        }
      }
      g_primary_win = obj;
      URN_INFO("user32", "CreateWindowEx class='%s' title='%s' %dx%d style=0x%08x hwnd=0x%x (primary SDL=%p)",
               obj->class_lower.c_str(), obj->title.c_str(), obj->width, obj->height,
               obj->style, obj->hwnd, static_cast<void*>(obj->sdl_win));
    } else {
      URN_INFO("user32", "CreateWindowEx class='%s' title='%s' %dx%d hwnd=0x%x (tid=%u)",
               obj->class_lower.c_str(), obj->title.c_str(), w, h, obj->hwnd, obj->owner_tid);
    }
  }

  if (spec.is_32bit) {
    auto* cs = static_cast<CREATESTRUCTW32*>(win32::low32_calloc(1, sizeof(CREATESTRUCTW32)));
    cs->lpCreateParams = static_cast<uint32_t>(spec.create_param);
    cs->hInstance      = static_cast<uint32_t>(spec.hinstance);
    cs->hMenu          = static_cast<uint32_t>(spec.menu);
    cs->hwndParent     = spec.parent_hwnd;
    cs->cy = h; cs->cx = w; cs->y = obj->y; cs->x = obj->x;
    cs->style          = static_cast<int32_t>(spec.style);
    cs->lpszName       = spec.raw_title32;
    cs->lpszClass      = spec.raw_class32;
    cs->dwExStyle      = spec.ex_style;
    uint32_t cs_va = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs));
    invoke_wndproc(obj->hwnd, 0x0081u /*WM_NCCREATE*/, 0, cs_va);
    invoke_wndproc(obj->hwnd, 0x0001u /*WM_CREATE*/, 0, cs_va);
    win32::low32_free(cs);
  } else {
    invoke_wndproc(obj->hwnd, 0x0001u /*WM_CREATE*/, 0, 0);
  }
  return obj->hwnd;
}

bool destroy_window(uint32_t hwnd) {
  invoke_wndproc(hwnd, 0x0002u /*WM_DESTROY*/, 0, 0);
  bool was_primary = false;
  bool was_64 = false;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    auto it = g_windows.find(hwnd);
    if (it == g_windows.end()) return false;
    was_primary = (g_primary_win == it->second);
    was_64 = !it->second->is_32bit;
    if (it->second->sdl_win) SDL_DestroyWindow(it->second->sdl_win);
    if (was_primary) g_primary_win = nullptr;
    delete it->second;
    g_windows.erase(it);
  }
  if (was_primary && was_64) arm_exit_watchdog(0);
  win32::destroy_gdi_window_surface(hwnd);
  return true;
}

bool show_window(uint32_t hwnd, int32_t cmd) {
  bool becoming_vis = false;
  bool send_size = false;
  uint32_t size_wp = 0;
  bool is_prim = false;
  bool is32 = false;
  int32_t w = 1280, h = 720;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    auto it = g_windows.find(hwnd);
    if (it == g_windows.end()) return false;
    WindowObj* obj = it->second;
    bool was_vis = obj->visible;
    is_prim = (obj == g_primary_win);
    is32 = obj->is_32bit;

    if (cmd == 0 /*SW_HIDE*/) {
      obj->visible = false;
      if (obj->sdl_win) SDL_HideWindow(obj->sdl_win);
      win32::mark_gdi_scene_dirty();
      return true;
    }

    if (obj != g_primary_win && ((obj->style & 0x40000000u) == 0) &&
        (!g_primary_win || !g_primary_win->visible) &&
        is_primary_candidate_class(obj->class_lower, obj->width, obj->height)) {
      if (g_primary_win && g_primary_win->sdl_win) {
        obj->sdl_win = g_primary_win->sdl_win;
        g_primary_win->sdl_win = nullptr;
      } else if (!obj->sdl_win) {
        int iw = (obj->width >= 160 && obj->height >= 120) ? obj->width : 1280;
        int ih = (obj->width >= 160 && obj->height >= 120) ? obj->height : 720;
        obj->sdl_win = SDL_CreateWindow(obj->title.c_str(), iw, ih, SDL_WINDOW_VULKAN);
        if (obj->sdl_win) win32::apply_main_exe_window_icon(obj->sdl_win);
      }
      if (obj->sdl_win) {
        SDL_SetWindowTitle(obj->sdl_win, obj->title.c_str());
        if (obj->width >= 160 && obj->height >= 120) {
          apply_window_geometry_locked(obj, obj->width, obj->height, true);
        }
      }
      g_primary_win = obj;
      is_prim = true;
    }

    obj->visible = true;
    obj->z_order = ++g_z_counter;
    becoming_vis = !was_vis;
    obj->needs_paint = true;

    if (cmd == 3 /*SW_SHOWMAXIMIZED / SW_MAXIMIZE*/) {
      if (!obj->zoomed && obj->width >= 160 && obj->height >= 120) {
        obj->normal_w = obj->width;
        obj->normal_h = obj->height;
      }
      obj->zoomed = true;
      obj->iconic = false;
#ifndef __ANDROID__
      bool has_caption = ((obj->style & 0x80000000u) == 0) || ((obj->style & 0x00C00000u) != 0);
      if (obj->sdl_win) {
        auto dm = query_display_metrics(obj->sdl_win);
        SDL_ShowWindow(obj->sdl_win);
        SDL_SetWindowMinimumSize(obj->sdl_win, 0, 0);
        SDL_SetWindowMaximumSize(obj->sdl_win, 0, 0);
        if (!has_caption) {
          // Borderless WS_POPUP + SC_MAXIMIZE = Windows Virtual Fullscreen!
          SDL_SetWindowFullscreen(obj->sdl_win, true);
          obj->width = dm.mon_w;
          obj->height = dm.mon_h;
        } else {
          SDL_SetWindowFullscreen(obj->sdl_win, false);
          SDL_SetWindowBordered(obj->sdl_win, true);
          SDL_MaximizeWindow(obj->sdl_win);
          obj->width = dm.work_w;
          obj->height = dm.work_h;
        }
      }
#else
      if (obj->sdl_win) SDL_ShowWindow(obj->sdl_win);
#endif
      send_size = true;
      size_wp = 2u /*SIZE_MAXIMIZED*/;
    } else if (cmd == 2 /*SW_SHOWMINIMIZED*/ || cmd == 6 /*SW_MINIMIZE*/ || cmd == 7) {
      obj->iconic = true;
      if (obj->sdl_win) SDL_MinimizeWindow(obj->sdl_win);
    } else if ((cmd == 9 /*SW_RESTORE*/ || cmd == 1 /*SW_SHOWNORMAL*/) && (obj->zoomed || obj->iconic)) {
      obj->zoomed = false;
      obj->iconic = false;
      if (obj->normal_w >= 160 && obj->normal_h >= 120) {
        obj->width = obj->normal_w;
        obj->height = obj->normal_h;
      }
      if (obj->sdl_win) {
        SDL_ShowWindow(obj->sdl_win);
#ifndef __ANDROID__
        SDL_RestoreWindow(obj->sdl_win);
#endif
        apply_window_geometry_locked(obj, obj->width, obj->height, true);
      }
      send_size = true;
      size_wp = 0u /*SIZE_RESTORED*/;
    } else {
      if (obj->sdl_win) SDL_ShowWindow(obj->sdl_win);
    }
    w = obj->width;
    h = obj->height;
  }

  if (becoming_vis) {
    win32::mark_gdi_scene_dirty();
    if (is32) {
      invoke_wndproc(hwnd, 0x0018u /*WM_SHOWWINDOW*/, 1, 0);
      invoke_wndproc(hwnd, 0x0005u /*WM_SIZE*/, size_wp,
                     (static_cast<uint32_t>(w) & 0xFFFFu) | ((static_cast<uint32_t>(h) & 0xFFFFu) << 16));
      send_size = false;
    }
    if (is_prim) {
      post_message(hwnd, 0x001Cu /*WM_ACTIVATEAPP*/, 1, 0);
      post_message(hwnd, 0x0006u /*WM_ACTIVATE*/, 1, 0);
      post_message(hwnd, 0x0007u /*WM_SETFOCUS*/, 0, 0);
    }
  }
  if (send_size) {
    invoke_wndproc(hwnd, 0x0005u /*WM_SIZE*/, size_wp,
                   (static_cast<uint32_t>(w) & 0xFFFFu) | ((static_cast<uint32_t>(h) & 0xFFFFu) << 16));
  }
  kernel::notify_wait_bus();
  return true;
}

bool is_window(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_windows.contains(hwnd);
}
bool is_window_visible(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  return it != g_windows.end() && is_effectively_visible_locked(it->second);
}
bool is_window_enabled(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  return it != g_windows.end() && it->second->enabled;
}
bool enable_window(uint32_t hwnd, bool enable) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return false;
  bool was_disabled = !it->second->enabled;
  it->second->enabled = enable;
  return was_disabled;
}
bool is_window_iconic(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return false;
  if (it->second->iconic) return true;
  return it->second->sdl_win && (SDL_GetWindowFlags(it->second->sdl_win) & SDL_WINDOW_MINIMIZED) != 0;
}
bool is_window_zoomed(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return false;
  if (it->second->zoomed) return true;
  return it->second->sdl_win && (SDL_GetWindowFlags(it->second->sdl_win) & SDL_WINDOW_MAXIMIZED) != 0;
}

bool set_window_pos(uint32_t hwnd, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags) {
  bool notify = false;
  bool send_wm_size = false;
  bool dirty_scene = false;
  [[maybe_unused]] bool is32 = false;
  int32_t new_w = 0, new_h = 0;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    auto it = g_windows.find(hwnd);
    if (it == g_windows.end()) return false;
    WindowObj* obj = it->second;
    is32 = obj->is_32bit;
    bool has_move = !(flags & 0x0002u /*SWP_NOMOVE*/);
    bool has_size = !(flags & 0x0001u /*SWP_NOSIZE*/) && cx > 0 && cy > 0;
    if (obj == g_primary_win) {
      URN_TRACE("user32", "SetWindowPos(hwnd=0x%x, pos=(%d,%d) size=(%d,%d) flags=0x%x)",
                hwnd, x, y, cx, cy, flags);
    }
    if (has_move) {
      if (obj->x != x || obj->y != y) dirty_scene = true;
      obj->x = x;
      obj->y = y;
      obj->pos_explicit = true;
    }
    if (!(flags & 0x0004u /*SWP_NOZORDER*/)) {
      obj->z_order = ++g_z_counter;
      dirty_scene = true;
    }
    if (flags & 0x0040u /*SWP_SHOWWINDOW*/) {
      obj->visible = true;
      obj->z_order = ++g_z_counter;
      obj->needs_paint = true;
      if (obj->sdl_win) SDL_ShowWindow(obj->sdl_win);
      notify = true;
      dirty_scene = true;
    } else if (flags & 0x0080u /*SWP_HIDEWINDOW*/) {
      obj->visible = false;
      if (obj->sdl_win) SDL_HideWindow(obj->sdl_win);
      dirty_scene = true;
    }
#ifndef __ANDROID__
    if (has_size) {
      if (obj->width != cx || obj->height != cy) {
        send_wm_size = is32;
        dirty_scene = true;
      }
      obj->width = cx;
      obj->height = cy;
      if (!obj->zoomed && cx >= 160 && cy >= 120) {
        obj->normal_w = cx;
        obj->normal_h = cy;
      }
    }
#else
    if (has_size && obj->is_32bit) {
      if (obj->width != cx || obj->height != cy) {
        send_wm_size = true;
        dirty_scene = true;
      }
      obj->width = cx;
      obj->height = cy;
      if (!obj->zoomed && cx >= 160 && cy >= 120) {
        obj->normal_w = cx;
        obj->normal_h = cy;
      }
    }
#endif
    new_w = obj->width;
    new_h = obj->height;
    if (!obj->zoomed || has_size) {
      apply_window_geometry_locked(obj, cx, cy, has_size);
    }
  }
  if (dirty_scene) win32::mark_gdi_scene_dirty();
  if (send_wm_size) {
    invoke_wndproc(hwnd, 0x0005u /*WM_SIZE*/, 0,
                   (static_cast<uint32_t>(new_w) & 0xFFFFu) | ((static_cast<uint32_t>(new_h) & 0xFFFFu) << 16));
  }
  if (notify) kernel::notify_wait_bus();
  return true;
}

bool set_window_text(uint32_t hwnd, const std::string& utf8_title) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return false;
  it->second->title = utf8_title;
  if (it->second->sdl_win) SDL_SetWindowTitle(it->second->sdl_win, utf8_title.c_str());
  return true;
}
std::string get_window_text(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  return (it != g_windows.end()) ? it->second->title : std::string{};
}
std::string get_window_class_name(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  return (it != g_windows.end()) ? it->second->class_lower : std::string{};
}

bool get_client_rect(uint32_t hwnd, int32_t* out_w, int32_t* out_h) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) {
    *out_w = 1280; *out_h = 720;
    return true;
  }
  if (it->second == g_primary_win && !it->second->is_32bit && g_swapchain_w > 0 && g_swapchain_h > 0) {
    *out_w = g_swapchain_w;
    *out_h = g_swapchain_h;
  } else {
    *out_w = it->second->width;
    *out_h = it->second->height;
  }
  return true;
}

namespace {

void screen_origin_locked(const WindowObj* obj, int32_t* out_x, int32_t* out_y) {
  int32_t ox = 0, oy = 0;
  const WindowObj* cur = obj;
  for (int d = 0; d < 16 && cur; ++d) {
    ox += cur->x;
    oy += cur->y;
    if (!(cur->style & 0x40000000u /*WS_CHILD*/) || !cur->parent_hwnd) break;
    auto pit = g_windows.find(cur->parent_hwnd);
    if (pit == g_windows.end() || pit->second == cur) break;
    cur = pit->second;
  }
  *out_x = ox;
  *out_y = oy;
}

const WindowObj* root_toplevel_locked(const WindowObj* obj) {
  const WindowObj* cur = obj;
  for (int d = 0; d < 16 && cur; ++d) {
    if (!(cur->style & 0x40000000u /*WS_CHILD*/) || !cur->parent_hwnd) break;
    auto pit = g_windows.find(cur->parent_hwnd);
    if (pit == g_windows.end() || pit->second == cur) break;
    cur = pit->second;
  }
  return cur;
}

OverlayWindowInfo compute_overlay_info_locked(const WindowObj* w) {
  OverlayWindowInfo ov{};
  ov.hwnd = w->hwnd;
  ov.width = w->width;
  ov.height = w->height;
  ov.z_order = w->z_order;
  int32_t pw = g_primary_win ? g_primary_win->width : 1280;
  int32_t ph = g_primary_win ? g_primary_win->height : 720;
  int32_t px = g_primary_win ? g_primary_win->x : 0;
  int32_t py = g_primary_win ? g_primary_win->y : 0;
  if (w->pos_explicit) {
    ov.rel_x = w->x - px;
    ov.rel_y = w->y - py;
    if (ov.rel_x < 0 || ov.rel_y < 0 || ov.rel_x + ov.width > pw || ov.rel_y + ov.height > ph) {
      ov.rel_x = std::clamp(ov.rel_x, 0, std::max(0, pw - ov.width));
      ov.rel_y = std::clamp(ov.rel_y, 0, std::max(0, ph - ov.height));
    }
  } else {
    ov.rel_x = std::max(0, (pw - ov.width) / 2);
    ov.rel_y = std::max(0, (ph - ov.height) / 2);
  }
  return ov;
}

uint32_t deepest_mouse_child_locked(uint32_t root_hwnd) {
  uint32_t best = root_hwnd;
  for (int depth = 0; depth < 8; ++depth) {
    uint32_t child_found = 0;
    for (const auto& [hw, w] : g_windows) {
      if (w && w->parent_hwnd == best && (w->style & 0x40000000u /*WS_CHILD*/) &&
          w->visible && w->enabled && w->width >= 32 && w->height >= 32) {
        child_found = hw;
      }
    }
    if (!child_found) break;
    best = child_found;
  }
  return best;
}

} // namespace

bool get_window_screen_origin(uint32_t hwnd, int32_t* out_x, int32_t* out_y) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) {
    *out_x = 0; *out_y = 0;
    return false;
  }
  screen_origin_locked(it->second, out_x, out_y);
  return true;
}

bool get_window_rect(uint32_t hwnd, int32_t* out_l, int32_t* out_t, int32_t* out_r, int32_t* out_b) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) {
    *out_l = 0; *out_t = 0; *out_r = 1280; *out_b = 720;
    return false;
  }
  int32_t ox = 0, oy = 0;
  screen_origin_locked(it->second, &ox, &oy);
  int32_t w = (it->second == g_primary_win && !it->second->is_32bit && g_swapchain_w > 0) ? g_swapchain_w : it->second->width;
  int32_t h = (it->second == g_primary_win && !it->second->is_32bit && g_swapchain_h > 0) ? g_swapchain_h : it->second->height;
  *out_l = ox; *out_t = oy; *out_r = ox + w; *out_b = oy + h;
  return true;
}

uint32_t root_toplevel_hwnd(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return g_primary_win ? g_primary_win->hwnd : 0;
  const WindowObj* r = root_toplevel_locked(it->second);
  return r ? r->hwnd : (g_primary_win ? g_primary_win->hwnd : 0);
}

void get_child_offset_in_toplevel(uint32_t hwnd, int32_t* out_dx, int32_t* out_dy) {
  int32_t dx = 0, dy = 0;
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  const WindowObj* cur = (it != g_windows.end()) ? it->second : nullptr;
  for (int d = 0; d < 16 && cur; ++d) {
    if (!(cur->style & 0x40000000u /*WS_CHILD*/) || !cur->parent_hwnd) break;
    dx += cur->x;
    dy += cur->y;
    auto pit = g_windows.find(cur->parent_hwnd);
    if (pit == g_windows.end() || pit->second == cur) break;
    cur = pit->second;
  }
  *out_dx = dx;
  *out_dy = dy;
}

std::vector<OverlayWindowInfo> get_visible_overlay_windows() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  std::vector<OverlayWindowInfo> out;
  for (const auto& [hw, w] : g_windows) {
    if (!w || w == g_primary_win || !w->visible) continue;
    if (w->style & 0x40000000u /*WS_CHILD*/) continue;
    if (w->width < 16 || w->height < 16) continue;
    if (w->class_lower == "tapplication" || w->class_lower == "tputilwindow") continue;
    out.push_back(compute_overlay_info_locked(w));
  }
  std::sort(out.begin(), out.end(), [](const OverlayWindowInfo& a, const OverlayWindowInfo& b) {
    return a.z_order < b.z_order;
  });
  return out;
}

uint32_t hit_test_mouse_target(int32_t primary_rel_x, int32_t primary_rel_y,
                               int32_t* out_client_x, int32_t* out_client_y) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  int32_t px = g_primary_win ? g_primary_win->x : 0;
  int32_t py = g_primary_win ? g_primary_win->y : 0;

  auto set_local_for = [&](uint32_t target, int32_t base_rel_x, int32_t base_rel_y) {
    int32_t dx = 0, dy = 0;
    auto it = g_windows.find(target);
    const WindowObj* cur = (it != g_windows.end()) ? it->second : nullptr;
    for (int d = 0; d < 16 && cur; ++d) {
      if (!(cur->style & 0x40000000u /*WS_CHILD*/) || !cur->parent_hwnd) break;
      dx += cur->x;
      dy += cur->y;
      auto pit = g_windows.find(cur->parent_hwnd);
      if (pit == g_windows.end() || pit->second == cur) break;
      cur = pit->second;
    }
    if (out_client_x) *out_client_x = primary_rel_x - (base_rel_x + dx);
    if (out_client_y) *out_client_y = primary_rel_y - (base_rel_y + dy);
  };

  if (g_capture_hwnd) {
    if (auto it = g_windows.find(g_capture_hwnd); it != g_windows.end()) {
      const WindowObj* root = root_toplevel_locked(it->second);
      if (root && root != g_primary_win) {
        auto ov = compute_overlay_info_locked(root);
        set_local_for(g_capture_hwnd, ov.rel_x, ov.rel_y);
      } else {
        int32_t ox = 0, oy = 0;
        screen_origin_locked(it->second, &ox, &oy);
        if (out_client_x) *out_client_x = primary_rel_x - (ox - px);
        if (out_client_y) *out_client_y = primary_rel_y - (oy - py);
      }
      return g_capture_hwnd;
    }
  }

  // Check visible overlay top-level windows top-to-bottom
  std::vector<OverlayWindowInfo> ovs;
  for (const auto& [hw, w] : g_windows) {
    if (!w || w == g_primary_win || !w->visible || !w->enabled) continue;
    if (w->style & 0x40000000u /*WS_CHILD*/) continue;
    if (w->width < 32 || w->height < 32) continue;
    if (w->class_lower == "tapplication" || w->class_lower == "tputilwindow") continue;
    ovs.push_back(compute_overlay_info_locked(w));
  }
  std::sort(ovs.begin(), ovs.end(), [](const OverlayWindowInfo& a, const OverlayWindowInfo& b) {
    return a.z_order > b.z_order;
  });
  for (const auto& ov : ovs) {
    if (primary_rel_x >= ov.rel_x && primary_rel_x < ov.rel_x + ov.width &&
        primary_rel_y >= ov.rel_y && primary_rel_y < ov.rel_y + ov.height) {
      uint32_t target = deepest_mouse_child_locked(ov.hwnd);
      set_local_for(target, ov.rel_x, ov.rel_y);
      return target;
    }
  }

  if (!g_primary_win) {
    if (out_client_x) *out_client_x = primary_rel_x;
    if (out_client_y) *out_client_y = primary_rel_y;
    return 0;
  }
  if (!g_primary_win->enabled && !ovs.empty()) {
    // Modal overlay is open and main window is disabled; don't leak clicks through.
    if (out_client_x) *out_client_x = primary_rel_x;
    if (out_client_y) *out_client_y = primary_rel_y;
    return 0;
  }
  uint32_t target = deepest_mouse_child_locked(g_primary_win->hwnd);
  set_local_for(target, 0, 0);
  return target;
}

int64_t get_window_long_ptr(uint32_t hwnd, int32_t idx) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  if (idx == -16) return it->second->style;
  if (idx == -20) return it->second->ex_style;
  if (idx == -21) return it->second->user_data;
  if (idx == -4)  return static_cast<int64_t>(it->second->wndproc);
  auto lit = it->second->longs.find(idx);
  return (lit != it->second->longs.end()) ? lit->second : 0;
}

int64_t set_window_long_ptr(uint32_t hwnd, int32_t idx, int64_t val) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  int64_t prev = 0;
  if (idx == -16) {
    prev = it->second->style;
    it->second->style = static_cast<uint32_t>(val);
    apply_window_geometry_locked(it->second, it->second->width, it->second->height, false);
  } else if (idx == -20) {
    prev = it->second->ex_style;
    it->second->ex_style = static_cast<uint32_t>(val);
  } else if (idx == -21) {
    prev = it->second->user_data;
    it->second->user_data = val;
  } else if (idx == -4) {
    prev = static_cast<int64_t>(it->second->wndproc);
    it->second->wndproc = static_cast<uint64_t>(val);
  } else {
    prev = it->second->longs[idx];
    it->second->longs[idx] = val;
  }
  return prev;
}

uint32_t get_window_owner_tid(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it != g_windows.end() && it->second->owner_tid != 0) return it->second->owner_tid;
  return g_primary_win ? g_primary_win->owner_tid : current_win_tid();
}

uint32_t find_window_by_class(std::string_view class_lower) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  for (const auto& [h, w] : g_windows) {
    if (!class_lower.empty() && w->class_lower == class_lower) return h;
  }
  return 0;
}

void enum_all_windows(bool is_32bit, uint64_t cb_va, uint64_t lparam) {
  if (!cb_va) return;
  std::vector<uint32_t> hwnds;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    for (const auto& [h, _] : g_windows) hwnds.push_back(h);
  }
  for (uint32_t h : hwnds) {
    if (is_32bit) {
      uint32_t a[2] = {h, static_cast<uint32_t>(lparam)};
      if (cpu::backend().call_guest32(static_cast<uint32_t>(cb_va), a, 2) == 0) break;
    } else {
      if (cpu::backend().call_guest64(cb_va, reinterpret_cast<uint64_t>(hwnd_to_handle(h)), lparam) == 0) break;
    }
  }
}

uint32_t get_parent(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  return (it != g_windows.end()) ? it->second->parent_hwnd : 0;
}
uint32_t set_parent(uint32_t hwnd, uint32_t new_parent) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  uint32_t prev = it->second->parent_hwnd;
  it->second->parent_hwnd = new_parent;
  return prev;
}
bool is_child(uint32_t parent, uint32_t child) {
  if (!parent || !child) return false;
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  uint32_t cur = child;
  for (int d = 0; d < 16 && cur != 0; ++d) {
    auto it = g_windows.find(cur);
    if (it == g_windows.end()) break;
    if (it->second->parent_hwnd == parent) return true;
    cur = it->second->parent_hwnd;
  }
  return false;
}

uint64_t get_prop(uint32_t hwnd, const std::string& key) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  auto pit = it->second->props.find(key);
  return (pit != it->second->props.end()) ? pit->second : 0;
}
bool set_prop(uint32_t hwnd, const std::string& key, uint64_t val) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return false;
  it->second->props[key] = val;
  return true;
}
uint64_t remove_prop(uint32_t hwnd, const std::string& key) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it == g_windows.end()) return 0;
  auto pit = it->second->props.find(key);
  if (pit == it->second->props.end()) return 0;
  uint64_t v = pit->second;
  it->second->props.erase(pit);
  return v;
}

uint32_t primary_hwnd() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_primary_win ? g_primary_win->hwnd : 0;
}
SDL_Window* primary_sdl_window() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_primary_win ? g_primary_win->sdl_win : nullptr;
}
SDL_Window* sdl_window_for_hwnd(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  if (auto it = g_windows.find(hwnd); it != g_windows.end() && it->second->sdl_win) {
    return it->second->sdl_win;
  }
  return g_primary_win ? g_primary_win->sdl_win : nullptr;
}

uint32_t primary_mouse_target_hwnd() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  if (g_capture_hwnd) return g_capture_hwnd;
  if (!g_primary_win) return 0;
  uint32_t best = g_primary_win->hwnd;
  for (int depth = 0; depth < 8; ++depth) {
    uint32_t child_found = 0;
    for (const auto& [hw, w] : g_windows) {
      if (w && w->parent_hwnd == best && (w->style & 0x40000000u /*WS_CHILD*/) &&
          w->visible && w->enabled && w->width >= 64 && w->height >= 64) {
        child_found = hw;
      }
    }
    if (!child_found) break;
    best = child_found;
  }
  return best;
}

void notify_swapchain_size(int32_t w, int32_t h) {
  if (w <= 0 || h <= 0) return;
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  g_swapchain_w = w;
  g_swapchain_h = h;
}
void get_effective_target_size(int32_t* out_w, int32_t* out_h) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  if (g_swapchain_w > 0 && g_swapchain_h > 0) {
    *out_w = g_swapchain_w;
    *out_h = g_swapchain_h;
  } else if (g_primary_win) {
    *out_w = g_primary_win->width;
    *out_h = g_primary_win->height;
  } else {
    *out_w = 1280;
    *out_h = 720;
  }
}

uint32_t get_focus_hwnd() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_focus_hwnd ? g_focus_hwnd : (g_primary_win ? g_primary_win->hwnd : 0);
}
uint32_t set_focus_hwnd(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  uint32_t prev = g_focus_hwnd;
  g_focus_hwnd = hwnd;
  if (auto it = g_windows.find(hwnd); it != g_windows.end() && it->second->sdl_win) {
    SDL_RaiseWindow(it->second->sdl_win);
  }
  return prev;
}
uint32_t get_capture_hwnd() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_capture_hwnd;
}
uint32_t set_capture_hwnd(uint32_t hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  uint32_t prev = g_capture_hwnd;
  g_capture_hwnd = hwnd;
  SDL_CaptureMouse(hwnd != 0);
  return prev;
}
void release_capture_hwnd() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  g_capture_hwnd = 0;
  SDL_CaptureMouse(false);
}

int32_t show_cursor(bool show) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  g_cursor_show_count += show ? 1 : -1;
  update_mouse_grab_locked();
  return g_cursor_show_count;
}
bool clip_cursor(const int32_t* rect4_or_null) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  if (!rect4_or_null) {
    g_cursor_clipped = false;
  } else {
    int32_t w = rect4_or_null[2] - rect4_or_null[0];
    int32_t h = rect4_or_null[3] - rect4_or_null[1];
    g_cursor_clipped = (w <= 32 && h <= 32) || (g_cursor_show_count < 0);
  }
  update_mouse_grab_locked();
  return true;
}
bool is_relative_mouse_active() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  return g_primary_win && g_primary_win->sdl_win && SDL_GetWindowRelativeMouseMode(g_primary_win->sdl_win);
}

bool get_window_placement(uint32_t hwnd, uint32_t* wp11) {
  if (!wp11) return false;
  std::memset(wp11, 0, 44);
  wp11[0] = 44;
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  auto it = g_windows.find(hwnd);
  if (it != g_windows.end()) {
    wp11[2]  = it->second->zoomed ? 3u : (it->second->iconic ? 2u : 1u);
    wp11[9]  = static_cast<uint32_t>(it->second->normal_w > 0 ? it->second->normal_w : it->second->width);
    wp11[10] = static_cast<uint32_t>(it->second->normal_h > 0 ? it->second->normal_h : it->second->height);
  } else {
    wp11[2]  = 1u;
    wp11[9]  = 1280u;
    wp11[10] = 720u;
  }
  return true;
}
bool set_window_placement(uint32_t hwnd, const uint32_t* wp11) {
  if (!wp11) return false;
  int32_t nw = static_cast<int32_t>(wp11[9]) - static_cast<int32_t>(wp11[7]);
  int32_t nh = static_cast<int32_t>(wp11[10]) - static_cast<int32_t>(wp11[8]);
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    if (auto it = g_windows.find(hwnd); it != g_windows.end() && nw >= 160 && nh >= 120) {
      it->second->normal_w = nw;
      it->second->normal_h = nh;
    }
  }
  show_window(hwnd, static_cast<int32_t>(wp11[2]));
  return true;
}

int64_t def_window_proc(uint32_t hwnd, uint32_t msg, uint64_t wp, int64_t /*lp*/) {
  switch (msg) {
    case 0x0081u /*WM_NCCREATE*/:
      return 1;
    case 0x0006u /*WM_ACTIVATE*/:
      if ((wp & 0xFFFFu) != 0) {
        uint32_t prev = set_focus_hwnd(hwnd);
        if (prev != hwnd) invoke_wndproc(hwnd, 0x0007u /*WM_SETFOCUS*/, prev, 0);
      }
      return 0;
    case 0x0010u /*WM_CLOSE*/:
      destroy_window(hwnd);
      return 0;
    case 0x0112u /*WM_SYSCOMMAND*/: {
      uint32_t sc = static_cast<uint32_t>(wp) & 0xFFF0u;
      if (sc == 0xF030u /*SC_MAXIMIZE*/) { show_window(hwnd, 3); return 0; }
      if (sc == 0xF120u /*SC_RESTORE*/)  { show_window(hwnd, 9); return 0; }
      if (sc == 0xF020u /*SC_MINIMIZE*/) { show_window(hwnd, 6); return 0; }
      if (sc == 0xF060u /*SC_CLOSE*/)    { invoke_wndproc(hwnd, 0x0010u, 0, 0); return 0; }
      return 0;
    }
    default:
      return 0;
  }
}

bool peek_paint_needed(uint32_t caller_tid, uint32_t filter_hwnd, bool consume, uint32_t* out_hwnd) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  // Check primary window first for snappy main-window repaints, then any other visible window on this thread
  if (g_primary_win && g_primary_win->owner_tid == caller_tid &&
      (filter_hwnd == 0 || filter_hwnd == g_primary_win->hwnd) &&
      g_primary_win->visible && g_primary_win->needs_paint) {
    if (consume) g_primary_win->needs_paint = false;
    if (out_hwnd) *out_hwnd = g_primary_win->hwnd;
    return true;
  }
  for (auto& [hw, w] : g_windows) {
    if (w && w->owner_tid == caller_tid &&
        (filter_hwnd == 0 || filter_hwnd == hw) &&
        w->needs_paint && is_effectively_visible_locked(w)) {
      if (consume) w->needs_paint = false;
      if (out_hwnd) *out_hwnd = hw;
      return true;
    }
  }
  return false;
}

void invalidate_window(uint32_t hwnd) {
  bool woke = false;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    if (auto it = g_windows.find(hwnd); it != g_windows.end()) {
      it->second->needs_paint = true;
      woke = is_effectively_visible_locked(it->second);
    }
  }
  if (woke) kernel::notify_wait_bus();
}

void update_window_now(uint32_t hwnd) {
  bool do_paint = false;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    if (auto it = g_windows.find(hwnd); it != g_windows.end() && it->second->needs_paint) {
      it->second->needs_paint = false;
      do_paint = true;
    }
  }
  if (do_paint) invoke_wndproc(hwnd, 0x000Fu /*WM_PAINT*/, 0, 0);
}

} // namespace urn::wm
