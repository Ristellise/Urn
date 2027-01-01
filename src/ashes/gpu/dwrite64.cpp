#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cstdint>

// Minimal PE64 DirectWrite factory for guests that probe dwrite.dll for system
// font fallback. DWriteCreateFactory returns a valid COM factory object whose
// methods beyond IUnknown return E_NOTIMPL so the guest cleanly falls back to
// its bundled / GDI / FreeType font stack.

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

URN_MS_ABI ULONG dw_addref(DWFactory64* self) {
  return self->refs.fetch_add(1) + 1;
}

URN_MS_ABI ULONG dw_release(DWFactory64* self) {
  return self->refs.fetch_sub(1) - 1;
}

URN_MS_ABI int32_t dw_notimpl(DWFactory64*, void*, void*, void*, void*, void*, void*, void*, void*, void*) {
  return kENotImpl;
}

const void* const* get_vtbl_dw_factory64() {
#if defined(URN_HOST_X86_64)
  static const void* const k[] = {
    reinterpret_cast<const void*>(&dw_qi),
    reinterpret_cast<const void*>(&dw_addref),
    reinterpret_cast<const void*>(&dw_release),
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
