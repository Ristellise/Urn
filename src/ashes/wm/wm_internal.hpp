#pragma once

#include "ashes/wm/wm_core.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace urn::wm::detail {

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

extern std::mutex g_wm_mtx;
extern std::unordered_map<uint32_t, WindowObj*> g_windows;
extern WindowObj* g_primary_win;
extern int32_t g_swapchain_w;
extern int32_t g_swapchain_h;
extern uint32_t g_capture_hwnd;

} // namespace urn::wm::detail
