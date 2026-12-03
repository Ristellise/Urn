#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "win32/input_sdl.hpp"
#include "win32/sdl_icon_cursor.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unistd.h>
#include <unordered_map>

namespace urn::win32 {

namespace {

struct WNDCLASSEXW32 {
  uint32_t cbSize;
  uint32_t style;
  uint32_t lpfnWndProc;
  int32_t  cbClsExtra;
  int32_t  cbWndExtra;
  uint32_t hInstance;
  uint32_t hIcon;
  uint32_t hCursor;
  uint32_t hbrBackground;
  uint32_t lpszMenuName;
  uint32_t lpszClassName;
  uint32_t hIconSm;
};

struct WNDCLASSW32 {
  uint32_t style;
  uint32_t lpfnWndProc;
  int32_t  cbClsExtra;
  int32_t  cbWndExtra;
  uint32_t hInstance;
  uint32_t hIcon;
  uint32_t hCursor;
  uint32_t hbrBackground;
  uint32_t lpszMenuName;
  uint32_t lpszClassName;
};

struct MSG32 {
  uint32_t hwnd;
  uint32_t message;
  uint32_t wParam;
  int32_t  lParam;
  uint32_t time;
  int32_t  pt_x;
  int32_t  pt_y;
};

struct RECT32 {
  int32_t left, top, right, bottom;
};

struct CREATESTRUCTW32 {
  uint32_t lpCreateParams;
  uint32_t hInstance;
  uint32_t hMenu;
  uint32_t hwndParent;
  int32_t  cy;
  int32_t  cx;
  int32_t  y;
  int32_t  x;
  int32_t  style;
  uint32_t lpszName;
  uint32_t lpszClass;
  uint32_t dwExStyle;
};

struct Win32WndObj {
  uint32_t hwnd = 0;
  std::string class_name;
  std::string title;
  uint32_t wndproc32 = 0;
  uint32_t style = 0;
  uint32_t ex_style = 0;
  int32_t x = 0, y = 0;
  int32_t width = 1280, height = 720;
  bool visible = false;
  bool enabled = true;
  bool needs_paint = false;
  SDL_Window* sdl_win = nullptr;
  std::unordered_map<int32_t, uint32_t> longs;
  std::unordered_map<std::string, uint32_t> props;
};

struct Timer32Entry {
  uint32_t hwnd = 0;
  uint32_t id = 0;
  uint32_t interval_ms = 16;
  uint32_t callback32 = 0;
  uint64_t next_fire_ms = 0;
};

std::mutex g_u32_32_mtx;
bool g_sdl32_inited = false;
uint32_t g_next_hwnd32 = 0x00100100u;
uint16_t g_next_atom32 = 0xC100u;
std::unordered_map<std::string, uint32_t> g_class_procs32;
std::unordered_map<uint16_t, std::string> g_atom_to_class32;
std::unordered_map<uint32_t, Win32WndObj*> g_wnds32;
std::vector<Timer32Entry> g_timers32;
Win32WndObj* g_primary32 = nullptr;
uint32_t g_capture_hwnd32 = 0;
uint32_t g_focus_hwnd32 = 0;
int32_t g_cursor_count32 = 0;
std::deque<MSG32> g_msgq32;
int32_t g_mouse_x32 = 0, g_mouse_y32 = 0;
uint8_t g_keys32[256]{};

void ensure_sdl32_video() {
  if (g_sdl32_inited) return;
  g_sdl32_inited = true;
  if (!SDL_WasInit(SDL_INIT_VIDEO)) {
    SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
  }
}

std::string resolve_class_name32(uint32_t ptr_or_atom) {
  if (ptr_or_atom == 0) return {};
  if (ptr_or_atom < 0x10000u) {
    auto it = g_atom_to_class32.find(static_cast<uint16_t>(ptr_or_atom));
    return (it != g_atom_to_class32.end()) ? it->second : "";
  }
  auto* ws = static_cast<LPCWSTR>(p32(ptr_or_atom));
  return utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws))));
}

uint32_t dispatch_wndproc32(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
  uint32_t proc = 0;
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    auto it = g_wnds32.find(hwnd);
    if (it != g_wnds32.end()) proc = it->second->wndproc32;
  }
  if (!proc) return 0;
  uint32_t args[4] = {hwnd, msg, wp, lp};
  return cpu::call_guest32(proc, args, 4);
}

void pump_sdl32_events() {
  ensure_sdl32_video();
  SDL_Event ev{};
  while (SDL_PollEvent(&ev)) {
    uint32_t ts = static_cast<uint32_t>(SDL_GetTicks());
    uint32_t hwnd = g_primary32 ? g_primary32->hwnd : 0;
    if (!hwnd) continue;
    switch (ev.type) {
      case SDL_EVENT_QUIT:
      case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        g_msgq32.push_back(MSG32{hwnd, 0x0010 /*WM_CLOSE*/, 0, 0, ts, g_mouse_x32, g_mouse_y32});
        break;
      case SDL_EVENT_WINDOW_MOUSE_LEAVE:
      case SDL_EVENT_WINDOW_FOCUS_LOST:
        restore_default_cursor();
        break;
      case SDL_EVENT_MOUSE_MOTION: {
        SDL_Renderer* ren = g_primary32 && g_primary32->sdl_win ? SDL_GetRenderer(g_primary32->sdl_win) : nullptr;
        if (ren) SDL_ConvertEventToRenderCoordinates(ren, &ev);
        g_mouse_x32 = static_cast<int32_t>(ev.motion.x);
        g_mouse_y32 = static_cast<int32_t>(ev.motion.y);
        g_msgq32.push_back(MSG32{hwnd, 0x0200 /*WM_MOUSEMOVE*/, 0,
                                 (g_mouse_x32 & 0xFFFF) | ((g_mouse_y32 & 0xFFFF) << 16),
                                 ts, g_mouse_x32, g_mouse_y32});
        break;
      }
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP: {
        bool down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        uint32_t m = 0;
        if (ev.button.button == SDL_BUTTON_LEFT)   m = down ? 0x0201u : 0x0202u;
        if (ev.button.button == SDL_BUTTON_RIGHT)  m = down ? 0x0204u : 0x0205u;
        if (ev.button.button == SDL_BUTTON_MIDDLE) m = down ? 0x0207u : 0x0208u;
        SDL_Renderer* ren = g_primary32 && g_primary32->sdl_win ? SDL_GetRenderer(g_primary32->sdl_win) : nullptr;
        if (ren) SDL_ConvertEventToRenderCoordinates(ren, &ev);
        g_mouse_x32 = static_cast<int32_t>(ev.button.x);
        g_mouse_y32 = static_cast<int32_t>(ev.button.y);
        if (m) {
          g_msgq32.push_back(MSG32{hwnd, m, 0,
                                   (g_mouse_x32 & 0xFFFF) | ((g_mouse_y32 & 0xFFFF) << 16),
                                   ts, g_mouse_x32, g_mouse_y32});
        }
        break;
      }
      case SDL_EVENT_MOUSE_WHEEL: {
        int16_t delta = static_cast<int16_t>(ev.wheel.y * 120.0f);
        g_msgq32.push_back(MSG32{hwnd, 0x020A /*WM_MOUSEWHEEL*/,
                                 static_cast<uint32_t>(static_cast<uint16_t>(delta)) << 16,
                                 (g_mouse_x32 & 0xFFFF) | ((g_mouse_y32 & 0xFFFF) << 16),
                                 ts, g_mouse_x32, g_mouse_y32});
        break;
      }
      case SDL_EVENT_KEY_DOWN:
      case SDL_EVENT_KEY_UP: {
        bool down = (ev.type == SDL_EVENT_KEY_DOWN);
        uint8_t vk = sdl_scancode_to_vk(ev.key.scancode);
        if (vk) {
          g_keys32[vk] = down ? 0x80 : 0x00;
          g_msgq32.push_back(MSG32{hwnd, down ? 0x0100u : 0x0101u, vk, 1, ts, g_mouse_x32, g_mouse_y32});
        }
        break;
      }
      default:
        break;
    }
  }
  // Fire any due Win32 SetTimer timers into the message queue!
  uint64_t now_ms = SDL_GetTicks();
  for (auto& tm : g_timers32) {
    if (now_ms >= tm.next_fire_ms) {
      tm.next_fire_ms = now_ms + std::max<uint32_t>(1, tm.interval_ms);
      g_msgq32.push_back(MSG32{tm.hwnd, 0x0113 /*WM_TIMER*/, tm.id, static_cast<int32_t>(tm.callback32),
                               static_cast<uint32_t>(now_ms), g_mouse_x32, g_mouse_y32});
    }
  }
}

uint32_t u32_32_RegisterClassExW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* wc = static_cast<const WNDCLASSEXW32*>(p32(a[0]));
  if (!wc || !wc->lpszClassName) return 0;
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  std::string name = resolve_class_name32(wc->lpszClassName);
  g_class_procs32[name] = wc->lpfnWndProc;
  uint16_t atom = g_next_atom32++;
  g_atom_to_class32[atom] = name;
  return atom;
}

uint32_t u32_32_RegisterClassW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* wc = static_cast<const WNDCLASSW32*>(p32(a[0]));
  if (!wc || !wc->lpszClassName) return 0;
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  std::string name = resolve_class_name32(wc->lpszClassName);
  g_class_procs32[name] = wc->lpfnWndProc;
  uint16_t atom = g_next_atom32++;
  g_atom_to_class32[atom] = name;
  return atom;
}

uint32_t u32_32_UnregisterClassW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  std::string name = resolve_class_name32(a[0]);
  return g_class_procs32.erase(name) > 0 ? 1u : 0u;
}

uint32_t u32_32_CreateWindowExW(const uint32_t* a, cpu::Guest32Regs*) {
  ensure_sdl32_video();
  uint32_t ex_style = a[0], cls_arg = a[1], title_arg = a[2], style = a[3];
  int32_t x = static_cast<int32_t>(a[4]), y = static_cast<int32_t>(a[5]);
  int32_t w = static_cast<int32_t>(a[6]), h = static_cast<int32_t>(a[7]);
  uint32_t parent = a[8], menu = a[9], hinst = a[10], lparam = a[11];
  if (w <= 0 || w == static_cast<int32_t>(0x80000000u)) w = 1280;
  if (h <= 0 || h == static_cast<int32_t>(0x80000000u)) h = 720;

  auto* obj = new Win32WndObj();
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    obj->hwnd = g_next_hwnd32++;
    obj->class_name = resolve_class_name32(cls_arg);
    if (title_arg) {
      auto* ts = static_cast<LPCWSTR>(p32(title_arg));
      obj->title = utf::utf16_to_utf8(std::u16string_view(ts, w16len(ts)));
    }
    obj->style = style;
    obj->ex_style = ex_style;
    obj->x = (x == static_cast<int32_t>(0x80000000u)) ? 0 : x;
    obj->y = (y == static_cast<int32_t>(0x80000000u)) ? 0 : y;
    obj->width = w;
    obj->height = h;
    if (auto it = g_class_procs32.find(obj->class_name); it != g_class_procs32.end()) {
      obj->wndproc32 = it->second;
    }
    g_wnds32[obj->hwnd] = obj;
    if (!g_primary32 && parent == 0 &&
        (obj->class_name == "tvpmainwindow" ||
         (w >= 160 && h >= 120 &&
          obj->class_name.find("application") == std::string::npos &&
          obj->class_name.find("queuewindow") == std::string::npos &&
          obj->class_name.find("timerwindow") == std::string::npos))) {
      int init_w = std::max(w, 1280), init_h = std::max(h, 720);
      SDL_WindowFlags wf = SDL_WINDOW_VULKAN;
      if (style & 0x00040000u /*WS_THICKFRAME*/) wf |= SDL_WINDOW_RESIZABLE;
      obj->sdl_win = SDL_CreateWindow(obj->title.c_str(), init_w, init_h, wf);
      if (obj->sdl_win) apply_main_exe_window_icon(obj->sdl_win);
      g_primary32 = obj;
      URN_INFO("user32", "CreateWindowExW(32) class='%s' title='%s' %dx%d hwnd=0x%x (SDL=%p)",
               obj->class_name.c_str(), obj->title.c_str(), w, h, obj->hwnd, static_cast<void*>(obj->sdl_win));
    } else {
      URN_INFO("user32", "CreateWindowExW(32) class='%s' title='%s' %dx%d hwnd=0x%x",
               obj->class_name.c_str(), obj->title.c_str(), w, h, obj->hwnd);
    }
  }

  // Send WM_NCCREATE (0x81) & WM_CREATE (0x01) with real 32-bit CREATESTRUCTW in low-4GB memory!
  auto* cs = static_cast<CREATESTRUCTW32*>(low32_calloc(1, sizeof(CREATESTRUCTW32)));
  cs->lpCreateParams = lparam;
  cs->hInstance = hinst;
  cs->hMenu = menu;
  cs->hwndParent = parent;
  cs->cy = h; cs->cx = w; cs->y = obj->y; cs->x = obj->x;
  cs->style = static_cast<int32_t>(style);
  cs->lpszName = title_arg;
  cs->lpszClass = cls_arg;
  cs->dwExStyle = ex_style;
  dispatch_wndproc32(obj->hwnd, 0x0081 /*WM_NCCREATE*/, 0, to32(cs));
  dispatch_wndproc32(obj->hwnd, 0x0001 /*WM_CREATE*/, 0, to32(cs));
  low32_free(cs);
  return obj->hwnd;
}

uint32_t u32_32_DestroyWindow(const uint32_t* a, cpu::Guest32Regs*) {
  dispatch_wndproc32(a[0], 0x0002 /*WM_DESTROY*/, 0, 0);
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end()) {
    if (it->second->sdl_win) SDL_DestroyWindow(it->second->sdl_win);
    if (g_primary32 == it->second) g_primary32 = nullptr;
    delete it->second;
    g_wnds32.erase(it);
  }
  return 1;
}

uint32_t u32_32_DefWindowProcW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1] == 0x0081 /*WM_NCCREATE*/) return 1;
  if (a[1] == 0x0010 /*WM_CLOSE*/) {
    uint32_t hwnd = a[0];
    u32_32_DestroyWindow(&hwnd, nullptr);
    return 0;
  }
  return 0;
}

uint32_t u32_32_SendMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  return dispatch_wndproc32(a[0], a[1], a[2], a[3]);
}

uint32_t u32_32_PostMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  g_msgq32.push_back(MSG32{a[0], a[1], a[2], static_cast<int32_t>(a[3]),
                           static_cast<uint32_t>(SDL_GetTicks()), g_mouse_x32, g_mouse_y32});
  return 1;
}

uint32_t u32_32_PostQuitMessage(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  g_msgq32.push_back(MSG32{0, 0x0012 /*WM_QUIT*/, a[0], 0,
                           static_cast<uint32_t>(SDL_GetTicks()), 0, 0});
  return 0;
}

uint32_t u32_32_PeekMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  pump_sdl32_events();
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (g_msgq32.empty() && g_primary32 && g_primary32->visible && g_primary32->needs_paint) {
    g_primary32->needs_paint = false;
    g_msgq32.push_back(MSG32{g_primary32->hwnd, 0x000F /*WM_PAINT*/, 0, 0,
                             static_cast<uint32_t>(SDL_GetTicks()), g_mouse_x32, g_mouse_y32});
  }
  if (g_msgq32.empty()) return 0;
  if (a[0]) std::memcpy(p32(a[0]), &g_msgq32.front(), sizeof(MSG32));
  if (a[4] & 1u) g_msgq32.pop_front();
  return 1;
}

uint32_t u32_32_GetMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  for (;;) {
    uint32_t pa[5] = {a[0], a[1], a[2], a[3], 1};
    if (u32_32_PeekMessageW(pa, nullptr)) {
      auto* m = static_cast<MSG32*>(p32(a[0]));
      return (m && m->message == 0x0012) ? 0u : 1u;
    }
    SDL_WaitEventTimeout(nullptr, 16);
  }
}

uint32_t u32_32_TranslateMessage(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_DispatchMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* m = static_cast<const MSG32*>(p32(a[0]));
  if (!m) return 0;
  return dispatch_wndproc32(m->hwnd, m->message, m->wParam, static_cast<uint32_t>(m->lParam));
}

uint32_t u32_32_ShowWindow(const uint32_t* a, cpu::Guest32Regs*) {
  bool becoming_visible = false;
  int32_t w = 1280, h = 720;
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end()) {
      bool was = it->second->visible;
      it->second->visible = (a[1] != 0);
      becoming_visible = (!was && it->second->visible);
      w = it->second->width;
      h = it->second->height;
      if (it->second->visible) it->second->needs_paint = true;
      if (it->second->sdl_win) {
        if (a[1] != 0) SDL_ShowWindow(it->second->sdl_win);
        else SDL_HideWindow(it->second->sdl_win);
      }
    }
  }
  if (becoming_visible) {
    dispatch_wndproc32(a[0], 0x0018 /*WM_SHOWWINDOW*/, 1, 0);
    dispatch_wndproc32(a[0], 0x0005 /*WM_SIZE*/, 0,
                       (static_cast<uint32_t>(w) & 0xFFFFu) | ((static_cast<uint32_t>(h) & 0xFFFFu) << 16));
  }
  return 1;
}

uint32_t u32_32_GetWindowLongW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end()) return 0;
  int32_t idx = static_cast<int32_t>(a[1]);
  if (idx == -16) return it->second->style;
  if (idx == -20) return it->second->ex_style;
  if (idx == -4)  return it->second->wndproc32;
  return it->second->longs[idx];
}

uint32_t u32_32_SetWindowLongW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end()) return 0;
  int32_t idx = static_cast<int32_t>(a[1]);
  uint32_t prev = 0;
  if (idx == -16) {
    prev = it->second->style;
    it->second->style = a[2];
    if (it->second->sdl_win) {
      SDL_SetWindowResizable(it->second->sdl_win, (a[2] & 0x00040000u) != 0);
    }
  }
  else if (idx == -20) { prev = it->second->ex_style; it->second->ex_style = a[2]; }
  else if (idx == -4) { prev = it->second->wndproc32; it->second->wndproc32 = a[2]; }
  else { prev = it->second->longs[idx]; it->second->longs[idx] = a[2]; }
  return prev;
}

uint32_t u32_32_GetClientRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[1]));
  if (!r) return 0;
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  int32_t w = (it != g_wnds32.end()) ? it->second->width : 1280;
  int32_t h = (it != g_wnds32.end()) ? it->second->height : 720;
  *r = RECT32{0, 0, w, h};
  return 1;
}
uint32_t u32_32_GetWindowRect(const uint32_t* a, cpu::Guest32Regs*) {
  return u32_32_GetClientRect(a, nullptr);
}
void query_display32_bounds(int32_t* mx, int32_t* my, int32_t* mw, int32_t* mh,
                            int32_t* wx, int32_t* wy, int32_t* ww, int32_t* wh, int32_t* hz) {
  ensure_sdl32_video();
  *mx = 0; *my = 0; *mw = 1920; *mh = 1080;
  *wx = 0; *wy = 0; *ww = 1920; *wh = 1080;
  *hz = 60;
  SDL_DisplayID did = (g_primary32 && g_primary32->sdl_win) ? SDL_GetDisplayForWindow(g_primary32->sdl_win) : 0;
  if (!did) did = SDL_GetPrimaryDisplay();
  if (did) {
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(did)) {
      if (m->w > 0 && m->h > 0) { *mw = m->w; *mh = m->h; }
      if (m->refresh_rate > 1.0f) *hz = static_cast<int32_t>(m->refresh_rate + 0.5f);
    }
    SDL_Rect b{}, u{};
    if (SDL_GetDisplayBounds(did, &b) && b.w > 0 && b.h > 0) { *mx = b.x; *my = b.y; *mw = b.w; *mh = b.h; }
    if (SDL_GetDisplayUsableBounds(did, &u) && u.w > 0 && u.h > 0) { *wx = u.x; *wy = u.y; *ww = u.w; *wh = u.h; }
    else { *wx = *mx; *wy = *my; *ww = *mw; *wh = *mh; }
  }
}

void apply_style_and_fs32(Win32WndObj* w, int32_t cx, int32_t cy, bool has_size) {
  if (!w || !w->sdl_win) return;
  int32_t mx, my, mw, mh, wx, wy, ww, wh, hz;
  query_display32_bounds(&mx, &my, &mw, &mh, &wx, &wy, &ww, &wh, &hz);
  bool has_caption = (w->style & 0x00C00000u) != 0;
  bool has_thick   = (w->style & 0x00040000u) != 0;
  int32_t tw = has_size ? cx : w->width;
  int32_t th = has_size ? cy : w->height;
  bool want_fs = (!has_caption) && (tw >= mw - 8 && th >= mh - 8);
  bool cur_fs  = (SDL_GetWindowFlags(w->sdl_win) & SDL_WINDOW_FULLSCREEN) != 0;
  if (want_fs) {
    SDL_SetWindowMinimumSize(w->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(w->sdl_win, 0, 0);
    if (!cur_fs) SDL_SetWindowFullscreen(w->sdl_win, true);
    w->width = mw; w->height = mh;
    return;
  }
  if (cur_fs) SDL_SetWindowFullscreen(w->sdl_win, false);
  SDL_SetWindowBordered(w->sdl_win, has_caption);
  SDL_SetWindowResizable(w->sdl_win, has_thick);
  if (has_size && tw > 0 && th > 0) {
    SDL_SetWindowMinimumSize(w->sdl_win, 0, 0);
    SDL_SetWindowMaximumSize(w->sdl_win, 0, 0);
    SDL_SetWindowSize(w->sdl_win, tw, th);
    if (!has_thick) {
      SDL_SetWindowMinimumSize(w->sdl_win, tw, th);
      SDL_SetWindowMaximumSize(w->sdl_win, tw, th);
    }
  }
}

uint32_t u32_32_SetWindowPos(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it != g_wnds32.end()) {
    int32_t cx = static_cast<int32_t>(a[4]), cy = static_cast<int32_t>(a[5]);
    bool has_size = !(a[6] & 0x0001u /*SWP_NOSIZE*/) && cx > 0 && cy > 0;
    if (has_size) { it->second->width = cx; it->second->height = cy; }
    apply_style_and_fs32(it->second, cx, cy, has_size);
  }
  return 1;
}

uint32_t u32_32_SetWindowTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 1;
  auto* ws = static_cast<LPCWSTR>(p32(a[1]));
  std::string t = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end()) {
    it->second->title = t;
    if (it->second->sdl_win) SDL_SetWindowTitle(it->second->sdl_win, t.c_str());
  }
  return 1;
}

uint32_t u32_32_GetSysColor(const uint32_t* a, cpu::Guest32Regs*) {
  // Standard Windows 10 system colors (COLORREF = 0x00BBGGRR)
  static constexpr uint32_t kSysColors[31] = {
    0x00C8C8C8, // 0  COLOR_SCROLLBAR
    0x00000000, // 1  COLOR_BACKGROUND / DESKTOP
    0x00D1B499, // 2  COLOR_ACTIVECAPTION
    0x00DBCDDF, // 3  COLOR_INACTIVECAPTION
    0x00F0F0F0, // 4  COLOR_MENU
    0x00FFFFFF, // 5  COLOR_WINDOW
    0x00646464, // 6  COLOR_WINDOWFRAME
    0x00000000, // 7  COLOR_MENUTEXT
    0x00000000, // 8  COLOR_WINDOWTEXT
    0x00000000, // 9  COLOR_CAPTIONTEXT
    0x00B4B4B4, // 10 COLOR_ACTIVEBORDER
    0x00FCF7F4, // 11 COLOR_INACTIVEBORDER
    0x00ABABAB, // 12 COLOR_APPWORKSPACE
    0x00D77800, // 13 COLOR_HIGHLIGHT
    0x00FFFFFF, // 14 COLOR_HIGHLIGHTTEXT
    0x00F0F0F0, // 15 COLOR_BTNFACE
    0x00A0A0A0, // 16 COLOR_BTNSHADOW
    0x006D6D6D, // 17 COLOR_GRAYTEXT
    0x00000000, // 18 COLOR_BTNTEXT
    0x00000000, // 19 COLOR_INACTIVECAPTIONTEXT
    0x00FFFFFF, // 20 COLOR_BTNHIGHLIGHT
    0x00696969, // 21 COLOR_3DDKSHADOW
    0x00E3E3E3, // 22 COLOR_3DLIGHT
    0x00000000, // 23 COLOR_INFOTEXT
    0x00E1FFFF, // 24 COLOR_INFOBK
    0x00000000, // 25 unused
    0x00CC6600, // 26 COLOR_HOTLIGHT
    0x00EAD1B9, // 27 COLOR_GRADIENTACTIVECAPTION
    0x00F2E4D7, // 28 COLOR_GRADIENTINACTIVECAPTION
    0x00FF9933, // 29 COLOR_MENUHILIGHT
    0x00F0F0F0, // 30 COLOR_MENUBAR
  };
  return (a[0] < 31) ? kSysColors[a[0]] : 0x00FFFFFFu;
}

uint32_t u32_32_GetSysColorBrush(const uint32_t* a, cpu::Guest32Regs*) {
  return 0x006D0080u + (a[0] & 0x3Fu);
}

uint32_t u32_32_GetSystemMetrics(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = int32_t (URN_MS_ABI *)(int32_t);
  auto fn = reinterpret_cast<Fn>(dll_host64("user32.dll", "GetSystemMetrics"));
  return fn ? static_cast<uint32_t>(fn(static_cast<int32_t>(a[0]))) : 0;
}

uint32_t u32_32_MessageBoxW(const uint32_t* a, cpu::Guest32Regs*) {
  std::string text = a[1] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1]))))) : "";
  std::string cap  = a[2] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[2])), w16len(static_cast<LPCWSTR>(p32(a[2]))))) : "";
  URN_WARN("user32", "MessageBoxW(32) [%s]: %s", cap.c_str(), text.c_str());
  return 1; // IDOK
}

uint32_t u32_32_GetKeyState(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vk = a[0];
  return (vk < 256 && (g_keys32[vk] & 0x80)) ? 0x8000u : 0u;
}
uint32_t u32_32_GetKeyboardState(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) std::memcpy(p32(a[0]), g_keys32, 256);
  return 1;
}
uint32_t u32_32_GetCursorPos(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) {
    auto* pt = static_cast<int32_t*>(p32(a[0]));
    pt[0] = g_mouse_x32;
    pt[1] = g_mouse_y32;
  }
  return 1;
}
uint32_t u32_32_SetCursorPos(const uint32_t* a, cpu::Guest32Regs*) {
  g_mouse_x32 = static_cast<int32_t>(a[0]);
  g_mouse_y32 = static_cast<int32_t>(a[1]);
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (g_primary32 && g_primary32->sdl_win) {
    SDL_WarpMouseInWindow(g_primary32->sdl_win, static_cast<float>(g_mouse_x32), static_cast<float>(g_mouse_y32));
  }
  return 1;
}
uint32_t u32_32_ScreenToClient(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_ClientToScreen(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_GetDC(const uint32_t*, cpu::Guest32Regs*) { return 0x00DC0001u; }
uint32_t u32_32_ReleaseDC(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_LoadCursorW(const uint32_t* a, cpu::Guest32Regs*) {
  return load_system_cursor_handle(a[1]);
}
uint32_t u32_32_LoadIconW(const uint32_t*, cpu::Guest32Regs*) { return 0x00003002u; }
uint32_t u32_32_SetCursor(const uint32_t* a, cpu::Guest32Regs*) {
  return apply_cursor_handle(a[0]);
}
uint32_t u32_32_ShowCursor(const uint32_t* a, cpu::Guest32Regs*) {
  g_cursor_count32 += (a[0] != 0) ? 1 : -1;
  if (SDL_GetMouseFocus()) {
    if (g_cursor_count32 >= 0) SDL_ShowCursor();
    else SDL_HideCursor();
  }
  return static_cast<uint32_t>(g_cursor_count32);
}
uint32_t u32_32_IsWindow(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  return g_wnds32.contains(a[0]) ? 1u : 0u;
}
uint32_t u32_32_IsWindowVisible(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  return (it != g_wnds32.end() && it->second->visible) ? 1u : 0u;
}
uint32_t u32_32_GetDesktopWindow(const uint32_t*, cpu::Guest32Regs*) { return 0x0000DE50u; }
uint32_t u32_32_GetActiveWindow(const uint32_t*, cpu::Guest32Regs*) {
  return g_focus_hwnd32 ? g_focus_hwnd32 : (g_primary32 ? g_primary32->hwnd : 0);
}
uint32_t u32_32_GetFocus(const uint32_t*, cpu::Guest32Regs*) {
  return g_focus_hwnd32 ? g_focus_hwnd32 : (g_primary32 ? g_primary32->hwnd : 0);
}
uint32_t u32_32_SetFocus(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t prev = g_focus_hwnd32;
  g_focus_hwnd32 = a[0];
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end() && it->second->sdl_win) {
    SDL_RaiseWindow(it->second->sdl_win);
  }
  return prev;
}
uint32_t u32_32_SetRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[0]));
  if (!r) return 0;
  r->left = static_cast<int32_t>(a[1]); r->top = static_cast<int32_t>(a[2]);
  r->right = static_cast<int32_t>(a[3]); r->bottom = static_cast<int32_t>(a[4]);
  return 1;
}
uint32_t u32_32_OffsetRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[0]));
  if (!r) return 0;
  int32_t dx = static_cast<int32_t>(a[1]), dy = static_cast<int32_t>(a[2]);
  r->left += dx; r->right += dx; r->top += dy; r->bottom += dy;
  return 1;
}
uint32_t u32_32_InflateRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* r = static_cast<RECT32*>(p32(a[0]));
  if (!r) return 0;
  int32_t dx = static_cast<int32_t>(a[1]), dy = static_cast<int32_t>(a[2]);
  r->left -= dx; r->right += dx; r->top -= dy; r->bottom += dy;
  return 1;
}
uint32_t u32_32_IntersectRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<RECT32*>(p32(a[0]));
  const auto* s1 = static_cast<const RECT32*>(p32(a[1]));
  const auto* s2 = static_cast<const RECT32*>(p32(a[2]));
  if (!dst || !s1 || !s2) return 0;
  dst->left   = std::max(s1->left, s2->left);
  dst->top    = std::max(s1->top, s2->top);
  dst->right  = std::min(s1->right, s2->right);
  dst->bottom = std::min(s1->bottom, s2->bottom);
  if (dst->left >= dst->right || dst->top >= dst->bottom) {
    *dst = RECT32{0, 0, 0, 0};
    return 0;
  }
  return 1;
}
uint32_t u32_32_UnionRect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<RECT32*>(p32(a[0]));
  const auto* s1 = static_cast<const RECT32*>(p32(a[1]));
  const auto* s2 = static_cast<const RECT32*>(p32(a[2]));
  if (!dst || !s1 || !s2) return 0;
  dst->left   = std::min(s1->left, s2->left);
  dst->top    = std::min(s1->top, s2->top);
  dst->right  = std::max(s1->right, s2->right);
  dst->bottom = std::max(s1->bottom, s2->bottom);
  return (dst->left < dst->right && dst->top < dst->bottom) ? 1u : 0u;
}
uint32_t u32_32_IsRectEmpty(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* r = static_cast<const RECT32*>(p32(a[0]));
  return (!r || r->left >= r->right || r->top >= r->bottom) ? 1u : 0u;
}
uint32_t u32_32_EqualRect(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* r1 = static_cast<const RECT32*>(p32(a[0]));
  const auto* r2 = static_cast<const RECT32*>(p32(a[1]));
  if (!r1 || !r2) return 0;
  return (r1->left == r2->left && r1->top == r2->top &&
          r1->right == r2->right && r1->bottom == r2->bottom) ? 1u : 0u;
}
uint32_t u32_32_CopyRect(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::memcpy(p32(a[0]), p32(a[1]), sizeof(RECT32));
  return 1;
}
uint32_t u32_32_PtInRect(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* r = static_cast<const RECT32*>(p32(a[0]));
  if (!r) return 0;
  int32_t x = static_cast<int32_t>(a[1]), y = static_cast<int32_t>(a[2]);
  return (x >= r->left && x < r->right && y >= r->top && y < r->bottom) ? 1u : 0u;
}

uint32_t u32_32_UpdateWindow(const uint32_t* a, cpu::Guest32Regs*) {
  bool do_paint = false;
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end() && it->second->needs_paint) {
      it->second->needs_paint = false;
      do_paint = true;
    }
  }
  if (do_paint) dispatch_wndproc32(a[0], 0x000F /*WM_PAINT*/, 0, 0);
  return 1;
}
uint32_t u32_32_InvalidateRect(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end()) {
    it->second->needs_paint = true;
  }
  return 1;
}
uint32_t u32_32_RedrawWindow(const uint32_t* a, cpu::Guest32Regs*) {
  bool now = (a[3] & 0x0100u /*RDW_UPDATENOW*/) != 0;
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end()) {
      it->second->needs_paint = !now;
    }
  }
  if (now && a[0]) dispatch_wndproc32(a[0], 0x000F /*WM_PAINT*/, 0, 0);
  return 1;
}
uint32_t u32_32_AdjustWindowRect(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_AdjustWindowRectEx(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_GetClassLongW(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_SetClassLongW(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_GetDoubleClickTime(const uint32_t*, cpu::Guest32Regs*) { return 500; }
uint32_t u32_32_SetTimer(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hwnd = a[0], id = a[1] ? a[1] : 1u, elapse = std::max<uint32_t>(1, a[2]), cb = a[3];
  uint64_t now = SDL_GetTicks();
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  for (auto& tm : g_timers32) {
    if (tm.hwnd == hwnd && tm.id == id) {
      tm.interval_ms = elapse;
      tm.callback32 = cb;
      tm.next_fire_ms = now + elapse;
      return id;
    }
  }
  g_timers32.push_back(Timer32Entry{hwnd, id, elapse, cb, now + elapse});
  return id;
}
uint32_t u32_32_KillTimer(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  size_t n = std::erase_if(g_timers32, [&](const Timer32Entry& tm) {
    return tm.hwnd == a[0] && tm.id == a[1];
  });
  return n > 0 ? 1u : 0u;
}

uint32_t u32_32_LoadStringW(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t hinst = a[0], uid = a[1], buf32 = a[2];
  int32_t cch_max = static_cast<int32_t>(a[3]);
  const uint8_t* blk = nullptr;
  uint32_t blk_sz = 0;
  // Win32 RT_STRING = 6; strings are stored in 16-entry blocks indexed by (uID / 16) + 1
  if (!find_pe_rsrc_data(hinst, 6 /*RT_STRING*/, (uid / 16u) + 1u, &blk, &blk_sz)) {
    return 0;
  }
  uint32_t idx = uid & 15u;
  size_t off = 0;
  for (uint32_t i = 0; i <= idx; ++i) {
    if (off + 2 > blk_sz) return 0;
    uint16_t len = 0;
    std::memcpy(&len, blk + off, 2);
    off += 2;
    if (off + static_cast<size_t>(len) * 2 > blk_sz) return 0;
    if (i == idx) {
      if (len == 0) return 0;
      if (cch_max == 0 && buf32) {
        // Special Win32 mode: cchBufferMax == 0 writes read-only pointer to resource string
        *static_cast<uint32_t*>(p32(buf32)) = to32(blk + off);
        return len;
      }
      if (!buf32 || cch_max <= 0) return 0;
      int32_t copy = std::min<int32_t>(cch_max - 1, len);
      if (copy > 0) std::memcpy(p32(buf32), blk + off, static_cast<size_t>(copy) * 2);
      static_cast<char16_t*>(p32(buf32))[copy] = 0;
      return static_cast<uint32_t>(copy);
    }
    off += static_cast<size_t>(len) * 2;
  }
  return 0;
}

uint32_t u32_32_LoadAcceleratorsW(const uint32_t*, cpu::Guest32Regs*) { return 0x00003010u; }
uint32_t u32_32_CreateAcceleratorTableW(const uint32_t*, cpu::Guest32Regs*) { return 0x00003011u; }
uint32_t u32_32_DestroyAcceleratorTable(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_TranslateAcceleratorW(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_LoadImageW(const uint32_t*, cpu::Guest32Regs*) { return 0x00003003u; }
uint32_t u32_32_MonitorFromWindow(const uint32_t*, cpu::Guest32Regs*) { return 0x00010001u; }
uint32_t u32_32_GetMonitorInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* mi = static_cast<uint32_t*>(p32(a[1]));
  if (!mi) return 0;
  int32_t mx, my, mw, mh, wx, wy, ww, wh, hz;
  query_display32_bounds(&mx, &my, &mw, &mh, &wx, &wy, &ww, &wh, &hz);
  uint32_t sz = mi[0];
  std::memset(mi, 0, sz);
  mi[0] = sz;
  mi[1] = static_cast<uint32_t>(mx); mi[2] = static_cast<uint32_t>(my);
  mi[3] = static_cast<uint32_t>(mx + mw); mi[4] = static_cast<uint32_t>(my + mh);
  mi[5] = static_cast<uint32_t>(wx); mi[6] = static_cast<uint32_t>(wy);
  mi[7] = static_cast<uint32_t>(wx + ww); mi[8] = static_cast<uint32_t>(wy + wh);
  mi[9] = 1; // MONITORINFOF_PRIMARY
  return 1;
}
uint32_t u32_32_EnumDisplayMonitors(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 1;
  int32_t mx, my, mw, mh, wx, wy, ww, wh, hz;
  query_display32_bounds(&mx, &my, &mw, &mh, &wx, &wy, &ww, &wh, &hz);
  auto* rc = static_cast<RECT32*>(low32_calloc(1, sizeof(RECT32)));
  *rc = RECT32{mx, my, mx + mw, my + mh};
  uint32_t cb_args[4] = {0x00010001u, 0, to32(rc), a[3]};
  cpu::call_guest32(a[2], cb_args, 4);
  low32_free(rc);
  return 1;
}
uint32_t u32_32_SystemParametersInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 0x0030 /*SPI_GETWORKAREA*/ && a[2]) {
    int32_t mx, my, mw, mh, wx, wy, ww, wh, hz;
    query_display32_bounds(&mx, &my, &mw, &mh, &wx, &wy, &ww, &wh, &hz);
    *static_cast<RECT32*>(p32(a[2])) = RECT32{wx, wy, wx + ww, wy + wh};
    return 1;
  }
  return 0;
}
uint32_t u32_32_MoveWindow(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t swp[7] = {a[0], 0, a[1], a[2], a[3], a[4], 0};
  return u32_32_SetWindowPos(swp, nullptr);
}
uint32_t u32_32_GetWindowThreadProcessId(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = static_cast<uint32_t>(getpid());
  return static_cast<uint32_t>(getpid());
}
uint32_t u32_32_CallWindowProcW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return u32_32_DefWindowProcW(a + 1, nullptr);
  uint32_t args[4] = {a[1], a[2], a[3], a[4]};
  return cpu::call_guest32(a[0], args, 4);
}
uint32_t u32_32_IsIconic(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it != g_wnds32.end() && it->second->sdl_win) {
    return (SDL_GetWindowFlags(it->second->sdl_win) & SDL_WINDOW_MINIMIZED) ? 1u : 0u;
  }
  return 0;
}
uint32_t u32_32_IsZoomed(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it != g_wnds32.end() && it->second->sdl_win) {
    return (SDL_GetWindowFlags(it->second->sdl_win) & SDL_WINDOW_MAXIMIZED) ? 1u : 0u;
  }
  return 0;
}
uint32_t u32_32_SetCapture(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t prev = g_capture_hwnd32;
  g_capture_hwnd32 = a[0];
  SDL_CaptureMouse(a[0] != 0);
  return prev;
}
uint32_t u32_32_ReleaseCapture(const uint32_t*, cpu::Guest32Regs*) {
  g_capture_hwnd32 = 0;
  SDL_CaptureMouse(false);
  return 1;
}
uint32_t u32_32_GetMessageTime(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(SDL_GetTicks()); }
uint32_t u32_32_GetMessagePos(const uint32_t*, cpu::Guest32Regs*) {
  return (static_cast<uint32_t>(g_mouse_x32) & 0xFFFFu) | ((static_cast<uint32_t>(g_mouse_y32) & 0xFFFFu) << 16);
}
uint32_t u32_32_GetWindowTextW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end() || !a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  std::u16string w = utf::utf8_to_utf16(it->second->title);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(p32(a[1]), w.data(), static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[1]))[copy] = 0;
  return static_cast<uint32_t>(copy);
}
uint32_t u32_32_GetPropW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end() || !a[1]) return 0;
  std::string k = (a[1] < 0x10000u)
      ? ("#" + std::to_string(a[1]))
      : utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1]))))));
  auto pit = it->second->props.find(k);
  return (pit != it->second->props.end()) ? pit->second : 0;
}
uint32_t u32_32_SetPropW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end() || !a[1]) return 0;
  std::string k = (a[1] < 0x10000u)
      ? ("#" + std::to_string(a[1]))
      : utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1]))))));
  it->second->props[k] = a[2];
  return 1;
}
uint32_t u32_32_RemovePropW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end() || !a[1]) return 0;
  std::string k = (a[1] < 0x10000u)
      ? ("#" + std::to_string(a[1]))
      : utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1]))))));
  auto pit = it->second->props.find(k);
  if (pit == it->second->props.end()) return 0;
  uint32_t v = pit->second;
  it->second->props.erase(pit);
  return v;
}
uint32_t u32_32_BeginPaint(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) std::memset(p32(a[1]), 0, 64);
  return 0x00DC0001u;
}
uint32_t u32_32_EndPaint(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_GetMenu(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_SetMenu(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_DestroyMenu(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_EnableWindow(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end()) return 0;
  bool was_disabled = !it->second->enabled;
  it->second->enabled = (a[1] != 0);
  return was_disabled ? 1u : 0u;
}
uint32_t u32_32_IsWindowEnabled(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  return (it != g_wnds32.end() && it->second->enabled) ? 1u : 0u;
}
uint32_t u32_32_GetCapture(const uint32_t*, cpu::Guest32Regs*) { return g_capture_hwnd32; }
uint32_t u32_32_BringWindowToTop(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end() && it->second->sdl_win) {
    SDL_RaiseWindow(it->second->sdl_win);
  }
  return 1;
}
uint32_t u32_32_SetActiveWindow(const uint32_t* a, cpu::Guest32Regs*) {
  return u32_32_SetFocus(a, nullptr);
}
uint32_t u32_32_WindowFromPoint(const uint32_t*, cpu::Guest32Regs*) { return g_primary32 ? g_primary32->hwnd : 0; }
uint32_t u32_32_MapWindowPoints(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_SetForegroundWindow(const uint32_t* a, cpu::Guest32Regs*) {
  return u32_32_BringWindowToTop(a, nullptr);
}
uint32_t u32_32_GetClassInfoExW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  std::string name = resolve_class_name32(a[1]);
  auto it = g_class_procs32.find(name);
  if (it == g_class_procs32.end()) {
    cpu::set_last_error(1411); // ERROR_CLASS_DOES_NOT_EXIST
    return 0;
  }
  if (a[2]) {
    auto* wc = static_cast<WNDCLASSEXW32*>(p32(a[2]));
    wc->lpfnWndProc = it->second;
    wc->hInstance = a[0];
  }
  return 1;
}

uint32_t u32_32_GetClassNameW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  auto it = g_wnds32.find(a[0]);
  if (it == g_wnds32.end() || !a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  std::u16string w = utf::utf8_to_utf16(it->second->class_name);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(p32(a[1]), w.data(), static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[1]))[copy] = 0;
  return static_cast<uint32_t>(copy);
}

uint32_t u32_32_EnumDisplaySettingsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  uint32_t mode = a[1];
  if (mode != 0xFFFFFFFFu && mode != 0xFFFFFFFEu && mode > 0) return 0;
  int32_t mx, my, mw, mh, wx, wy, ww, wh, hz;
  query_display32_bounds(&mx, &my, &mw, &mh, &wx, &wy, &ww, &wh, &hz);
  auto* dm = static_cast<uint8_t*>(p32(a[2]));
  uint16_t sz = 220;
  std::memset(dm, 0, sz);
  std::memcpy(dm + 68, &sz, 2);
  uint32_t fields = 0x001C0000u | 0x00400000u;
  uint32_t bpp = 32, w = static_cast<uint32_t>(mw), h = static_cast<uint32_t>(mh), rhz = static_cast<uint32_t>(hz);
  std::memcpy(dm + 72,  &fields, 4);
  std::memcpy(dm + 168, &bpp, 4);
  std::memcpy(dm + 172, &w, 4);
  std::memcpy(dm + 176, &h, 4);
  std::memcpy(dm + 184, &rhz, 4);
  return 1;
}

uint32_t u32_32_GetWindowPlacement(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* wp = static_cast<uint32_t*>(p32(a[1]));
  std::memset(wp, 0, 44);
  wp[0] = 44; wp[2] = 1; // SW_SHOWNORMAL
  wp[7] = 0; wp[8] = 0; wp[9] = 1280; wp[10] = 720;
  return 1;
}
uint32_t u32_32_SetWindowPlacement(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const auto* wp = static_cast<const uint32_t*>(p32(a[1]));
  uint32_t show_cmd = wp[2];
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  if (auto it = g_wnds32.find(a[0]); it != g_wnds32.end() && it->second->sdl_win) {
    if (show_cmd == 3 /*SW_SHOWMAXIMIZED*/) SDL_MaximizeWindow(it->second->sdl_win);
    else if (show_cmd == 2 || show_cmd == 6 /*SW_SHOWMINIMIZED*/) SDL_MinimizeWindow(it->second->sdl_win);
    else if (show_cmd == 9 /*SW_RESTORE*/) SDL_RestoreWindow(it->second->sdl_win);
  }
  return 1;
}
uint32_t u32_32_GetSystemMenu(const uint32_t*, cpu::Guest32Regs*) { return 0x00004001u; }
uint32_t u32_32_EnableMenuItem(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_CreateMenu(const uint32_t*, cpu::Guest32Regs*) { return 0x00004002u; }
uint32_t u32_32_DrawMenuBar(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_SetWindowRgn(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t u32_32_EnumWindows(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cb32 = a[0], lparam = a[1];
  if (!cb32) return 0;
  std::vector<uint32_t> hwnds;
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    for (const auto& [h, _] : g_wnds32) hwnds.push_back(h);
  }
  for (uint32_t h : hwnds) {
    uint32_t args[2] = {h, lparam};
    if (cpu::call_guest32(cb32, args, 2) == 0) break;
  }
  return 1;
}

uint32_t u32_32_FindWindowW(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  std::string cls = a[0] ? resolve_class_name32(a[0]) : "";
  for (const auto& [h, w] : g_wnds32) {
    if (!cls.empty() && w->class_name == cls) return h;
  }
  return 0;
}

uint32_t u32_32_RegisterWindowMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  static std::mutex s_mtx;
  static std::unordered_map<std::string, uint32_t> s_msgs;
  static uint32_t s_next = 0xC000u;
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string k = utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws))));
  std::lock_guard<std::mutex> lock(s_mtx);
  if (auto it = s_msgs.find(k); it != s_msgs.end()) return it->second;
  uint32_t id = s_next++;
  s_msgs[k] = id;
  return id;
}

uint32_t u32_32_GetKeyNameTextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  const char* kn = ps2_lparam_to_key_name(a[0]);
  char tmp[32];
  if (!kn) {
    std::snprintf(tmp, sizeof(tmp), "Key_%u", (a[0] >> 16) & 0x1FFu);
    kn = tmp;
  }
  std::u16string w = utf::utf8_to_utf16(kn);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[2]) - 1, static_cast<int32_t>(w.size()));
  if (copy > 0) std::memcpy(p32(a[1]), w.data(), static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[1]))[copy] = 0;
  return static_cast<uint32_t>(copy);
}

uint32_t u32_32_CreatePopupMenu(const uint32_t*, cpu::Guest32Regs*) { return 0x00004003u; }
uint32_t u32_32_InsertMenuItemW(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_SetMenuItemInfoW(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_GetMenuItemCount(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_RemoveMenu(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_DeleteMenu(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_CheckMenuItem(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_CheckMenuRadioItem(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t u32_32_GetSubMenu(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_GetMenuItemInfoW(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t u32_32_GetParent(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_GetWindow(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_GetLastActivePopup(const uint32_t* a, cpu::Guest32Regs*) { return a[0]; }

uint32_t u32_32_ImmRet0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t u32_32_ImmRet1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t u32_32_WaitMessage(const uint32_t*, cpu::Guest32Regs*) {
  pump_sdl32_events();
  {
    std::lock_guard<std::mutex> lock(g_u32_32_mtx);
    if (!g_msgq32.empty()) return 1;
  }
  SDL_WaitEventTimeout(nullptr, 16);
  return 1;
}

uint32_t u32_32_MsgWaitForMultipleObjects(const uint32_t* a, cpu::Guest32Regs*) {
  pump_sdl32_events();
  if (!g_msgq32.empty()) return a[0];
  if (a[3] > 0) SDL_WaitEventTimeout(nullptr, std::min<uint32_t>(a[3], 16));
  return 0x00000102u; // WAIT_TIMEOUT
}

} // namespace

void* get_primary_sdl_window32() {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  return g_primary32 ? g_primary32->sdl_win : nullptr;
}

void post_wow32_message(uint32_t hwnd, uint32_t msg, uint32_t wp, int32_t lp) {
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  g_msgq32.push_back(MSG32{hwnd, msg, wp, lp, static_cast<uint32_t>(SDL_GetTicks()), g_mouse_x32, g_mouse_y32});
}

bool has_wow32_queued_messages() {
  pump_sdl32_events();
  std::lock_guard<std::mutex> lock(g_u32_32_mtx);
  return !g_msgq32.empty();
}

uint32_t invoke_wow32_user32_w(std::string_view fn_name, const uint32_t* args, cpu::Guest32Regs* regs) {
  if (fn_name == "RegisterClassExW") return u32_32_RegisterClassExW(args, regs);
  if (fn_name == "UnregisterClassW") return u32_32_UnregisterClassW(args, regs);
  if (fn_name == "CreateWindowExW")  return u32_32_CreateWindowExW(args, regs);
  if (fn_name == "DefWindowProcW")   return u32_32_DefWindowProcW(args, regs);
  if (fn_name == "GetWindowLongW")   return u32_32_GetWindowLongW(args, regs);
  if (fn_name == "SetWindowLongW")   return u32_32_SetWindowLongW(args, regs);
  if (fn_name == "SendMessageW")     return u32_32_SendMessageW(args, regs);
  if (fn_name == "PeekMessageW")     return u32_32_PeekMessageW(args, regs);
  if (fn_name == "LoadIconW")        return u32_32_LoadIconW(args, regs);
  if (fn_name == "FindWindowW")      return u32_32_FindWindowW(args, regs);
  if (fn_name == "GetPropW")         return u32_32_GetPropW(args, regs);
  if (fn_name == "SetPropW")         return u32_32_SetPropW(args, regs);
  if (fn_name == "GetSysColor")      return u32_32_GetSysColor(args, regs);
  return 0;
}

void register_wow32_user32() {
  reg32_custom("user32.dll", "RegisterClassExW",    1, u32_32_RegisterClassExW);
  reg32_custom("user32.dll", "RegisterClassW",      1, u32_32_RegisterClassW);
  reg32_custom("user32.dll", "GetClassInfoExW",     3, u32_32_GetClassInfoExW);
  reg32_custom("user32.dll", "GetClassInfoW",       3, u32_32_GetClassInfoExW);
  reg32_custom("user32.dll", "GetClassNameW",       3, u32_32_GetClassNameW);
  reg32_custom("user32.dll", "EnumDisplaySettingsW",3, u32_32_EnumDisplaySettingsW);
  reg32_custom("user32.dll", "GetWindowPlacement",  2, u32_32_GetWindowPlacement);
  reg32_custom("user32.dll", "SetWindowPlacement",  2, u32_32_SetWindowPlacement);
  reg32_custom("user32.dll", "GetSystemMenu",       2, u32_32_GetSystemMenu);
  reg32_custom("user32.dll", "EnableMenuItem",      3, u32_32_EnableMenuItem);
  reg32_custom("user32.dll", "CreateMenu",          0, u32_32_CreateMenu);
  reg32_custom("user32.dll", "DrawMenuBar",         1, u32_32_DrawMenuBar);
  reg32_custom("user32.dll", "SetWindowRgn",        3, u32_32_SetWindowRgn);
  reg32_custom("user32.dll", "EnumWindows",         2, u32_32_EnumWindows);
  reg32_custom("user32.dll", "FindWindowW",         2, u32_32_FindWindowW);
  reg32_custom("user32.dll", "RegisterWindowMessageW", 1, u32_32_RegisterWindowMessageW);
  reg32_custom("user32.dll", "GetParent",           1, u32_32_GetParent);
  reg32_custom("user32.dll", "GetKeyNameTextW",     3, u32_32_GetKeyNameTextW);
  reg32_custom("user32.dll", "CreatePopupMenu",     0, u32_32_CreatePopupMenu);
  reg32_custom("user32.dll", "InsertMenuItemW",     4, u32_32_InsertMenuItemW);
  reg32_custom("user32.dll", "SetMenuItemInfoW",    4, u32_32_SetMenuItemInfoW);
  reg32_custom("user32.dll", "GetMenuItemCount",    1, u32_32_GetMenuItemCount);
  reg32_custom("user32.dll", "RemoveMenu",          3, u32_32_RemoveMenu);
  reg32_custom("user32.dll", "DeleteMenu",          3, u32_32_DeleteMenu);
  reg32_custom("user32.dll", "CheckMenuItem",       3, u32_32_CheckMenuItem);
  reg32_custom("user32.dll", "CheckMenuRadioItem",  5, u32_32_CheckMenuRadioItem);
  reg32_custom("user32.dll", "GetSubMenu",          2, u32_32_GetSubMenu);
  reg32_custom("user32.dll", "GetMenuItemInfoW",    4, u32_32_GetMenuItemInfoW);
  reg32_custom("user32.dll", "GetWindow",           2, u32_32_GetWindow);
  reg32_custom("user32.dll", "GetLastActivePopup",  1, u32_32_GetLastActivePopup);
  reg32_custom("user32.dll", "UnregisterClassW",    2, u32_32_UnregisterClassW);
  reg32_custom("user32.dll", "CreateWindowExW",    12, u32_32_CreateWindowExW);
  reg32_custom("user32.dll", "DestroyWindow",       1, u32_32_DestroyWindow);
  reg32_custom("user32.dll", "DefWindowProcW",      4, u32_32_DefWindowProcW);
  reg32_custom("user32.dll", "SendMessageW",        4, u32_32_SendMessageW);
  reg32_custom("user32.dll", "PostMessageW",        4, u32_32_PostMessageW);
  reg32_custom("user32.dll", "PostQuitMessage",     1, u32_32_PostQuitMessage);
  reg32_custom("user32.dll", "PeekMessageW",        5, u32_32_PeekMessageW);
  reg32_custom("user32.dll", "GetMessageW",         4, u32_32_GetMessageW);
  reg32_custom("user32.dll", "TranslateMessage",    1, u32_32_TranslateMessage);
  reg32_custom("user32.dll", "DispatchMessageW",    1, u32_32_DispatchMessageW);
  reg32_custom("user32.dll", "ShowWindow",          2, u32_32_ShowWindow);
  reg32_custom("user32.dll", "GetWindowLongW",      2, u32_32_GetWindowLongW);
  reg32_custom("user32.dll", "SetWindowLongW",      3, u32_32_SetWindowLongW);
  reg32_custom("user32.dll", "GetClientRect",       2, u32_32_GetClientRect);
  reg32_custom("user32.dll", "GetWindowRect",       2, u32_32_GetWindowRect);
  reg32_custom("user32.dll", "SetWindowPos",        7, u32_32_SetWindowPos);
  reg32_custom("user32.dll", "SetWindowTextW",      2, u32_32_SetWindowTextW);
  reg32_custom("user32.dll", "GetSystemMetrics",    1, u32_32_GetSystemMetrics);
  reg32_custom("user32.dll", "GetSysColor",         1, u32_32_GetSysColor);
  reg32_custom("user32.dll", "GetSysColorBrush",    1, u32_32_GetSysColorBrush);
  reg32_custom("user32.dll", "MessageBoxW",         4, u32_32_MessageBoxW);
  reg32_custom("user32.dll", "GetKeyState",         1, u32_32_GetKeyState);
  reg32_custom("user32.dll", "GetAsyncKeyState",    1, u32_32_GetKeyState);
  reg32_custom("user32.dll", "GetKeyboardState",    1, u32_32_GetKeyboardState);
  reg32_custom("user32.dll", "GetCursorPos",        1, u32_32_GetCursorPos);
  reg32_custom("user32.dll", "SetCursorPos",        2, u32_32_SetCursorPos);
  reg32_custom("user32.dll", "ScreenToClient",      2, u32_32_ScreenToClient);
  reg32_custom("user32.dll", "ClientToScreen",      2, u32_32_ClientToScreen);
  reg32_custom("user32.dll", "GetDC",               1, u32_32_GetDC);
  reg32_custom("user32.dll", "ReleaseDC",           2, u32_32_ReleaseDC);
  reg32_custom("user32.dll", "LoadCursorW",         2, u32_32_LoadCursorW);
  reg32_custom("user32.dll", "LoadIconW",           2, u32_32_LoadIconW);
  reg32_custom("user32.dll", "SetCursor",           1, u32_32_SetCursor);
  reg32_custom("user32.dll", "ShowCursor",          1, u32_32_ShowCursor);
  reg32_custom("user32.dll", "IsWindow",            1, u32_32_IsWindow);
  reg32_custom("user32.dll", "IsWindowVisible",     1, u32_32_IsWindowVisible);
  reg32_custom("user32.dll", "GetDesktopWindow",    0, u32_32_GetDesktopWindow);
  reg32_custom("user32.dll", "GetActiveWindow",     0, u32_32_GetActiveWindow);
  reg32_custom("user32.dll", "GetForegroundWindow", 0, u32_32_GetActiveWindow);
  reg32_custom("user32.dll", "GetFocus",            0, u32_32_GetFocus);
  reg32_custom("user32.dll", "SetFocus",            1, u32_32_SetFocus);
  reg32_custom("user32.dll", "UpdateWindow",        1, u32_32_UpdateWindow);
  reg32_custom("user32.dll", "SetRect",             5, u32_32_SetRect);
  reg32_custom("user32.dll", "OffsetRect",          3, u32_32_OffsetRect);
  reg32_custom("user32.dll", "InflateRect",         3, u32_32_InflateRect);
  reg32_custom("user32.dll", "IntersectRect",       3, u32_32_IntersectRect);
  reg32_custom("user32.dll", "UnionRect",           3, u32_32_UnionRect);
  reg32_custom("user32.dll", "IsRectEmpty",         1, u32_32_IsRectEmpty);
  reg32_custom("user32.dll", "EqualRect",           2, u32_32_EqualRect);
  reg32_custom("user32.dll", "CopyRect",            2, u32_32_CopyRect);
  reg32_custom("user32.dll", "PtInRect",            3, u32_32_PtInRect);
  reg32_custom("user32.dll", "InvalidateRect",      3, u32_32_InvalidateRect);
  reg32_custom("user32.dll", "RedrawWindow",        4, u32_32_RedrawWindow);
  reg32_custom("user32.dll", "AdjustWindowRect",    3, u32_32_AdjustWindowRect);
  reg32_custom("user32.dll", "AdjustWindowRectEx",  4, u32_32_AdjustWindowRectEx);
  reg32_custom("user32.dll", "GetClassLongW",       2, u32_32_GetClassLongW);
  reg32_custom("user32.dll", "SetClassLongW",       3, u32_32_SetClassLongW);
  reg32_custom("user32.dll", "GetDoubleClickTime",  0, u32_32_GetDoubleClickTime);
  reg32_custom("user32.dll", "SetTimer",            4, u32_32_SetTimer);
  reg32_custom("user32.dll", "KillTimer",           2, u32_32_KillTimer);
  reg32_custom("user32.dll", "LoadStringW",         4, u32_32_LoadStringW);
  reg32_custom("user32.dll", "LoadAcceleratorsW",   2, u32_32_LoadAcceleratorsW);
  reg32_custom("user32.dll", "CreateAcceleratorTableW", 2, u32_32_CreateAcceleratorTableW);
  reg32_custom("user32.dll", "DestroyAcceleratorTable", 1, u32_32_DestroyAcceleratorTable);
  reg32_custom("user32.dll", "TranslateAcceleratorW",3, u32_32_TranslateAcceleratorW);
  reg32_custom("user32.dll", "LoadImageW",          6, u32_32_LoadImageW);
  reg32_custom("user32.dll", "MonitorFromWindow",   2, u32_32_MonitorFromWindow);
  reg32_custom("user32.dll", "MonitorFromRect",     2, u32_32_MonitorFromWindow);
  reg32_custom("user32.dll", "MonitorFromPoint",    3, u32_32_MonitorFromWindow);
  reg32_custom("user32.dll", "GetMonitorInfoW",     2, u32_32_GetMonitorInfoW);
  reg32_fwd("dwmapi.dll",    "DwmIsCompositionEnabled", 1);
  reg32_fwd("dwmapi.dll",    "DwmFlush",            0);
  reg32_fwd("dwmapi.dll",    "DwmGetWindowAttribute", 4);
  reg32_fwd("dwmapi.dll",    "DwmSetWindowAttribute", 4);
  reg32_custom("user32.dll", "EnumDisplayMonitors", 4, u32_32_EnumDisplayMonitors);
  reg32_custom("user32.dll", "SystemParametersInfoW",4, u32_32_SystemParametersInfoW);
  reg32_custom("user32.dll", "MoveWindow",          6, u32_32_MoveWindow);
  reg32_custom("user32.dll", "GetWindowThreadProcessId", 2, u32_32_GetWindowThreadProcessId);
  reg32_custom("user32.dll", "CallWindowProcW",     5, u32_32_CallWindowProcW);
  reg32_custom("user32.dll", "IsIconic",            1, u32_32_IsIconic);
  reg32_custom("user32.dll", "IsZoomed",            1, u32_32_IsZoomed);
  reg32_custom("user32.dll", "SetCapture",          1, u32_32_SetCapture);
  reg32_custom("user32.dll", "ReleaseCapture",      0, u32_32_ReleaseCapture);
  reg32_custom("user32.dll", "GetMessageTime",      0, u32_32_GetMessageTime);
  reg32_custom("user32.dll", "GetMessagePos",       0, u32_32_GetMessagePos);
  reg32_custom("user32.dll", "GetWindowTextW",      3, u32_32_GetWindowTextW);
  reg32_custom("user32.dll", "GetPropW",            2, u32_32_GetPropW);
  reg32_custom("user32.dll", "SetPropW",            3, u32_32_SetPropW);
  reg32_custom("user32.dll", "RemovePropW",         2, u32_32_RemovePropW);
  reg32_custom("user32.dll", "BeginPaint",          2, u32_32_BeginPaint);
  reg32_custom("user32.dll", "EndPaint",            2, u32_32_EndPaint);
  reg32_custom("user32.dll", "GetMenu",             1, u32_32_GetMenu);
  reg32_custom("user32.dll", "SetMenu",             2, u32_32_SetMenu);
  reg32_custom("user32.dll", "DestroyMenu",         1, u32_32_DestroyMenu);
  reg32_custom("user32.dll", "EnableWindow",        2, u32_32_EnableWindow);
  reg32_custom("user32.dll", "IsWindowEnabled",     1, u32_32_IsWindowEnabled);
  reg32_custom("user32.dll", "GetCapture",          0, u32_32_GetCapture);
  reg32_custom("user32.dll", "BringWindowToTop",    1, u32_32_BringWindowToTop);
  reg32_custom("user32.dll", "SetActiveWindow",     1, u32_32_SetActiveWindow);
  reg32_custom("user32.dll", "WindowFromPoint",     2, u32_32_WindowFromPoint);
  reg32_custom("user32.dll", "MapWindowPoints",     4, u32_32_MapWindowPoints);
  reg32_custom("user32.dll", "GetWindowDC",         1, u32_32_GetDC);
  reg32_custom("user32.dll", "SetForegroundWindow", 1, u32_32_SetForegroundWindow);
  reg32_fwd("user32.dll",    "TrackMouseEvent",     1);
  reg32_custom("user32.dll", "MsgWaitForMultipleObjects", 5, u32_32_MsgWaitForMultipleObjects);
  reg32_custom("user32.dll", "WaitMessage",         0, u32_32_WaitMessage);
  reg32_fwd("user32.dll",    "MapVirtualKeyW",      2);
  reg32_fwd("user32.dll",    "MapVirtualKeyExW",    3);
  reg32_fwd("user32.dll",    "GetKeyboardLayout",   1);
  reg32_fwd("user32.dll",    "ToUnicodeEx",         7);
  reg32_fwd("user32.dll",    "ToUnicode",           6);
  reg32_fwd("user32.dll",    "ToAscii",             5);
  reg32_fwd("imm32.dll",     "ImmGetContext",       1);
  reg32_fwd("imm32.dll",     "ImmReleaseContext",   2);
  reg32_fwd("imm32.dll",     "ImmAssociateContext", 2);
  reg32_fwd("imm32.dll",     "ImmSetOpenStatus",    2);
  reg32_fwd("imm32.dll",     "ImmGetOpenStatus",    1);
  reg32_fwd("imm32.dll",     "ImmSetCompositionWindow", 2);
  reg32_custom("imm32.dll",  "ImmAssociateContextEx",   3, u32_32_ImmRet1);
  reg32_custom("imm32.dll",  "ImmGetConversionStatus",  3, u32_32_ImmRet0);
  reg32_custom("imm32.dll",  "ImmSetConversionStatus",  3, u32_32_ImmRet1);
  reg32_custom("imm32.dll",  "ImmSetCompositionFontW",  2, u32_32_ImmRet1);
  reg32_custom("imm32.dll",  "ImmGetCompositionStringW",4, u32_32_ImmRet0);
  reg32_custom("imm32.dll",  "ImmIsIME",                1, u32_32_ImmRet0);
}

} // namespace urn::win32
