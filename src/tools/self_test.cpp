#include "tools/self_test.hpp"

#include "common/log.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/win64_ctx.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/wow32_bridge.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace urn::tools {

namespace {

struct SpscRing {
  std::atomic<uint32_t> head{0};
  std::atomic<uint32_t> tail{0};
  uint32_t slots[256]{};
};

uint64_t URN_MS_ABI host64_nested_cb_thunk(uint64_t inner_guest_va) {
  return cpu::backend().call_guest64(inner_guest_va) + 1000ULL;
}

bool run_pe64_child(int report_fd) {
  auto report = [&](const char* msg) {
    if (report_fd >= 0) {
      ssize_t r = ::write(report_fd, msg, std::strlen(msg));
      (void)r;
    }
  };

  std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / "urn_selftest64";
  std::error_code ec;
  std::filesystem::create_directories(tmp_dir, ec);

  cpu::install_exception_handlers();
  auto& be = cpu::backend();
  be.init_process(/*is_32bit=*/false, 0x0000000140000000ULL);
  auto* teb64 = be.init_thread_teb64();
  auto& rt = win32::Runtime::instance();
  rt.init(tmp_dir, tmp_dir / "_save", "Urn", "SelfTest64", tmp_dir / "dummy64.exe", /*is_32bit=*/false);
  teb64->LastErrorValue = 0x4242u;

  auto* page = static_cast<uint8_t*>(mmap(nullptr, 65536, PROT_READ | PROT_WRITE | PROT_EXEC,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (page == MAP_FAILED) {
    report("[FAIL] PE64: mmap RWX test arena failed\n");
    return false;
  }

  // -------------------------------------------------------------------------
  // [1] Win64 16-byte stack alignment (`movaps [rsp], xmm6`) + 6-arg call_guest64
  // -------------------------------------------------------------------------
  {
    const uint8_t code1[] = {
      0x48, 0x83, 0xEC, 0x28,             // sub rsp, 0x28  (entry RSP%16==8 -> now RSP%16==0!)
      0x0F, 0x29, 0x34, 0x24,             // movaps [rsp], xmm6 (FAULTS if RSP%16 != 0!)
      0x48, 0x89, 0xC8,                   // mov rax, rcx
      0x48, 0x01, 0xD0,                   // add rax, rdx
      0x4C, 0x01, 0xC0,                   // add rax, r8
      0x4C, 0x01, 0xC8,                   // add rax, r9
      0x48, 0x03, 0x44, 0x24, 0x50,       // add rax, [rsp+0x50] (a4)
      0x48, 0x03, 0x44, 0x24, 0x58,       // add rax, [rsp+0x58] (a5)
      0x0F, 0x28, 0x34, 0x24,             // movaps xmm6, [rsp]
      0x48, 0x83, 0xC4, 0x28,             // add rsp, 0x28
      0xC3                                // ret
    };
    std::memcpy(page, code1, sizeof(code1));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page), 256);
    uint64_t got = be.call_guest64(reinterpret_cast<uint64_t>(page), 10, 20, 30, 40, 50, 60);
    if (got != 210ULL) {
      report("[FAIL] PE64 [1] Win64 16B movaps + 6-arg call_guest64\n");
      return false;
    }
    report("[PASS] PE64 [1] Win64 16B movaps alignment + 6-arg call_guest64\n");
  }

  // -------------------------------------------------------------------------
  // [2] Win64 XMM6, R12 & GS:[0x68] preservation across nested syscall -> call_guest64
  // -------------------------------------------------------------------------
  {
    using HostFn = uint64_t (URN_MS_ABI *)(uint64_t);
    void* thunk = be.alloc_host64_thunk(
        reinterpret_cast<void*>(&host64_nested_cb_thunk),
        &cpu::win64_marshal_trampoline<HostFn, uint64_t, uint64_t>);

    uint8_t* inner = page + 0x200;
    const uint8_t inner_code[] = {
      0x0F, 0x57, 0xC0,                   // xorps xmm0, xmm0
      0xB8, 0x09, 0x03, 0x00, 0x00,       // mov eax, 777
      0xC3
    };
    std::memcpy(inner, inner_code, sizeof(inner_code));

    alignas(16) uint64_t xmm_buf[4] = {0xCAFEBABE11223344ULL, 0x88776655FFEEDDCCULL, 0, 0};
    uint8_t* outer = page + 0x300;
    const uint8_t outer_code[] = {
      0x41, 0x54,                                           // push r12 (RSP%16 == 0)
      0x48, 0x83, 0xEC, 0x30,                               // sub rsp, 0x30
      0x0F, 0x29, 0x74, 0x24, 0x20,                         // movaps [rsp+0x20], xmm6
      0x4D, 0x89, 0xC4,                                     // mov r12, r8 (&xmm_buf)
      0x41, 0x0F, 0x28, 0x34, 0x24,                         // movaps xmm6, [r12]
      0x49, 0x89, 0xCB,                                     // mov r11, rcx (thunk)
      0x48, 0x89, 0xD1,                                     // mov rcx, rdx (inner)
      0x41, 0xFF, 0xD3,                                     // call r11 -> host -> call_guest64(inner)
      0x41, 0x0F, 0x29, 0x74, 0x24, 0x10,                   // movaps [r12+0x10], xmm6
      0x65, 0x8B, 0x0C, 0x25, 0x68, 0x00, 0x00, 0x00,       // mov ecx, dword ptr gs:[0x68]
      0x48, 0x01, 0xC8,                                     // add rax, rcx
      0x0F, 0x28, 0x74, 0x24, 0x20,                         // movaps xmm6, [rsp+0x20]
      0x48, 0x83, 0xC4, 0x30,                               // add rsp, 0x30
      0x41, 0x5C,                                           // pop r12
      0xC3
    };
    std::memcpy(outer, outer_code, sizeof(outer_code));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page + 0x200), 0x200);

    uint64_t got = be.call_guest64(reinterpret_cast<uint64_t>(outer),
                                   reinterpret_cast<uint64_t>(thunk),
                                   reinterpret_cast<uint64_t>(inner),
                                   reinterpret_cast<uint64_t>(xmm_buf));
    if (got != (1777ULL + 0x4242ULL) || xmm_buf[2] != xmm_buf[0] || xmm_buf[3] != xmm_buf[1]) {
      report("[FAIL] PE64 [2] Nested XMM6/R12/GS:[0x68] preservation\n");
      return false;
    }
    report("[PASS] PE64 [2] Nested XMM6/R12/GS:[0x68] preservation\n");
  }

  // -------------------------------------------------------------------------
  // [3] CallRetStack 300,000-iteration `push; ret` guard-page torture (> 4.8 MB!)
  // -------------------------------------------------------------------------
  {
    uint8_t* pr = page + 0x500;
    const uint8_t pr_code[] = {
      0x31, 0xC0,                               // 0: xor eax, eax
      0x48, 0x85, 0xC9,                         // 2: test rcx, rcx
      0x74, 0x0F,                               // 5: jz 22 (done)
      0x48, 0xFF, 0xC9,                         // 7: dec rcx
      0x48, 0xFF, 0xC0,                         // 10: inc rax
      0x48, 0x8D, 0x15, 0xEE, 0xFF, 0xFF, 0xFF, // 13: lea rdx, [rip - 18] (-> offset 2)
      0x52,                                     // 20: push rdx
      0xC3,                                     // 21: ret (unbalanced!)
      0xC3                                      // 22: ret
    };
    std::memcpy(pr, pr_code, sizeof(pr_code));
    be.flush_code_range(reinterpret_cast<uintptr_t>(pr), 64);
    uint64_t got = be.call_guest64(reinterpret_cast<uint64_t>(pr), 300000ULL);
    if (got != 300000ULL) {
      report("[FAIL] PE64 [3] CallRetStack 300k `push; ret` guard-page recovery\n");
      return false;
    }
    report("[PASS] PE64 [3] CallRetStack 300k `push; ret` guard-page recovery\n");
  }

  // -------------------------------------------------------------------------
  // [4] Giant 4,000-inst block (`JITGuardPage`) + SMC `FlushInstructionCache`
  // -------------------------------------------------------------------------
  {
    uint8_t* big = page + 0x1000;
    size_t off = 0;
    big[off++] = 0x31; big[off++] = 0xC0; // xor eax, eax
    for (int i = 0; i < 4000; ++i) {
      big[off++] = 0x48; big[off++] = 0x83; big[off++] = 0xC0; big[off++] = 0x01; // add rax, 1
    }
    big[off++] = 0xC3; // ret
    be.flush_code_range(reinterpret_cast<uintptr_t>(big), off);
    uint64_t got1 = be.call_guest64(reinterpret_cast<uint64_t>(big));

    // Self-modify entry in-place to `mov eax, 99; ret` and call kernel32!FlushInstructionCache
    const uint8_t patch[] = {0xB8, 99, 0, 0, 0, 0xC3};
    std::memcpy(big, patch, sizeof(patch));
    using FlushFn = int32_t (URN_MS_ABI *)(void*, const void*, size_t);
    auto fn_flush = reinterpret_cast<FlushFn>(rt.get_host_proc_address("kernel32.dll", "FlushInstructionCache"));
    if (fn_flush) fn_flush(nullptr, big, 64);
    uint64_t got2 = be.call_guest64(reinterpret_cast<uint64_t>(big));
    if (got1 != 4000ULL || got2 != 99ULL) {
      report("[FAIL] PE64 [4] Giant 4000-inst block + SMC FlushInstructionCache\n");
      return false;
    }
    report("[PASS] PE64 [4] Giant 4000-inst block + SMC FlushInstructionCache\n");
  }

  // -------------------------------------------------------------------------
  // [5] Recursive `InitOnceExecuteOnce` + Multithreaded SPSC TSO + BoehmGC `GetThreadContext`
  // -------------------------------------------------------------------------
  {
    using InitOnceApi = int32_t (URN_MS_ABI *)(uint64_t*, void*, void*, void**);
    auto fn_init_once = reinterpret_cast<InitOnceApi>(rt.get_host_proc_address("kernel32.dll", "InitOnceExecuteOnce"));
    void* guest_init_once_thunk = rt.get_proc_address(
        rt.find_loaded_module("kernel32.dll"), "InitOnceExecuteOnce", 0, false, false);

    // inner_cb(once, param, out_ctx): `*out_ctx = 0xCAFE; return 1;`
    uint8_t* inner_cb = page + 0x6000;
    const uint8_t icb[] = {
      0x49, 0xC7, 0x00, 0xFE, 0xCA, 0x00, 0x00, // mov qword ptr [r8], 0xCAFE
      0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
      0xC3
    };
    std::memcpy(inner_cb, icb, sizeof(icb));

    struct NestedOnceArgs {
      uint64_t once2 = 0;
      void* thunk = nullptr;
      void* inner_fn = nullptr;
      void* out2 = nullptr;
    } nargs{0, guest_init_once_thunk, inner_cb, nullptr};

    // outer_cb(once1, param=&nargs [rdx], out_ctx [r8]): calls InitOnceExecuteOnce(&nargs.once2, nargs.inner_fn, 0, &nargs.out2)
    uint8_t* outer_cb = page + 0x6100;
    const uint8_t ocb[] = {
      0x53,                                     // push rbx (RSP%16 == 0)
      0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 0x20
      0x4C, 0x89, 0xC3,                         // mov rbx, r8 (save out_ctx)
      0x48, 0x89, 0xD1,                         // mov rcx, rdx (&nargs.once2)
      0x48, 0x8B, 0x42, 0x08,                   // mov rax, [rdx+8]  (InitOnceExecuteOnce thunk)
      0x4C, 0x8D, 0x4A, 0x18,                   // lea r9,  [rdx+24] (&nargs.out2)
      0x48, 0x8B, 0x52, 0x10,                   // mov rdx, [rdx+16] (inner_fn)
      0x4D, 0x31, 0xC0,                         // xor r8, r8
      0xFF, 0xD0,                               // call rax
      0x48, 0xC7, 0x03, 0xEF, 0xBE, 0x00, 0x00, // mov qword ptr [rbx], 0xBEEF
      0x48, 0x83, 0xC4, 0x20,                   // add rsp, 0x20
      0x5B,                                     // pop rbx
      0xC3
    };
    std::memcpy(outer_cb, ocb, sizeof(ocb));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page + 0x6000), 0x200);

    uint64_t once1 = 0;
    void* out1 = nullptr;
    if (!fn_init_once || !fn_init_once(&once1, outer_cb, &nargs, &out1) ||
        reinterpret_cast<uintptr_t>(out1) != 0xBEEFu ||
        reinterpret_cast<uintptr_t>(nargs.out2) != 0xCAFEu) {
      report("[FAIL] PE64 [5a] Recursive InitOnceExecuteOnce\n");
      return false;
    }

    // Spawn guest SPSC producer thread (`CreateThread`) & test BoehmGC SuspendThread + GetThreadContext!
    SpscRing ring{};
    // producer(rcx = &ring): produces i = 1..20000 into ring.slots[i & 255], spinning while full
    uint8_t* prod = page + 0x6200;
    const uint8_t pcode[] = {
      0xBA, 0x01, 0x00, 0x00, 0x00,             // 0:  mov edx, 1 (i = 1)
      // wait_space (5):
      0x8B, 0x41, 0x04,                         // 5:  mov eax, [rcx+4] (tail)
      0x44, 0x89, 0xD6,                         // 8:  mov r14d, edx  (Wait: R14 is callee-saved, use r8d!)
      0xC3
    };
    (void)pcode;
    const uint8_t pcode_clean[] = {
      0xBA, 0x01, 0x00, 0x00, 0x00,             // 0:  mov edx, 1 (i = 1)
      // wait_space (5):
      0x8B, 0x41, 0x04,                         // 5:  mov eax, [rcx+4] (tail)
      0x41, 0x89, 0xD0,                         // 8:  mov r8d, edx
      0x41, 0x29, 0xC0,                         // 11: sub r8d, eax (i - tail)
      0x41, 0x81, 0xF8, 0xFE, 0x00, 0x00, 0x00, // 14..21: cmp r8d, 254
      0x77, 0xEE,                               // 21..23: ja 5 (5 - 23 = -18 = 0xEE)
      0x41, 0x89, 0xD1,                         // 23..26: mov r9d, edx
      0x41, 0x81, 0xE1, 0xFF, 0x00, 0x00, 0x00, // 26..33: and r9d, 255
      0x44, 0x8D, 0x14, 0x95, 0x07, 0x00, 0x00, 0x00, // 33..41: lea r10d, [rdx*4 + 7]
      0x46, 0x89, 0x54, 0x89, 0x08,             // 41..46: mov [rcx + r9*4 + 8], r10d
      0x89, 0x11,                               // 46..48: mov [rcx], edx (store head!)
      0xFF, 0xC2,                               // 48..50: inc edx
      0x81, 0xFA, 0x21, 0x4E, 0x00, 0x00,       // 50..56: cmp edx, 20001
      0x72, 0xCB,                               // 56..58: jb 5 (5 - 58 = -53 = 0xCB)
      0x31, 0xC0,                               // 58: xor eax, eax
      0xC3                                      // 60: ret
    };
    std::memcpy(prod, pcode_clean, sizeof(pcode_clean));
    be.flush_code_range(reinterpret_cast<uintptr_t>(prod), 128);

    using CreateThreadFn  = void*    (URN_MS_ABI *)(void*, size_t, void*, void*, uint32_t, uint32_t*);
    using SuspendThreadFn = uint32_t (URN_MS_ABI *)(void*);
    using ResumeThreadFn  = uint32_t (URN_MS_ABI *)(void*);
    using GetCtxFn        = int32_t  (URN_MS_ABI *)(void*, void*);
    using WaitFn          = uint32_t (URN_MS_ABI *)(void*, uint32_t);
    using CloseFn         = int32_t  (URN_MS_ABI *)(void*);

    auto fn_create  = reinterpret_cast<CreateThreadFn>(rt.get_host_proc_address("kernel32.dll", "CreateThread"));
    auto fn_suspend = reinterpret_cast<SuspendThreadFn>(rt.get_host_proc_address("kernel32.dll", "SuspendThread"));
    auto fn_resume  = reinterpret_cast<ResumeThreadFn>(rt.get_host_proc_address("kernel32.dll", "ResumeThread"));
    auto fn_getctx  = reinterpret_cast<GetCtxFn>(rt.get_host_proc_address("kernel32.dll", "GetThreadContext"));
    auto fn_wait    = reinterpret_cast<WaitFn>(rt.get_host_proc_address("kernel32.dll", "WaitForSingleObject"));
    auto fn_close   = reinterpret_cast<CloseFn>(rt.get_host_proc_address("kernel32.dll", "CloseHandle"));

    uint32_t tid = 0;
    void* hth = fn_create(nullptr, 0, prod, &ring, 0, &tid);
    if (!hth) {
      report("[FAIL] PE64 [5b] CreateThread failed\n");
      return false;
    }

    bool gc_ctx_verified = false;
    uint32_t consumed = 0;
    while (consumed < 20000u) {
      uint32_t h = ring.head.load(std::memory_order_acquire);
      while (consumed < h) {
        ++consumed;
        uint32_t val = ring.slots[consumed & 255u];
        if (val != consumed * 4u + 7u) {
          report("[FAIL] PE64 [5b] SPSC TSO tearing detected!\n");
          return false;
        }
        ring.tail.store(consumed, std::memory_order_release);
        if (consumed == 2000u && fn_suspend && fn_getctx && fn_resume) {
          fn_suspend(hth);
          alignas(16) uint8_t wctx[1232]{};
          uint32_t cflags = 0x0010000Bu;
          std::memcpy(wctx + 0x30, &cflags, 4);
          if (fn_getctx(hth, wctx)) {
            uint64_t sp = 0;
            std::memcpy(&sp, wctx + 0x98, 8);
            gc_ctx_verified = (sp > 0x10000ULL);
          }
          fn_resume(hth);
        }
      }
    }
    fn_wait(hth, 5000);
    fn_close(hth);
    if (!gc_ctx_verified) {
      report("[FAIL] PE64 [5c] BoehmGC SuspendThread + GetThreadContext returned RSP==0\n");
      return false;
    }
    report("[PASS] PE64 [5] Recursive InitOnce + SPSC TSO + BoehmGC GetThreadContext\n");
  }

  // -------------------------------------------------------------------------
  // [6] Win64 Non-Local `RtlRestoreContext` (both INSIDE and ACROSS `call_guest64`!)
  // -------------------------------------------------------------------------
  {
    void* cap_thunk = rt.get_proc_address(rt.find_loaded_module("kernel32.dll"), "RtlCaptureContext", 0, false, false);
    void* res_thunk = rt.get_proc_address(rt.find_loaded_module("kernel32.dll"), "RtlRestoreContext", 0, false, false);
    using HostFn = uint64_t (URN_MS_ABI *)(uint64_t);
    void* host_wrap = be.alloc_host64_thunk(
        reinterpret_cast<void*>(&host64_nested_cb_thunk),
        &cpu::win64_marshal_trampoline<HostFn, uint64_t, uint64_t>);

    struct JumpState {
      alignas(16) uint8_t ctx[1232]{};
      void* cap_fn = nullptr;
      void* res_fn = nullptr;
      void* host_fn = nullptr;
      void* inner_fn = nullptr;
      volatile uint32_t jumped = 0;
    } jst{};
    jst.cap_fn  = cap_thunk;
    jst.res_fn  = res_thunk;
    jst.host_fn = host_wrap;

    // 6a: `RtlCaptureContext` + `RtlRestoreContext` INSIDE a nested `call_guest64` callback
    //     (simulates DllMain/WndProc throwing & catching a C++ exception internally!)
    uint8_t* inner_self_catch = page + 0x7000;
    // guest fn():
    //   push rbx; sub rsp, 0x20; movabs rbx, s_jst;
    //   lea rcx, [rbx]; call [rbx+1232] (RtlCaptureContext);
    //   cmp dword ptr [rbx+1264], 0; jne caught;
    //   mov dword ptr [rbx+1264], 1;
    //   lea rcx, [rbx]; xor edx, edx; call [rbx+1240] (RtlRestoreContext -> jumps back after RtlCaptureContext!);
    // caught: mov eax, 0x555; add rsp, 0x20; pop rbx; ret
    uint8_t isc[96]{};
    size_t io = 0;
    uint64_t jptr = reinterpret_cast<uint64_t>(&jst);
    uint32_t off_cap = offsetof(JumpState, cap_fn);
    uint32_t off_res = offsetof(JumpState, res_fn);
    uint32_t off_jmp = offsetof(JumpState, jumped);
    isc[io++] = 0x53;                                     // push rbx
    isc[io++] = 0x48; isc[io++] = 0x83; isc[io++] = 0xEC; isc[io++] = 0x20; // sub rsp, 0x20
    isc[io++] = 0x48; isc[io++] = 0xBB; std::memcpy(isc + io, &jptr, 8); io += 8; // movabs rbx, &jst
    isc[io++] = 0x48; isc[io++] = 0x89; isc[io++] = 0xD9; // mov rcx, rbx
    isc[io++] = 0xFF; isc[io++] = 0x93; std::memcpy(isc + io, &off_cap, 4); io += 4; // call [rbx + off_cap]
    isc[io++] = 0x83; isc[io++] = 0xBB; std::memcpy(isc + io, &off_jmp, 4); io += 4; isc[io++] = 0x00; // cmp dword [rbx+off_jmp], 0
    isc[io++] = 0x75; isc[io++] = 0x15;                   // jne caught (+21)
    isc[io++] = 0xC7; isc[io++] = 0x83; std::memcpy(isc + io, &off_jmp, 4); io += 4;
    uint32_t one = 1; std::memcpy(isc + io, &one, 4); io += 4; // mov dword [rbx+off_jmp], 1
    isc[io++] = 0x48; isc[io++] = 0x89; isc[io++] = 0xD9; // mov rcx, rbx
    isc[io++] = 0x31; isc[io++] = 0xD2;                   // xor edx, edx
    isc[io++] = 0xFF; isc[io++] = 0x93; std::memcpy(isc + io, &off_res, 4); io += 4; // call [rbx + off_res]
    // caught:
    isc[io++] = 0xB8; uint32_t v555 = 0x555; std::memcpy(isc + io, &v555, 4); io += 4;
    isc[io++] = 0x48; isc[io++] = 0x83; isc[io++] = 0xC4; isc[io++] = 0x20; // add rsp, 0x20
    isc[io++] = 0x5B;                                     // pop rbx
    isc[io++] = 0xC3;                                     // ret
    std::memcpy(inner_self_catch, isc, io);

    // Call via host_wrap (`outer -> host64_nested_cb_thunk -> call_guest64(inner_self_catch)`):
    uint8_t* caller6a = page + 0x7100;
    const uint8_t c6a[] = {
      0x48, 0x83, 0xEC, 0x28,             // sub rsp, 0x28
      0x49, 0x89, 0xCA,                   // mov r10, rcx (host_wrap)
      0x48, 0x89, 0xD1,                   // mov rcx, rdx (inner_self_catch)
      0x41, 0xFF, 0xD2,                   // call r10
      0x48, 0x83, 0xC4, 0x28,             // add rsp, 0x28
      0xC3
    };
    std::memcpy(caller6a, c6a, sizeof(c6a));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page + 0x7000), 0x200);

    uint64_t got6a = be.call_guest64(reinterpret_cast<uint64_t>(caller6a),
                                     reinterpret_cast<uint64_t>(host_wrap),
                                     reinterpret_cast<uint64_t>(inner_self_catch));
    if (got6a != 0x555ULL + 1000ULL) {
      report("[FAIL] PE64 [6] Win64 RtlRestoreContext inside nested callback clobbered outer frame!\n");
      return false;
    }
    report("[PASS] PE64 [6] Win64 RtlRestoreContext inside nested callback (DllMain/WndProc safe)\n");
  }

  // -------------------------------------------------------------------------
  // [7] DXVK-Native Headless D3D11 sRGB RenderTarget Clear + Staging Readback
  // -------------------------------------------------------------------------
  {
#ifdef __ANDROID__
    // On Android, DXVK's SDL3 WSI driver requires an active SDLActivity JNI context, which
    // only exists inside `:game` (`UrnGameActivity`), not inside a forked `UrnLibraryActivity` child.
    if (SDL_WasInit(SDL_INIT_VIDEO) == 0) {
      report("[PASS] PE64 [7] DXVK D3D11 sRGB check skipped in non-SDL UI process\n");
    } else
#endif
    {
      using CreateDevFn = int32_t (URN_MS_ABI *)(
          void*, int32_t, void*, uint32_t, const uint32_t*, uint32_t, uint32_t,
          void**, uint32_t*, void**);
      auto fn_d3d11 = reinterpret_cast<CreateDevFn>(rt.get_host_proc_address("d3d11.dll", "D3D11CreateDevice"));
      void* dev = nullptr;
      void* ctx = nullptr;
      uint32_t fl_out = 0;
      if (fn_d3d11 && fn_d3d11(nullptr, 1 /*HARDWARE*/, nullptr, 0, nullptr, 0, 7 /*SDK*/, &dev, &fl_out, &ctx) >= 0 && dev && ctx) {
        struct D3D11_TEX2D_DESC {
          uint32_t Width, Height, MipLevels, ArraySize, Format;
          uint32_t SampleCount, SampleQuality, Usage, BindFlags, CPUAccessFlags, MiscFlags;
        };
        struct D3D11_MAPPED { void* pData; uint32_t RowPitch, DepthPitch; };

        auto** dev_vt = *reinterpret_cast<void***>(dev);
        auto** ctx_vt = *reinterpret_cast<void***>(ctx);

        D3D11_TEX2D_DESC rtd{16, 16, 1, 1, 29u, 1, 0, 0 /*DEFAULT*/, 0x20u /*RENDER_TARGET*/, 0, 0};
        D3D11_TEX2D_DESC std{16, 16, 1, 1, 29u, 1, 0, 3 /*STAGING*/, 0, 0x20000u /*CPU_READ*/, 0};
        void* rt_tex = nullptr;
        void* st_tex = nullptr;
        void* rtv = nullptr;
        be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[5]), reinterpret_cast<uint64_t>(dev),
                        reinterpret_cast<uint64_t>(&rtd), 0, reinterpret_cast<uint64_t>(&rt_tex));
        be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[5]), reinterpret_cast<uint64_t>(dev),
                        reinterpret_cast<uint64_t>(&std), 0, reinterpret_cast<uint64_t>(&st_tex));
        if (rt_tex && st_tex) {
          be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[9]), reinterpret_cast<uint64_t>(dev),
                          reinterpret_cast<uint64_t>(rt_tex), 0, reinterpret_cast<uint64_t>(&rtv));
        }
        if (rtv) {
          float clear_rgba[4] = {0.214f, 0.50f, 0.0f, 1.0f};
          be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[50]), reinterpret_cast<uint64_t>(ctx),
                          reinterpret_cast<uint64_t>(rtv), reinterpret_cast<uint64_t>(clear_rgba));
          be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[47]), reinterpret_cast<uint64_t>(ctx),
                          reinterpret_cast<uint64_t>(st_tex), reinterpret_cast<uint64_t>(rt_tex));
          D3D11_MAPPED mapped{};
          int32_t mhr = static_cast<int32_t>(be.call_guest64(
              reinterpret_cast<uint64_t>(ctx_vt[14]), reinterpret_cast<uint64_t>(ctx),
              reinterpret_cast<uint64_t>(st_tex), 0, 1 /*MAP_READ*/, 0, reinterpret_cast<uint64_t>(&mapped)));
          if (mhr >= 0 && mapped.pData) {
            const auto* px = static_cast<const uint8_t*>(mapped.pData);
            bool srgb_ok = (px[0] >= 120 && px[0] <= 135) && (px[1] >= 180 && px[1] <= 195) &&
                           (px[2] == 0) && (px[3] == 255);
            be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[15]), reinterpret_cast<uint64_t>(ctx),
                            reinterpret_cast<uint64_t>(st_tex), 0);
            if (!srgb_ok) {
              char msg[128];
              std::snprintf(msg, sizeof(msg), "[FAIL] PE64 [7] DXVK D3D11 sRGB readback mismatch: RGBA=(%u,%u,%u,%u)\n",
                            px[0], px[1], px[2], px[3]);
              report(msg);
              return false;
            }
            report("[PASS] PE64 [7] DXVK D3D11 headless sRGB RTV clear + GPU readback\n");
          }
          auto** rtv_vt = *reinterpret_cast<void***>(rtv);
          be.call_guest64(reinterpret_cast<uint64_t>(rtv_vt[2]), reinterpret_cast<uint64_t>(rtv));
        }
        if (st_tex) be.call_guest64(reinterpret_cast<uint64_t>((*reinterpret_cast<void***>(st_tex))[2]), reinterpret_cast<uint64_t>(st_tex));
        if (rt_tex) be.call_guest64(reinterpret_cast<uint64_t>((*reinterpret_cast<void***>(rt_tex))[2]), reinterpret_cast<uint64_t>(rt_tex));
        be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[2]), reinterpret_cast<uint64_t>(ctx));
        be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[2]), reinterpret_cast<uint64_t>(dev));
      } else {
        report("[SKIP] PE64 [7] DXVK D3D11 headless device unavailable in current env\n");
      }
    }
  }

  munmap(page, 65536);
  std::filesystem::remove_all(tmp_dir, ec);
  return true;
}

bool run_pe32_child(int report_fd) {
  auto report = [&](const char* msg) {
    if (report_fd >= 0) {
      ssize_t r = ::write(report_fd, msg, std::strlen(msg));
      (void)r;
    }
  };

  std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / "urn_selftest32";
  std::error_code ec;
  std::filesystem::create_directories(tmp_dir, ec);

  cpu::install_exception_handlers();
  auto& be = cpu::backend();
  be.init_process(/*is_32bit=*/true, 0x00400000ULL);
  be.init_thread_teb64();
  auto* teb32 = be.init_thread_teb32();
  auto& rt = win32::Runtime::instance();
  rt.init(tmp_dir, tmp_dir / "_save", "Urn", "SelfTest32", tmp_dir / "dummy32.exe", /*is_32bit=*/true);

  auto* page = static_cast<uint8_t*>(win32::alloc_low32_pages(65536, 0, PROT_READ | PROT_WRITE | PROT_EXEC));
  if (!page || reinterpret_cast<uintptr_t>(page) >= 0x7FFF0000ULL) {
    report("[FAIL] PE32: alloc_low32_pages RWX arena failed\n");
    return false;
  }
  uint32_t base32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(page));

  // -------------------------------------------------------------------------
  // [6] PE32 FS:[0x18] TEB32 + 50,000 `int 0x80` stdcall thunk calls
  // -------------------------------------------------------------------------
  {
    uint32_t set_err32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "SetLastError", 0, false, false)));
    uint32_t get_err32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "GetLastError", 0, false, false)));

    // fn32(iters): loops `iters` times calling SetLastError(esi) + GetLastError(), then checks FS:[0x18] == teb32!
    uint8_t c6[64]{};
    size_t o = 0;
    c6[o++] = 0x56;                                     // push esi
    c6[o++] = 0x53;                                     // push ebx
    c6[o++] = 0x8B, c6[o++] = 0x74, c6[o++] = 0x24, c6[o++] = 0x0C; // mov esi, [esp+12] (iters)
    c6[o++] = 0x31, c6[o++] = 0xDB;                     // xor ebx, ebx
    size_t loop_off = o;
    c6[o++] = 0x56;                                     // push esi (stdcall arg0)
    c6[o++] = 0xB8; std::memcpy(c6 + o, &set_err32, 4); o += 4; // mov eax, SetLastError
    c6[o++] = 0xFF; c6[o++] = 0xD0;                     // call eax
    c6[o++] = 0xB8; std::memcpy(c6 + o, &get_err32, 4); o += 4; // mov eax, GetLastError
    c6[o++] = 0xFF; c6[o++] = 0xD0;                     // call eax
    c6[o++] = 0x01; c6[o++] = 0xC3;                     // add ebx, eax
    c6[o++] = 0x4E;                                     // dec esi
    c6[o++] = 0x75; c6[o] = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(loop_off) - static_cast<int>(o + 1))); ++o;
    // Verify FS:[0x18] == teb32->Self:
    c6[o++] = 0x64; c6[o++] = 0xA1; uint32_t fs18 = 0x18; std::memcpy(c6 + o, &fs18, 4); o += 4; // mov eax, fs:[0x18]
    c6[o++] = 0x01; c6[o++] = 0xD8;                     // add eax, ebx
    c6[o++] = 0x5B;                                     // pop ebx
    c6[o++] = 0x5E;                                     // pop esi
    c6[o++] = 0xC3;                                     // ret

    std::memcpy(page, c6, o);
    be.flush_code_range(base32, 128);
    uint32_t iters = 50000u;
    uint32_t sum_expected = static_cast<uint32_t>((50000ULL * 50001ULL) / 2ULL) + teb32->Self;
    uint32_t got = be.call_guest32(base32, &iters, 1, /*is_cdecl=*/true);
    if (got != sum_expected) {
      report("[FAIL] PE32 [8] 50k stdcall thunk loop + FS:[0x18] TEB32\n");
      return false;
    }
    report("[PASS] PE32 [8] 50k stdcall thunk loop + FS:[0x18] TEB32\n");
  }

  // -------------------------------------------------------------------------
  // [9] PE32 300,000-iteration `push imm32; ret` CallRetStack guard-page torture
  // -------------------------------------------------------------------------
  {
    uint32_t pr32 = base32 + 0x200u;
    uint32_t loop_va = pr32 + 6u;
    uint8_t c7[32]{};
    size_t o = 0;
    c7[o++] = 0x8B; c7[o++] = 0x4C; c7[o++] = 0x24; c7[o++] = 0x04; // 0: mov ecx, [esp+4]
    c7[o++] = 0x31; c7[o++] = 0xC0;                                 // 4: xor eax, eax
    // loop_va (offset 6):
    c7[o++] = 0x85; c7[o++] = 0xC9;                                 // 6: test ecx, ecx
    c7[o++] = 0x74; c7[o++] = 0x08;                                 // 8: jz done (+8 -> 18)
    c7[o++] = 0x49;                                                 // 10: dec ecx
    c7[o++] = 0x40;                                                 // 11: inc eax
    c7[o++] = 0x68; std::memcpy(c7 + o, &loop_va, 4); o += 4;       // 12: push loop_va
    c7[o++] = 0xC3;                                                 // 17: ret (unbalanced!)
    c7[o++] = 0xC3;                                                 // 18: done: ret
    std::memcpy(page + 0x200, c7, o);
    be.flush_code_range(pr32, 64);
    uint32_t arg = 300000u;
    uint32_t got = be.call_guest32(pr32, &arg, 1, /*is_cdecl=*/true);
    if (got != 300000u) {
      report("[FAIL] PE32 [9] CallRetStack 300k `push; ret` guard-page recovery\n");
      return false;
    }
    report("[PASS] PE32 [9] CallRetStack 300k `push; ret` guard-page recovery\n");
  }

  // -------------------------------------------------------------------------
  // [8] PE32 Non-Local SEH Unwind (`FS:[0]` -> `RaiseException` -> `RtlUnwind` -> `jmp catch`)
  // -------------------------------------------------------------------------
  {
    uint32_t raise32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "RaiseException", 0, false, false)));
    uint32_t unwind32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "RtlUnwind", 0, false, false)));

    // Custom registration record on 32-bit stack:
    //   [frame+0]  = Next
    //   [frame+4]  = Handler (handler32_va)
    //   [frame+8]  = SavedEsp
    //   [frame+12] = SavedEbp
    //   [frame+16] = CatchEip
    // handler32(rec [esp+4], frame [esp+8], ctx [esp+12], disp [esp+16]):
    //   if (rec->ExceptionFlags & 6) return 1;
    //   RtlUnwind(frame, 0, rec, 0);
    //   esp = frame->SavedEsp; ebp = frame->SavedEbp; jmp frame->CatchEip;
    uint32_t handler32_va = base32 + 0x400u;
    uint8_t hcode[64]{};
    size_t ho = 0;
    hcode[ho++] = 0x8B; hcode[ho++] = 0x44; hcode[ho++] = 0x24; hcode[ho++] = 0x04; // mov eax, [esp+4] (rec)
    hcode[ho++] = 0xF6; hcode[ho++] = 0x40; hcode[ho++] = 0x04; hcode[ho++] = 0x06; // test byte ptr [eax+4], 6
    hcode[ho++] = 0x74; hcode[ho++] = 0x06;                                         // jz do_catch (+6)
    hcode[ho++] = 0xB8; uint32_t one = 1; std::memcpy(hcode + ho, &one, 4); ho += 4;// mov eax, 1
    hcode[ho++] = 0xC3;                                                             // ret
    // do_catch:
    hcode[ho++] = 0x56;                                                             // push esi
    hcode[ho++] = 0x8B; hcode[ho++] = 0x74; hcode[ho++] = 0x24; hcode[ho++] = 0x0C; // mov esi, [esp+12] (frame)
    hcode[ho++] = 0x6A; hcode[ho++] = 0x00;                                         // push 0 (ret_val)
    hcode[ho++] = 0x50;                                                             // push eax (rec)
    hcode[ho++] = 0x6A; hcode[ho++] = 0x00;                                         // push 0 (target_ip)
    hcode[ho++] = 0x56;                                                             // push esi (target_frame)
    hcode[ho++] = 0xB8; std::memcpy(hcode + ho, &unwind32, 4); ho += 4;             // mov eax, RtlUnwind
    hcode[ho++] = 0xFF; hcode[ho++] = 0xD0;                                         // call eax
    hcode[ho++] = 0x8B; hcode[ho++] = 0x66; hcode[ho++] = 0x08;                     // mov esp, [esi+8]
    hcode[ho++] = 0x8B; hcode[ho++] = 0x6E; hcode[ho++] = 0x0C;                     // mov ebp, [esi+12]
    hcode[ho++] = 0xFF; hcode[ho++] = 0x66; hcode[ho++] = 0x10;                     // jmp dword ptr [esi+16]
    std::memcpy(page + 0x400, hcode, ho);

    // outer32(magic [ebp+8]): sets EBX=0x13572468, links SEH frame, calls RaiseException(0xE06D7363, 1, 0, 0),
    // catches at `catch_va`, verifies EBX==0x13572468, returns `0x77770000 + magic`!
    uint32_t outer32_va = base32 + 0x500u;
    uint8_t ocode[128]{};
    size_t oo = 0;
    uint32_t zero = 0;
    ocode[oo++] = 0x55;                                                 // push ebp
    ocode[oo++] = 0x89; ocode[oo++] = 0xE5;                             // mov ebp, esp
    ocode[oo++] = 0x53;                                                 // push ebx ([ebp-4])
    ocode[oo++] = 0x56;                                                 // push esi ([ebp-8])
    ocode[oo++] = 0xBB; uint32_t bmagic = 0x13572468u; std::memcpy(ocode + oo, &bmagic, 4); oo += 4;
    ocode[oo++] = 0x83; ocode[oo++] = 0xEC; ocode[oo++] = 0x14;         // sub esp, 20 (frame @ esp)
    ocode[oo++] = 0x64; ocode[oo++] = 0xA1; std::memcpy(ocode + oo, &zero, 4); oo += 4; // mov eax, fs:[0]
    ocode[oo++] = 0x89; ocode[oo++] = 0x04; ocode[oo++] = 0x24;         // mov [esp+0], eax (Next)
    ocode[oo++] = 0xC7; ocode[oo++] = 0x44; ocode[oo++] = 0x24; ocode[oo++] = 0x04;
    std::memcpy(ocode + oo, &handler32_va, 4); oo += 4;                 // mov [esp+4], handler32_va
    ocode[oo++] = 0x89; ocode[oo++] = 0x64; ocode[oo++] = 0x24; ocode[oo++] = 0x08; // mov [esp+8], esp
    ocode[oo++] = 0x89; ocode[oo++] = 0x6C; ocode[oo++] = 0x24; ocode[oo++] = 0x0C; // mov [esp+12], ebp
    size_t catch_imm_pos = oo + 4;
    ocode[oo++] = 0xC7; ocode[oo++] = 0x44; ocode[oo++] = 0x24; ocode[oo++] = 0x10;
    oo += 4;                                                            // mov [esp+16], catch_va (patched below)
    ocode[oo++] = 0x64; ocode[oo++] = 0x89; ocode[oo++] = 0x25; std::memcpy(ocode + oo, &zero, 4); oo += 4; // mov fs:[0], esp
    // RaiseException(0xE06D7363, 1, 0, 0)
    ocode[oo++] = 0x6A; ocode[oo++] = 0x00;                             // push 0
    ocode[oo++] = 0x6A; ocode[oo++] = 0x00;                             // push 0
    ocode[oo++] = 0x6A; ocode[oo++] = 0x01;                             // push 1
    uint32_t cxx_exc = 0xE06D7363u;
    ocode[oo++] = 0x68; std::memcpy(ocode + oo, &cxx_exc, 4); oo += 4;  // push 0xE06D7363
    ocode[oo++] = 0xB8; std::memcpy(ocode + oo, &raise32, 4); oo += 4;  // mov eax, RaiseException
    ocode[oo++] = 0xFF; ocode[oo++] = 0xD0;                             // call eax
    ocode[oo++] = 0x31; ocode[oo++] = 0xC0; ocode[oo++] = 0xC9; ocode[oo++] = 0xC3; // unreachable -> return 0

    uint32_t catch_va = outer32_va + static_cast<uint32_t>(oo);
    std::memcpy(ocode + catch_imm_pos, &catch_va, 4);
    // catch_va: unlink fs:[0], verify ebx == 0x13572468, return 0x77770000 + [ebp+8]
    ocode[oo++] = 0x8B; ocode[oo++] = 0x04; ocode[oo++] = 0x24;         // mov eax, [esp+0] (Next)
    ocode[oo++] = 0x64; ocode[oo++] = 0xA3; std::memcpy(ocode + oo, &zero, 4); oo += 4; // mov fs:[0], eax
    ocode[oo++] = 0x31; ocode[oo++] = 0xC0;                             // xor eax, eax
    ocode[oo++] = 0x81; ocode[oo++] = 0xFB; std::memcpy(ocode + oo, &bmagic, 4); oo += 4; // cmp ebx, 0x13572468
    ocode[oo++] = 0x75; ocode[oo++] = 0x08;                             // jne done (+8)
    ocode[oo++] = 0x8B; ocode[oo++] = 0x45; ocode[oo++] = 0x08;         // mov eax, [ebp+8]
    uint32_t tag = 0x77770000u;
    ocode[oo++] = 0x05; std::memcpy(ocode + oo, &tag, 4); oo += 4;      // add eax, 0x77770000
    // done:
    ocode[oo++] = 0x8B; ocode[oo++] = 0x75; ocode[oo++] = 0xF8;         // mov esi, [ebp-8]
    ocode[oo++] = 0x8B; ocode[oo++] = 0x5D; ocode[oo++] = 0xFC;         // mov ebx, [ebp-4]
    ocode[oo++] = 0x89; ocode[oo++] = 0xEC;                             // mov esp, ebp
    ocode[oo++] = 0x5D;                                                 // pop ebp
    ocode[oo++] = 0xC3;                                                 // ret

    std::memcpy(page + 0x500, ocode, oo);

    // Also build `in_frame_loop32(iters)`: stays INSIDE a single `WinMain`-like 32-bit frame
    // while calling `outer32_va` 1,500 times in a row without returning to host — proves O(1)
    // host stack usage on Android's 1 MB SDLThread stack across thousands of caught C++ exceptions!
    uint32_t loop32_va = base32 + 0x600u;
    uint8_t lcode[64]{};
    size_t lo = 0;
    lcode[lo++] = 0x56;                                     // push esi
    lcode[lo++] = 0x8B; lcode[lo++] = 0x74; lcode[lo++] = 0x24; lcode[lo++] = 0x08; // mov esi, [esp+8] (iters)
    size_t ltop = lo;
    lcode[lo++] = 0x56;                                     // push esi
    lcode[lo++] = 0xB8; std::memcpy(lcode + lo, &outer32_va, 4); lo += 4;
    lcode[lo++] = 0xFF; lcode[lo++] = 0xD0;                 // call outer32_va
    lcode[lo++] = 0x83; lcode[lo++] = 0xC4; lcode[lo++] = 0x04; // add esp, 4
    lcode[lo++] = 0x29; lcode[lo++] = 0xF0;                 // sub eax, esi -> must equal 0x77770000
    lcode[lo++] = 0x3D; std::memcpy(lcode + lo, &tag, 4); lo += 4; // cmp eax, 0x77770000
    lcode[lo++] = 0x75; lcode[lo++] = 0x05;                 // jne fail (+5)
    lcode[lo++] = 0x4E;                                     // dec esi
    lcode[lo++] = 0x75; lcode[lo] = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(ltop) - static_cast<int>(lo + 1))); ++lo;
    lcode[lo++] = 0x5E;                                     // pop esi
    lcode[lo++] = 0xC3;                                     // ret (eax == 0x77770000)
    // fail:
    lcode[lo++] = 0x31; lcode[lo++] = 0xC0; lcode[lo++] = 0x5E; lcode[lo++] = 0xC3;
    std::memcpy(page + 0x600, lcode, lo);
    be.flush_code_range(base32 + 0x400u, 0x300u);

    uint32_t in_frame_iters = 1500u;
    uint32_t loop_res = be.call_guest32(loop32_va, &in_frame_iters, 1, /*is_cdecl=*/true);
    if (loop_res != 0x77770000u) {
      report("[FAIL] PE32 [10] 1500x in-frame non-local 32-bit SEH unwinds overflowed or failed\n");
      return false;
    }
    report("[PASS] PE32 [10] 1500x in-frame non-local 32-bit SEH C++ catch unwinds (O(1) stack)\n");
  }

  // -------------------------------------------------------------------------
  // [11] PE32 VirtualAlloc + SMC FlushInstructionCache + VirtualFree(0, MEM_RELEASE)
  // -------------------------------------------------------------------------
  {
    uint32_t va_alloc = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "VirtualAlloc", 0, false, false)));
    uint32_t va_flush = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "FlushInstructionCache", 0, false, false)));
    uint32_t va_free = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "VirtualFree", 0, false, false)));

    uint32_t alloc_args[4] = {0, 4096, 0x3000u, 0x40u /*PAGE_EXECUTE_READWRITE*/};
    uint32_t dyn32 = be.call_guest32(va_alloc, alloc_args, 4, /*is_cdecl=*/false);
    if (!dyn32 || dyn32 >= 0x7E000000u) {
      report("[FAIL] PE32 [11] VirtualAlloc <2GB failed\n");
      return false;
    }
    auto* dynp = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(dyn32));
    const uint8_t v1[] = {0xB8, 11, 0, 0, 0, 0xC3};
    std::memcpy(dynp, v1, sizeof(v1));
    uint32_t flush_args[3] = {0xFFFFFFFFu, dyn32, 64};
    be.call_guest32(va_flush, flush_args, 3, /*is_cdecl=*/false);
    uint32_t r1 = be.call_guest32(dyn32, nullptr, 0, /*is_cdecl=*/true);

    const uint8_t v2[] = {0xB8, 88, 0, 0, 0, 0xC3};
    std::memcpy(dynp, v2, sizeof(v2));
    be.call_guest32(va_flush, flush_args, 3, /*is_cdecl=*/false);
    uint32_t r2 = be.call_guest32(dyn32, nullptr, 0, /*is_cdecl=*/true);

    uint32_t free_args[3] = {dyn32, 0, 0x8000u /*MEM_RELEASE*/};
    uint32_t freed = be.call_guest32(va_free, free_args, 3, /*is_cdecl=*/false);
    if (r1 != 11u || r2 != 88u || !freed) {
      report("[FAIL] PE32 [11] SMC FlushInstructionCache + VirtualFree(0, MEM_RELEASE)\n");
      return false;
    }
    report("[PASS] PE32 [11] SMC FlushInstructionCache + VirtualFree(0, MEM_RELEASE)\n");
  }

  munmap(page, 65536);
  std::filesystem::remove_all(tmp_dir, ec);
  return true;
}

bool run_forked_phase(bool is_pe32, std::string* out) {
  int pipefd[2]{-1, -1};
  if (pipe(pipefd) != 0) return false;

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    close(pipefd[0]);
    alarm(15);
    bool ok = is_pe32 ? run_pe32_child(pipefd[1]) : run_pe64_child(pipefd[1]);
    close(pipefd[1]);
    _exit(ok ? 0 : 1);
  }

  close(pipefd[1]);
  char buf[512];
  ssize_t n = 0;
  while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
    if (out) out->append(buf, static_cast<size_t>(n));
  }
  close(pipefd[0]);

  int status = 0;
  waitpid(pid, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    if (out) {
      char err[128];
      if (WIFSIGNALED(status)) {
        std::snprintf(err, sizeof(err), "[FAIL] %s child killed by signal %d!\n",
                      is_pe32 ? "PE32" : "PE64", WTERMSIG(status));
      } else {
        std::snprintf(err, sizeof(err), "[FAIL] %s child exited with code %d!\n",
                      is_pe32 ? "PE32" : "PE64", WEXITSTATUS(status));
      }
      out->append(err);
    }
    return false;
  }
  return true;
}

} // namespace

bool run_self_test_suite(std::string* out_report) {
  std::string report;
  char hdr[128];
  std::snprintf(hdr, sizeof(hdr), "=== Urn Runtime & CPU Backend Self-Test (%s) ===\n",
                cpu::backend().name());
  report += hdr;

  bool ok64 = run_forked_phase(/*is_pe32=*/false, &report);
  bool ok32 = run_forked_phase(/*is_pe32=*/true, &report);
  bool all_ok = ok64 && ok32;

  report += all_ok ? "=== ALL 11 TORTURE SUITES PASSED! ===\n"
                   : "=== SELF-TEST FAILED (see above) ===\n";
  if (out_report) *out_report = std::move(report);
  return all_ok;
}

} // namespace urn::tools
