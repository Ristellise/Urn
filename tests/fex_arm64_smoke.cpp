#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/win64_ctx.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static void smoke_sig(int sig, siginfo_t* si, void* uctx) {
  auto* uc = static_cast<ucontext_t*>(uctx);
  uint64_t pc = uc->uc_mcontext.pc;
  uint64_t lr = uc->uc_mcontext.regs[30];
  uint64_t sysno = uc->uc_mcontext.regs[8];
  Dl_info dli{}, dli_lr{};
  dladdr(reinterpret_cast<void*>(pc), &dli);
  dladdr(reinterpret_cast<void*>(lr), &dli_lr);
  std::fprintf(stderr, "[SMOKE SIG %d] fault=%p pc=0x%llx lr=0x%llx x0=0x%llx\n",
               sig, si->si_addr, static_cast<unsigned long long>(pc),
               static_cast<unsigned long long>(lr),
               static_cast<unsigned long long>(uc->uc_mcontext.regs[0]));
  if (lr > 0x10000) {
    auto* ins = reinterpret_cast<const uint32_t*>(lr - 40);
    std::fprintf(stderr, "  ins@lr-40: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                 ins[0], ins[1], ins[2], ins[3], ins[4], ins[5], ins[6], ins[7], ins[8], ins[9]);
  }
  _exit(128 + sig);
}

// Minimal standalone stubs so fex_arm64_smoke links without the full Win32/SDL3/FFmpeg runtime
namespace urn::crash {
void record_log_line(const char*) {}
std::filesystem::path write_crash_report(const CrashContext&) { return {}; }
}
namespace urn::pe {
LoadedModule::~LoadedModule() = default;
}
namespace urn::win32 {
Runtime& Runtime::instance() { static Runtime rt; return rt; }
void Runtime::init_thread_static_tls(cpu::Win64TEB*) {}
}

// Minimal standalone dispatch stub for smoke test (PE64 + PE32 thunk verification)
extern "C" void urn_win32_thunk_dispatch_c(urn::cpu::Guest32Regs* regs) {
  uint32_t ret_eip = *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(regs->esp + 4));
  uint32_t arg0    = *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(regs->esp + 8));
  uint32_t arg1    = *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(regs->esp + 12));
  regs->eax = arg0 * 10u + arg1;
  regs->edx = 0;
  regs->esp = regs->esp + 16; // pop thunk_id + ret_eip + 2 stdcall args
  regs->eip = ret_eip;
}

static int64_t host_add_scaled(int64_t a, int64_t b, double scale, int64_t c, int64_t d) {
  return static_cast<int64_t>((a + b) * scale) + c + d;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);
  struct sigaction sa{};
  sa.sa_sigaction = smoke_sig;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGILL, &sa, nullptr);
  sigaction(SIGABRT, &sa, nullptr);
  sigaction(SIGALRM, &sa, nullptr);
  alarm(1);
  std::printf("[urn-fex-smoke] Starting FexArm64Backend smoke test on ARM64...\n");

  auto& be = urn::cpu::backend();
  std::printf("[urn-fex-smoke] Backend: %s (emulated=%d)\n", be.name(), be.is_emulated() ? 1 : 0);

  be.init_process(/*is_32bit=*/false, 0x0000000140000000ULL);
  auto* teb64 = be.init_thread_teb64();
  teb64->LastErrorValue = 0x1337u;

  // 1. Allocate a Win64 -> ARM64 compile-time marshaled thunk for host_add_scaled(a, b, scale, c, d)
  using FnPtr = int64_t (*)(int64_t, int64_t, double, int64_t, int64_t);
  void* host_thunk = be.alloc_host64_thunk(
      reinterpret_cast<void*>(&host_add_scaled),
      &urn::cpu::win64_marshal_trampoline<FnPtr, int64_t, int64_t, int64_t, double, int64_t, int64_t>);

  // 2. Emit real x86_64 machine code in executable memory:
  //    uint64_t guest_fn(uint64_t a0 /*rcx*/, uint64_t a1 /*rdx*/, uint64_t thunk_va /*r8*/, uint64_t unused /*r9*/) {
  //      // Reads TEB64->LastErrorValue via `mov eax, gs:[0x68]`!
  //      // Calls host_add_scaled(a0, a1, 2.5, gs:[0x68], 7) using Microsoft x64 ABI!
  //      return host_add_scaled(a0, a1, 2.5, teb->LastErrorValue, 7);
  //    }
  auto* code = static_cast<uint8_t*>(mmap(nullptr, 4096,
                                          PROT_READ | PROT_WRITE | PROT_EXEC,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  // Store 2.5 double right after code at offset +0x100
  double scale_val = 2.5;
  std::memcpy(code + 0x100, &scale_val, sizeof(double));
  uint64_t scale_addr = reinterpret_cast<uint64_t>(code + 0x100);

  uint8_t prog[] = {
    0x48, 0x83, 0xEC, 0x38,                               // sub rsp, 0x38 (shadow[32] + arg5[8] + align[8] + ret)
    0x4D, 0x89, 0xC3,                                     // mov r11, r8 (REX.WRB=0x4D -> reg=r8, rm=r11!)
    0x65, 0x44, 0x8B, 0x0C, 0x25, 0x68, 0x00, 0x00, 0x00, // mov r9d, dword ptr gs:[0x68]  (arg3 = LastErrorValue!)
    0x48, 0xB8, 0,0,0,0,0,0,0,0,                          // movabs rax, scale_addr
    0xF2, 0x0F, 0x10, 0x10,                               // movsd xmm2, [rax]             (arg2 = 2.5 in XMM2!)
    0x48, 0xC7, 0x44, 0x24, 0x20, 0x07, 0x00, 0x00, 0x00, // mov qword ptr [rsp+0x20], 7   (arg4 = 7 on stack!)
    0x41, 0xFF, 0xD3,                                     // call r11                      (invoke ARM64 C++!)
    0x48, 0x83, 0xC4, 0x38,                               // add rsp, 0x38
    0xC3                                                  // ret
  };
  std::memcpy(prog + 18, &scale_addr, 8);
  std::memcpy(code, prog, sizeof(prog));
  be.flush_code_range(reinterpret_cast<uintptr_t>(code), 4096);

  uint64_t got = be.call_guest64(reinterpret_cast<uint64_t>(code),
                                 100, 40,
                                 reinterpret_cast<uint64_t>(host_thunk), 0);
  // Expected: (100 + 40) * 2.5 + 0x1337 (4919) + 7 = 350 + 4919 + 7 = 5276
  uint64_t expected = static_cast<uint64_t>(host_add_scaled(100, 40, 2.5, 0x1337, 7));

  std::printf("[urn-fex-smoke] Guest x86_64 -> GS:[0x68] + Win64 ABI -> ARM64 C++ -> Guest ret:\n");
  std::printf("[urn-fex-smoke]   got      = %llu\n", static_cast<unsigned long long>(got));
  std::printf("[urn-fex-smoke]   expected = %llu\n", static_cast<unsigned long long>(expected));
  std::printf("[urn-fex-smoke]   STATUS   = %s\n", (got == expected) ? "PASS!" : "FAIL!");
  return (got == expected) ? 0 : 1;
}
