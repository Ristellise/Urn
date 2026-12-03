#include "win32/win32_types.hpp"
#include "win32/runtime.hpp"
#include "win32/user32_win.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <cstring>
#include <linux/hidraw.h>
#include <sys/ioctl.h>

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// setupapi.dll (2) + hid.dll (13) backed by Linux hidraw ioctl
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL sp_SetupDiEnumDeviceInfo(HANDLE, DWORD, void*) {
  cpu::set_last_error(259 /*ERROR_NO_MORE_ITEMS*/);
  return 0;
}

URN_MS_ABI BOOL sp_SetupDiGetDeviceInterfaceDetailW(HANDLE, void*, void*, DWORD, DWORD* req, void*) {
  if (req) *req = 0;
  cpu::set_last_error(259);
  return 0;
}

struct HIDD_ATTRIBUTES_W {
  ULONG    Size;
  uint16_t VendorID;
  uint16_t ProductID;
  uint16_t VersionNumber;
};

struct HIDP_CAPS_W {
  uint16_t Usage, UsagePage;
  uint16_t InputReportByteLength, OutputReportByteLength, FeatureReportByteLength;
  uint16_t Reserved[17];
  uint16_t NumberLinkCollectionNodes;
  uint16_t NumberInputButtonCaps, NumberInputValueCaps, NumberInputDataIndices;
  uint16_t NumberOutputButtonCaps, NumberOutputValueCaps, NumberOutputDataIndices;
  uint16_t NumberFeatureButtonCaps, NumberFeatureValueCaps, NumberFeatureDataIndices;
};

URN_MS_ABI BOOL hid_GetAttributes(HANDLE h, HIDD_ATTRIBUTES_W* attr) {
  if (!attr) return 0;
  int fd = get_host_fd(h);
  if (fd < 0) return 0;
  struct hidraw_devinfo info{};
  if (::ioctl(fd, HIDIOCGRAWINFO, &info) != 0) return 0;
  attr->Size = sizeof(HIDD_ATTRIBUTES_W);
  attr->VendorID = static_cast<uint16_t>(info.vendor);
  attr->ProductID = static_cast<uint16_t>(info.product);
  attr->VersionNumber = 0x0100;
  return 1;
}

URN_MS_ABI BOOL hid_GetRawString(HANDLE h, void* buf, ULONG bytes) {
  if (!buf || bytes < 2) return 0;
  int fd = get_host_fd(h);
  if (fd < 0) return 0;
  char name[256]{};
  if (::ioctl(fd, HIDIOCGRAWNAME(sizeof(name)), name) < 0) return 0;
  std::u16string w = utf::utf8_to_utf16(name);
  size_t maxc = (bytes / 2) - 1;
  size_t c = std::min<size_t>(w.size(), maxc);
  std::memcpy(buf, w.data(), c * 2);
  static_cast<char16_t*>(buf)[c] = 0;
  return 1;
}

URN_MS_ABI BOOL hid_GetPreparsedData(HANDLE h, void** ppd) {
  if (!ppd) return 0;
  auto* caps = new HIDP_CAPS_W{};
  caps->UsagePage = 0x01; caps->Usage = 0x05; // Generic Desktop / Gamepad
  caps->InputReportByteLength = 64;
  caps->OutputReportByteLength = 64;
  *ppd = caps;
  return 1;
}

URN_MS_ABI BOOL hid_FreePreparsedData(void* ppd) {
  delete static_cast<HIDP_CAPS_W*>(ppd);
  return 1;
}

URN_MS_ABI int32_t hidp_GetCaps(void* ppd, HIDP_CAPS_W* out) {
  if (!ppd || !out) return static_cast<int32_t>(0xC0110001u);
  *out = *static_cast<HIDP_CAPS_W*>(ppd);
  return 0x00110000; // HIDP_STATUS_SUCCESS
}

URN_MS_ABI int32_t hidp_GetButtonCaps(int, void*, uint16_t* len, void*) {
  if (len) *len = 0;
  return 0x00110000;
}
URN_MS_ABI int32_t hidp_GetValueCaps(int, void*, uint16_t* len, void*) {
  if (len) *len = 0;
  return 0x00110000;
}
URN_MS_ABI ULONG hidp_MaxDataListLength(int, void*) { return 0; }
URN_MS_ABI int32_t hidp_GetData(int, void*, ULONG* len, void*, char*, ULONG) {
  if (len) *len = 0;
  return 0x00110000;
}
URN_MS_ABI int32_t hidp_SetUsages(int, uint16_t, uint16_t, uint16_t*, ULONG*, void*, char*, ULONG) {
  return 0x00110000;
}
URN_MS_ABI int32_t hidp_SetUsageValue(int, uint16_t, uint16_t, uint16_t, ULONG, void*, char*, ULONG) {
  return 0x00110000;
}

// ---------------------------------------------------------------------------
// gdi32.dll WGL pixel format (3) + opengl32.dll WGL (6) backed by SDL_GL_*
// ---------------------------------------------------------------------------
thread_local HANDLE g_cur_wgl_dc = nullptr;

URN_MS_ABI int32_t gdi_ChoosePixelFormat(HANDLE, const void*) { return 1; }
URN_MS_ABI BOOL    gdi_SetPixelFormat(HANDLE, int32_t, const void*) { return 1; }
URN_MS_ABI BOOL    gdi_SwapBuffers(HANDLE) {
  if (SDL_Window* w = get_sdl_window_for_hwnd(get_primary_hwnd())) {
    SDL_GL_SwapWindow(w);
    return 1;
  }
  return 0;
}

URN_MS_ABI HANDLE wgl_CreateContext(HANDLE) {
  SDL_Window* w = get_sdl_window_for_hwnd(get_primary_hwnd());
  if (!w) return nullptr;
  return SDL_GL_CreateContext(w);
}

URN_MS_ABI BOOL wgl_DeleteContext(HANDLE hglrc) {
  if (!hglrc) return 0;
  return SDL_GL_DestroyContext(static_cast<SDL_GLContext>(hglrc)) ? 1 : 0;
}

URN_MS_ABI BOOL wgl_MakeCurrent(HANDLE hdc, HANDLE hglrc) {
  SDL_Window* w = get_sdl_window_for_hwnd(get_primary_hwnd());
  if (!w) return 0;
  g_cur_wgl_dc = hglrc ? hdc : nullptr;
  return SDL_GL_MakeCurrent(w, static_cast<SDL_GLContext>(hglrc)) ? 1 : 0;
}

URN_MS_ABI HANDLE wgl_GetCurrentContext() { return SDL_GL_GetCurrentContext(); }
URN_MS_ABI HANDLE wgl_GetCurrentDC() { return g_cur_wgl_dc; }
URN_MS_ABI void*  wgl_GetProcAddress(LPCSTR name) {
  return name ? reinterpret_cast<void*>(SDL_GL_GetProcAddress(name)) : nullptr;
}

} // namespace

void register_hid_wgl(Runtime& rt) {
  rt.register_api("setupapi.dll", "SetupDiEnumDeviceInfo",            reinterpret_cast<void*>(&sp_SetupDiEnumDeviceInfo));
  rt.register_api("setupapi.dll", "SetupDiGetDeviceInterfaceDetailW", reinterpret_cast<void*>(&sp_SetupDiGetDeviceInterfaceDetailW));
  rt.register_api("hid.dll",      "HidD_GetAttributes",               reinterpret_cast<void*>(&hid_GetAttributes));
  rt.register_api("hid.dll",      "HidD_GetManufacturerString",       reinterpret_cast<void*>(&hid_GetRawString));
  rt.register_api("hid.dll",      "HidD_GetProductString",            reinterpret_cast<void*>(&hid_GetRawString));
  rt.register_api("hid.dll",      "HidD_GetSerialNumberString",       reinterpret_cast<void*>(&hid_GetRawString));
  rt.register_api("hid.dll",      "HidD_GetPreparsedData",            reinterpret_cast<void*>(&hid_GetPreparsedData));
  rt.register_api("hid.dll",      "HidD_FreePreparsedData",           reinterpret_cast<void*>(&hid_FreePreparsedData));
  rt.register_api("hid.dll",      "HidP_GetCaps",                     reinterpret_cast<void*>(&hidp_GetCaps));
  rt.register_api("hid.dll",      "HidP_GetButtonCaps",               reinterpret_cast<void*>(&hidp_GetButtonCaps));
  rt.register_api("hid.dll",      "HidP_GetValueCaps",                reinterpret_cast<void*>(&hidp_GetValueCaps));
  rt.register_api("hid.dll",      "HidP_MaxDataListLength",           reinterpret_cast<void*>(&hidp_MaxDataListLength));
  rt.register_api("hid.dll",      "HidP_GetData",                     reinterpret_cast<void*>(&hidp_GetData));
  rt.register_api("hid.dll",      "HidP_SetUsages",                   reinterpret_cast<void*>(&hidp_SetUsages));
  rt.register_api("hid.dll",      "HidP_SetUsageValue",               reinterpret_cast<void*>(&hidp_SetUsageValue));
  rt.register_api("gdi32.dll",    "ChoosePixelFormat",                reinterpret_cast<void*>(&gdi_ChoosePixelFormat));
  rt.register_api("gdi32.dll",    "SetPixelFormat",                   reinterpret_cast<void*>(&gdi_SetPixelFormat));
  rt.register_api("gdi32.dll",    "SwapBuffers",                      reinterpret_cast<void*>(&gdi_SwapBuffers));
  rt.register_api("opengl32.dll", "wglCreateContext",                 reinterpret_cast<void*>(&wgl_CreateContext));
  rt.register_api("opengl32.dll", "wglDeleteContext",                 reinterpret_cast<void*>(&wgl_DeleteContext));
  rt.register_api("opengl32.dll", "wglMakeCurrent",                   reinterpret_cast<void*>(&wgl_MakeCurrent));
  rt.register_api("opengl32.dll", "wglGetCurrentContext",             reinterpret_cast<void*>(&wgl_GetCurrentContext));
  rt.register_api("opengl32.dll", "wglGetCurrentDC",                  reinterpret_cast<void*>(&wgl_GetCurrentDC));
  rt.register_api("opengl32.dll", "wglGetProcAddress",                reinterpret_cast<void*>(&wgl_GetProcAddress));
}

} // namespace urn::win32
