#pragma once

#if defined(URN_WITH_FEX)

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LongJump.h>

#include <csignal>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

namespace urn::cpu::fex_detail {

struct GuardedCallRetStack {
  uintptr_t alloc_base = 0;
  size_t    alloc_size = 0;
  uint64_t  default_sp = 0;

  void init(FEXCore::Core::InternalThreadState* th) {
    const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t body_sz = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
    alloc_size = body_sz + 2 * page_sz;
    void* raw = mmap(nullptr, alloc_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
      alloc_base = 0;
      alloc_size = 0;
      return;
    }
    alloc_base = reinterpret_cast<uintptr_t>(raw);
    void* usable = reinterpret_cast<void*>(alloc_base + page_sz);
    mprotect(usable, body_sz, PROT_READ | PROT_WRITE);
    // Place initial callret_sp in the middle so both upward (`push; ret` / `longjmp`)
    // and downward (`call` without `ret`) imbalances have megabytes of headroom before
    // touching either guard page.
    default_sp = static_cast<uint64_t>(alloc_base + page_sz + body_sz / 2);
    th->CallRetStackBase = usable;
    th->CurrentFrame->State.callret_sp = default_sp;
  }

  void destroy() {
    if (alloc_base && alloc_size) {
      munmap(reinterpret_cast<void*>(alloc_base), alloc_size);
    }
    alloc_base = 0;
    alloc_size = 0;
    default_sp = 0;
  }

  bool contains_fault(uintptr_t addr) const {
    return alloc_base != 0 && addr >= alloc_base && addr < alloc_base + alloc_size;
  }
};

#if defined(__aarch64__)
inline __uint128_t* find_arm64_uc_fprs(ucontext_t* uc) {
  constexpr uint32_t kFpsimdMagic = 0x46508001u;
  struct CtxHdr {
    uint32_t magic;
    uint32_t size;
  };
  size_t off = 0;
  while (off + sizeof(CtxHdr) <= sizeof(uc->uc_mcontext.__reserved)) {
    auto* hdr = reinterpret_cast<CtxHdr*>(&uc->uc_mcontext.__reserved[off]);
    if (hdr->magic == 0 || hdr->size == 0) break;
    if (hdr->magic == kFpsimdMagic && off + 16 + 32 * sizeof(__uint128_t) <= sizeof(uc->uc_mcontext.__reserved)) {
      return reinterpret_cast<__uint128_t*>(&uc->uc_mcontext.__reserved[off + 16]);
    }
    off += hdr->size;
  }
  return nullptr;
}
#endif

// Handles non-fatal internal FEX-Core runtime signals:
//  1. SIGBUS in JIT code -> ARM64 half-barrier TSO unaligned atomic emulation
//  2. SIGSEGV on Thread->JITGuardPage -> expands temporary JIT codegen buffer via RestartJump
//  3. SIGSEGV on CallRetStack guard pages -> re-centers X25 (REG_CALLRET_SP) to default_sp
inline bool handle_fex_internal_signal(int sig,
                                       siginfo_t* info,
                                       void* uctx_raw,
                                       FEXCore::Context::Context* ctx,
                                       FEXCore::Core::InternalThreadState* th,
                                       const GuardedCallRetStack& crs) {
#if defined(__aarch64__)
  if (!ctx || !th || !uctx_raw) return false;
  auto* uc = static_cast<ucontext_t*>(uctx_raw);
  const uintptr_t fault_addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;

  if (sig == SIGBUS && ctx->IsAddressInCodeBuffer(th, static_cast<uintptr_t>(uc->uc_mcontext.pc))) {
    auto res = FEXCore::ArchHelpers::Arm64::HandleUnalignedAccess(
        th,
        FEXCore::ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier,
        static_cast<uintptr_t>(uc->uc_mcontext.pc),
        reinterpret_cast<uint64_t*>(uc->uc_mcontext.regs),
        true);
    if (res.has_value()) {
      uc->uc_mcontext.pc += *res;
      return true;
    }
  }

  if (sig == SIGSEGV) {
    // 1. FEX JIT temporary emission buffer overflow -> restart compilation with larger buffer
    const size_t guard_span = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    if (th->JITGuardPage != 0 && fault_addr >= th->JITGuardPage &&
        fault_addr < th->JITGuardPage + (guard_span > 4096 ? guard_span : 4096)) {
      if (auto* fprs = find_arm64_uc_fprs(uc)) {
        // Note: on Linux/Android aarch64 sigcontext, `&regs[31]` is `sp`!
        FEXCore::UncheckedLongJump::ManuallyLoadJumpBuf(
            th->RestartJump,
            th->JITGuardOverflowArgument,
            reinterpret_cast<uint64_t*>(uc->uc_mcontext.regs),
            fprs,
            reinterpret_cast<uint64_t*>(&uc->uc_mcontext.pc));
        return true;
      }
    }

    // 2. Speculative CallRetStack guard page hit -> reset X25 (REG_CALLRET_SP) to midpoint
    if (crs.contains_fault(fault_addr)) {
      uc->uc_mcontext.regs[25] = crs.default_sp;
      th->CurrentFrame->State.callret_sp = crs.default_sp;
      return true;
    }
  }
#else
  (void)sig; (void)info; (void)uctx_raw; (void)ctx; (void)th; (void)crs;
#endif
  return false;
}

// Reconstructs a 1232-byte Windows x64 CONTEXT from a signal's `ucontext_t` + FEX thread state.
// Safe inside async signals (SIGRTMIN+5 BoehmGC suspension and SIGSEGV/SIGILL crash reports).
inline bool reconstruct_win64_context_from_signal(void* uctx_raw,
                                                  void* win64_ctx_out,
                                                  FEXCore::Context::Context* ctx,
                                                  FEXCore::Core::InternalThreadState* th,
                                                  const FEXCore::SignalDelegatorConfig& sig_cfg) {
  if (!win64_ctx_out || !ctx || !th) return false;
  auto* out = static_cast<uint8_t*>(win64_ctx_out);
  std::memset(out, 0, 1232);

  uint32_t ctx_flags = 0x0010000Bu; // CONTEXT_AMD64 | CONTROL | INTEGER | SEGMENTS
  std::memcpy(out + 0x30, &ctx_flags, 4);

  auto& st = th->CurrentFrame->State;
  uint64_t gregs[16];
  std::memcpy(gregs, st.gregs, sizeof(gregs));
  uint64_t guest_rip = st.rip;
  uint32_t eflags = 0x202u;

#if defined(__aarch64__)
  if (uctx_raw) {
    auto* uc = static_cast<ucontext_t*>(uctx_raw);
    const uint64_t host_pc = static_cast<uint64_t>(uc->uc_mcontext.pc);
    const bool in_jit = (th->CurrentFrame->InSyscallInfo == 0) &&
                        ctx->IsAddressInCodeBuffer(th, static_cast<uintptr_t>(host_pc));
    if (in_jit) {
      // Extract live x86/x86_64 GPRs directly from FEX's ARM64 Static Register Allocation (SRA)
      for (size_t i = 0; i < sig_cfg.SRAGPRCount && i < 16; ++i) {
        uint8_t arm_reg = sig_cfg.SRAGPRMapping[i];
        if (arm_reg < 31) {
          gregs[i] = static_cast<uint64_t>(uc->uc_mcontext.regs[arm_reg]);
        }
      }
      uint64_t restored = ctx->RestoreRIPFromHostPC(th, host_pc);
      if (restored) guest_rip = restored;
      eflags = ctx->ReconstructCompactedEFLAGS(
          th, true, reinterpret_cast<const uint64_t*>(uc->uc_mcontext.regs), uc->uc_mcontext.pstate);
    } else {
      eflags = ctx->ReconstructCompactedEFLAGS(th, false, nullptr, 0);
    }
  }
#else
  (void)uctx_raw; (void)sig_cfg;
#endif

  auto wr64 = [&](size_t off, uint64_t v) { std::memcpy(out + off, &v, 8); };
  std::memcpy(out + 0x44, &eflags, 4);
  wr64(0x78, gregs[FEXCore::X86State::REG_RAX]);
  wr64(0x80, gregs[FEXCore::X86State::REG_RCX]);
  wr64(0x88, gregs[FEXCore::X86State::REG_RDX]);
  wr64(0x90, gregs[FEXCore::X86State::REG_RBX]);
  wr64(0x98, gregs[FEXCore::X86State::REG_RSP]);
  wr64(0xA0, gregs[FEXCore::X86State::REG_RBP]);
  wr64(0xA8, gregs[FEXCore::X86State::REG_RSI]);
  wr64(0xB0, gregs[FEXCore::X86State::REG_RDI]);
  wr64(0xB8, gregs[FEXCore::X86State::REG_R8]);
  wr64(0xC0, gregs[FEXCore::X86State::REG_R9]);
  wr64(0xC8, gregs[FEXCore::X86State::REG_R10]);
  wr64(0xD0, gregs[FEXCore::X86State::REG_R11]);
  wr64(0xD8, gregs[FEXCore::X86State::REG_R12]);
  wr64(0xE0, gregs[FEXCore::X86State::REG_R13]);
  wr64(0xE8, gregs[FEXCore::X86State::REG_R14]);
  wr64(0xF0, gregs[FEXCore::X86State::REG_R15]);
  wr64(0xF8, guest_rip);
  return true;
}

} // namespace urn::cpu::fex_detail

#endif // defined(URN_WITH_FEX)
