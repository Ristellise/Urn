#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "win32/lowmem32.hpp"
#include "common/log.hpp"

#if defined(URN_WITH_FEX)

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>

#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

// FEXCore embedder allocator hooks — forward directly to Android Bionic / host allocator.
namespace FEXCore::Allocator {
void* malloc(size_t size) { return std::malloc(size); }
void* calloc(size_t n, size_t size) { return std::calloc(n, size); }
void* memalign(size_t align, size_t s) {
  void* p = nullptr;
  if (align < sizeof(void*)) align = sizeof(void*);
  return (::posix_memalign(&p, align, s) == 0) ? p : nullptr;
}
void* valloc(size_t size) { return memalign(static_cast<size_t>(sysconf(_SC_PAGESIZE)), size); }
int posix_memalign(void** r, size_t a, size_t s) { return ::posix_memalign(r, a, s); }
void* realloc(void* ptr, size_t size) { return std::realloc(ptr, size); }
void free(void* ptr) { std::free(ptr); }
size_t malloc_usable_size(void* ptr) { return ::malloc_usable_size(ptr); }
void* aligned_alloc(size_t a, size_t s) { return memalign(a, s); }
void aligned_free(void* ptr) { std::free(ptr); }
void SetupAllocatorHooks(void* (*)(void*, size_t, int, int, int, off_t), int (*)(void*, size_t)) {}
void InitializeAllocator(size_t) {}
} // namespace FEXCore::Allocator

extern "C" void urn_win32_thunk_dispatch_c(urn::cpu::Guest32Regs* regs);

namespace urn::cpu {

namespace {

constexpr uint32_t kFexReturnSentinel = 0xFFFFFFFFu;
constexpr uint32_t kFexThunk64Base    = 0x00010000u;
constexpr uint32_t kFexThunk32Base    = 0x00020000u;
constexpr size_t   kFexStubArenaSize  = 2 * 1024 * 1024;
constexpr size_t   kFexStubStride     = 16;

struct Host64ThunkEntry {
  void* host_fn = nullptr;
  Win64MarshalFn marshaler = nullptr;
  void* stub_va = nullptr;
};

class FexArm64Backend;

// Bridges FEX-Core guest `syscall` (64-bit) / `int 0x80` (32-bit) directly into Urn's
// native ARM64 C++20 Win32, COM, DXVK-Native, SDL3, Cairo, and FFmpeg shims.
class UrnFexSyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  explicit UrnFexSyscallHandler(FexArm64Backend* owner) : owner_(owner) {}

  void HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) override;

  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
      FEXCore::Core::InternalThreadState* /*Thread*/, uint64_t Address) override {
    return {Address & ~0xFFFULL, 0x1000, true};
  }

  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
      FEXCore::Core::InternalThreadState* /*Thread*/, uint64_t /*GuestAddr*/) override {
    return std::nullopt;
  }

private:
  FexArm64Backend* owner_;
};

class UrnFexSignalDelegator final : public FEXCore::SignalDelegator {
public:
  explicit UrnFexSignalDelegator(uintptr_t cb_ret) : cb_ret_(cb_ret) {}
  uintptr_t GetThunkCallbackRET() const override { return cb_ret_; }
private:
  uintptr_t cb_ret_;
};

class FexArm64Backend final : public ExecutionBackend {
public:
  const char* name() const override { return "fex-arm64"; }
  bool is_emulated() const override { return true; }

  void ensure_stub_arena() {
    if (stub_arena_) return;
    stub_arena_ = static_cast<uint8_t*>(win32::alloc_low32_pages(kFexStubArenaSize, 0, PROT_READ | PROT_WRITE | PROT_EXEC));
    if (!stub_arena_) {
      stub_arena_ = static_cast<uint8_t*>(mmap(nullptr, kFexStubArenaSize,
                                               PROT_READ | PROT_WRITE | PROT_EXEC,
                                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    }
    // Reserve FEX built-in CallbackReturn stub (`0F 3E`) at offset 0 for both PE64 & PE32,
    // plus a 4-byte 32-bit call trampoline at offset 8 (`89 DC FF E0` = mov esp, ebx; jmp eax)
    // so ExecuteJITCallback's 8-byte stack write never clobbers 32-bit [esp+4] arg0!
    ret_stub64_ = reinterpret_cast<uint64_t>(stub_arena_ + 0);
    ret_stub32_ = static_cast<uint32_t>(ret_stub64_);
    stub_arena_[0] = 0x0F;
    stub_arena_[1] = 0x3E;
    enter32_stub_ = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(stub_arena_ + 8));
    stub_arena_[8]  = 0x89;
    stub_arena_[9]  = 0xCC; // mov esp, ecx (caller-saved! preserves callee-saved EBX!)
    stub_arena_[10] = 0xFF;
    stub_arena_[11] = 0xE0; // jmp eax
    stub_used_ = 16;
  }

  void init_process(bool is_32bit, uint64_t image_base) override {
    std::lock_guard<std::mutex> lock(mtx_);
    is_32bit_ = is_32bit;
    init_process_peb(image_base);
    if (is_32bit) init_process_peb32(static_cast<uint32_t>(image_base));

    ensure_stub_arena();

    // Initialize GDT descriptors for 64-bit CS (0x33 -> slot 6, L=1) and 32-bit CS (0x23 -> slot 4, D=1)
    std::memset(gdt_, 0, sizeof(gdt_));
    gdt_[6].L = 1; // 64-bit long mode CS (0x33)
    gdt_[6].P = 1;
    gdt_[4].D = 1; // 32-bit compat/x86 CS (0x23)
    gdt_[4].P = 1;
    gdt_[5].D = 1; // flat data DS/ES/SS (0x2B)
    gdt_[5].P = 1;

    // Disable Android Bionic TBI heap pointer tagging (0xb4...) so all malloc/HeapAlloc pointers
    // are clean canonical 48-bit x86_64 addresses expected by Unity/IL2CPP/BoehmGC!
#ifdef __ANDROID__
    mallopt(-204 /*M_BIONIC_SET_HEAP_TAGGING_LEVEL*/, 0);
#endif

    // Note: Do NOT call FEXCore::Allocator::SetupHooks() here — Create64BitAllocator() reserves
    // the entire >4GB VA space for Linux 32-bit emulation and starves 64-bit Unity VirtualAlloc()!
    // FEXCore::Allocator::mmap/munmap already default directly to ::mmap/::munmap.
    FEXCore::Config::Initialize();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, is_32bit ? "0" : "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "5000");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_X87REDUCEDPRECISION, "1");
    // Keep TSO enabled with fast ARM64 RCPC half-barriers so multithreaded Unity Job/Gfx queues never tear!
    FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_HALFBARRIERTSOENABLED, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_VECTORTSOENABLED, "0");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MEMCPYSETTSOENABLED, "0");
    FEXCore::HostFeatures features{};
    features.DCacheLineLog2 = 4; // 64-byte cache line
    features.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Linux;
    features.ProcessFeatures.Is64BitMode = is_32bit ? 0 : 1;
    features.ProcessPID = static_cast<uint32_t>(getpid());
    features.CPUMIDRs.resize(8, 0);
#if defined(__aarch64__)
    unsigned long hwcap  = getauxval(AT_HWCAP);
    unsigned long hwcap2 = getauxval(AT_HWCAP2);
    if (hwcap & (1UL << 3))  features.SupportsAES = 1;
    if (hwcap & (1UL << 4))  features.SupportsPMULL_128Bit = 1;
    if (hwcap & (1UL << 6))  features.SupportsSHA = 1;
    if (hwcap & (1UL << 7))  features.SupportsCRC = 1;
    if (hwcap & (1UL << 8))  features.SupportsAtomics = 1;
    if (hwcap & (1UL << 16)) features.SupportsFCMA = 1;
    if (hwcap & (1UL << 17)) features.SupportsRCPC = 1;
    if (hwcap & (1UL << 20)) features.SupportsDotProd = 1;
    if (hwcap & (1UL << 23)) features.SupportsTSOImm9 = 1;
    if (hwcap & (1UL << 27)) features.SupportsFlagM = 1;
    if (hwcap2 & (1UL << 7)) features.SupportsFlagM2 = 1;
    if (hwcap2 & (1UL << 8)) features.SupportsFRINTTS = 1;
    (void)hwcap2;
#endif
    ctx_ = FEXCore::Context::Context::CreateNewContext(features);
    sig_delegator_ = std::make_unique<UrnFexSignalDelegator>(static_cast<uintptr_t>(ret_stub64_));
    syscall_handler_ = std::make_unique<UrnFexSyscallHandler>(this);
    ctx_->SetSignalDelegator(sig_delegator_.get());
    ctx_->SetSyscallHandler(syscall_handler_.get());
    ctx_->InitCore();
    install_sigbus_handler();

    URN_INFO("fex", "Initialized FexArm64Backend (mode=%s, ret64=0x%llx, ret32=0x%x)",
             is_32bit ? "PE32/x86" : "PE64/x86_64",
             static_cast<unsigned long long>(ret_stub64_), ret_stub32_);
  }

  Win64TEB* init_thread_teb64() override {
    auto* teb = init_current_thread_teb();
    ensure_fex_thread();
    if (t_fex_thread_) {
      t_fex_thread_->CurrentFrame->State.gs_cached = reinterpret_cast<uint64_t>(teb);
      if (t_guest_stack_base_) {
        teb->StackBase  = t_guest_stack_base_ + t_guest_stack_size_;
        teb->StackLimit = t_guest_stack_base_;
      }
    }
    return teb;
  }

  Win32TEB* init_thread_teb32() override {
    auto* teb32 = init_current_thread_teb32();
    ensure_fex_thread();
    if (t_fex_thread_) {
      t_fex_thread_->CurrentFrame->State.fs_cached = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(teb32));
    }
    return teb32;
  }

  void cleanup_thread_teb32() override {
    if (t_fex_thread_ && ctx_) {
      ctx_->DestroyThread(t_fex_thread_);
      t_fex_thread_ = nullptr;
    }
    cleanup_current_thread_teb32();
  }

  uint64_t call_guest64(uint64_t entry_va,
                        uint64_t a0,
                        uint64_t a1,
                        uint64_t a2,
                        uint64_t a3) override {
    auto* th = ensure_fex_thread();
    auto& st = th->CurrentFrame->State;

    uint64_t saved_gregs[16];
    std::memcpy(saved_gregs, st.gregs, sizeof(saved_gregs));
    uint64_t saved_rip = st.rip;

    // Reserve Win64 32-byte shadow space; FEX ExecuteJITCallback subtracts 16 & writes ThunkCallbackRet at [rsp]
    uint64_t rsp = (st.gregs[FEXCore::X86State::REG_RSP] - 48ULL) & ~0xFULL;
    st.gregs[FEXCore::X86State::REG_RSP] = rsp;
    st.gregs[FEXCore::X86State::REG_RCX] = a0;
    st.gregs[FEXCore::X86State::REG_RDX] = a1;
    st.gregs[FEXCore::X86State::REG_R8]  = a2;
    st.gregs[FEXCore::X86State::REG_R9]  = a3;
    st.rip = entry_va;

    ctx_->HandleCallback(th, entry_va);

    uint64_t result = st.gregs[FEXCore::X86State::REG_RAX];
    std::memcpy(st.gregs, saved_gregs, sizeof(saved_gregs));
    st.rip = saved_rip;
    return result;
  }

  uint32_t call_guest32(uint32_t entry_va,
                        const uint32_t* args,
                        int nargs,
                        bool is_cdecl,
                        uint32_t* out_edx) override {
    auto* th = ensure_fex_thread();
    auto& st = th->CurrentFrame->State;

    uint64_t saved_gregs[16];
    std::memcpy(saved_gregs, st.gregs, sizeof(saved_gregs));
    auto saved_xmm = st.xmm;
    uint64_t saved_rip = st.rip;

    uint32_t cur_esp = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RSP]);
    auto* t64 = current_teb();
    uint32_t base_esp = (t64 && t64->Wow32SavedEsp32 != 0 && t64->Wow32SavedEsp32 < cur_esp)
        ? t64->Wow32SavedEsp32 : cur_esp;
    uint32_t esp = (base_esp - 64u) & ~0xFu;
    for (int i = nargs - 1; i >= 0; --i) {
      esp -= 4;
      *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(esp)) = args[i];
    }
    esp -= 4;
    *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(esp)) = ret_stub32_;

    // Enter via enter32_stub_ (`mov esp, ecx; jmp eax`) using ONLY caller-saved EAX/ECX
    // so callee-saved EBX/ESI/EDI/EBP stay intact if a 32-bit SEH handler jumps to catch!
    st.gregs[FEXCore::X86State::REG_RAX] = entry_va;
    st.gregs[FEXCore::X86State::REG_RCX] = esp;
    st.gregs[FEXCore::X86State::REG_RSP] = esp - 32u;
    st.rip = enter32_stub_;

    ctx_->HandleCallback(th, enter32_stub_);

    uint32_t eax = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RAX]);
    if (out_edx) *out_edx = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RDX]);
    (void)is_cdecl;
    std::memcpy(st.gregs, saved_gregs, sizeof(saved_gregs));
    st.xmm = saved_xmm;
    st.rip = saved_rip;
    return eax;
  }

  void* alloc_host64_thunk(void* host_fn, Win64MarshalFn marshaler) override {
    std::lock_guard<std::mutex> lock(mtx_);
    ensure_stub_arena();
    if (!stub_arena_ || stub_used_ + kFexStubStride > kFexStubArenaSize) return nullptr;
    uint32_t id = kFexThunk64Base + static_cast<uint32_t>(thunks64_.size());
    uint8_t* p = stub_arena_ + stub_used_;
    stub_used_ += kFexStubStride;

    // 11-byte x86_64 guest->host thunk:
    //   49 89 CA           mov r10, rcx   (preserve Win64 arg0 since syscall overwrites RCX!)
    //   B8 <id:32>         mov eax, id
    //   0F 05              syscall        -> UrnFexSyscallHandler::HandleSyscall
    //   C3                 ret
    p[0] = 0x49; p[1] = 0x89; p[2] = 0xCA;
    p[3] = 0xB8;
    std::memcpy(p + 4, &id, 4);
    p[8] = 0x0F; p[9] = 0x05;
    p[10] = 0xC3;

    thunks64_.push_back(Host64ThunkEntry{host_fn, marshaler, p});
    return p;
  }

  uint32_t alloc_host32_thunk(uint32_t thunk_id) override {
    std::lock_guard<std::mutex> lock(mtx_);
    ensure_stub_arena();
    if (!stub_arena_ || stub_used_ + kFexStubStride > kFexStubArenaSize) return 0;
    uint32_t id = kFexThunk32Base + thunk_id;
    uint8_t* p = stub_arena_ + stub_used_;
    stub_used_ += kFexStubStride;

    // 8-byte x86_32 guest->host thunk (pop_bytes handled inside HandleSyscall via Guest32Regs):
    //   B8 <id:32>         mov eax, id
    //   CD 80              int 0x80       -> UrnFexSyscallHandler::HandleSyscall
    //   C3                 ret
    p[0] = 0xB8;
    std::memcpy(p + 1, &id, 4);
    p[5] = 0xCD; p[6] = 0x80;
    p[7] = 0xC3;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
  }

  void flush_code_range(uintptr_t addr, size_t len) override {
    if (!ctx_ || len == 0) return;
    std::unique_lock lk(ctx_->GetCodeInvalidationMutex());
    ctx_->InvalidateCodeBuffersCodeRange(static_cast<uint64_t>(addr), static_cast<uint64_t>(len));
  }

  uint64_t restore_guest_rip(uint64_t host_pc) override {
    if (ctx_ && t_fex_thread_ && ctx_->IsAddressInCodeBuffer(t_fex_thread_, static_cast<uintptr_t>(host_pc))) {
      uint64_t grip = ctx_->RestoreRIPFromHostPC(t_fex_thread_, host_pc);
      if (grip) return grip;
    }
    return host_pc;
  }

  bool capture_guest64_seh_context(void* ctx_bytes) override {
    if (!t_fex_thread_ || !ctx_bytes) return false;
    auto& st = t_fex_thread_->CurrentFrame->State;
    auto* c = static_cast<uint8_t*>(ctx_bytes);
    std::memset(c, 0, 1232);
    uint32_t flags = 0x0010000Fu; // CONTEXT_AMD64 | CONTROL | INTEGER | FLOATING_POINT
    std::memcpy(c + 0x30, &flags, 4);
    // Win64 CONTEXT offsets: Rax@0x78, Rcx@0x80, Rdx@0x88, Rbx@0x90, Rsp@0x98, Rbp@0xA0,
    // Rsi@0xA8, Rdi@0xB0, R8@0xB8..R15@0xF0, Rip@0xF8, Xmm0@0x1A0..Xmm15@0x290
    // When guest called RaiseException/RtlUnwindEx, the return RIP is at [RSP] and caller RSP is RSP+8!
    uint64_t guest_rsp = st.gregs[FEXCore::X86State::REG_RSP];
    uint64_t caller_rip = *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(guest_rsp));
    uint64_t caller_rsp = guest_rsp + 8;
    auto wr64 = [&](size_t off, uint64_t v) { std::memcpy(c + off, &v, 8); };
    wr64(0x78, st.gregs[FEXCore::X86State::REG_RAX]);
    wr64(0x80, st.gregs[FEXCore::X86State::REG_R10]); // original RCX saved in R10 by 11-byte thunk
    wr64(0x88, st.gregs[FEXCore::X86State::REG_RDX]);
    wr64(0x90, st.gregs[FEXCore::X86State::REG_RBX]);
    wr64(0x98, caller_rsp);
    wr64(0xA0, st.gregs[FEXCore::X86State::REG_RBP]);
    wr64(0xA8, st.gregs[FEXCore::X86State::REG_RSI]);
    wr64(0xB0, st.gregs[FEXCore::X86State::REG_RDI]);
    wr64(0xB8, st.gregs[FEXCore::X86State::REG_R8]);
    wr64(0xC0, st.gregs[FEXCore::X86State::REG_R9]);
    wr64(0xC8, st.gregs[FEXCore::X86State::REG_R10]);
    wr64(0xD0, st.gregs[FEXCore::X86State::REG_R11]);
    wr64(0xD8, st.gregs[FEXCore::X86State::REG_R12]);
    wr64(0xE0, st.gregs[FEXCore::X86State::REG_R13]);
    wr64(0xE8, st.gregs[FEXCore::X86State::REG_R14]);
    wr64(0xF0, st.gregs[FEXCore::X86State::REG_R15]);
    wr64(0xF8, caller_rip);
    for (int i = 0; i < 16; ++i) {
      std::memcpy(c + 0x1A0 + i * 16, st.xmm.sse.data[i], 16);
    }
    return true;
  }

  [[noreturn]] void restore_guest64_seh_context(const void* ctx_bytes) override {
    if (!t_fex_thread_ || !t_seh_jmp_active_ || !ctx_bytes) std::abort();
    auto& st = t_fex_thread_->CurrentFrame->State;
    const auto* c = static_cast<const uint8_t*>(ctx_bytes);
    auto rd64 = [&](size_t off) -> uint64_t { uint64_t v = 0; std::memcpy(&v, c + off, 8); return v; };
    st.gregs[FEXCore::X86State::REG_RAX] = rd64(0x78);
    st.gregs[FEXCore::X86State::REG_RCX] = rd64(0x80);
    st.gregs[FEXCore::X86State::REG_RDX] = rd64(0x88);
    st.gregs[FEXCore::X86State::REG_RBX] = rd64(0x90);
    st.gregs[FEXCore::X86State::REG_RSP] = rd64(0x98);
    st.gregs[FEXCore::X86State::REG_RBP] = rd64(0xA0);
    st.gregs[FEXCore::X86State::REG_RSI] = rd64(0xA8);
    st.gregs[FEXCore::X86State::REG_RDI] = rd64(0xB0);
    st.gregs[FEXCore::X86State::REG_R8]  = rd64(0xB8);
    st.gregs[FEXCore::X86State::REG_R9]  = rd64(0xC0);
    st.gregs[FEXCore::X86State::REG_R10] = rd64(0xC8);
    st.gregs[FEXCore::X86State::REG_R11] = rd64(0xD0);
    st.gregs[FEXCore::X86State::REG_R12] = rd64(0xD8);
    st.gregs[FEXCore::X86State::REG_R13] = rd64(0xE0);
    st.gregs[FEXCore::X86State::REG_R14] = rd64(0xE8);
    st.gregs[FEXCore::X86State::REG_R15] = rd64(0xF0);
    st.rip = rd64(0xF8);
    for (int i = 0; i < 16; ++i) {
      std::memcpy(st.xmm.sse.data[i], c + 0x1A0 + i * 16, 16);
    }
    // Restore FEX frame refcount & callret_sp to the outer SEH entry point and longjmp back!
    t_fex_thread_->CurrentFrame->SignalHandlerRefCounter = t_seh_saved_refcount_;
    st.callret_sp = t_seh_saved_callret_sp_;
    std::longjmp(t_seh_jmp_, 1);
  }

  void dispatch_syscall(FEXCore::Core::CpuStateFrame* Frame) {
    auto& st = Frame->State;
    uint32_t id = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RAX]);
    URN_TRACE("fex", "dispatch_syscall id=0x%x rip=0x%llx rcx=0x%llx",
              id, static_cast<unsigned long long>(st.rip),
              static_cast<unsigned long long>(st.gregs[FEXCore::X86State::REG_RCX]));
    if (id == kFexReturnSentinel) {
      // Unwind back to caller of HandleCallback()
      st.rip = 0;
      return;
    }

    if (id >= kFexThunk64Base && id < kFexThunk32Base) {
      uint32_t idx = id - kFexThunk64Base;
      Host64ThunkEntry ent{};
      {
        std::lock_guard<std::mutex> lock(mtx_);
        if (idx < thunks64_.size()) ent = thunks64_[idx];
      }
      if (ent.host_fn && ent.marshaler) {
        Win64CallFrame in{};
        in.gpr[0] = st.gregs[FEXCore::X86State::REG_R10]; // original RCX
        in.gpr[1] = st.gregs[FEXCore::X86State::REG_RDX];
        in.gpr[2] = st.gregs[FEXCore::X86State::REG_R8];
        in.gpr[3] = st.gregs[FEXCore::X86State::REG_R9];
        for (int i = 0; i < 4; ++i) in.xmm[i] = st.xmm.sse.data[i][0];
        in.stack = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(st.gregs[FEXCore::X86State::REG_RSP] + 40ULL));

        Win64CallRet out{};
        // Arm outer SEH longjmp target (only outermost thunk call arms it so nested handlers unwind cleanly!)
        bool armed_here = false;
        if (!t_seh_jmp_active_) {
          t_seh_saved_refcount_   = Frame->SignalHandlerRefCounter;
          t_seh_saved_callret_sp_ = st.callret_sp;
          t_seh_jmp_active_       = true;
          armed_here              = true;
          if (setjmp(t_seh_jmp_) != 0) {
            // Returned via restore_guest64_seh_context() -> Frame->State already holds target catch RIP/regs!
            t_seh_jmp_active_ = false;
            return;
          }
        }
        ent.marshaler(ent.host_fn, in, out);
        if (armed_here) t_seh_jmp_active_ = false;
        st.gregs[FEXCore::X86State::REG_RAX] = out.rax;
        if (out.returns_float) st.xmm.sse.data[0][0] = out.xmm0;
      }
      // Resume at the `ret` instruction right after `syscall` (saved in RCX by FEX SyscallOp)
      st.rip = st.gregs[FEXCore::X86State::REG_RCX];
      return;
    }

    if (id >= kFexThunk32Base) {
      uint32_t thunk_id = id - kFexThunk32Base;
      Guest32Regs regs{};
      regs.eax = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RAX]);
      regs.ebx = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RBX]);
      regs.ecx = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RCX]);
      regs.edx = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RDX]);
      regs.esi = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RSI]);
      regs.edi = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RDI]);
      regs.ebp = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RBP]);
      // Push synthetic thunk_id slot below ESP to match native wow32_thunk_dispatch layout:
      // [esp+0]=thunk_id, [esp+4]=retaddr, [esp+8]=arg0...
      uint32_t orig_esp = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RSP]);
      if (auto* t64 = current_teb()) t64->Wow32SavedEsp32 = orig_esp;
      regs.esp = orig_esp - 4;
      *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(regs.esp)) = thunk_id;

      urn_win32_thunk_dispatch_c(&regs);

      // Push return address back onto guest ESP and resume at the `ret` (0xC3) right after `int 0x80`
      // so FEX's CallRetStack pops 1:1 with the guest's `call` and NEVER overflows!
      uint32_t ret_esp = regs.esp - 4;
      *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ret_esp)) = regs.eip;
      st.gregs[FEXCore::X86State::REG_RAX] = regs.eax;
      st.gregs[FEXCore::X86State::REG_RDX] = regs.edx;
      st.gregs[FEXCore::X86State::REG_RSP] = ret_esp;
      st.rip = st.rip + 2; // skip 2-byte `CD 80` (`int 0x80`) -> execute `C3` (`ret`)!
    }
  }

private:
  FEXCore::Core::InternalThreadState* ensure_fex_thread() {
    if (!t_fex_thread_) {
      FEXCore::Core::CPUState init_state{};
      // Allocate 8 MB guest stack (< 2 GB for PE32 compatibility)
      constexpr size_t kStackSz = 8 * 1024 * 1024;
      void* stk = is_32bit_
          ? win32::alloc_low32_pages(kStackSz, 0, PROT_READ | PROT_WRITE)
          : mmap(nullptr, kStackSz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      t_guest_stack_base_ = reinterpret_cast<uint64_t>(stk);
      t_guest_stack_size_ = kStackSz;
      t_fex_thread_ = ctx_->CreateThread(nullptr);
      if (!t_fex_thread_->CallRetStackBase) {
        t_fex_thread_->CallRetStackBase = mmap(
            nullptr, FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE,
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      }
      auto& st = t_fex_thread_->CurrentFrame->State;
      st.segment_arrays[0] = gdt_;
      st.segment_arrays[1] = gdt_;
      st.cs_idx = is_32bit_ ? 0x23u : 0x33u;
      st.ds_idx = 0x2Bu;
      st.es_idx = 0x2Bu;
      st.ss_idx = 0x2Bu;
      st.callret_sp =
          reinterpret_cast<uint64_t>(t_fex_thread_->CallRetStackBase) +
          FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE - 0x100;
      st.gregs[FEXCore::X86State::REG_RSP] =
          reinterpret_cast<uint64_t>(stk) + kStackSz - 64;
      auto* teb64 = init_current_thread_teb();
      st.gs_cached = reinterpret_cast<uint64_t>(teb64);
      teb64->StackBase  = t_guest_stack_base_ + t_guest_stack_size_;
      teb64->StackLimit = t_guest_stack_base_;
      if (is_32bit_) {
        auto* teb32 = init_current_thread_teb32();
        teb32->StackBase  = static_cast<uint32_t>(t_guest_stack_base_ + t_guest_stack_size_);
        teb32->StackLimit = static_cast<uint32_t>(t_guest_stack_base_);
        st.fs_cached = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(teb32));
      }
      t_fex_thread_->CurrentFrame->Pointers.ThunkCallbackRet = static_cast<uintptr_t>(ret_stub64_);
      URN_INFO("fex", "Thread ready: LoopTop=0x%llx SyscallFn=0x%llx ThunkRet=0x%llx",
               static_cast<unsigned long long>(t_fex_thread_->CurrentFrame->Pointers.DispatcherLoopTop),
               static_cast<unsigned long long>(t_fex_thread_->CurrentFrame->Pointers.SyscallHandlerFunc),
               static_cast<unsigned long long>(t_fex_thread_->CurrentFrame->Pointers.ThunkCallbackRet));
    }
    return t_fex_thread_;
  }

  void install_sigbus_handler() {
    g_active_backend_ = this;
    struct sigaction sa{};
    sa.sa_sigaction = &FexArm64Backend::sigbus_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGBUS, &sa, &prev_sigbus_);
  }

  static void sigbus_handler(int sig, siginfo_t* info, void* uctx_raw) {
#if defined(__aarch64__)
    auto* be = g_active_backend_;
    auto* th = t_fex_thread_;
    auto* uc = static_cast<ucontext_t*>(uctx_raw);
    if (be && be->ctx_ && th && uc &&
        be->ctx_->IsAddressInCodeBuffer(th, static_cast<uintptr_t>(uc->uc_mcontext.pc))) {
      auto res = FEXCore::ArchHelpers::Arm64::HandleUnalignedAccess(
          th,
          FEXCore::ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier,
          static_cast<uintptr_t>(uc->uc_mcontext.pc),
          reinterpret_cast<uint64_t*>(uc->uc_mcontext.regs),
          true);
      if (res.has_value()) {
        uc->uc_mcontext.pc += *res;
        return;
      }
    }
    if (be && (be->prev_sigbus_.sa_flags & SA_SIGINFO) && be->prev_sigbus_.sa_sigaction) {
      be->prev_sigbus_.sa_sigaction(sig, info, uctx_raw);
      return;
    }
#endif
    std::_Exit(128 + sig);
  }

  std::mutex mtx_;
  bool is_32bit_ = false;
  uint8_t* stub_arena_ = nullptr;
  size_t stub_used_ = 0;
  uint64_t ret_stub64_ = 0;
  uint32_t ret_stub32_ = 0;
  uint32_t enter32_stub_ = 0;
  fextl::unique_ptr<FEXCore::Context::Context> ctx_;
  std::unique_ptr<UrnFexSignalDelegator> sig_delegator_;
  std::unique_ptr<UrnFexSyscallHandler> syscall_handler_;
  FEXCore::Core::CPUState::gdt_segment gdt_[32]{};
  struct sigaction prev_sigbus_{};
  std::vector<Host64ThunkEntry> thunks64_;
  static FexArm64Backend* g_active_backend_;
  static thread_local FEXCore::Core::InternalThreadState* t_fex_thread_;
  static thread_local uint64_t t_guest_stack_base_;
  static thread_local size_t   t_guest_stack_size_;
  static thread_local jmp_buf  t_seh_jmp_;
  static thread_local bool     t_seh_jmp_active_;
  static thread_local uint32_t t_seh_saved_refcount_;
  static thread_local uint64_t t_seh_saved_callret_sp_;
};

FexArm64Backend* FexArm64Backend::g_active_backend_ = nullptr;
thread_local FEXCore::Core::InternalThreadState* FexArm64Backend::t_fex_thread_ = nullptr;
thread_local uint64_t FexArm64Backend::t_guest_stack_base_ = 0;
thread_local size_t   FexArm64Backend::t_guest_stack_size_ = 0;
thread_local jmp_buf  FexArm64Backend::t_seh_jmp_{};
thread_local bool     FexArm64Backend::t_seh_jmp_active_ = false;
thread_local uint32_t FexArm64Backend::t_seh_saved_refcount_ = 0;
thread_local uint64_t FexArm64Backend::t_seh_saved_callret_sp_ = 0;

void UrnFexSyscallHandler::HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) {
  owner_->dispatch_syscall(Frame);
}

} // namespace

#if defined(URN_HOST_ARM64) || defined(URN_FORCE_FEX_BACKEND)
ExecutionBackend& backend() {
  static FexArm64Backend s_backend;
  return s_backend;
}
#endif

} // namespace urn::cpu

#endif // defined(URN_WITH_FEX)
