#include "ashes/gpu/gdiplus_internal.hpp"
#include "runtime/runtime.hpp"

#include <cstdlib>

namespace urn::win32 {

namespace {

URN_MS_ABI uint32_t gp64_GdiplusStartup(uintptr_t* token, const void*, void*) {
  if (token) *token = 0x6D1B0001ULL;
  return gp::kGdipOk;
}
URN_MS_ABI void gp64_GdiplusShutdown(uintptr_t) {}
URN_MS_ABI void* gp64_GdipAlloc(size_t n) { return std::calloc(1, n ? n : 1); }
URN_MS_ABI void  gp64_GdipFree(void* p) { std::free(p); }

} // namespace

void register_gdiplus_apis(Runtime& rt) {
  rt.register_api("gdiplus.dll", "GdiplusStartup",  &gp64_GdiplusStartup);
  rt.register_api("gdiplus.dll", "GdiplusShutdown", &gp64_GdiplusShutdown);
  rt.register_api("gdiplus.dll", "GdipAlloc",       &gp64_GdipAlloc);
  rt.register_api("gdiplus.dll", "GdipFree",        &gp64_GdipFree);
}

} // namespace urn::win32
