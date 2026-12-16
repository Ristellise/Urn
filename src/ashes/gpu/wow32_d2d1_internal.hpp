#pragma once

#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "ashes/gpu/surface_upload.hpp"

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
  urn::gpu::StreamingSurface2D gpu_surf;

  void mark_dirty_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    gpu_surf.mark_dirty_rect(x0, y0, x1, y1, width, height);
  }
  void mark_dirty_full() {
    gpu_surf.mark_dirty_full(width, height);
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

struct D2DLayerEntry32 {
  bool pushed_clip = false;
  float prev_opacity = 1.0f;
};

struct D2DContext32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  D2DBitmap32* target = nullptr;
  Matrix3x2F transform{1, 0, 0, 1, 0, 0};
  std::vector<SDL_Rect> clip_stack;
  std::vector<D2DLayerEntry32> layer_stack;
  float layer_opacity = 1.0f;
  bool in_draw = false;
  uint32_t primitive_blend = 0; // 0=SOURCE_OVER, 1=COPY, 2=MIN, 3=ADD
  uint32_t unit_mode = 0;       // 0=DIPS, 1=PIXELS
  uint32_t antialias_mode = 0;
  uint32_t text_antialias_mode = 0;
  uint32_t text_rendering_params32 = 0;
  uint64_t tag1 = 0;
  uint64_t tag2 = 0;
  float dpi_x = 96.0f;
  float dpi_y = 96.0f;
  uint32_t hwnd32 = 0;
  int32_t width = 0;
  int32_t height = 0;
  uint32_t factory32 = 0;
  uint32_t device32 = 0;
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
