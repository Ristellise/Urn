#include "cpu/exec_backend.hpp"
#include "cpu/win64_ctx.hpp"
#include "cpu/win64_seh.hpp"
#include "cpu/win32_ctx.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "runtime/runtime.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__linux__) && defined(URN_HOST_X86_64)
#include <asm/prctl.h>
#endif

namespace urn::cpu {

namespace {
Win64PEB g_peb{};
alignas(16) uint8_t g_proc_params[1024]{};
bool g_peb_ready = false;

thread_local Win64TEB* t_teb = nullptr;

void crash_signal_handler(int sig, siginfo_t* info, void* uctx_raw) {
  // Let emulated CPU backend (FEX-Core) handle non-fatal internal JIT signals first
  // (SIGBUS unaligned atomics, JITGuardPage buffer growth, CallRetStack guard rebalance).
  if (backend().try_handle_signal(sig, info, uctx_raw)) {
    return;
  }
  if (try_dispatch_win32_seh_signal(sig, info, uctx_raw)) {
    return;
  }
  if (try_dispatch_win64_veh_signal(sig, info, uctx_raw)) {
    return;
  }

#if defined(__linux__) && defined(URN_HOST_X86_64)
  // If we faulted while executing 32-bit guest code (FS = LDT selector -> TEB32),
  // restore glibc's 64-bit FS_BASE immediately via %gs:0x16A0 before using any C++/libc!
  {
    uint64_t host_fs = 0;
    __asm__ volatile("movq %%gs:0x16a0, %0" : "=r"(host_fs));
    if (host_fs != 0) {
      syscall(SYS_arch_prctl, ARCH_SET_FS, host_fs);
    }
  }
#endif
  static std::atomic<bool> s_in_crash{false};
  if (s_in_crash.exchange(true)) {
    std::_Exit(128 + sig);
  }
  const char* sig_name = "SIG?";
  switch (sig) {
    case SIGSEGV: sig_name = "SIGSEGV"; break;
    case SIGILL:  sig_name = "SIGILL";  break;
    case SIGBUS:  sig_name = "SIGBUS";  break;
    case SIGFPE:  sig_name = "SIGFPE";  break;
    case SIGTRAP: sig_name = "SIGTRAP"; break;
    case SIGABRT: sig_name = "SIGABRT"; break;
  }

  crash::CrashContext cctx;
  cctx.kind = std::string("SIGNAL ") + sig_name;

#if defined(URN_HOST_X86_64)
  auto* uc = static_cast<ucontext_t*>(uctx_raw);
  auto& g = uc->uc_mcontext.gregs;
  cctx.regs.valid = true;
  cctx.regs.rip = static_cast<uint64_t>(g[REG_RIP]);
  cctx.regs.rsp = static_cast<uint64_t>(g[REG_RSP]);
  cctx.regs.rbp = static_cast<uint64_t>(g[REG_RBP]);
  cctx.regs.rax = static_cast<uint64_t>(g[REG_RAX]);
  cctx.regs.rbx = static_cast<uint64_t>(g[REG_RBX]);
  cctx.regs.rcx = static_cast<uint64_t>(g[REG_RCX]);
  cctx.regs.rdx = static_cast<uint64_t>(g[REG_RDX]);
  cctx.regs.rsi = static_cast<uint64_t>(g[REG_RSI]);
  cctx.regs.rdi = static_cast<uint64_t>(g[REG_RDI]);
  cctx.regs.r8  = static_cast<uint64_t>(g[REG_R8]);
  cctx.regs.r9  = static_cast<uint64_t>(g[REG_R9]);
  cctx.regs.r10 = static_cast<uint64_t>(g[REG_R10]);
  cctx.regs.r11 = static_cast<uint64_t>(g[REG_R11]);
  cctx.regs.r12 = static_cast<uint64_t>(g[REG_R12]);
  cctx.regs.r13 = static_cast<uint64_t>(g[REG_R13]);
  cctx.regs.r14 = static_cast<uint64_t>(g[REG_R14]);
  cctx.regs.r15 = static_cast<uint64_t>(g[REG_R15]);
  cctx.regs.eflags = static_cast<uint64_t>(g[REG_EFL]);
  cctx.regs.fault_addr = reinterpret_cast<uint64_t>(info ? info->si_addr : nullptr);
  cctx.regs.si_code = info ? info->si_code : 0;

  std::string loc = win32::Runtime::instance().format_guest_address(cctx.regs.rip);
  char sbuf[256];
  std::snprintf(sbuf, sizeof(sbuf), "%s at %s (FaultAddr=0x%llx)",
                sig_name, loc.c_str(), static_cast<unsigned long long>(cctx.regs.fault_addr));
  cctx.summary = sbuf;
#elif defined(URN_HOST_ARM64)
  auto* uc = static_cast<ucontext_t*>(uctx_raw);
  cctx.regs.valid = true;
  uint64_t host_pc = static_cast<uint64_t>(uc->uc_mcontext.pc);
  alignas(16) uint8_t wctx[1232]{};
  if (backend().capture_signal_context(uctx_raw, wctx)) {
    auto rd64 = [&](size_t off) { uint64_t v = 0; std::memcpy(&v, wctx + off, 8); return v; };
    uint32_t efl = 0;
    std::memcpy(&efl, wctx + 0x44, 4);
    cctx.regs.eflags = efl;
    cctx.regs.rax = rd64(0x78); cctx.regs.rcx = rd64(0x80);
    cctx.regs.rdx = rd64(0x88); cctx.regs.rbx = rd64(0x90);
    cctx.regs.rsp = rd64(0x98); cctx.regs.rbp = rd64(0xA0);
    cctx.regs.rsi = rd64(0xA8); cctx.regs.rdi = rd64(0xB0);
    cctx.regs.r8  = rd64(0xB8); cctx.regs.r9  = rd64(0xC0);
    cctx.regs.r10 = rd64(0xC8); cctx.regs.r11 = rd64(0xD0);
    cctx.regs.r12 = rd64(0xD8); cctx.regs.r13 = rd64(0xE0);
    cctx.regs.r14 = rd64(0xE8); cctx.regs.r15 = rd64(0xF0);
    cctx.regs.rip = rd64(0xF8);
  } else {
    cctx.regs.rip = backend().restore_guest_rip(host_pc);
    cctx.regs.rsp = static_cast<uint64_t>(uc->uc_mcontext.sp);
    cctx.regs.rbp = static_cast<uint64_t>(uc->uc_mcontext.regs[29]);
  }
  cctx.regs.fault_addr = info ? reinterpret_cast<uint64_t>(info->si_addr) : 0;
  cctx.regs.si_code = info ? info->si_code : 0;
  std::string loc = win32::Runtime::instance().format_guest_address(cctx.regs.rip);
  char sbuf[256];
  std::snprintf(sbuf, sizeof(sbuf), "%s at %s (host_pc=0x%llx FaultAddr=0x%llx si_code=%d)",
                sig_name, loc.c_str(),
                static_cast<unsigned long long>(host_pc),
                static_cast<unsigned long long>(cctx.regs.fault_addr),
                cctx.regs.si_code);
  cctx.summary = sbuf;
#else
  (void)info;
  (void)uctx_raw;
  cctx.summary = sig_name;
#endif
  crash::write_crash_report(cctx);
  std::_Exit(128 + sig);
}

} // namespace

Win64PEB* init_process_peb(uint64_t main_image_base) {
  if (!g_peb_ready) {
    std::memset(&g_peb, 0, sizeof(g_peb));
    g_peb.BeingDebugged = 0;
    g_peb.ImageBaseAddress = main_image_base;
    g_peb.ProcessParameters = reinterpret_cast<uint64_t>(g_proc_params);
    // Use a distinct magic heap handle for GetProcessHeap()
    g_peb.ProcessHeap = 0x00000000CAFE0001ULL;
    g_peb_ready = true;
  } else if (main_image_base != 0) {
    g_peb.ImageBaseAddress = main_image_base;
  }
  return &g_peb;
}

Win64PEB* get_process_peb() {
  if (!g_peb_ready) {
    return init_process_peb(0);
  }
  return &g_peb;
}

Win64TEB* init_current_thread_teb() {
  if (t_teb) {
    return t_teb;
  }

  auto* teb = new Win64TEB{};
  teb->Self = teb;
  teb->ProcessEnvironmentBlock = get_process_peb();
  teb->ClientIdUniqueProcess = static_cast<uint64_t>(getpid());
  teb->ClientIdUniqueThread  = static_cast<uint64_t>(syscall(SYS_gettid));

  // Query real pthread stack bounds for BoehmGC / IL2CPP stack root scanning!
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    void* stack_addr = nullptr;
    size_t stack_size = 0;
    if (pthread_attr_getstack(&attr, &stack_addr, &stack_size) == 0 && stack_addr && stack_size > 0) {
      teb->StackLimit = reinterpret_cast<uint64_t>(stack_addr);
      teb->StackBase  = reinterpret_cast<uint64_t>(stack_addr) + stack_size;
    }
    pthread_attr_destroy(&attr);
  }

  // Allocate static TLS module pointer table (up to 256 modules)
  teb->ThreadLocalStoragePointer = new void*[256]();

#if defined(__linux__) && defined(URN_HOST_X86_64)
  if (syscall(SYS_arch_prctl, ARCH_SET_GS, reinterpret_cast<uintptr_t>(teb)) != 0) {
    URN_ERROR("cpu", "ARCH_SET_GS failed for TEB %p!", static_cast<void*>(teb));
  }
#endif

  t_teb = teb;
  win32::Runtime::instance().init_thread_static_tls(teb);
  return teb;
}

Win64TEB* current_teb() {
  if (!t_teb) {
    return init_current_thread_teb();
  }
  return t_teb;
}

Win64TEB* try_current_teb() {
  return t_teb;
}

uint32_t get_last_error() {
  auto* t = current_teb();
  if (t->Wow32Teb32Ptr) {
    return reinterpret_cast<Win32TEB*>(t->Wow32Teb32Ptr)->LastErrorValue;
  }
  return t->LastErrorValue;
}

void set_last_error(uint32_t err) {
  auto* t = current_teb();
  t->LastErrorValue = err;
  if (t->Wow32Teb32Ptr) {
    reinterpret_cast<Win32TEB*>(t->Wow32Teb32Ptr)->LastErrorValue = err;
  }
}

void install_exception_handlers() {
  // Allocate an alternate signal stack so stack overflows or tight guest stacks never break diagnostics
  stack_t ss{};
  ss.ss_size = 256 * 1024;
  ss.ss_sp = std::malloc(ss.ss_size);
  ss.ss_flags = 0;
  if (ss.ss_sp) {
    sigaltstack(&ss, nullptr);
  }

  struct sigaction sa{};
  sa.sa_sigaction = crash_signal_handler;
  sigemptyset(&sa.sa_mask);
  // Keep SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGTRAP on the thread's real stack (not heap sigaltstack)
  // so Win64 VEH handlers (Mono JIT / BoehmGC) see consistent StackBase/GC_stackbottom!
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;

  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGILL,  &sa, nullptr);
  sigaction(SIGBUS,  &sa, nullptr);
  sigaction(SIGFPE,  &sa, nullptr);
  sigaction(SIGTRAP, &sa, nullptr);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigaction(SIGABRT, &sa, nullptr);
}

} // namespace urn::cpu
