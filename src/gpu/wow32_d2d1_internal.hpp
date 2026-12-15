#pragma once

#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace urn::win32::d2d32 {

inline float bits_to_f32(uint32_t b) {
  float v = 0.0f;
  std::memcpy(&v, &b, 4);
  return v;
}

struct RectF32    { float left, top, right, bottom; };
struct ColorF32   { float r, g, b, a; };
struct Matrix3x2F { float m11, m12, m21, m22, dx, dy; };

struct ComBase32 {
  uint32_t vtbl32;
  std::atomic<uint32_t> refs;
};

struct Tex2D32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  int32_t width = 1280;
  int32_t height = 720;
  int32_t pitch = 1280 * 4;
  uint8_t* bits = nullptr;
  bool is_backbuffer = false;
  SDL_Texture* sdl_tex[2] = {nullptr, nullptr};
  uint8_t tex_idx = 0;
  bool dirty[2] = {true, true};
  int32_t dirty_x0[2] = {0, 0}, dirty_y0[2] = {0, 0}, dirty_x1[2] = {0, 0}, dirty_y1[2] = {0, 0};

  void mark_dirty_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    x0 = std::max(0, x0); y0 = std::max(0, y0);
    x1 = std::min(width, x1); y1 = std::min(height, y1);
    if (x1 <= x0 || y1 <= y0) return;
    for (int i = 0; i < 2; ++i) {
      if (!dirty[i] || dirty_x1[i] <= dirty_x0[i] || dirty_y1[i] <= dirty_y0[i]) {
        dirty_x0[i] = x0; dirty_y0[i] = y0; dirty_x1[i] = x1; dirty_y1[i] = y1;
      } else {
        dirty_x0[i] = std::min(dirty_x0[i], x0); dirty_y0[i] = std::min(dirty_y0[i], y0);
        dirty_x1[i] = std::max(dirty_x1[i], x1); dirty_y1[i] = std::max(dirty_y1[i], y1);
      }
      dirty[i] = true;
    }
  }
  void mark_dirty_full() {
    for (int i = 0; i < 2; ++i) {
      dirty_x0[i] = 0; dirty_y0[i] = 0; dirty_x1[i] = width; dirty_y1[i] = height;
      dirty[i] = true;
    }
  }
};

struct D2DBitmap32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  Tex2D32* tex = nullptr;
};

struct SwapChain32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  uint32_t hwnd32 = 0;
  int32_t width = 1280;
  int32_t height = 720;
  bool fullscreen = false;
  Tex2D32* backbuffer = nullptr;
  SDL_Renderer* ren = nullptr;
  uint64_t frame_count = 0;
};

struct D3D11Ctx32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct D3D11Dev32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D3D11Ctx32* ctx = nullptr;
};

struct DxgiObj32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D3D11Dev32* dev = nullptr;
};

struct D2DFactory32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct D2DDevice32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
};

struct D2DContext32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D2DBitmap32* target = nullptr;
  Matrix3x2F transform{1, 0, 0, 1, 0, 0};
  std::vector<SDL_Rect> clip_stack;
  bool in_draw = false;
  uint32_t primitive_blend = 0; // 0=SOURCE_OVER, 1=COPY
  uint32_t hwnd32 = 0;
  int32_t width = 0;
  int32_t height = 0;
  uint32_t factory32 = 0;
  uint64_t frame_count = 0;
};

std::mutex&   d2d_mutex();
SDL_Renderer* ensure_sdl_renderer32();
Tex2D32*      create_tex2d32(int32_t w, int32_t h, bool is_bb, const void* init_data = nullptr, int32_t init_pitch = 0);
void          release_tex2d32(Tex2D32* t);

uint32_t com_QI_self(const uint32_t* a, cpu::Guest32Regs*);
uint32_t com_AddRef(const uint32_t* a, cpu::Guest32Regs*);
uint32_t com_ReleaseNoFree(const uint32_t* a, cpu::Guest32Regs*);
uint32_t build_com_vtbl32(const char* dll, const char* iface, int num_slots,
                          const std::vector<std::pair<int, std::pair<uint32_t, Custom32Fn>>>& methods);

void register_wow32_d3d11_dxgi();
void notify_d2d1_factory_created32();
uint32_t create_dxvk_d3d11_device32(const uint32_t* a);
uint32_t create_dxvk_dxgi_factory32(const uint32_t* a);

} // namespace urn::win32::d2d32
