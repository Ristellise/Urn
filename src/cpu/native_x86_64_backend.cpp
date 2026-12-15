#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"

#include <cstring>
#include <mutex>
#include <sys/mman.h>

#if defined(URN_HOST_X86_64) && !defined(URN_FORCE_FEX_BACKEND)

namespace urn::cpu {

namespace {

using Guest64Fn6 = uint64_t (__attribute__((ms_abi)) *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

constexpr size_t kHost64StubArenaSize = 2 * 1024 * 1024; // 2 MB -> ~43,000 hot-patchable Win64 stubs
constexpr size_t kHost64StubStride    = 48;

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

  void* alloc_host64_thunk(void* host_fn,
                           Win64MarshalFn /*marshaler*/,
                           bool /*needs_seh*/ = true,
                           const char* /*dll_tag*/ = nullptr,
                           const char* /*fn_tag*/ = nullptr) override {
    if (!host_fn) return nullptr;
    std::lock_guard<std::mutex> lock(stub_mtx_);
    if (!stub_arena_) {
      void* p = mmap(nullptr, kHost64StubArenaSize,
                     PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (p == MAP_FAILED) return host_fn;
      stub_arena_ = static_cast<uint8_t*>(p);
    }
    if (stub_used_ + kHost64StubStride > kHost64StubArenaSize) return host_fn;
    uint8_t* slot = stub_arena_ + stub_used_;
    stub_used_ += kHost64StubStride;

    // Hot-patchable Win64 API trampoline (8-byte NOP pad before entry + clean 5-byte and
    // 14-byte instruction boundaries so MinHook / Detours x64 / VFS hookers can safely detour):
    //   [entry+0..4]   48 8D 64 24 00        lea rsp, [rsp+0]   (5B — exact E9 rel32 boundary)
    //   [entry+5..9]   48 8D 64 24 00        lea rsp, [rsp+0]   (5B)
    //   [entry+10..13] 0F 1F 40 00           nop dword [rax+0]  (4B — exact 14B FF 25 boundary)
    //   [entry+14..19] FF 25 02 00 00 00     jmp qword [rip+2]
    //   [entry+20..21] 90 90
    //   [entry+22..29] <host_fn:64>
    std::memset(slot, 0x90, 8);
    uint8_t* e = slot + 8;
    e[0]  = 0x48; e[1]  = 0x8D; e[2]  = 0x64; e[3]  = 0x24; e[4]  = 0x00;
    e[5]  = 0x48; e[6]  = 0x8D; e[7]  = 0x64; e[8]  = 0x24; e[9]  = 0x00;
    e[10] = 0x0F; e[11] = 0x1F; e[12] = 0x40; e[13] = 0x00;
    e[14] = 0xFF; e[15] = 0x25; e[16] = 0x02; e[17] = 0x00; e[18] = 0x00; e[19] = 0x00;
    e[20] = 0x90; e[21] = 0x90;
    uint64_t target = reinterpret_cast<uint64_t>(host_fn);
    std::memcpy(e + 22, &target, 8);
    return e;
  }

  uint32_t alloc_host32_thunk(uint32_t thunk_id) override {
    return alloc_win32_thunk_trampoline(thunk_id);
  }
  uint8_t* host32_arena_base() override { return win32_thunk_arena_base(); }
  size_t   host32_arena_size() override { return win32_thunk_arena_size(); }

  void flush_code_range(uintptr_t /*addr*/, size_t /*len*/) override {
    // Native x86_64 has coherent I-cache / D-cache.
  }

private:
  std::mutex stub_mtx_;
  uint8_t*   stub_arena_ = nullptr;
  size_t     stub_used_ = 0;
};

} // namespace

ExecutionBackend& backend() {
  static NativeX86_64Backend s_backend;
  return s_backend;
}

} // namespace urn::cpu

#endif // defined(URN_HOST_X86_64) && !defined(URN_FORCE_FEX_BACKEND)
