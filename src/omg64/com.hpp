#pragma once

// ============================================================================
// omg64/com.hpp — Dual-ABI (PE64 + PE32) COM Vtable & Stream Infrastructure
// ============================================================================
// Place `omg64::ComHeader vt;` as the first member (offset 0) of any C++ COM
// object allocated via `low32_calloc`, implement each method ONCE as a 64-bit
// `URN_MS_ABI` function, and build both the 64-bit and `< 2 GB` 32-bit vtables
// from a single `build_com_vtbl_dual` table!

#include "omg64/marshal.hpp"
#include "omg64/lowmem32.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace urn::omg64 {

union ComHeader {
  const void* const* vt64;
  uint32_t           vt32;
};
static_assert(sizeof(ComHeader) == 8);

struct ComSlotDualSpec {
  void*    slot64;
  uint32_t nargs_dwords;
  uint32_t (*fn32)(const uint32_t*, cpu::Guest32Regs*);
};

template <auto Fn64>
inline ComSlotDualSpec com_slot_dual() {
  constexpr auto s32 = com_slot32<Fn64>();
  return ComSlotDualSpec{
      ::urn::cpu::wrap_com64_slot(Fn64),
      s32.nargs_dwords,
      s32.fn32,
  };
}

// Custom dual-ABI slot when 64-bit and 32-bit struct layouts genuinely differ.
template <auto Fn64>
inline ComSlotDualSpec com_slot_dual_custom(uint32_t nargs32,
                                            uint32_t (*fn32)(const uint32_t*, cpu::Guest32Regs*)) {
  return ComSlotDualSpec{
      ::urn::cpu::wrap_com64_slot(Fn64),
      nargs32,
      fn32,
  };
}

struct ComVtblDual {
  const void* const* vt64 = nullptr;
  uint32_t           vt32 = 0;

  void bind(ComHeader* hdr, bool is_32bit) const {
    hdr->vt64 = nullptr;
    if (is_32bit) {
      hdr->vt32 = vt32;
    } else {
      hdr->vt64 = vt64;
    }
  }
};

// Builds paired 64-bit and `< 2 GB` 32-bit COM vtables from one slot list.
// Unspecified slots return `default_hr` (default 0 = S_OK) on 64-bit and resolve
// to diagnostic soft-stubs on 32-bit.
ComVtblDual build_com_vtbl_dual(const char* dll, const char* iface, int num_slots,
                                const std::vector<std::pair<int, ComSlotDualSpec>>& methods,
                                uint32_t default_hr = 0u);

// Reads bytes from a guest or host IStream* (either 32-bit or 64-bit depending on
// `Runtime::instance().is_32bit_process()`). If `seek_start` is true, seeks to 0 first.
bool read_com_istream(void* istream, std::vector<uint8_t>& out,
                      size_t max_bytes = 0, bool seek_start = true);

} // namespace urn::omg64
