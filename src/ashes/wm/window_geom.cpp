#include "ashes/wm/wm_internal.hpp"
#include "ashes/input/input_sdl.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstring>

namespace urn::wm {

namespace {

using namespace detail;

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
    if (w->class_lower == "#32770") continue;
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

  std::vector<OverlayWindowInfo> ovs;
  for (const auto& [hw, w] : g_windows) {
    if (!w || w == g_primary_win || !w->visible || !w->enabled) continue;
    if (w->style & 0x40000000u /*WS_CHILD*/) continue;
    if (w->width < 32 || w->height < 32) continue;
    if (w->class_lower == "#32770") continue;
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
    if (out_client_x) *out_client_x = primary_rel_x;
    if (out_client_y) *out_client_y = primary_rel_y;
    return 0;
  }
  uint32_t target = deepest_mouse_child_locked(g_primary_win->hwnd);
  set_local_for(target, 0, 0);
  return target;
}

uint32_t primary_mouse_target_hwnd() {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  if (g_capture_hwnd) return g_capture_hwnd;
  if (!g_primary_win) return 0;
  return deepest_mouse_child_locked(g_primary_win->hwnd);
}

void notify_swapchain_size(int32_t w, int32_t h) {
  if (w <= 0 || h <= 0) return;
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  g_swapchain_w = w;
  g_swapchain_h = h;
}

void get_effective_target_size(int32_t* out_w, int32_t* out_h) {
  std::lock_guard<std::mutex> lk(g_wm_mtx);
  if (g_primary_win && !g_primary_win->is_32bit && g_swapchain_w > 0 && g_swapchain_h > 0) {
    *out_w = g_swapchain_w;
    *out_h = g_swapchain_h;
  } else if (g_primary_win && g_primary_win->width > 0 && g_primary_win->height > 0) {
    *out_w = g_primary_win->width;
    *out_h = g_primary_win->height;
  } else if (g_swapchain_w > 0 && g_swapchain_h > 0) {
    *out_w = g_swapchain_w;
    *out_h = g_swapchain_h;
  } else {
    *out_w = 1280;
    *out_h = 720;
  }
}

void get_cursor_screen_pos(int32_t* out_x, int32_t* out_y) {
  int32_t px = 0, py = 0;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    if (g_primary_win) screen_origin_locked(g_primary_win, &px, &py);
  }
  const auto& inp = win32::live_input();
  if (out_x) *out_x = px + inp.mouse_x;
  if (out_y) *out_y = py + inp.mouse_y;
}

void set_cursor_screen_pos(int32_t screen_x, int32_t screen_y) {
  int32_t px = 0, py = 0;
  SDL_Window* w = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_wm_mtx);
    if (g_primary_win) {
      screen_origin_locked(g_primary_win, &px, &py);
      w = g_primary_win->sdl_win;
    }
  }
  auto& inp = win32::live_input();
  inp.mouse_x = screen_x - px;
  inp.mouse_y = screen_y - py;
  if (w) SDL_WarpMouseInWindow(w, static_cast<float>(inp.mouse_x), static_cast<float>(inp.mouse_y));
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

} // namespace urn::wm
