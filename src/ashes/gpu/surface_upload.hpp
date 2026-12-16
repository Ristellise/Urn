#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#elif defined(__SSSE3__)
#include <tmmintrin.h>
#endif

namespace urn::gpu {

// Fast SIMD BGRA8 -> RGBA8 row swizzle (preserves alpha channel).
inline void swizzle_bgra_to_rgba_row(const uint8_t* src, uint8_t* dst, int32_t pixels) {
  int32_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
  for (; x + 16 <= pixels; x += 16) {
    uint8x16x4_t v = vld4q_u8(src + x * 4);
    uint8x16_t tmp = v.val[0];
    v.val[0] = v.val[2];
    v.val[2] = tmp;
    vst4q_u8(dst + x * 4, v);
  }
#elif defined(__SSSE3__)
  const __m128i shuf = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  for (; x + 8 <= pixels; x += 8) {
    __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4));
    __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (x + 4) * 4));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 4), _mm_shuffle_epi8(a, shuf));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (x + 4) * 4), _mm_shuffle_epi8(b, shuf));
  }
  for (; x + 4 <= pixels; x += 4) {
    __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 4), _mm_shuffle_epi8(a, shuf));
  }
#endif
  for (; x < pixels; ++x) {
    const uint8_t* s = src + x * 4;
    uint8_t* d = dst + x * 4;
    d[0] = s[2];
    d[1] = s[1];
    d[2] = s[0];
    d[3] = s[3];
  }
}

// Fast SIMD BGRX8 -> RGBA8 row swizzle (forces opaque alpha = 0xFF).
inline void swizzle_bgrx_to_rgba_row(const uint8_t* src, uint8_t* dst, int32_t pixels) {
  int32_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
  const uint8x16_t ff = vdupq_n_u8(0xFFu);
  for (; x + 16 <= pixels; x += 16) {
    uint8x16x4_t v = vld4q_u8(src + x * 4);
    uint8x16_t tmp = v.val[0];
    v.val[0] = v.val[2];
    v.val[2] = tmp;
    v.val[3] = ff;
    vst4q_u8(dst + x * 4, v);
  }
#elif defined(__SSSE3__)
  const __m128i shuf = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  const __m128i alpha_ff = _mm_set1_epi32(static_cast<int>(0xFF000000u));
  for (; x + 8 <= pixels; x += 8) {
    __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4));
    __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (x + 4) * 4));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 4),
                     _mm_or_si128(_mm_shuffle_epi8(a, shuf), alpha_ff));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (x + 4) * 4),
                     _mm_or_si128(_mm_shuffle_epi8(b, shuf), alpha_ff));
  }
  for (; x + 4 <= pixels; x += 4) {
    __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x * 4),
                     _mm_or_si128(_mm_shuffle_epi8(a, shuf), alpha_ff));
  }
#endif
  for (; x < pixels; ++x) {
    const uint8_t* s = src + x * 4;
    uint8_t* d = dst + x * 4;
    d[0] = s[2];
    d[1] = s[1];
    d[2] = s[0];
    d[3] = 0xFFu;
  }
}

// Shared double-buffered 2D streaming texture uploader for D2D1, GDI, and DirectDraw7.
// - Uses native GL_RGBA8 (ABGR8888) + SIMD BGRA->RGBA swizzle on Android GLES to avoid
//   slow Adreno/Mali GL_BGRA driver CPU conversion.
// - Uses zero-copy ARGB8888/XRGB8888 on desktop OpenGL/Vulkan.
// - Ping-pongs between 2 GPU textures on large (>=25% area) updates to avoid in-flight GPU
//   pipeline stalls, while keeping tiny dirty-rect updates hot on the active slot.
struct StreamingSurface2D {
  SDL_Renderer* ren = nullptr;
  SDL_Texture*  tex[2]{};
  int32_t       w = 0;
  int32_t       h = 0;
  uint8_t       idx = 0;
  bool          opaque_xrgb = false;
  SDL_BlendMode blend_mode = SDL_BLENDMODE_NONE;
  bool          dirty[2]{};
  int32_t       dx0[2]{}, dy0[2]{}, dx1[2]{}, dy1[2]{};

  void destroy() {
    for (int i = 0; i < 2; ++i) {
      if (tex[i]) { SDL_DestroyTexture(tex[i]); tex[i] = nullptr; }
      dirty[i] = false;
      dx0[i] = dy0[i] = dx1[i] = dy1[i] = 0;
    }
    ren = nullptr;
    w = h = 0;
    idx = 0;
  }

  void mark_dirty_full(int32_t full_w, int32_t full_h) {
    for (int i = 0; i < 2; ++i) {
      dirty[i] = true;
      dx0[i] = 0; dy0[i] = 0;
      dx1[i] = full_w; dy1[i] = full_h;
    }
  }

  void mark_dirty_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t full_w, int32_t full_h) {
    x0 = std::clamp(x0, 0, full_w);
    y0 = std::clamp(y0, 0, full_h);
    x1 = std::clamp(x1, 0, full_w);
    y1 = std::clamp(y1, 0, full_h);
    if (x1 <= x0 || y1 <= y0) return;
    for (int i = 0; i < 2; ++i) {
      if (!dirty[i]) {
        dx0[i] = x0; dy0[i] = y0; dx1[i] = x1; dy1[i] = y1;
        dirty[i] = true;
      } else {
        dx0[i] = std::min(dx0[i], x0);
        dy0[i] = std::min(dy0[i], y0);
        dx1[i] = std::max(dx1[i], x1);
        dy1[i] = std::max(dy1[i], y1);
      }
    }
  }

  SDL_Texture* upload(SDL_Renderer* r, int32_t width, int32_t height,
                      const uint8_t* bgra_bits, int32_t pitch,
                      SDL_BlendMode blend, bool opaque) {
    if (!r || !bgra_bits || width <= 0 || height <= 0) return nullptr;
    if (ren != r || w != width || h != height || opaque_xrgb != opaque || blend_mode != blend) {
      destroy();
      ren = r; w = width; h = height;
      opaque_xrgb = opaque; blend_mode = blend;
      mark_dirty_full(width, height);
    }

    int slot = idx;
    if (dirty[slot] && tex[slot]) {
      int64_t dirty_area = static_cast<int64_t>(std::max(0, dx1[slot] - dx0[slot])) *
                           static_cast<int64_t>(std::max(0, dy1[slot] - dy0[slot]));
      int64_t full_area = static_cast<int64_t>(w) * static_cast<int64_t>(h);
      if (dirty_area * 4 >= full_area) {
        slot = 1 - slot;
        idx = static_cast<uint8_t>(slot);
      }
    }

    if (!tex[slot]) {
#ifdef __ANDROID__
      const SDL_PixelFormat fmt = SDL_PIXELFORMAT_ABGR8888;
#else
      const SDL_PixelFormat fmt = opaque ? SDL_PIXELFORMAT_XRGB8888 : SDL_PIXELFORMAT_ARGB8888;
#endif
      tex[slot] = SDL_CreateTexture(r, fmt, SDL_TEXTUREACCESS_STREAMING, w, h);
      if (tex[slot]) SDL_SetTextureBlendMode(tex[slot], blend);
      dx0[slot] = 0; dy0[slot] = 0; dx1[slot] = w; dy1[slot] = h;
      dirty[slot] = true;
    }
    SDL_Texture* gtex = tex[slot];
    if (!gtex) return nullptr;

    if (dirty[slot]) {
      bool partial = (dx1[slot] > dx0[slot] && dy1[slot] > dy0[slot] &&
                      (dx0[slot] > 0 || dy0[slot] > 0 || dx1[slot] < w || dy1[slot] < h));
      SDL_Rect ur = partial
          ? SDL_Rect{dx0[slot], dy0[slot], dx1[slot] - dx0[slot], dy1[slot] - dy0[slot]}
          : SDL_Rect{0, 0, w, h};
#ifdef __ANDROID__
      void* locked_px = nullptr;
      int locked_pitch = 0;
      if (SDL_LockTexture(gtex, partial ? &ur : nullptr, &locked_px, &locked_pitch) && locked_px) {
        for (int32_t y = 0; y < ur.h; ++y) {
          const uint8_t* src_row = bgra_bits + static_cast<size_t>(ur.y + y) * pitch +
                                   static_cast<size_t>(ur.x) * 4u;
          uint8_t* dst_row = static_cast<uint8_t*>(locked_px) + static_cast<size_t>(y) * locked_pitch;
          if (opaque) swizzle_bgrx_to_rgba_row(src_row, dst_row, ur.w);
          else        swizzle_bgra_to_rgba_row(src_row, dst_row, ur.w);
        }
        SDL_UnlockTexture(gtex);
      }
#else
      if (partial) {
        const uint8_t* ptr = bgra_bits + static_cast<size_t>(ur.y) * pitch +
                             static_cast<size_t>(ur.x) * 4u;
        SDL_UpdateTexture(gtex, &ur, ptr, pitch);
      } else {
        SDL_UpdateTexture(gtex, nullptr, bgra_bits, pitch);
      }
#endif
      dirty[slot] = false;
      dx0[slot] = dy0[slot] = dx1[slot] = dy1[slot] = 0;
    }
    return gtex;
  }
};

} // namespace urn::gpu
