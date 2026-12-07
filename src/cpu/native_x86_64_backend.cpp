#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"

#if defined(URN_HOST_X86_64) && !defined(URN_FORCE_FEX_BACKEND)

namespace urn::cpu {

namespace {

using Guest64Fn6 = uint64_t (__attribute__((ms_abi)) *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

class NativeX86_64Backend final : public ExecutionBackend {
public:
  const char* name() const override { return "native-x86_64"; }
  bool is_emulated() const override { return false; }

  void init_process(bool is_32bit, uint64_t image_base) override {
    init_process_peb(image_base);
    if (is_32bit) {
      init_process_peb32(static_cast<uint32_t>(image_base));
    }
  }

  Win64TEB* init_thread_teb64() override {
    return init_current_thread_teb();
  }

  Win32TEB* init_thread_teb32() override {
    return init_current_thread_teb32();
  }

  void cleanup_thread_teb32() override {
    cleanup_current_thread_teb32();
  }

  uint64_t call_guest64(uint64_t entry_va,
                        uint64_t a0,
                        uint64_t a1,
                        uint64_t a2,
                        uint64_t a3,
                        uint64_t a4,
                        uint64_t a5) override {
    auto fn = reinterpret_cast<Guest64Fn6>(static_cast<uintptr_t>(entry_va));
    return fn(a0, a1, a2, a3, a4, a5);
  }

  uint32_t call_guest32(uint32_t entry_va,
                        const uint32_t* args,
                        int nargs,
                        bool is_cdecl,
                        uint32_t* out_edx) override {
    return urn::cpu::call_guest32(entry_va, args, nargs, is_cdecl, out_edx);
  }

  void* alloc_host64_thunk(void* host_fn, Win64MarshalFn /*marshaler*/) override {
    // On native x86_64, every host Win32/COM function is already compiled with URN_MS_ABI!
    return host_fn;
  }

  uint32_t alloc_host32_thunk(uint32_t thunk_id) override {
    return alloc_win32_thunk_trampoline(thunk_id);
  }
  uint8_t* host32_arena_base() override { return win32_thunk_arena_base(); }
  size_t   host32_arena_size() override { return win32_thunk_arena_size(); }

  void flush_code_range(uintptr_t /*addr*/, size_t /*len*/) override {
    // Native x86_64 has coherent I-cache / D-cache.
  }
};

} // namespace

ExecutionBackend& backend() {
  static NativeX86_64Backend s_backend;
  return s_backend;
}

} // namespace urn::cpu

#endif // defined(URN_HOST_X86_64) && !defined(URN_FORCE_FEX_BACKEND)
