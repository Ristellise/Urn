#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "wm/wm_core.hpp"

#include <SDL3/SDL.h>

namespace urn::win32 {

namespace {

thread_local HANDLE g_cur_wgl_dc = nullptr;

URN_MS_ABI int32_t gdi_ChoosePixelFormat(HANDLE, const void*) { return 1; }
URN_MS_ABI BOOL    gdi_SetPixelFormat(HANDLE, int32_t, const void*) { return 1; }
URN_MS_ABI BOOL    gdi_SwapBuffers(HANDLE) {
  if (SDL_Window* w = wm::primary_sdl_window()) {
    SDL_GL_SwapWindow(w);
    return 1;
  }
  return 0;
}

URN_MS_ABI HANDLE wgl_CreateContext(HANDLE) {
  SDL_Window* w = wm::primary_sdl_window();
  return w ? SDL_GL_CreateContext(w) : nullptr;
}

URN_MS_ABI BOOL wgl_DeleteContext(HANDLE hglrc) {
  return hglrc ? (SDL_GL_DestroyContext(static_cast<SDL_GLContext>(hglrc)) ? 1 : 0) : 0;
}

URN_MS_ABI BOOL wgl_MakeCurrent(HANDLE hdc, HANDLE hglrc) {
  SDL_Window* w = wm::primary_sdl_window();
  if (!w) return 0;
  g_cur_wgl_dc = hglrc ? hdc : nullptr;
  return SDL_GL_MakeCurrent(w, static_cast<SDL_GLContext>(hglrc)) ? 1 : 0;
}

URN_MS_ABI HANDLE wgl_GetCurrentContext() { return SDL_GL_GetCurrentContext(); }
URN_MS_ABI HANDLE wgl_GetCurrentDC()      { return g_cur_wgl_dc; }
URN_MS_ABI void*  wgl_GetProcAddress(LPCSTR name) {
  return name ? reinterpret_cast<void*>(SDL_GL_GetProcAddress(name)) : nullptr;
}

} // namespace

void register_wgl_opengl(Runtime& rt) {
  rt.register_api("gdi32.dll",    "ChoosePixelFormat",    &gdi_ChoosePixelFormat);
  rt.register_api("gdi32.dll",    "SetPixelFormat",       &gdi_SetPixelFormat);
  rt.register_api("gdi32.dll",    "SwapBuffers",          &gdi_SwapBuffers);
  rt.register_api("opengl32.dll", "wglCreateContext",     &wgl_CreateContext);
  rt.register_api("opengl32.dll", "wglDeleteContext",     &wgl_DeleteContext);
  rt.register_api("opengl32.dll", "wglMakeCurrent",       &wgl_MakeCurrent);
  rt.register_api("opengl32.dll", "wglGetCurrentContext", &wgl_GetCurrentContext);
  rt.register_api("opengl32.dll", "wglGetCurrentDC",      &wgl_GetCurrentDC);
  rt.register_api("opengl32.dll", "wglGetProcAddress",    &wgl_GetProcAddress);
  rt.register_soft_stub("d2d1.dll",    "D2D1CreateFactory", StubBehavior::ReturnZero);
  rt.register_soft_stub("gdiplus.dll", "GdiplusStartup",    StubBehavior::ReturnZero);
}

} // namespace urn::win32
