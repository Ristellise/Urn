#pragma once

#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/perf_stats.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <utility>

namespace urn::cpu {

// Snapshot of Microsoft x64 ABI argument registers + stack arg base (RSP + 40)
// passed by FexArm64Backend into compile-time generated C++20 host marshalers.
struct Win64CallFrame {
  uint64_t gpr[4]{};       // RCX, RDX, R8, R9
  uint64_t xmm[4]{};       // low 64 bits of XMM0..XMM3
  const uint64_t* stack{}; // RSP + 40 (5th+ arguments, 8 bytes each)
};

struct Win64CallRet {
  uint64_t rax = 0;
  uint64_t xmm0 = 0;
  bool returns_float = false;
};

using Win64MarshalFn = void (*)(void* host_fn, const Win64CallFrame& in, Win64CallRet& out);

namespace detail {

template <size_t Idx, bool IsFloat>
inline uint64_t load_win64_slot(const Win64CallFrame& f) {
  if constexpr (Idx < 4) {
    return IsFloat ? f.xmm[Idx] : f.gpr[Idx];
  } else {
    return f.stack[Idx - 4];
  }
}

template <typename T, size_t Idx>
inline T extract_win64_arg(const Win64CallFrame& f) {
  if constexpr (sizeof(T) > 8) {
    // In Microsoft x64 ABI, structs > 8 bytes passed by value arrive as a pointer in the slot!
    uint64_t ptr = load_win64_slot<Idx, false>(f);
    return *reinterpret_cast<const T*>(static_cast<uintptr_t>(ptr));
  } else if constexpr (std::is_same_v<std::decay_t<T>, float>) {
    uint32_t b32 = static_cast<uint32_t>(load_win64_slot<Idx, true>(f));
    float v = 0.0f;
    std::memcpy(&v, &b32, sizeof(v));
    return v;
  } else if constexpr (std::is_same_v<std::decay_t<T>, double>) {
    uint64_t bits = load_win64_slot<Idx, true>(f);
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  } else if constexpr (std::is_pointer_v<T>) {
    return reinterpret_cast<T>(static_cast<uintptr_t>(load_win64_slot<Idx, false>(f)));
  } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
    return static_cast<T>(load_win64_slot<Idx, false>(f));
  } else {
    uint64_t raw = load_win64_slot<Idx, false>(f);
    T v{};
    std::memcpy(&v, &raw, sizeof(T));
    return v;
  }
}

template <typename Ret, typename FnPtr, typename... Args, size_t... I>
inline void invoke_win64_impl(void* host_fn,
                              const Win64CallFrame& in,
                              Win64CallRet& out,
                              std::index_sequence<I...>) {
  auto fn = reinterpret_cast<FnPtr>(host_fn);
  if constexpr (std::is_void_v<Ret>) {
    fn(extract_win64_arg<Args, I>(in)...);
  } else if constexpr (std::is_same_v<std::decay_t<Ret>, float>) {
    float r = fn(extract_win64_arg<Args, I>(in)...);
    uint32_t b32 = 0;
    std::memcpy(&b32, &r, sizeof(b32));
    out.xmm0 = b32;
    out.returns_float = true;
  } else if constexpr (std::is_same_v<std::decay_t<Ret>, double>) {
    double r = fn(extract_win64_arg<Args, I>(in)...);
    std::memcpy(&out.xmm0, &r, sizeof(r));
    out.returns_float = true;
  } else if constexpr (std::is_pointer_v<Ret>) {
    out.rax = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn(extract_win64_arg<Args, I>(in)...)));
  } else if constexpr (std::is_integral_v<Ret> || std::is_enum_v<Ret>) {
    out.rax = static_cast<uint64_t>(fn(extract_win64_arg<Args, I>(in)...));
  } else {
    static_assert(sizeof(Ret) <= 8, "Win64 direct marshaler expects <= 8-byte return value");
    Ret r = fn(extract_win64_arg<Args, I>(in)...);
    std::memcpy(&out.rax, &r, sizeof(Ret));
  }
}

} // namespace detail

// Zero-libffi compile-time Win64->Native host marshaler generated automatically for typed register_api() calls.
template <typename FnPtr, typename Ret, typename... Args>
inline void win64_marshal_trampoline(void* host_fn, const Win64CallFrame& in, Win64CallRet& out) {
  detail::invoke_win64_impl<Ret, FnPtr, Args...>(host_fn, in, out, std::index_sequence_for<Args...>{});
}

// Pluggable CPU execution backend isolating all host-arch specifics inside src/cpu/:
//  - NativeX86_64Backend (Linux x86_64): runs PE64/PE32 directly on host silicon.
//  - FexArm64Backend (Android arm64-v8a / Linux aarch64): runs PE64/PE32 under FEX-Core JIT
//    while executing 100% of Win32/COM/DXVK/SDL3/FFmpeg/Cairo natively on ARM64.
class ExecutionBackend {
public:
  virtual ~ExecutionBackend() = default;

  virtual const char* name() const = 0;
  virtual bool is_emulated() const = 0;

  // One-time process initialization before loading PE images.
  virtual void init_process(bool is_32bit, uint64_t image_base) = 0;

  // Per-thread TEB/context setup and teardown.
  virtual Win64TEB* init_thread_teb64() = 0;
  virtual Win32TEB* init_thread_teb32() = 0;
  virtual void cleanup_thread_teb32() = 0;
  virtual void cleanup_thread() {}

  // Host -> Guest invocation (WinMain, DllMain, TLS callbacks, WndProc, ThreadProc, Enum* callbacks).
  virtual uint64_t call_guest64(uint64_t entry_va,
                                uint64_t a0 = 0,
                                uint64_t a1 = 0,
                                uint64_t a2 = 0,
                                uint64_t a3 = 0,
                                uint64_t a4 = 0,
                                uint64_t a5 = 0) = 0;

  virtual uint32_t call_guest32(uint32_t entry_va,
                                const uint32_t* args,
                                int nargs,
                                bool is_cdecl = false,
                                uint32_t* out_edx = nullptr) = 0;

  // Guest -> Host IAT/COM thunk allocation.
  // On native x86_64, returns `host_fn` directly (already ms_abi).
  // On ARM64/FEX, emits an 11-byte x86_64 trampoline invoking `marshaler(host_fn, frame, ret)`.
  // Set `needs_seh = false` for leaf host/COM functions that never invoke guest callbacks or
  // `restore_guest64_seh_context()` to skip per-call `setjmp` overhead on emulated backends.
  virtual void* alloc_host64_thunk(void* host_fn,
                                   Win64MarshalFn marshaler,
                                   bool needs_seh = true,
                                   const char* dll_tag = nullptr,
                                   const char* fn_tag = nullptr) = 0;

  // Allocates a < 2 GB x86_32 guest->host trampoline invoking `wow32_thunk_dispatch(thunk_id, regs)`.
  virtual uint32_t alloc_host32_thunk(uint32_t thunk_id) = 0;

  // Notifies JIT code cache (FEX-Core) whenever executable guest memory is written or re-protected.
  virtual void flush_code_range(uintptr_t addr, size_t len) = 0;

  // Notifies backend when Mono JIT (`mono-2.0-bdwgc.dll` / `mono.dll`) is loaded so SMC/ringbuffer
  // protections can be enabled.
  virtual void notify_mono_loaded() {}

  // Marks a 32-bit guest->host thunk VA as `RaiseException` so emulated backends only arm
  // `setjmp` O(1) stack reclamation around `RaiseException` (zero cost on normal Win32 calls).
  virtual void register_raise32_thunk_va(uint32_t /*thunk_va*/) {}

  // Returns the 64 KB-aligned < 2 GB 32-bit thunk arena (`kernel32.dll` synthetic PE32 image).
  virtual uint8_t* host32_arena_base() { return nullptr; }
  virtual size_t   host32_arena_size() { return 0; }

  // Intercepts internal JIT runtime signals (FEX SIGBUS unaligned atomics, JITGuardPage expansion,
  // CallRetStack guard-page rebalance) before crash reporting treats them as fatal guest faults.
  virtual bool try_handle_signal(int /*sig*/, void* /*siginfo_raw*/, void* /*uctx_raw*/) { return false; }

  // Reconstructs live Win64 guest CPU context (1232-byte CONTEXT) inside an async signal handler
  // (used by BoehmGC SIGRTMIN+5 SuspendThread/GetThreadContext and ARM64 crash reports).
  virtual bool capture_signal_context(void* /*uctx_raw*/, void* /*win64_ctx_out*/) { return false; }

  // Translates a faulting host PC back to the corresponding guest x86/x86_64 RIP (when emulated).
  virtual uint64_t restore_guest_rip(uint64_t host_pc) { return host_pc; }

  // Captures / restores full Win64 guest CPU register context for SEH RaiseException / RtlUnwindEx / RtlRestoreContext.
  // `ctx_bytes` points to a 1232-byte FullWin64Context (Windows CONTEXT struct).
  virtual bool capture_guest64_seh_context(void* /*ctx_bytes*/) { return false; }
  [[noreturn]] virtual void restore_guest64_seh_context(const void* /*ctx_bytes*/) { std::abort(); }
};

// Returns the active CPU execution backend singleton (NativeX86_64Backend on x86_64, FexArm64Backend on arm64).
ExecutionBackend& backend();

// Convenience wrapper for manual 64-bit COM vtable slots:
//  - On x86_64: zero-overhead direct pointer (already URN_MS_ABI).
//  - On ARM64/FEX: allocates an 11-byte x86_64 guest->host thunk with compile-time marshaling!
template <typename Ret, typename... Args>
inline void* wrap_com64_slot(Ret (*fn)(Args...), const char* dll_tag = nullptr, const char* fn_tag = nullptr) {
  using FnPtr = Ret (*)(Args...);
  return backend().alloc_host64_thunk(
      reinterpret_cast<void*>(fn),
      &win64_marshal_trampoline<FnPtr, Ret, Args...>,
      /*needs_seh=*/false,
      dll_tag,
      fn_tag);
}
#if defined(URN_HOST_X86_64)
template <typename Ret, typename... Args>
inline void* wrap_com64_slot(Ret (__attribute__((ms_abi)) *fn)(Args...), const char* dll_tag = nullptr, const char* fn_tag = nullptr) {
  if (dll_tag && fn_tag && perf::is_deep_profile_enabled()) {
    return backend().alloc_host64_thunk(reinterpret_cast<void*>(fn), nullptr, false, dll_tag, fn_tag);
  }
  return reinterpret_cast<void*>(fn);
}
#endif

} // namespace urn::cpu
