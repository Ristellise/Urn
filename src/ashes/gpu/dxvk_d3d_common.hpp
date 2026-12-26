#pragma once

#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace urn::win32::d3d_common {

constexpr uint32_t kD3DLockReadOnly = 0x00000010u;
constexpr uint32_t kD3DLockDiscard  = 0x00002000u;

// Win32 windowed D3D8/D3D9 allows BackBufferWidth/Height == 0 to mean "use the window client rect".
// On Android, SDL_Window is always fullscreen native panel size, so resolve 0x0 from the Win32
// logical client rect before passing D3DPRESENT_PARAMETERS to DXVK.
template <typename UintT>
inline void resolve_windowed_backbuffer_size(uint32_t hwnd, bool windowed, UintT* w, UintT* h) {
  if (!windowed || !w || !h || (*w != 0 && *h != 0)) return;
  uint32_t hw = hwnd ? hwnd : wm::primary_hwnd();
  int32_t cw = 0, ch = 0;
  if (hw && wm::get_client_rect(hw, &cw, &ch) && cw >= 160 && ch >= 120) {
    if (*w == 0) *w = static_cast<UintT>(cw);
    if (*h == 0) *h = static_cast<UintT>(ch);
  }
}

// Scales a Win32-client-space Present() destination RECT onto the actual SDL pixel surface
// (returning nullptr when it covers the full client rect so DXVK blits full-surface).
template <typename RectT>
inline const RectT* scale_present_dst_rect(uint32_t hwnd, const RectT* raw_dst_rc, RectT* out_scaled) {
  if (!raw_dst_rc) return nullptr;
  uint32_t hw = hwnd ? hwnd : wm::primary_hwnd();
  SDL_Window* swin = hw ? wm::sdl_window_for_hwnd(hw) : wm::primary_sdl_window();
  int32_t cw = 0, ch = 0;
  int sw = 0, sh = 0;
  if (swin && hw && wm::get_client_rect(hw, &cw, &ch) && cw > 0 && ch > 0) {
    SDL_GetWindowSizeInPixels(swin, &sw, &sh);
    if (sw > 0 && sh > 0 && (sw != cw || sh != ch)) {
      if (raw_dst_rc->left <= 0 && raw_dst_rc->top <= 0 &&
          raw_dst_rc->right >= cw && raw_dst_rc->bottom >= ch) {
        return nullptr;
      }
      if (out_scaled) {
        using CoordT = decltype(out_scaled->left);
        out_scaled->left   = static_cast<CoordT>((static_cast<int64_t>(raw_dst_rc->left)   * sw) / cw);
        out_scaled->top    = static_cast<CoordT>((static_cast<int64_t>(raw_dst_rc->top)    * sh) / ch);
        out_scaled->right  = static_cast<CoordT>((static_cast<int64_t>(raw_dst_rc->right)  * sw) / cw);
        out_scaled->bottom = static_cast<CoordT>((static_cast<int64_t>(raw_dst_rc->bottom) * sh) / ch);
        return out_scaled;
      }
    }
  }
  return raw_dst_rc;
}

// Desktop-only initial SDL window sizing when CreateDevice is called on an uninitialized/tiny window.
inline void ensure_desktop_initial_window_size(SDL_Window* sdl_win, bool windowed, uint32_t w, uint32_t h) {
#ifndef __ANDROID__
  if (sdl_win && windowed && w >= 160 && h >= 120) {
    int cw = 0, ch = 0;
    SDL_GetWindowSize(sdl_win, &cw, &ch);
    if (cw < 160 || ch < 120) {
      SDL_SetWindowSize(sdl_win, static_cast<int>(w), static_cast<int>(h));
    }
  }
#else
  (void)sdl_win; (void)windowed; (void)w; (void)h;
#endif
}

// Computes locked row count for D3D8/D3D9 surfaces/textures (accounting for 4x4 DXT1..DXT5 blocks).
template <typename RectT>
inline size_t compute_d3d_lock_rows(uint32_t fmt_fourcc, uint32_t full_h, const RectT* rect) {
  uint32_t rows = full_h;
  if (rect && rect->bottom > rect->top) rows = static_cast<uint32_t>(rect->bottom - rect->top);
  rows = std::max<uint32_t>(1u, rows);
  if (fmt_fourcc == 0x31545844u || fmt_fourcc == 0x32545844u || fmt_fourcc == 0x33545844u ||
      fmt_fourcc == 0x34545844u || fmt_fourcc == 0x35545844u) {
    rows = (rows + 3u) / 4u;
  }
  return rows;
}

// Shared 32-bit COM vtable builder for DXVK D3D8/D3D9 bridges.
inline uint32_t build_d3d_vtbl32(
    const char* dll_name, const char* prefix, const char* iface, int num_slots,
    const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods) {
  auto* v = static_cast<uint32_t*>(low32_calloc(static_cast<size_t>(num_slots), sizeof(uint32_t)));
  for (int i = 0; i < num_slots; ++i) {
    std::string nm = std::string(prefix) + iface + "_slot" + std::to_string(i);
    v[i] = to32(resolve_wow32_import(dll_name, nm, 0, false, true));
  }
  for (const auto& [slot, spec] : methods) {
    std::string nm = std::string(prefix) + iface + "_m" + std::to_string(slot);
    reg32_custom(dll_name, nm, spec.first, spec.second);
    v[slot] = to32(resolve_wow32_import(dll_name, nm, 0, false, true));
  }
  return to32(v);
}

// Reusable <2 GB bounce buffer for 32-bit guests locking 64-bit DXVK surfaces, textures, VBs, or IBs.
struct LockBounce32 {
  void*  real_bits = nullptr;
  void*  low32_bits = nullptr;
  size_t capacity = 0;
  size_t active_bytes = 0;
  bool   readonly = false;

  uint32_t map(void* host_bits, size_t bytes, uint32_t flags) {
    if (!host_bits) return 0;
    if (is_low32_ptr(host_bits)) {
      real_bits = nullptr;
      active_bytes = 0;
      readonly = true;
      return to32(host_bits);
    }
    if (bytes == 0) bytes = 4;
    if (low32_bits && capacity < bytes) {
      low32_free(low32_bits);
      low32_bits = nullptr;
      capacity = 0;
    }
    if (!low32_bits) {
      low32_bits = low32_malloc(bytes);
      capacity = low32_bits ? bytes : 0;
    }
    real_bits = host_bits;
    active_bytes = low32_bits ? bytes : 0;
    readonly = (flags & kD3DLockReadOnly) != 0;
    if (low32_bits && !(flags & kD3DLockDiscard)) {
      std::memcpy(low32_bits, host_bits, bytes);
    }
    return to32(low32_bits);
  }

  void unmap_copyback() {
    if (!readonly && real_bits && low32_bits && active_bytes > 0) {
      std::memcpy(real_bits, low32_bits, active_bytes);
    }
    real_bits = nullptr;
    active_bytes = 0;
  }

  void release() {
    if (low32_bits) {
      low32_free(low32_bits);
      low32_bits = nullptr;
    }
    real_bits = nullptr;
    capacity = 0;
    active_bytes = 0;
  }
};

} // namespace urn::win32::d3d_common
