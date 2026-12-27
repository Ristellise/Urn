#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"

#include <cstring>
#include <mutex>
#include <sys/mman.h>

#if defined(URN_HOST_X86_64) && !defined(URN_FORCE_FEX_BACKEND)

namespace urn::cpu {

namespace {

using Guest64Fn6 = uint64_t (__attribute__((ms_abi)) *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

constexpr size_t kHost64StubArenaSize = 2 * 1024 * 1024; // 2 MB -> 32,768 hot-patchable Win64 stubs
constexpr size_t kHost64StubStride    = 64;

constexpr size_t kProf64MaxDepth = 128;
struct Prof64Frame {
  uint32_t slot_id;
  uint64_t t0_ns;
  uint64_t orig_ret;
  uint64_t caller_rsp;
};
thread_local Prof64Frame t_prof64_stack[kProf64MaxDepth];
thread_local size_t      t_prof64_depth = 0;

} // namespace

extern "C" URN_MS_ABI uint32_t urn_prof64_enter(uint32_t slot_id, uint64_t orig_ret, uint64_t caller_rsp) {
  if (t_prof64_depth >= kProf64MaxDepth) return 0;
  // Reap any stale frames skipped by an SEH/C++ longjmp unwind above caller_rsp.
  while (t_prof64_depth > 0 && t_prof64_stack[t_prof64_depth - 1].caller_rsp < caller_rsp) {
    --t_prof64_depth;
  }
  t_prof64_stack[t_prof64_depth++] = Prof64Frame{slot_id, perf::api_enter_ns(), orig_ret, caller_rsp};
  return 1;
}

extern "C" URN_MS_ABI uint64_t urn_prof64_leave(uint64_t caller_rsp) {
  while (t_prof64_depth > 0) {
    const Prof64Frame& f = t_prof64_stack[--t_prof64_depth];
    perf::api_leave(f.slot_id, f.t0_ns);
    if (f.caller_rsp >= caller_rsp) {
      return f.orig_ret;
    }
  }
  return 0;
}

extern "C" void urn_prof64_trampoline();
extern "C" void urn_prof64_return();

__asm__(
  ".text\n"
  ".global urn_prof64_trampoline\n"
  ".type urn_prof64_trampoline, @function\n"
  "urn_prof64_trampoline:\n"
  // Entry: RSP % 16 == 8 (guest executed `call stub`), [rsp+0] = orig_ret, r10d = slot_id, r11 = host_fn.
  // Calling URN_MS_ABI urn_prof64_enter automatically preserves Win64 callee-saved RDI, RSI, RBX, RBP, R12-R15, XMM6-XMM15!
  "  subq $0x98, %rsp\n"           // 0x20 Win64 shadow space + 0x78 save area -> RSP % 16 == 0
  "  movq %rcx, 0x20(%rsp)\n"
  "  movq %rdx, 0x28(%rsp)\n"
  "  movq %r8,  0x30(%rsp)\n"
  "  movq %r9,  0x38(%rsp)\n"
  "  movq %r11, 0x40(%rsp)\n"
  "  movq %rax, 0x48(%rsp)\n"
  "  movdqu %xmm0, 0x50(%rsp)\n"
  "  movdqu %xmm1, 0x60(%rsp)\n"
  "  movdqu %xmm2, 0x70(%rsp)\n"
  "  movdqu %xmm3, 0x80(%rsp)\n"
  "  movl %r10d, %ecx\n"           // Win64 arg0: slot_id
  "  movq 0x98(%rsp), %rdx\n"      // Win64 arg1: orig_ret
  "  leaq 0xA0(%rsp), %r8\n"       // Win64 arg2: caller_rsp (post-ret)
  "  call urn_prof64_enter\n"
  "  testl %eax, %eax\n"
  "  jz .Lprof64_skip\n"
  "  leaq urn_prof64_return(%rip), %rax\n"
  "  movq %rax, 0x98(%rsp)\n"      // redirect host_fn's ret -> urn_prof64_return
  ".Lprof64_skip:\n"
  "  movdqu 0x80(%rsp), %xmm3\n"
  "  movdqu 0x70(%rsp), %xmm2\n"
  "  movdqu 0x60(%rsp), %xmm1\n"
  "  movdqu 0x50(%rsp), %xmm0\n"
  "  movq 0x48(%rsp), %rax\n"
  "  movq 0x40(%rsp), %r11\n"
  "  movq 0x38(%rsp), %r9\n"
  "  movq 0x30(%rsp), %r8\n"
  "  movq 0x28(%rsp), %rdx\n"
  "  movq 0x20(%rsp), %rcx\n"
  "  addq $0x98, %rsp\n"
  "  jmp *%r11\n"

  ".global urn_prof64_return\n"
  ".type urn_prof64_return, @function\n"
  "urn_prof64_return:\n"
  // Entry: RSP % 16 == 0 (host_fn just executed `ret`), return value in RAX/RDX/XMM0/XMM1
  "  subq $0x50, %rsp\n"           // 0x20 Win64 shadow space + 0x30 save area -> RSP % 16 == 0
  "  movq %rax, 0x20(%rsp)\n"
  "  movq %rdx, 0x28(%rsp)\n"
  "  movdqu %xmm0, 0x30(%rsp)\n"
  "  movdqu %xmm1, 0x40(%rsp)\n"
  "  leaq 0x50(%rsp), %rcx\n"      // Win64 arg0: caller_rsp
  "  call urn_prof64_leave\n"
  "  movq %rax, %r11\n"            // orig_ret
  "  movdqu 0x40(%rsp), %xmm1\n"
  "  movdqu 0x30(%rsp), %xmm0\n"
  "  movq 0x28(%rsp), %rdx\n"
  "  movq 0x20(%rsp), %rax\n"
  "  addq $0x50, %rsp\n"
  "  jmp *%r11\n"
);

namespace {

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
                           const char* dll_tag = nullptr,
                           const char* fn_tag = nullptr) override {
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
    // 14-byte instruction boundaries so MinHook / Detours x64 / VFS hookers can safely detour).
    std::memset(slot, 0x90, 8);
    uint8_t* e = slot + 8;
    e[0]  = 0x48; e[1]  = 0x8D; e[2]  = 0x64; e[3]  = 0x24; e[4]  = 0x00; // lea rsp, [rsp+0] (5B)
    e[5]  = 0x48; e[6]  = 0x8D; e[7]  = 0x64; e[8]  = 0x24; e[9]  = 0x00; // lea rsp, [rsp+0] (5B)
    e[10] = 0x0F; e[11] = 0x1F; e[12] = 0x40; e[13] = 0x00;               // nop dword [rax+0] (4B)

    // When --profile is active, route Win64 calls through the thread-local return-stack profiler
    // trampoline (preserves all Win64 GPR/XMM/stack args & SEH unwinding; zero cost when disabled).
    if (perf::is_deep_profile_enabled() && dll_tag && fn_tag) {
      uint32_t slot_id = perf::alloc_api_slot(dll_tag, fn_tag);
      uint64_t target  = reinterpret_cast<uint64_t>(host_fn);
      uint64_t tramp   = reinterpret_cast<uint64_t>(&urn_prof64_trampoline);
      // [14..19] 41 BA <slot_id:32>       mov r10d, imm32 (6B)
      e[14] = 0x41; e[15] = 0xBA;
      std::memcpy(e + 16, &slot_id, 4);
      // [20..29] 49 BB <host_fn:64>       movabs r11, imm64 (10B)
      e[20] = 0x49; e[21] = 0xBB;
      std::memcpy(e + 22, &target, 8);
      // [30..35] FF 25 02 00 00 00        jmp qword [rip+2] (6B)
      e[30] = 0xFF; e[31] = 0x25; e[32] = 0x02; e[33] = 0x00; e[34] = 0x00; e[35] = 0x00;
      e[36] = 0x90; e[37] = 0x90;
      // [38..45] <urn_prof64_trampoline:64>
      std::memcpy(e + 38, &tramp, 8);
      return e;
    }

    // Standard zero-overhead direct jump:
    //   [entry+14..19] FF 25 02 00 00 00     jmp qword [rip+2]
    //   [entry+20..21] 90 90
    //   [entry+22..29] <host_fn:64>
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
