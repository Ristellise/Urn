#pragma once

// ============================================================================
// omg64 — Urn Automatic 64-bit <-> 32-bit ABI Compatibility Layer
// ============================================================================
// Write every Windows API or COM method ONCE as a 64-bit `URN_MS_ABI` C++20
// host function, and omg64 generates its 32-bit x86 `__stdcall` or `__cdecl`
// thunk at compile time:
//   - 1-dword integers, enums, HANDLEs, pointers T*
//   - 2-dword 64-bit integers (int64_t / uint64_t)
//   - IEEE-754 float (1 dword) & double (2 dwords)
//   - Mutable T** out-parameters (reads initial 32-bit slot, writes back <2 GB ptr)
//   - 64-bit integer returns (populates EDX:EAX)
//   - `const char*` host returns >= 2 GB (auto-interned into `<2 GB` lowmem32)
//   - >10 arguments (bypasses the 10-arg fast forwarder automatically)

#include "cpu/exec_backend.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace urn::cpu { struct Guest32Regs; }

namespace urn::win32 {

// Implemented in src/omg64/bridge.cpp
void reg32_fwd_from_both(std::string_view dll, std::string_view fn, uint32_t nargs, bool ret64);
void reg32_custom_from_both(std::string_view dll, std::string_view fn, uint32_t nargs,
                            uint32_t (*impl)(const uint32_t*, cpu::Guest32Regs*));
void set_guest32_edx(cpu::Guest32Regs* regs, uint32_t hi);
uint32_t intern_low32_cstr(const char* s);

} // namespace urn::win32

namespace urn::omg64 {

enum class CallConv32 : uint8_t {
  Stdcall = 0, // Win32 / COM: callee pops `total_dwords * 4`
  Cdecl   = 1, // C / Steamworks / CRT: caller pops (`pop_bytes = 0`)
};

// Compile-time safety check for zero-overhead 1-dword stdcall -> ms_abi forwarding.
template <typename T>
struct IsSafeFwd32Arg {
  using U = std::remove_cv_t<T>;
  static constexpr bool value =
      ((std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) <= 4) ||
      (std::is_pointer_v<U> && !std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<U>>>);
};

// Compile-time return-type trait for 32-bit x86 ABI.
template <typename R>
struct IsSafeFwd32Ret {
  using U = std::remove_cv_t<R>;
  static constexpr bool value =
      ((std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) <= 8) ||
      std::is_pointer_v<U>;
  static constexpr bool ret64 =
      (std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) == 8;
};

template <>
struct IsSafeFwd32Ret<void> {
  static constexpr bool value = true;
  static constexpr bool ret64 = false;
};

// Compile-time auto-marshaling traits for every supported 32-bit parameter type.
template <typename T>
struct AutoArg32 {
  using U = std::remove_cv_t<T>;
  static constexpr bool is_int32 = (std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) <= 4;
  static constexpr bool is_int64 = (std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) == 8;
  static constexpr bool is_float = std::is_same_v<U, float>;
  static constexpr bool is_double = std::is_same_v<U, double>;
  static constexpr bool is_ptr1 =
      std::is_pointer_v<U> && !std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<U>>>;
  static constexpr bool is_ptr2_out =
      std::is_pointer_v<U> &&
      std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<U>>> &&
      !std::is_const_v<std::remove_pointer_t<U>> &&
      !std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<std::remove_pointer_t<U>>>>;

  static constexpr bool supported = is_int32 || is_int64 || is_float || is_double || is_ptr1 || is_ptr2_out;
  static constexpr bool needs_thunk = is_int64 || is_float || is_double || is_ptr2_out;
  static constexpr uint32_t slots = (is_double || is_int64) ? 2u : 1u;
};

template <typename T>
struct AutoArgHolder32 {
  using Trait = AutoArg32<T>;
  using U = std::remove_cv_t<T>;
  using StorageT = std::conditional_t<Trait::is_ptr2_out, std::remove_pointer_t<U>, U>;

  StorageT val{};
  uint32_t* guest_slot = nullptr;

  explicit AutoArgHolder32(const uint32_t* a) {
    if constexpr (Trait::is_int32) {
      val = static_cast<U>(a[0]);
    } else if constexpr (Trait::is_int64) {
      uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
      val = static_cast<U>(bits);
    } else if constexpr (Trait::is_ptr1) {
      val = reinterpret_cast<U>(static_cast<uintptr_t>(a[0]));
    } else if constexpr (Trait::is_float) {
      val = std::bit_cast<float>(a[0]);
    } else if constexpr (Trait::is_double) {
      uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
      val = std::bit_cast<double>(bits);
    } else if constexpr (Trait::is_ptr2_out) {
      if (a[0] != 0) {
        guest_slot = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(a[0]));
        val = reinterpret_cast<StorageT>(static_cast<uintptr_t>(*guest_slot));
      }
    }
  }

  T get() {
    if constexpr (Trait::is_ptr2_out) {
      return guest_slot ? &val : nullptr;
    } else {
      return val;
    }
  }

  void write_back() const {
    if constexpr (Trait::is_ptr2_out) {
      if (guest_slot) {
        *guest_slot = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(val));
      }
    }
  }
};

template <typename... Args>
constexpr std::array<uint32_t, sizeof...(Args) + 1> compute_arg_offsets32() {
  std::array<uint32_t, sizeof...(Args) + 1> off{};
  uint32_t cur = 0;
  size_t i = 0;
  ((off[i++] = cur, cur += AutoArg32<Args>::slots), ...);
  off[sizeof...(Args)] = cur;
  return off;
}

template <auto Fn64, typename Ret, typename... Args, size_t... Is>
uint32_t invoke_auto32_impl(const uint32_t* a, cpu::Guest32Regs* regs,
                            Ret (URN_MS_ABI *)(Args...), std::index_sequence<Is...>) {
  constexpr auto kOff = compute_arg_offsets32<Args...>();
  std::tuple<AutoArgHolder32<Args>...> holders{AutoArgHolder32<Args>(a + kOff[Is])...};
  if constexpr (std::is_void_v<Ret>) {
    Fn64(std::get<Is>(holders).get()...);
    (std::get<Is>(holders).write_back(), ...);
    return 0u;
  } else {
    Ret r = Fn64(std::get<Is>(holders).get()...);
    (std::get<Is>(holders).write_back(), ...);
    if constexpr (std::is_same_v<std::remove_cv_t<Ret>, const char*> ||
                  std::is_same_v<std::remove_cv_t<Ret>, const unsigned char*>) {
      uintptr_t p = reinterpret_cast<uintptr_t>(r);
      return (p >= 0x80000000ULL)
          ? win32::intern_low32_cstr(reinterpret_cast<const char*>(r))
          : static_cast<uint32_t>(p);
    } else if constexpr (std::is_pointer_v<std::remove_cv_t<Ret>>) {
      return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(r));
    } else if constexpr (sizeof(Ret) == 8) {
      uint64_t u = static_cast<uint64_t>(r);
      win32::set_guest32_edx(regs, static_cast<uint32_t>(u >> 32));
      return static_cast<uint32_t>(u & 0xFFFFFFFFu);
    } else {
      return static_cast<uint32_t>(r);
    }
  }
}

template <auto Fn64, typename Ret, typename... Args>
uint32_t auto_thunk32_entry(const uint32_t* a, cpu::Guest32Regs* regs) {
  return invoke_auto32_impl<Fn64>(a, regs, Fn64, std::index_sequence_for<Args...>{});
}

// Helper descriptor for building 32-bit COM vtable slots directly from 64-bit URN_MS_ABI functions!
struct ComSlot32Spec {
  uint32_t nargs_dwords;
  uint32_t (*fn32)(const uint32_t*, cpu::Guest32Regs*);
};

template <auto Fn64, typename Ret, typename... Args>
constexpr ComSlot32Spec make_com_slot32_impl(Ret (URN_MS_ABI *)(Args...)) {
  static_assert((AutoArg32<Args>::supported && ...), "omg64::com_slot32: unsupported arg type");
  static_assert(IsSafeFwd32Ret<Ret>::value, "omg64::com_slot32: unsupported return type");
  constexpr auto kOff = compute_arg_offsets32<Args...>();
  return ComSlot32Spec{kOff[sizeof...(Args)], &auto_thunk32_entry<Fn64, Ret, Args...>};
}

template <auto Fn64>
constexpr ComSlot32Spec com_slot32() {
  return make_com_slot32_impl<Fn64>(Fn64);
}

} // namespace urn::omg64
