#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cstdint>

// Minimal PE64 DirectWrite factory for guests that only probe DWrite for
// font fallback (e.g. Godot's dwrite driver). DWriteCreateFactory succeeds
// with a real COM object; every factory method beyond IUnknown returns
// E_NOTIMPL so the guest disables its DWrite path and falls back to its
// bundled font stack. (PE32 has the full FreeType-backed implementation in
// wow32_dwrite.cpp; this is the 64-bit counterpart's failure surface.)

namespace urn::win32 {
namespace {

constexpr int32_t kENotImpl = static_cast<int32_t>(0x80004001u);
constexpr int32_t kEPointer = static_cast<int32_t>(0x80004003u);

struct DWFactory64 {
  const void* vtbl = nullptr;
  std::atomic<ULONG> refs{1};
};

URN_MS_ABI int32_t dw_qi(DWFactory64* self, const void*, void** ppv) {
  if (!ppv) return kEPointer;
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}

URN_MS_ABI ULONG dw_addref(DWFactory64* self) { return self->refs.fetch_add(1) + 1; }

// Leak-on-zero (mirrors WASAPI COM objects): never free under a guest that
// may still hold the pointer; counts still behave correctly for guests.
URN_MS_ABI ULONG dw_release(DWFactory64* self) { return self->refs.fetch_sub(1) - 1; }

// Generic failing slot: signature intentionally wide; extra args ignored.
URN_MS_ABI int32_t dw_notimpl(DWFactory64*, void*, void*, void*, void*, void*, void*, void*, void*, void*) {
  return kENotImpl;
}

const void* const* get_vtbl_dw_factory64() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
    reinterpret_cast<const void*>(&dw_qi),
    reinterpret_cast<const void*>(&dw_addref),
    reinterpret_cast<const void*>(&dw_release),
    // IDWriteFactory slots 3..23: all fail cleanly (guest falls back).
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl), reinterpret_cast<const void*>(&dw_notimpl),
    reinterpret_cast<const void*>(&dw_notimpl),
  };
  return k;
#else
  static void* const k[] = {
    ::urn::cpu::wrap_com64_slot(&dw_qi),
    ::urn::cpu::wrap_com64_slot(&dw_addref),
    ::urn::cpu::wrap_com64_slot(&dw_release),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl), ::urn::cpu::wrap_com64_slot(&dw_notimpl),
    ::urn::cpu::wrap_com64_slot(&dw_notimpl),
  };
  return k;
#endif
}

URN_MS_ABI int32_t dw_DWriteCreateFactory(uint32_t /*factory_type*/, const void* /*iid*/, void** ppv) {
  if (!ppv) return kEPointer;
  auto* fac = new DWFactory64();
  fac->vtbl = get_vtbl_dw_factory64();
  *ppv = fac;
  URN_INFO("dwrite", "DWriteCreateFactory -> minimal factory %p (methods return E_NOTIMPL)", static_cast<void*>(fac));
  return 0;
}

} // namespace

void register_dwrite64_apis(Runtime& rt) {
  rt.register_api("dwrite.dll", "DWriteCreateFactory", &dw_DWriteCreateFactory);
}

} // namespace urn::win32
