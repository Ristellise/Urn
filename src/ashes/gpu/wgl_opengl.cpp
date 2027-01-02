#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "omg64/bridge.hpp"
#include "omg64/marshal.hpp"
#include "cpu/exec_backend.hpp"
#include "ashes/wm/wm_core.hpp"
#include "tools/tas_driver.hpp"
#include "common/log.hpp"

#include <SDL3/SDL.h>
#include <cairo/cairo.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

// Implemented in src/ashes/generated/opengl_bridge_gen.cpp
void  register_opengl32_static_exports(Runtime& rt);
void* lookup_opengl_guest_proc(const char* name, bool is_32bit);

namespace {

thread_local HANDLE      g_cur_wgl_dc  = nullptr;
thread_local HANDLE      g_cur_wgl_ctx = nullptr;
thread_local SDL_Window* g_cur_wgl_win = nullptr;
std::mutex               g_wgl_mtx;
SDL_Window*              g_gl_window   = nullptr;
std::atomic<uint64_t>    g_gl_frame_count{0};
uint32_t                 g_next_glrc_id = 1;
std::unordered_map<uint32_t, SDL_GLContext> g_glrc_map;

HANDLE wrap_glrc(SDL_GLContext ctx) {
  if (!ctx) return nullptr;
  std::lock_guard<std::mutex> lk(g_wgl_mtx);
  uint32_t id = 0x006C0000u + (g_next_glrc_id++);
  g_glrc_map[id] = ctx;
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
}

SDL_GLContext unwrap_glrc(HANDLE h) {
  if (!h) return nullptr;
  uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h));
  std::lock_guard<std::mutex> lk(g_wgl_mtx);
  auto it = g_glrc_map.find(id);
  return (it != g_glrc_map.end()) ? it->second : nullptr;
}

constexpr uint32_t kPfdDrawToWindow = 0x00000004u;
constexpr uint32_t kPfdSupportOpengl = 0x00000020u;
constexpr uint32_t kPfdDoubleBuffer = 0x00000001u;

struct PIXELFORMATDESCRIPTOR {
  WORD  nSize;
  WORD  nVersion;
  DWORD dwFlags;
  BYTE  iPixelType;
  BYTE  cColorBits;
  BYTE  cRedBits, cRedShift, cGreenBits, cGreenShift, cBlueBits, cBlueShift;
  BYTE  cAlphaBits, cAlphaShift, cAccumBits, cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits;
  BYTE  cDepthBits;
  BYTE  cStencilBits;
  BYTE  cAuxBuffers;
  BYTE  iLayerType;
  BYTE  bReserved;
  DWORD dwLayerMask, dwVisibleMask, dwDamageMask;
};
static_assert(sizeof(PIXELFORMATDESCRIPTOR) == 40);

SDL_Window* get_or_create_gl_window() {
  std::lock_guard<std::mutex> lk(g_wgl_mtx);
  if (g_gl_window && (SDL_GetWindowFlags(g_gl_window) & SDL_WINDOW_OPENGL) != 0) {
    return g_gl_window;
  }
  SDL_Window* w = wm::ensure_sdl_window_for_gl(wm::primary_hwnd());
  if (!w) {
    // Fallback hidden probe window when Unity creates its bootstrap dummy GL context
    // before the main game window has even been created!
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    w = SDL_CreateWindow("Urn GL", 1280, 720, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
  }
  g_gl_window = w;
  return w;
}

void save_gl_backbuffer_png(SDL_Window* w, const char* path) {
  if (!w || !path) return;
  int pw = 0, ph = 0;
  SDL_GetWindowSizeInPixels(w, &pw, &ph);
  if (pw <= 0 || ph <= 0) return;
  using ReadPixelsFn = void (*)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void*);
  auto fn = reinterpret_cast<ReadPixelsFn>(SDL_GL_GetProcAddress("glReadPixels"));
  if (!fn) return;
  std::vector<uint8_t> rgba(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4u);
  fn(0, 0, pw, ph, 0x1908u /*GL_RGBA*/, 0x1401u /*GL_UNSIGNED_BYTE*/, rgba.data());
  std::vector<uint8_t> bgra(rgba.size());
  for (int y = 0; y < ph; ++y) {
    const uint8_t* src = rgba.data() + static_cast<size_t>(ph - 1 - y) * static_cast<size_t>(pw) * 4u;
    uint8_t*       dst = bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(pw) * 4u;
    for (int x = 0; x < pw; ++x) {
      dst[x * 4 + 0] = src[x * 4 + 2];
      dst[x * 4 + 1] = src[x * 4 + 1];
      dst[x * 4 + 2] = src[x * 4 + 0];
      dst[x * 4 + 3] = 0xFF;
    }
  }
  cairo_surface_t* cs = cairo_image_surface_create_for_data(
      bgra.data(), CAIRO_FORMAT_RGB24, pw, ph, pw * 4);
  if (cs) {
    cairo_surface_write_to_png(cs, path);
    cairo_surface_destroy(cs);
    URN_INFO("capture", "Saved %dx%d OpenGL screenshot -> %s", pw, ph, path);
  }
}

URN_MS_ABI int32_t gdi_ChoosePixelFormat(HANDLE, const void*) { return 1; }
URN_MS_ABI int32_t gdi_GetPixelFormat(HANDLE) { return 1; }
URN_MS_ABI BOOL    gdi_SetPixelFormat(HANDLE, int32_t, const void*) { return 1; }

URN_MS_ABI int32_t gdi_DescribePixelFormat(HANDLE, int32_t iPixelFormat, uint32_t nBytes,
                                           PIXELFORMATDESCRIPTOR* ppfd) {
  if (ppfd && nBytes >= sizeof(PIXELFORMATDESCRIPTOR)) {
    std::memset(ppfd, 0, sizeof(*ppfd));
    ppfd->nSize        = sizeof(PIXELFORMATDESCRIPTOR);
    ppfd->nVersion     = 1;
    ppfd->dwFlags      = kPfdDrawToWindow | kPfdSupportOpengl | kPfdDoubleBuffer;
    ppfd->iPixelType   = 0; // PFD_TYPE_RGBA
    ppfd->cColorBits   = 32;
    ppfd->cRedBits     = 8; ppfd->cRedShift   = 0;
    ppfd->cGreenBits   = 8; ppfd->cGreenShift = 8;
    ppfd->cBlueBits    = 8; ppfd->cBlueShift  = 16;
    ppfd->cAlphaBits   = 8; ppfd->cAlphaShift = 24;
    ppfd->cDepthBits   = 24;
    ppfd->cStencilBits = 8;
  }
  return (iPixelFormat >= 1) ? 1 : 1; // total pixel formats available = 1
}

URN_MS_ABI BOOL gdi_SwapBuffers(HANDLE) {
  SDL_Window* w = g_cur_wgl_win ? g_cur_wgl_win : wm::primary_sdl_window();
  if (!w) w = g_gl_window;
  if (!w) return 0;
  uint64_t f = g_gl_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;
  if (f <= 5 || (f % 60) == 0) {
    URN_INFO("wgl", "SwapBuffers frame #%llu", static_cast<unsigned long long>(f));
  }
  tas::on_frame_presented_sdl(f, [](void* ctx, const char* path) {
    save_gl_backbuffer_png(static_cast<SDL_Window*>(ctx), path);
  }, w);
  SDL_GL_SwapWindow(w);
  return 1;
}

URN_MS_ABI HANDLE wgl_CreateContext(HANDLE) {
  SDL_Window* w = get_or_create_gl_window();
  if (!w) return nullptr;
  SDL_GLContext ctx = SDL_GL_CreateContext(w);
  if (!ctx) {
    URN_WARN("wgl", "wglCreateContext failed: %s", SDL_GetError());
    return nullptr;
  }
  HANDLE h = wrap_glrc(ctx);
  URN_INFO("wgl", "wglCreateContext -> %p (sdl=%p win=%p)", h, static_cast<void*>(ctx), static_cast<void*>(w));
  return h;
}

URN_MS_ABI HANDLE wgl_CreateContextAttribsARB(HANDLE /*hdc*/, HANDLE share_ctx, const int32_t* attribs) {
  int major = 3, minor = 3;
  int profile_mask = 1; // WGL_CONTEXT_CORE_PROFILE_BIT_ARB
  int flags = 0;
  if (attribs) {
    for (int i = 0; attribs[i] != 0; i += 2) {
      int k = attribs[i], v = attribs[i + 1];
      if (k == 0x2091 /*MAJOR*/)        major = v;
      else if (k == 0x2092 /*MINOR*/)   minor = v;
      else if (k == 0x9126 /*PROFILE*/) profile_mask = v;
      else if (k == 0x2094 /*FLAGS*/)   flags = v;
    }
  }
  SDL_Window* w = wm::ensure_sdl_window_for_gl(wm::primary_hwnd());
  if (!w) w = get_or_create_gl_window();
  if (!w) return nullptr;

  SDL_GLContext share_sdl = unwrap_glrc(share_ctx);
#ifdef __ANDROID__
  (void)flags;
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#else
  int sdl_prof = (profile_mask & 2) ? SDL_GL_CONTEXT_PROFILE_COMPATIBILITY : SDL_GL_CONTEXT_PROFILE_CORE;
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, sdl_prof);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
  int sdl_flags = 0;
  if (flags & 1) sdl_flags |= SDL_GL_CONTEXT_DEBUG_FLAG;
  if (flags & 2) sdl_flags |= SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG;
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, sdl_flags);
#endif
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
  SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, share_sdl ? 1 : 0);

  SDL_GLContext prev_ctx = SDL_GL_GetCurrentContext();
  SDL_Window*   prev_win = SDL_GL_GetCurrentWindow();
  if (share_sdl) {
    SDL_GL_MakeCurrent(w, share_sdl);
  }
  SDL_GLContext ctx = SDL_GL_CreateContext(w);
  if (!ctx && major >= 4) {
    // Fallback to OpenGL 4.3 / 3.3 Core if exact requested version isn't advertised
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    ctx = SDL_GL_CreateContext(w);
  }
  if (share_sdl && prev_ctx && prev_win) {
    SDL_GL_MakeCurrent(prev_win, prev_ctx);
  }
  if (!ctx) {
    URN_WARN("wgl", "wglCreateContextAttribsARB(%d.%d) failed: %s", major, minor, SDL_GetError());
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lk(g_wgl_mtx);
    g_gl_window = w;
  }
  HANDLE h = wrap_glrc(ctx);
  URN_INFO("wgl", "wglCreateContextAttribsARB(%d.%d prof=0x%x share=%p) -> %p",
           major, minor, profile_mask, share_ctx, h);
  return h;
}

URN_MS_ABI BOOL wgl_DeleteContext(HANDLE hglrc) {
  if (!hglrc) return 0;
  SDL_GLContext ctx = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_wgl_mtx);
    uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hglrc));
    auto it = g_glrc_map.find(id);
    if (it == g_glrc_map.end()) return 0;
    ctx = it->second;
    g_glrc_map.erase(it);
  }
  if (g_cur_wgl_ctx == hglrc) g_cur_wgl_ctx = nullptr;
  return SDL_GL_DestroyContext(ctx) ? 1 : 0;
}

URN_MS_ABI BOOL wgl_MakeCurrent(HANDLE hdc, HANDLE hglrc) {
  if (!hglrc) {
    g_cur_wgl_dc = nullptr;
    g_cur_wgl_ctx = nullptr;
    g_cur_wgl_win = nullptr;
    SDL_GL_MakeCurrent(nullptr, nullptr);
    return 1;
  }
  SDL_GLContext ctx = unwrap_glrc(hglrc);
  if (!ctx) return 0;
  SDL_Window* w = wm::ensure_sdl_window_for_gl(wm::primary_hwnd());
  if (!w) w = g_gl_window;
  if (!w) return 0;
  if (!SDL_GL_MakeCurrent(w, ctx)) {
    // Try existing GL probe window if primary window was just created/upgraded
    if (g_gl_window && g_gl_window != w && SDL_GL_MakeCurrent(g_gl_window, ctx)) {
      w = g_gl_window;
    } else {
      URN_WARN("wgl", "wglMakeCurrent(%p) failed: %s", hglrc, SDL_GetError());
      return 0;
    }
  }
  g_cur_wgl_dc = hdc;
  g_cur_wgl_ctx = hglrc;
  g_cur_wgl_win = w;
  return 1;
}

URN_MS_ABI HANDLE wgl_GetCurrentContext() { return g_cur_wgl_ctx; }
URN_MS_ABI HANDLE wgl_GetCurrentDC()      { return g_cur_wgl_dc; }
URN_MS_ABI BOOL   wgl_ShareLists(HANDLE, HANDLE) { return 1; }

URN_MS_ABI const char* wgl_GetExtensionsStringARB(HANDLE) {
  return "WGL_ARB_create_context WGL_ARB_create_context_profile WGL_ARB_pixel_format "
         "WGL_ARB_multisample WGL_ARB_framebuffer_sRGB WGL_EXT_swap_control "
         "WGL_EXT_swap_control_tear WGL_EXT_extensions_string";
}
URN_MS_ABI const char* wgl_GetExtensionsStringEXT() {
  return wgl_GetExtensionsStringARB(nullptr);
}

URN_MS_ABI BOOL wgl_ChoosePixelFormatARB(HANDLE, const int32_t*, const float*,
                                         uint32_t max_formats, int32_t* formats, uint32_t* num_formats) {
  if (formats && max_formats >= 1) formats[0] = 1;
  if (num_formats) *num_formats = 1;
  return 1;
}

URN_MS_ABI BOOL wgl_GetPixelFormatAttribivARB(HANDLE, int32_t, int32_t, uint32_t n_attrs,
                                              const int32_t* attrs, int32_t* vals) {
  if (!attrs || !vals) return 0;
  for (uint32_t i = 0; i < n_attrs; ++i) {
    switch (attrs[i]) {
      case 0x2000: vals[i] = 1; break;      // WGL_NUMBER_PIXEL_FORMATS_ARB
      case 0x2001: vals[i] = 1; break;      // WGL_DRAW_TO_WINDOW_ARB
      case 0x2003: vals[i] = 0x2027; break; // WGL_FULL_ACCELERATION_ARB
      case 0x2010: vals[i] = 1; break;      // WGL_SUPPORT_OPENGL_ARB
      case 0x2011: vals[i] = 1; break;      // WGL_DOUBLE_BUFFER_ARB
      case 0x2013: vals[i] = 0x202B; break; // WGL_TYPE_RGBA_ARB
      case 0x2014: vals[i] = 32; break;     // WGL_COLOR_BITS_ARB
      case 0x2015: case 0x2017: case 0x2019: case 0x201B: vals[i] = 8; break; // R/G/B/A bits
      case 0x2022: vals[i] = 24; break;     // WGL_DEPTH_BITS_ARB
      case 0x2023: vals[i] = 8; break;      // WGL_STENCIL_BITS_ARB
      case 0x2041: vals[i] = 0; break;      // WGL_SAMPLE_BUFFERS_ARB
      case 0x2042: vals[i] = 0; break;      // WGL_SAMPLES_ARB
      case 0x20A9: vals[i] = 1; break;      // WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB
      default:     vals[i] = 0; break;
    }
  }
  return 1;
}

URN_MS_ABI BOOL wgl_SwapIntervalEXT(int32_t interval) {
  return SDL_GL_SetSwapInterval(interval) ? 1 : 0;
}
URN_MS_ABI int32_t wgl_GetSwapIntervalEXT() {
  int v = 1;
  SDL_GL_GetSwapInterval(&v);
  return v;
}

URN_MS_ABI void gl_DebugMessageCallback_noop(void*, const void*) {}

template <auto Fn64>
void* wrap_wgl_ext_proc(const char* sym, bool is_32bit) {
  if (!is_32bit) return ::urn::cpu::wrap_com64_slot(Fn64);
  constexpr auto s = ::urn::omg64::com_slot32<Fn64>();
  reg32_custom("__gl_ext__", sym, s.nargs_dwords, s.fn32);
  return resolve_wow32_import("__gl_ext__", sym, 0, false, true);
}

URN_MS_ABI void* wgl_GetProcAddress(LPCSTR name) {
  if (!name || !name[0]) return nullptr;
  bool is_32bit = Runtime::instance().is_32bit_process();
  if (std::strcmp(name, "wglCreateContextAttribsARB") == 0)
    return wrap_wgl_ext_proc<&wgl_CreateContextAttribsARB>(name, is_32bit);
  if (std::strcmp(name, "wglGetExtensionsStringARB") == 0)
    return wrap_wgl_ext_proc<&wgl_GetExtensionsStringARB>(name, is_32bit);
  if (std::strcmp(name, "wglGetExtensionsStringEXT") == 0)
    return wrap_wgl_ext_proc<&wgl_GetExtensionsStringEXT>(name, is_32bit);
  if (std::strcmp(name, "wglChoosePixelFormatARB") == 0)
    return wrap_wgl_ext_proc<&wgl_ChoosePixelFormatARB>(name, is_32bit);
  if (std::strcmp(name, "wglGetPixelFormatAttribivARB") == 0)
    return wrap_wgl_ext_proc<&wgl_GetPixelFormatAttribivARB>(name, is_32bit);
  if (std::strcmp(name, "wglSwapIntervalEXT") == 0)
    return wrap_wgl_ext_proc<&wgl_SwapIntervalEXT>(name, is_32bit);
  if (std::strcmp(name, "wglGetSwapIntervalEXT") == 0)
    return wrap_wgl_ext_proc<&wgl_GetSwapIntervalEXT>(name, is_32bit);
  if (std::strcmp(name, "glDebugMessageCallback") == 0 ||
      std::strcmp(name, "glDebugMessageCallbackARB") == 0 ||
      std::strcmp(name, "glDebugMessageCallbackKHR") == 0)
    return wrap_wgl_ext_proc<&gl_DebugMessageCallback_noop>(name, is_32bit);
  return lookup_opengl_guest_proc(name, is_32bit);
}

} // namespace

void register_wgl_opengl(Runtime& rt) {
  rt.register_api_both("gdi32.dll", "ChoosePixelFormat",   &gdi_ChoosePixelFormat);
  rt.register_api_both("gdi32.dll", "GetPixelFormat",      &gdi_GetPixelFormat);
  rt.register_api_both("gdi32.dll", "DescribePixelFormat", &gdi_DescribePixelFormat);
  rt.register_api_both("gdi32.dll", "SetPixelFormat",      &gdi_SetPixelFormat);
  rt.register_api_both("gdi32.dll", "SwapBuffers",         &gdi_SwapBuffers);
  rt.register_api_both<&wgl_CreateContext>("opengl32.dll",     "wglCreateContext");
  rt.register_api_both<&wgl_DeleteContext>("opengl32.dll",     "wglDeleteContext");
  rt.register_api_both<&wgl_MakeCurrent>("opengl32.dll",       "wglMakeCurrent");
  rt.register_api_both<&wgl_GetCurrentContext>("opengl32.dll", "wglGetCurrentContext");
  rt.register_api_both<&wgl_GetCurrentDC>("opengl32.dll",      "wglGetCurrentDC");
  rt.register_api_both<&wgl_ShareLists>("opengl32.dll",        "wglShareLists");
  rt.register_api_both<&wgl_GetProcAddress>("opengl32.dll",    "wglGetProcAddress");
  register_opengl32_static_exports(rt);
}

} // namespace urn::win32
