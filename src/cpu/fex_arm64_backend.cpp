#include "cpu/exec_backend.hpp"
#include "cpu/fex_arm64_signals.hpp"
#include "cpu/win32_thunk.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "common/win_clock.hpp"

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

#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_set>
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
constexpr uint32_t kMaxThunks64       = 16384u;
constexpr size_t   kFexStubArenaSize  = 2 * 1024 * 1024;
constexpr size_t   kFexStubStride     = 32;

struct Host64ThunkEntry {
  void* host_fn = nullptr;
  Win64MarshalFn marshaler = nullptr;
  void* stub_va = nullptr;
  uint32_t perf_slot = 0xFFFFFFFFu;
  bool needs_seh = true;
};

// Per-thread active host->guest callback frame (`call_guest64` / `call_guest32`).
// Allows non-local SEH unwinds (`__CxxFrameHandler3`, `RtlUnwind`, `longjmp`) that jump
// out of an inner callback into an outer callback to unwind skipped C++ frames cleanly.
struct FexRaise32Node;

struct FexCallbackNode {
  FexCallbackNode* prev = nullptr;
  FexRaise32Node* saved_raise32_head = nullptr;
  jmp_buf jb{};
  uint64_t caller_base_rsp = 0;
  uint32_t saved_refcount = 0;
  uint64_t saved_callret_sp = 0;
  uint32_t saved_wow32_esp = 0;
  uint64_t ret_rax = 0;
  uint32_t ret_edx = 0;
};

// Per-thread active 64-bit guest->host syscall frame (`dispatch_syscall`).
// Allows `restore_guest64_seh_context` (`RtlUnwindEx` / `RtlRestoreContext`) to `longjmp`
// to the exact syscall level matching `target_rsp` without clobbering outer `DllMain`/`WndProc` callbacks.
struct FexSyscallNode {
  FexSyscallNode* prev = nullptr;
  FexCallbackNode* cb_top = nullptr;
  jmp_buf jb{};
  uint64_t entry_guest_rsp = 0;
  uint32_t saved_refcount = 0;
  uint64_t saved_callret_sp = 0;
};

// Armed ONLY around 32-bit `RaiseException` (`id == raise32_fex_id_`): zero `setjmp` cost on
// normal Win32 calls, and O(1) host-stack reclamation when `__CxxFrameHandler3` jumps to `catch`!
struct FexRaise32Node {
  FexRaise32Node* prev = nullptr;
  FexCallbackNode* cb_top = nullptr;
  jmp_buf jb{};
  uint32_t entry_esp = 0;
  uint32_t saved_refcount = 0;
  uint64_t saved_callret_sp = 0;
};

class FexArm64Backend;

class UrnFexSyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  explicit UrnFexSyscallHandler(FexArm64Backend* owner) : owner_(owner) {}
  void HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) override;

  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
      FEXCore::Core::InternalThreadState* /*Thread*/, uint64_t Address) override {
    if (auto* mod = win32::Runtime::instance().find_module_containing_address(Address)) {
      if (mod->base && mod->mapped_size > 0) {
        return {reinterpret_cast<uint64_t>(mod->base), mod->mapped_size, false};
      }
    }
    return {Address & ~0xFFFULL, 0x1000, true};
  }

  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
      FEXCore::Core::InternalThreadState* /*Thread*/, uint64_t /*GuestAddr*/) override {
    return std::nullopt;
  }

  void InvalidateGuestCodeRange(FEXCore::Core::InternalThreadState* /*Thread*/,
                                uint64_t Start,
                                uint64_t Length) override;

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
    stub_arena_ = static_cast<uint8_t*>(
        win32::alloc_low32_aligned_64k(kFexStubArenaSize, 0x77000000ULL, PROT_READ | PROT_WRITE | PROT_EXEC));
    if (!stub_arena_) {
      stub_arena_ = static_cast<uint8_t*>(mmap(nullptr, kFexStubArenaSize,
                                               PROT_READ | PROT_WRITE | PROT_EXEC,
                                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    }
    // +0x000..+0x1FF is reserved for synthetic kernel32.dll PE32 ('MZ' + 'PE\0\0' + section) headers!
    // +0x200: FEX built-in CallbackReturn opcode (`0F 3E`).
    // +0x208: 4-byte 32-bit call trampoline (`89 CC FF E0` = `mov esp, ecx; jmp eax`).
    ret_stub64_ = reinterpret_cast<uint64_t>(stub_arena_ + 0x200);
    ret_stub32_ = static_cast<uint32_t>(ret_stub64_);
    stub_arena_[0x200] = 0x0F;
    stub_arena_[0x201] = 0x3E;
    enter32_stub_ = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(stub_arena_ + 0x208));
    stub_arena_[0x208] = 0x89;
    stub_arena_[0x209] = 0xCC; // mov esp, ecx
    stub_arena_[0x20A] = 0xFF;
    stub_arena_[0x20B] = 0xE0; // jmp eax
    stub_used_ = 0x300;
  }

  void init_process(bool is_32bit, uint64_t image_base) override {
    std::lock_guard<std::mutex> lock(mtx_);
    is_32bit_ = is_32bit;
    init_process_peb(image_base);
    if (is_32bit) init_process_peb32(static_cast<uint32_t>(image_base));

    ensure_stub_arena();

    std::memset(gdt_, 0, sizeof(gdt_));
    gdt_[6].L = 1; gdt_[6].P = 1; // 64-bit long mode CS (0x33)
    gdt_[4].D = 1; gdt_[4].P = 1; // 32-bit compat/x86 CS (0x23)
    gdt_[5].D = 1; gdt_[5].P = 1; // flat data DS/ES/SS (0x2B)

#ifdef __ANDROID__
    // Disable Android Bionic TBI heap pointer tagging (0xb4...) so all malloc/HeapAlloc pointers
    // remain canonical 48-bit x86_64 addresses expected by Unity/IL2CPP/BoehmGC.
    mallopt(-204 /*M_BIONIC_SET_HEAP_TAGGING_LEVEL*/, 0);
#endif

    // Do NOT call FEXCore::Allocator::SetupHooks(): Create64BitAllocator() reserves >4GB VA space
    // for 32-bit Linux syscalls and starves 64-bit Unity VirtualAlloc().
    FEXCore::Config::Initialize();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, is_32bit ? "0" : "1");

    // URN_FEX_PROFILE: "strict" | "balanced" (default) | "fast"
    const char* profile_env = std::getenv("URN_FEX_PROFILE");
    const char* fex_profile = "balanced";
    if (profile_env && profile_env[0]) {
      if (std::strcmp(profile_env, "strict") == 0 || std::strcmp(profile_env, "balanced") == 0 ||
          std::strcmp(profile_env, "fast") == 0) {
        fex_profile = profile_env;
      } else {
        URN_WARN("fex", "Unknown URN_FEX_PROFILE='%s', falling back to 'balanced'", profile_env);
      }
    }
    const bool profile_strict = std::strcmp(fex_profile, "strict") == 0;
    const bool profile_fast   = std::strcmp(fex_profile, "fast") == 0;
    const char* tso_enabled   = profile_fast ? "0" : (profile_strict ? "1" : (is_32bit ? "0" : "1"));
    const char* x87_reduced   = profile_strict ? "0" : "1";

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "5000");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_X87REDUCEDPRECISION, x87_reduced);
    // Full scalar TSO (LDAPR/STLR on every mov) is essential for 64-bit Unity lock-free SPSC queues,
    // while 32-bit VNs spend 95% of CPU in software pixel-blending loops (LOCK atomics still use LSE!).
    FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, tso_enabled);
    FEXCore::Config::Set(FEXCore::Config::CONFIG_HALFBARRIERTSOENABLED, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_VECTORTSOENABLED, "0");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MEMCPYSETTSOENABLED, "0");
    URN_INFO("fex", "URN_FEX_PROFILE=%s (TSOEnabled=%s X87ReducedPrecision=%s)",
             fex_profile, tso_enabled, x87_reduced);

    FEXCore::HostFeatures features{};
    features.DCacheLineLog2 = 4;
    features.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Linux;
    features.ProcessFeatures.Is64BitMode = is_32bit ? 0 : 1;
    features.ProcessPID = static_cast<uint32_t>(getpid());
    features.CPUMIDRs.resize(8, 0);
    features.Supports3DNow = 1;
    features.SupportsAVXInst = 1;
#if defined(__aarch64__)
    unsigned long hwcap  = getauxval(AT_HWCAP);
    unsigned long hwcap2 = getauxval(AT_HWCAP2);
    if (hwcap & (1UL << 3))   features.SupportsAES = 1;
    if (hwcap & (1UL << 4))   features.SupportsPMULL_128Bit = 1;
    if (hwcap & (1UL << 6))   features.SupportsSHA = 1;
    if (hwcap & (1UL << 7))   features.SupportsCRC = 1;
    if (hwcap & (1UL << 8))   features.SupportsAtomics = 1;
    if (hwcap & (1UL << 16))  features.SupportsFCMA = 1;
    if (hwcap & (1UL << 17))  features.SupportsRCPC = 1;
    if (hwcap & (1UL << 20))  features.SupportsDotProd = 1;
    if (hwcap & (1UL << 23))  features.SupportsTSOImm9 = 1;
    if (hwcap & (1UL << 27))  features.SupportsFlagM = 1;
    if (hwcap2 & (1UL << 1))  features.ProcessFeatures.SupportsSVE128 = 1;
    if (hwcap2 & (1UL << 4))  features.SupportsSVEBitPerm = 1;
    if (hwcap2 & (1UL << 7))  features.SupportsFlagM2 = 1;
    if (hwcap2 & (1UL << 8))  features.SupportsFRINTTS = 1;
    if (hwcap2 & (1UL << 13)) features.SupportsI8MM = 1;
    if (hwcap2 & (1UL << 14)) features.SupportsBF16 = 1;
    if (hwcap2 & (1UL << 19)) features.SupportsECV = 1;
    if (hwcap2 & (1UL << 20)) features.SupportsAFP = 1;
    if (hwcap2 & (1UL << 21)) features.SupportsRPRES = 1;
    if (hwcap2 & (1UL << 36)) features.SupportsSVE2_1 = 1;
    features.SupportsAES256 = features.SupportsAVX() && features.SupportsAES;
    URN_INFO("fex", "ARM64 features: AVX=%u SVE128=%u Atomics=%u RCPC=%u TSOImm9=%u FlagM=%u/%u AFP=%u I8MM=%u TSO=%d",
             features.SupportsAVXInst, features.ProcessFeatures.SupportsSVE128, features.SupportsAtomics,
             features.SupportsRCPC, features.SupportsTSOImm9, features.SupportsFlagM, features.SupportsFlagM2,
             features.SupportsAFP, features.SupportsI8MM, is_32bit ? 0 : 1);
#endif
    ctx_ = FEXCore::Context::Context::CreateNewContext(features);
    sig_delegator_ = std::make_unique<UrnFexSignalDelegator>(static_cast<uintptr_t>(ret_stub64_));
    syscall_handler_ = std::make_unique<UrnFexSyscallHandler>(this);
    ctx_->SetSignalDelegator(sig_delegator_.get());
    ctx_->SetSyscallHandler(syscall_handler_.get());
    ctx_->InitCore();
    if (mono_loaded_) ctx_->MarkMonoDetected();

    URN_INFO("fex", "Initialized FexArm64Backend (mode=%s, ret64=0x%llx, ret32=0x%x)",
             is_32bit ? "PE32/x86" : "PE64/x86_64",
             static_cast<unsigned long long>(ret_stub64_), ret_stub32_);
  }

  void notify_mono_loaded() override {
    std::lock_guard<std::mutex> lock(mtx_);
    mono_loaded_ = true;
    if (ctx_) ctx_->MarkMonoDetected();
    URN_INFO("fex", "Enabled FEX Mono SMC & Unity ringbuffer TSO protections");
  }

  uint8_t* host32_arena_base() override {
    std::lock_guard<std::mutex> lock(mtx_);
    ensure_stub_arena();
    return stub_arena_;
  }
  size_t host32_arena_size() override { return kFexStubArenaSize; }

  void register_raise32_thunk_va(uint32_t thunk_va) override {
    if (!thunk_va) return;
    const auto* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(thunk_va));
    uint32_t id = 0;
    if (p[0] == 0xB8) {
      std::memcpy(&id, p + 1, 4);
    } else if (p[0] == 0x8B && p[1] == 0xFF && p[6] == 0xB8) {
      std::memcpy(&id, p + 7, 4);
    }
    if (!id) return;
    for (uint32_t i = 0; i < raise32_fex_id_count_; ++i) {
      if (raise32_fex_ids_[i] == id) return;
    }
    if (raise32_fex_id_count_ < 8) {
      raise32_fex_ids_[raise32_fex_id_count_++] = id;
    }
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
      if (t_guest_stack_base_) {
        teb32->StackBase  = static_cast<uint32_t>(t_guest_stack_base_ + t_guest_stack_size_);
        teb32->StackLimit = static_cast<uint32_t>(t_guest_stack_base_);
      }
      t_fex_thread_->CurrentFrame->State.fs_cached = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(teb32));
    }
    return teb32;
  }

  void cleanup_thread() override {
    if (t_fex_thread_ && ctx_) {
      {
        std::lock_guard<std::mutex> tlk(threads_mtx_);
        live_threads_.erase(t_fex_thread_);
      }
      ctx_->DestroyThread(t_fex_thread_);
      t_fex_thread_ = nullptr;
    }
    t_callret_stack_.destroy();
    if (t_guest_stack_base_ && t_guest_stack_size_) {
      munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(t_guest_stack_base_)), t_guest_stack_size_);
      t_guest_stack_base_ = 0;
      t_guest_stack_size_ = 0;
    }
    t_cb_head_ = nullptr;
    t_syscall_head_ = nullptr;
    t_raise32_head_ = nullptr;
  }

  void cleanup_thread_teb32() override {
    cleanup_thread();
    cleanup_current_thread_teb32();
  }

  uint64_t call_guest64(uint64_t entry_va,
                        uint64_t a0,
                        uint64_t a1,
                        uint64_t a2,
                        uint64_t a3,
                        uint64_t a4,
                        uint64_t a5) override {
    auto* th = ensure_fex_thread();
    auto* frame = th->CurrentFrame;
    auto& st = frame->State;

    uint64_t saved_gregs[16];
    std::memcpy(saved_gregs, st.gregs, sizeof(saved_gregs));
    auto saved_xmm = st.xmm;
    uint32_t saved_eflags = ctx_->ReconstructCompactedEFLAGS(th, false, nullptr, 0);
    uint64_t saved_rip = st.rip;

    // Win64 ABI requires `entry_rsp % 16 == 8` at function entry (`[entry_rsp]` = return addr,
    // `[entry_rsp+8..+39]` = 32B shadow space, `[entry_rsp+40]` = a4, `[entry_rsp+48]` = a5).
    // FEX ExecuteJITCallback does `entry_rsp = REG_RSP - 16; *(uint64_t*)entry_rsp = ThunkCallbackRet`.
    // Setting `call_frame_rsp` to `16n` and `REG_RSP = call_frame_rsp + 8` yields `entry_rsp = 16n - 8`!
    uint64_t cur_rsp = st.gregs[FEXCore::X86State::REG_RSP];
    uint64_t call_frame_rsp = (cur_rsp - 80ULL) & ~0xFULL;
    *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(call_frame_rsp + 32ULL)) = a4;
    *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(call_frame_rsp + 40ULL)) = a5;

    FexCallbackNode node{};
    node.prev             = t_cb_head_;
    node.caller_base_rsp  = cur_rsp;
    node.saved_refcount   = frame->SignalHandlerRefCounter;
    node.saved_callret_sp = st.callret_sp;
    t_cb_head_ = &node;

    if (setjmp(node.jb) == 0) {
      st.gregs[FEXCore::X86State::REG_RSP] = call_frame_rsp + 8ULL;
      st.gregs[FEXCore::X86State::REG_RCX] = a0;
      st.gregs[FEXCore::X86State::REG_RDX] = a1;
      st.gregs[FEXCore::X86State::REG_R8]  = a2;
      st.gregs[FEXCore::X86State::REG_R9]  = a3;
      st.rip = entry_va;

      ctx_->HandleCallback(th, entry_va);

      uint64_t actual_rsp = st.gregs[FEXCore::X86State::REG_RSP];
      FexCallbackNode* target = &node;
      while (target->prev && actual_rsp > target->caller_base_rsp) {
        target = target->prev;
      }
      target->ret_rax = st.gregs[FEXCore::X86State::REG_RAX];
      if (target != &node) {
        frame->SignalHandlerRefCounter = target->saved_refcount;
        st.callret_sp = target->saved_callret_sp;
        std::longjmp(target->jb, 1);
      }
    }

    t_cb_head_ = node.prev;
    std::memcpy(st.gregs, saved_gregs, sizeof(saved_gregs));
    st.xmm = saved_xmm;
    ctx_->SetFlagsFromCompactedEFLAGS(th, saved_eflags);
    st.rip = saved_rip;
    return node.ret_rax;
  }

  uint32_t call_guest32(uint32_t entry_va,
                        const uint32_t* args,
                        int nargs,
                        bool is_cdecl,
                        uint32_t* out_edx) override {
    auto* th = ensure_fex_thread();
    auto* frame = th->CurrentFrame;
    auto& st = frame->State;

    uint64_t saved_gregs[16];
    std::memcpy(saved_gregs, st.gregs, sizeof(saved_gregs));
    auto saved_xmm = st.xmm;
    uint32_t saved_eflags = ctx_->ReconstructCompactedEFLAGS(th, false, nullptr, 0);
    uint64_t saved_rip = st.rip;

    auto* t64 = current_teb();
    uint32_t cur_esp = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RSP]);
    uint32_t prev_wow_esp = t64 ? t64->Wow32SavedEsp32 : 0;
    uint32_t base_esp = (prev_wow_esp != 0 && prev_wow_esp < cur_esp) ? prev_wow_esp : cur_esp;

    // Align `arg_base` (`&args[0]`) to 16 bytes so `entry_esp = arg_base - 4` is `16n - 4` (SSE-aligned)!
    uint32_t arg_bytes = static_cast<uint32_t>(std::max(0, nargs)) * 4u;
    uint32_t arg_base = (base_esp - 64u - arg_bytes) & ~0xFu;
    for (int i = 0; i < nargs; ++i) {
      *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(arg_base + static_cast<uint32_t>(i) * 4u)) = args[i];
    }
    uint32_t entry_esp = arg_base - 4u;
    *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(entry_esp)) = ret_stub32_;
    if (t64) t64->Wow32SavedEsp32 = entry_esp;

    FexCallbackNode node{};
    node.prev               = t_cb_head_;
    node.saved_raise32_head = t_raise32_head_;
    node.caller_base_rsp    = base_esp;
    node.saved_refcount     = frame->SignalHandlerRefCounter;
    node.saved_callret_sp   = st.callret_sp;
    node.saved_wow32_esp    = prev_wow_esp;
    t_cb_head_ = &node;

    if (setjmp(node.jb) == 0) {
      st.gregs[FEXCore::X86State::REG_RAX] = entry_va;
      st.gregs[FEXCore::X86State::REG_RCX] = entry_esp;
      st.gregs[FEXCore::X86State::REG_RSP] = entry_esp - 32u;
      st.rip = enter32_stub_;

      ctx_->HandleCallback(th, enter32_stub_);

      uint32_t actual_esp = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RSP]);
      FexCallbackNode* target = &node;
      while (target->prev && actual_esp > target->caller_base_rsp) {
        target = target->prev;
      }
      target->ret_rax = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RAX]);
      target->ret_edx = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RDX]);
      if (target != &node) {
        // Non-local 32-bit SEH unwind skipped inner callback(s) and returned from `target`!
        frame->SignalHandlerRefCounter = target->saved_refcount;
        st.callret_sp = target->saved_callret_sp;
        t_raise32_head_ = target->saved_raise32_head;
        std::longjmp(target->jb, 1);
      }
    }

    t_cb_head_ = node.prev;
    t_raise32_head_ = node.saved_raise32_head;
    if (t64) t64->Wow32SavedEsp32 = node.saved_wow32_esp;
    if (out_edx) *out_edx = node.ret_edx;
    (void)is_cdecl;
    std::memcpy(st.gregs, saved_gregs, sizeof(saved_gregs));
    st.xmm = saved_xmm;
    ctx_->SetFlagsFromCompactedEFLAGS(th, saved_eflags);
    st.rip = saved_rip;
    return static_cast<uint32_t>(node.ret_rax);
  }

  void* alloc_host64_thunk(void* host_fn,
                           Win64MarshalFn marshaler,
                           bool needs_seh = true,
                           const char* dll_tag = nullptr,
                           const char* fn_tag = nullptr) override {
    std::lock_guard<std::mutex> lock(mtx_);
    ensure_stub_arena();
    uint32_t count = thunk64_count_.load(std::memory_order_relaxed);
    if (!stub_arena_ || count >= kMaxThunks64 || stub_used_ + (kFexStubStride * 4) > kFexStubArenaSize - 0x40000) return nullptr;
    uint32_t id = kFexThunk64Base + count;
    uint8_t* p = stub_arena_ + stub_used_;

    auto emit_fast64 = [&](const uint8_t* code, size_t len, bool append_slow_syscall) {
      std::memcpy(p, code, len);
      size_t total = len;
      if (append_slow_syscall) {
        uint8_t* s = p + len;
        s[0] = 0x49; s[1] = 0x89; s[2] = 0xCA; // mov r10, rcx
        s[3] = 0xB8; std::memcpy(s + 4, &id, 4); // mov eax, id
        s[8] = 0x0F; s[9] = 0x05; s[10] = 0xC3; // syscall; ret
        total += 11;
      }
      stub_used_ += (total + kFexStubStride - 1) & ~(kFexStubStride - 1);
    };

    // Ultra-fast pure-guest inline x86_64 stubs: execute completely inside FEX JIT without ever
    // exiting to host C++ (eliminates ~97% of FEX VM exits in Unity/IL2CPP/Mono/CoreCLR!).
    std::string_view fn_sv = fn_tag ? std::string_view(fn_tag) : std::string_view();
    if (fn_sv == "TlsGetValue") {
      static const uint8_t kFast[] = {
        0x83, 0xF9, 0x40,
        0x73, 0x18,
        0x65, 0xC7, 0x04, 0x25, 0x68, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x89, 0xC9,
        0x65, 0x48, 0x8B, 0x04, 0xCD, 0x80, 0x14, 0x00, 0x00,
        0xC3,
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "TlsSetValue") {
      static const uint8_t kFast[] = {
        0x83, 0xF9, 0x40,
        0x73, 0x11,
        0x89, 0xC9,
        0x65, 0x48, 0x89, 0x14, 0xCD, 0x80, 0x14, 0x00, 0x00,
        0xB8, 0x01, 0x00, 0x00, 0x00,
        0xC3,
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "GetLastError" || fn_sv == "RtlGetLastWin32Error") {
      static const uint8_t kFast[] = { 0x65, 0x8B, 0x04, 0x25, 0x68, 0x00, 0x00, 0x00, 0xC3 };
      emit_fast64(kFast, sizeof(kFast), false);
    } else if (fn_sv == "SetLastError" || fn_sv == "RtlSetLastWin32Error") {
      static const uint8_t kFast[] = { 0x65, 0x89, 0x0C, 0x25, 0x68, 0x00, 0x00, 0x00, 0xC3 };
      emit_fast64(kFast, sizeof(kFast), false);
    } else if (fn_sv == "GetCurrentThreadId") {
      static const uint8_t kFast[] = { 0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00, 0xC3 };
      emit_fast64(kFast, sizeof(kFast), false);
    } else if (fn_sv == "GetCurrentProcessId") {
      static const uint8_t kFast[] = { 0x65, 0x8B, 0x04, 0x25, 0x40, 0x00, 0x00, 0x00, 0xC3 };
      emit_fast64(kFast, sizeof(kFast), false);
    } else if (fn_sv == "EnterCriticalSection" || fn_sv == "RtlEnterCriticalSection") {
      // 3-state futex CRITICAL_SECTION64 fast path (uncontended & recursive stay 100% in JIT!)
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                                     // test rcx, rcx
        0x74, 0x35,                                           // jz .done
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00, // mov rax, gs:[0x48]
        0x48, 0x39, 0x41, 0x10,                               // cmp [rcx+0x10], rax
        0x74, 0x23,                                           // je .rec
        0x31, 0xC0,                                           // xor eax, eax
        0xBA, 0x01, 0x00, 0x00, 0x00,                         // mov edx, 1
        0xF0, 0x0F, 0xB1, 0x51, 0x08,                         // lock cmpxchg [rcx+0x08], edx
        0x75, 0x19,                                           // jne .slow
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00, // mov rax, gs:[0x48]
        0x48, 0x89, 0x41, 0x10,                               // mov [rcx+0x10], rax
        0xC7, 0x41, 0x0C, 0x01, 0x00, 0x00, 0x00,             // mov dword [rcx+0x0c], 1
        0xC3,                                                 // ret
        0xFF, 0x41, 0x0C,                                     // .rec: inc dword [rcx+0x0c]
        0xC3,                                                 // .done: ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "TryEnterCriticalSection" || fn_sv == "RtlTryEnterCriticalSection") {
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                                     // test rcx, rcx
        0x74, 0x40,                                           // jz .fail
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00, // mov rax, gs:[0x48]
        0x48, 0x39, 0x41, 0x10,                               // cmp [rcx+0x10], rax
        0x74, 0x28,                                           // je .rec
        0x31, 0xC0,                                           // xor eax, eax
        0xBA, 0x01, 0x00, 0x00, 0x00,                         // mov edx, 1
        0xF0, 0x0F, 0xB1, 0x51, 0x08,                         // lock cmpxchg [rcx+0x08], edx
        0x75, 0x23,                                           // jne .fail
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00, // mov rax, gs:[0x48]
        0x48, 0x89, 0x41, 0x10,                               // mov [rcx+0x10], rax
        0xC7, 0x41, 0x0C, 0x01, 0x00, 0x00, 0x00,             // mov dword [rcx+0x0c], 1
        0xB8, 0x01, 0x00, 0x00, 0x00,                         // mov eax, 1
        0xC3,                                                 // ret
        0xFF, 0x41, 0x0C,                                     // .rec: inc dword [rcx+0x0c]
        0xB8, 0x01, 0x00, 0x00, 0x00,                         // mov eax, 1
        0xC3,                                                 // ret
        0x31, 0xC0,                                           // .fail: xor eax, eax
        0xC3,                                                 // ret
      };
      emit_fast64(kFast, sizeof(kFast), false);
    } else if (fn_sv == "LeaveCriticalSection" || fn_sv == "RtlLeaveCriticalSection") {
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                               // test rcx, rcx
        0x74, 0x25,                                     // jz .done
        0x83, 0x79, 0x0C, 0x01,                         // cmp dword [rcx+0x0c], 1
        0x77, 0x20,                                     // ja .rec
        0x72, 0x1D,                                     // jb .done
        0xC7, 0x41, 0x0C, 0x00, 0x00, 0x00, 0x00,       // mov dword [rcx+0x0c], 0
        0x48, 0xC7, 0x41, 0x10, 0x00, 0x00, 0x00, 0x00, // mov qword [rcx+0x10], 0
        0xB8, 0x01, 0x00, 0x00, 0x00,                   // mov eax, 1
        0x31, 0xD2,                                     // xor edx, edx
        0xF0, 0x0F, 0xB1, 0x51, 0x08,                   // lock cmpxchg [rcx+0x08], edx
        0x75, 0x05,                                     // jne .slow
        0xC3,                                           // .done: ret
        0xFF, 0x49, 0x0C,                               // .rec: dec dword [rcx+0x0c]
        0xC3,                                           // ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "AcquireSRWLockExclusive" || fn_sv == "RtlAcquireSRWLockExclusive") {
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                   // test rcx, rcx
        0x74, 0x0D,                         // jz .done
        0x31, 0xC0,                         // xor eax, eax
        0xBA, 0x00, 0x00, 0x00, 0x40,       // mov edx, 0x40000000
        0xF0, 0x0F, 0xB1, 0x11,             // lock cmpxchg [rcx], edx
        0x75, 0x01,                         // jne .slow
        0xC3,                               // .done: ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "ReleaseSRWLockExclusive" || fn_sv == "RtlReleaseSRWLockExclusive") {
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                   // test rcx, rcx
        0x74, 0x0D,                         // jz .done
        0xB8, 0x00, 0x00, 0x00, 0x40,       // mov eax, 0x40000000
        0x31, 0xD2,                         // xor edx, edx
        0xF0, 0x0F, 0xB1, 0x11,             // lock cmpxchg [rcx], edx
        0x75, 0x01,                         // jne .slow
        0xC3,                               // .done: ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "AcquireSRWLockShared" || fn_sv == "RtlAcquireSRWLockShared") {
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                   // test rcx, rcx
        0x74, 0x12,                         // jz .done
        0x8B, 0x01,                         // mov eax, [rcx]
        0xA9, 0x00, 0x00, 0x00, 0x40,       // test eax, 0x40000000
        0x75, 0x0A,                         // jnz .slow
        0x8D, 0x50, 0x01,                   // lea edx, [rax+1]
        0xF0, 0x0F, 0xB1, 0x11,             // lock cmpxchg [rcx], edx
        0x75, 0x01,                         // jne .slow
        0xC3,                               // .done: ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "QueryPerformanceFrequency") {
      // Constant 1 GHz frequency matching CLOCK_MONOTONIC / DXVK SyncQPCTime (0 VM exits!)
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                               // test rcx, rcx
        0x74, 0x07,                                     // jz .done
        0x48, 0xC7, 0x01, 0x00, 0xCA, 0x9A, 0x3B,       // mov qword [rcx], 1000000000
        0xB8, 0x01, 0x00, 0x00, 0x00,                   // .done: mov eax, 1
        0xC3,                                           // ret
      };
      emit_fast64(kFast, sizeof(kFast), false);
    } else if (fn_sv == "QueryPerformanceCounter"
#if defined(__aarch64__)
               && true
#else
               && false
#endif
    ) {
#if defined(__aarch64__)
      // Pure-guest x86_64 RDTSC (FEX lowers to single MRS CNTVCT_EL0 << TSCScale) ->
      // exact 1 GHz monotonic ns calibrated against urn::mono_ns() at startup (0 VM exits!).
      uint64_t raw_freq = 0, raw_cnt = 0;
      asm volatile("mrs %0, cntfrq_el0" : "=r"(raw_freq));
      asm volatile("mrs %0, cntvct_el0" : "=r"(raw_cnt));
      uint64_t t0_mono = urn::mono_ns();
      if (raw_freq > 0) {
        uint64_t tsc_freq = raw_freq;
        uint32_t tsc_scale = 0;
        while (tsc_freq < 1000000000ULL) {
          tsc_freq <<= 1;
          ++tsc_scale;
        }
        uint64_t t0_tsc = raw_cnt << tsc_scale;
        uint64_t mul_q32 = static_cast<uint64_t>(
            ((static_cast<unsigned __int128>(1000000000ULL) << 32) + (tsc_freq / 2)) / tsc_freq);
        uint8_t kFast[] = {
          0x48, 0x85, 0xC9,                                                 // test rcx, rcx
          0x74, 0x38,                                                       // jz .done
          0x0F, 0x31,                                                       // rdtsc
          0x48, 0xC1, 0xE2, 0x20,                                           // shl rdx, 32
          0x48, 0x09, 0xD0,                                                 // or rax, rdx
          0x49, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                               // movabs r8, t0_tsc
          0x4C, 0x29, 0xC0,                                                 // sub rax, r8
          0x48, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,                               // movabs rdx, mul_q32
          0x48, 0xF7, 0xE2,                                                 // mul rdx
          0x48, 0x0F, 0xAC, 0xD0, 0x20,                                     // shrd rax, rdx, 32
          0x49, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                               // movabs r8, t0_mono
          0x4C, 0x01, 0xC0,                                                 // add rax, r8
          0x48, 0x89, 0x01,                                                 // mov [rcx], rax
          0xB8, 0x01, 0x00, 0x00, 0x00,                                     // .done: mov eax, 1
          0xC3,                                                             // ret
        };
        std::memcpy(kFast + 0x10, &t0_tsc, 8);
        std::memcpy(kFast + 0x1D, &mul_q32, 8);
        std::memcpy(kFast + 0x2F, &t0_mono, 8);
        emit_fast64(kFast, sizeof(kFast), false);
      } else {
        stub_used_ += kFexStubStride;
        p[0] = 0x49; p[1] = 0x89; p[2] = 0xCA;
        p[3] = 0xB8; std::memcpy(p + 4, &id, 4);
        p[8] = 0x0F; p[9] = 0x05; p[10] = 0xC3;
      }
#endif
    } else if (fn_sv.ends_with("::PSSetShaderResources") ||
               fn_sv.ends_with("::VSSetShaderResources") ||
               fn_sv.ends_with("::PSSetSamplers") ||
               fn_sv.ends_with("::VSSetSamplers") ||
               fn_sv.ends_with("::PSSetConstantBuffers") ||
               fn_sv.ends_with("::VSSetConstantBuffers")) {
      // Pure-guest x86_64 D3D11 redundant single-slot state-bind elision via GuestComProxy::ctx_shadow
      // (eliminates redundant FEX VM exits on Unity's ~171k/s PSSetShaderResources & CB/Sampler binds!).
      uint8_t lim = 16;
      uint32_t off = 0x000;
      if (fn_sv.ends_with("::PSSetShaderResources"))      { lim = 16; off = 0x000; }
      else if (fn_sv.ends_with("::VSSetShaderResources")) { lim = 16; off = 0x080; }
      else if (fn_sv.ends_with("::PSSetSamplers"))        { lim = 16; off = 0x100; }
      else if (fn_sv.ends_with("::VSSetSamplers"))        { lim = 16; off = 0x180; }
      else if (fn_sv.ends_with("::PSSetConstantBuffers")) { lim = 14; off = 0x200; }
      else                                                { lim = 14; off = 0x270; }
      uint8_t kFast[] = {
        0x41, 0x83, 0xF8, 0x01,                               // cmp r8d, 1
        0x75, 0x23,                                           // jne .slow
        0x83, 0xFA, lim,                                      // cmp edx, lim
        0x73, 0x1E,                                           // jae .slow
        0x4D, 0x85, 0xC9,                                     // test r9, r9
        0x74, 0x19,                                           // jz .slow
        0x4C, 0x8B, 0x51, 0x18,                               // mov r10, [rcx + 0x18]
        0x4D, 0x85, 0xD2,                                     // test r10, r10
        0x74, 0x10,                                           // jz .slow
        0x89, 0xD2,                                           // mov edx, edx
        0x49, 0x8B, 0x01,                                     // mov rax, [r9]
        0x49, 0x39, 0x84, 0xD2, 0, 0, 0, 0,                   // cmp [r10 + rdx*8 + off], rax
        0x75, 0x01,                                           // jne .slow
        0xC3,                                                 // ret
      };
      std::memcpy(kFast + 34, &off, 4);
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv.ends_with("::PSSetShader") || fn_sv.ends_with("::VSSetShader")) {
      uint32_t off = fn_sv.ends_with("::PSSetShader") ? 0x2E0u : 0x2E8u;
      uint8_t kFast[] = {
        0x45, 0x85, 0xC9,                         // test r9d, r9d
        0x75, 0x13,                               // jnz .slow
        0x4C, 0x8B, 0x51, 0x18,                   // mov r10, [rcx + 0x18]
        0x4D, 0x85, 0xD2,                         // test r10, r10
        0x74, 0x0A,                               // jz .slow
        0x49, 0x39, 0x92, 0, 0, 0, 0,             // cmp [r10 + off], rdx
        0x75, 0x01,                               // jne .slow
        0xC3,                                     // ret
      };
      std::memcpy(kFast + 17, &off, 4);
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv.ends_with("::IASetInputLayout")) {
      static const uint8_t kFast[] = {
        0x4C, 0x8B, 0x51, 0x18,                   // mov r10, [rcx + 0x18]
        0x4D, 0x85, 0xD2,                         // test r10, r10
        0x74, 0x0A,                               // jz .slow
        0x49, 0x39, 0x92, 0xF0, 0x02, 0x00, 0x00, // cmp [r10 + 0x2f0], rdx
        0x75, 0x01,                               // jne .slow
        0xC3,                                     // ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv.ends_with("::IASetPrimitiveTopology")) {
      static const uint8_t kFast[] = {
        0x4C, 0x8B, 0x51, 0x18,                   // mov r10, [rcx + 0x18]
        0x4D, 0x85, 0xD2,                         // test r10, r10
        0x74, 0x0A,                               // jz .slow
        0x41, 0x39, 0x92, 0xF8, 0x02, 0x00, 0x00, // cmp dword [r10 + 0x2f8], edx
        0x75, 0x01,                               // jne .slow
        0xC3,                                     // ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else if (fn_sv == "ReleaseSRWLockShared" || fn_sv == "RtlReleaseSRWLockShared") {
      static const uint8_t kFast[] = {
        0x48, 0x85, 0xC9,                   // test rcx, rcx
        0x74, 0x12,                         // jz .done
        0x8B, 0x01,                         // mov eax, [rcx]
        0xA9, 0x00, 0x00, 0x00, 0x80,       // test eax, 0x80000000
        0x75, 0x0A,                         // jnz .slow
        0x8D, 0x50, 0xFF,                   // lea edx, [rax-1]
        0xF0, 0x0F, 0xB1, 0x11,             // lock cmpxchg [rcx], edx
        0x75, 0x01,                         // jne .slow
        0xC3,                               // .done: ret
      };
      emit_fast64(kFast, sizeof(kFast), true);
    } else {
      stub_used_ += kFexStubStride;
      // Hot-patchable 25-byte x86_64 guest->host thunk (clean 5B and 14B detour boundaries):
      //   48 8D 64 24 00; 48 8D 64 24 00; 0F 1F 40 00; mov r10, rcx; mov eax, id; syscall; ret
      p[0]  = 0x48; p[1]  = 0x8D; p[2]  = 0x64; p[3]  = 0x24; p[4]  = 0x00;
      p[5]  = 0x48; p[6]  = 0x8D; p[7]  = 0x64; p[8]  = 0x24; p[9]  = 0x00;
      p[10] = 0x0F; p[11] = 0x1F; p[12] = 0x40; p[13] = 0x00;
      p[14] = 0x49; p[15] = 0x89; p[16] = 0xCA;
      p[17] = 0xB8;
      std::memcpy(p + 18, &id, 4);
      p[22] = 0x0F; p[23] = 0x05;
      p[24] = 0xC3;
    }

    uint32_t pslot = (fn_tag && *fn_tag) ? perf::alloc_api_slot(dll_tag ? dll_tag : "win64", fn_tag) : 0xFFFFFFFFu;
    thunks64_[count] = Host64ThunkEntry{host_fn, marshaler, p, pslot, needs_seh};
    thunk64_count_.store(count + 1u, std::memory_order_release);
    return p;
  }

  uint32_t alloc_host32_thunk(uint32_t thunk_id) override {
    std::lock_guard<std::mutex> lock(mtx_);
    ensure_stub_arena();
    if (!stub_arena_ || stub_used_ + kFexStubStride > kFexStubArenaSize - 0x40000) return 0;
    uint32_t id = kFexThunk32Base + thunk_id;
    uint8_t* slot = stub_arena_ + stub_used_;
    stub_used_ += kFexStubStride;

    // Standard hot-patchable 32-bit Win32 prologue + 8-byte FEX syscall thunk:
    std::memset(slot, 0x90, 8);
    uint8_t* p = slot + 8;
    p[0]  = 0x8B; p[1]  = 0xFF; // mov edi, edi
    p[2]  = 0x55;               // push ebp
    p[3]  = 0x8B; p[4]  = 0xEC; // mov ebp, esp
    p[5]  = 0x5D;               // pop ebp
    p[6]  = 0xB8;
    std::memcpy(p + 7, &id, 4);
    p[11] = 0xCD; p[12] = 0x80;
    p[13] = 0xC3;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
  }

  void flush_code_range(uintptr_t addr, size_t len) override {
    if (!ctx_ || len == 0) return;
    uint64_t start = static_cast<uint64_t>(addr) & ~0xFFFULL;
    uint64_t end   = (static_cast<uint64_t>(addr) + static_cast<uint64_t>(len) + 0xFFFULL) & ~0xFFFULL;
    uint64_t span  = end - start;
    std::unique_lock lk(ctx_->GetCodeInvalidationMutex());
    ctx_->InvalidateCodeBuffersCodeRange(start, span);
    std::lock_guard<std::mutex> tlk(threads_mtx_);
    for (auto* th : live_threads_) {
      ctx_->InvalidateThreadCachedCodeRange(th, start, span);
    }
  }

  bool try_handle_signal(int sig, void* siginfo_raw, void* uctx_raw) override {
    return fex_detail::handle_fex_internal_signal(
        sig, static_cast<siginfo_t*>(siginfo_raw), uctx_raw,
        ctx_.get(), t_fex_thread_, t_callret_stack_);
  }

  bool capture_signal_context(void* uctx_raw, void* win64_ctx_out) override {
    if (!ctx_ || !t_fex_thread_ || !sig_delegator_) return false;
    return fex_detail::reconstruct_win64_context_from_signal(
        uctx_raw, win64_ctx_out, ctx_.get(), t_fex_thread_, sig_delegator_->GetConfig());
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
    uint32_t flags = 0x0010000Fu;
    std::memcpy(c + 0x30, &flags, 4);
    uint32_t eflags = ctx_->ReconstructCompactedEFLAGS(t_fex_thread_, false, nullptr, 0);
    std::memcpy(c + 0x44, &eflags, 4);

    uint64_t guest_rsp = st.gregs[FEXCore::X86State::REG_RSP];
    uint64_t caller_rip = (guest_rsp > 0x10000ULL)
        ? *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(guest_rsp)) : st.rip;
    uint64_t caller_rsp = guest_rsp + 8ULL;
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
    if (!t_fex_thread_ || !t_syscall_head_ || !ctx_bytes) std::abort();
    auto* frame = t_fex_thread_->CurrentFrame;
    auto& st = frame->State;
    const auto* c = static_cast<const uint8_t*>(ctx_bytes);
    auto rd64 = [&](size_t off) -> uint64_t { uint64_t v = 0; std::memcpy(&v, c + off, 8); return v; };
    uint64_t target_rsp = rd64(0x98);

    st.gregs[FEXCore::X86State::REG_RAX] = rd64(0x78);
    st.gregs[FEXCore::X86State::REG_RCX] = rd64(0x80);
    st.gregs[FEXCore::X86State::REG_RDX] = rd64(0x88);
    st.gregs[FEXCore::X86State::REG_RBX] = rd64(0x90);
    st.gregs[FEXCore::X86State::REG_RSP] = target_rsp;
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

    // Walk active syscall nodes to find the exact host syscall level below `target_rsp`:
    //  - If caught inside an active callback (`DllMain`/`WndProc`), stops at the inner syscall!
    //  - If caught outside an active callback, unwinds across the skipped callback(s) cleanly!
    FexSyscallNode* target = t_syscall_head_;
    while (target->prev && target_rsp > target->prev->entry_guest_rsp) {
      target = target->prev;
    }
    t_syscall_head_ = target;
    t_cb_head_      = target->cb_top;
    frame->SignalHandlerRefCounter = target->saved_refcount;
    st.callret_sp = target->saved_callret_sp;
    std::longjmp(target->jb, 1);
  }

  void dispatch_syscall(FEXCore::Core::CpuStateFrame* Frame) {
    auto& st = Frame->State;
    uint32_t id = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RAX]);
    if (id == kFexReturnSentinel) {
      st.rip = 0;
      return;
    }

    if (id >= kFexThunk64Base && id < kFexThunk32Base) {
      perf::record_syscall();
      uint32_t idx = id - kFexThunk64Base;
      if (idx < thunk64_count_.load(std::memory_order_acquire)) {
        const Host64ThunkEntry& ent = thunks64_[idx];
        if (ent.host_fn && ent.marshaler) {
          uint64_t guest_rsp = st.gregs[FEXCore::X86State::REG_RSP];
          Win64CallFrame in{};
          in.gpr[0] = st.gregs[FEXCore::X86State::REG_R10]; // original RCX
          in.gpr[1] = st.gregs[FEXCore::X86State::REG_RDX];
          in.gpr[2] = st.gregs[FEXCore::X86State::REG_R8];
          in.gpr[3] = st.gregs[FEXCore::X86State::REG_R9];
          for (int i = 0; i < 4; ++i) in.xmm[i] = st.xmm.sse.data[i][0];
          in.stack = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(guest_rsp + 40ULL));

          Win64CallRet out{};
          const bool do_prof = (ent.perf_slot != 0xFFFFFFFFu) && perf::is_deep_profile_enabled();
          const uint64_t t_api0 = do_prof ? perf::api_enter_ns() : 0;
          if (!ent.needs_seh) {
            // Fast leaf path (all D3D11/DXGI COM thunks & non-SEH Win32 APIs):
            // zero mutex lock, zero 256B FexSyscallNode zero-init, zero Bionic setjmp!
            ent.marshaler(ent.host_fn, in, out);
          } else {
            FexSyscallNode snode;
            snode.prev             = t_syscall_head_;
            snode.cb_top           = t_cb_head_;
            snode.entry_guest_rsp  = guest_rsp;
            snode.saved_refcount   = Frame->SignalHandlerRefCounter;
            snode.saved_callret_sp = st.callret_sp;
            t_syscall_head_ = &snode;

            if (setjmp(snode.jb) != 0) {
              // Returned via restore_guest64_seh_context() -> Frame->State already holds catch RIP/regs!
              t_syscall_head_ = snode.prev;
              return;
            }

            ent.marshaler(ent.host_fn, in, out);
            t_syscall_head_ = snode.prev;
          }
          if (do_prof) perf::api_leave(ent.perf_slot, t_api0);

          st.gregs[FEXCore::X86State::REG_RAX] = out.rax;
          if (out.returns_float) {
            st.xmm.sse.data[0][0] = out.xmm0;
            st.xmm.sse.data[0][1] = 0;
          }
        }
      }
      // Resume at the `ret` instruction right after `syscall` (saved in RCX by FEX SyscallOp)
      st.rip = st.gregs[FEXCore::X86State::REG_RCX];
      return;
    }

    if (id >= kFexThunk32Base) {
      uint32_t orig_esp = static_cast<uint32_t>(st.gregs[FEXCore::X86State::REG_RSP]);

      if (t_raise32_head_ && orig_esp >= t_raise32_head_->entry_esp) {
        FexRaise32Node* target = t_raise32_head_;
        while (target->prev && orig_esp >= target->prev->entry_esp) {
          target = target->prev;
        }
        t_raise32_head_ = target;
        t_cb_head_      = target->cb_top;
        Frame->SignalHandlerRefCounter = target->saved_refcount;
        st.callret_sp   = target->saved_callret_sp;
        std::longjmp(target->jb, 1);
      }

      FexRaise32Node rnode; // intentionally uninitialized unless is_raise == true (avoids 256B memset/call)
      for (;;) {
        auto* volatile cur_frame = t_fex_thread_->CurrentFrame;
        auto& cur_st = cur_frame->State;
        uint32_t cur_id = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RAX]);
        orig_esp        = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RSP]);

        bool is_raise = false;
        for (uint32_t i = 0; i < raise32_fex_id_count_; ++i) {
          if (cur_id == raise32_fex_ids_[i]) { is_raise = true; break; }
        }
        if (is_raise) {
          rnode.prev             = t_raise32_head_;
          rnode.cb_top           = t_cb_head_;
          rnode.entry_esp        = orig_esp;
          rnode.saved_refcount   = cur_frame->SignalHandlerRefCounter;
          rnode.saved_callret_sp = cur_st.callret_sp;
          t_raise32_head_        = &rnode;
          if (setjmp(rnode.jb) != 0) {
            t_raise32_head_ = rnode.prev;
            continue;
          }
        }

        uint32_t thunk_id = cur_id - kFexThunk32Base;
        Guest32Regs regs{};
        regs.eax = cur_id;
        regs.ebx = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RBX]);
        regs.ecx = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RCX]);
        regs.edx = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RDX]);
        regs.esi = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RSI]);
        regs.edi = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RDI]);
        regs.ebp = static_cast<uint32_t>(cur_st.gregs[FEXCore::X86State::REG_RBP]);

        auto* t64 = current_teb();
        uint32_t prev_wow_esp = t64 ? t64->Wow32SavedEsp32 : 0;
        if (t64) t64->Wow32SavedEsp32 = orig_esp;
        regs.esp = orig_esp - 4u;
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(regs.esp)) = thunk_id;

        urn_win32_thunk_dispatch_c(&regs);
        if (is_raise) t_raise32_head_ = rnode.prev;
        if (t64) t64->Wow32SavedEsp32 = prev_wow_esp;

        uint32_t ret_esp = regs.esp - 4u;
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ret_esp)) = regs.eip;
        cur_st.gregs[FEXCore::X86State::REG_RAX] = regs.eax;
        cur_st.gregs[FEXCore::X86State::REG_RBX] = regs.ebx;
        cur_st.gregs[FEXCore::X86State::REG_RCX] = regs.ecx;
        cur_st.gregs[FEXCore::X86State::REG_RDX] = regs.edx;
        cur_st.gregs[FEXCore::X86State::REG_RSI] = regs.esi;
        cur_st.gregs[FEXCore::X86State::REG_RDI] = regs.edi;
        cur_st.gregs[FEXCore::X86State::REG_RBP] = regs.ebp;
        cur_st.gregs[FEXCore::X86State::REG_RSP] = ret_esp;
        cur_st.rip = cur_st.rip + 2;
        break;
      }
    }
  }

private:
  FEXCore::Core::InternalThreadState* ensure_fex_thread() {
    if (!t_fex_thread_) {
      auto* teb64 = init_current_thread_teb();
      Win32TEB* teb32 = nullptr;
      if (is_32bit_) {
        // Reuse TEB32's single 4 MB `< 2 GB` stack so `TEB32->StackLimit..StackBase`,
        // `Wow32SavedEsp32`, and FEX `REG_RSP` all share the exact same stack!
        teb32 = init_current_thread_teb32();
        t_guest_stack_base_ = 0; // owned & unmapped by `cleanup_current_thread_teb32()`
        t_guest_stack_size_ = 0;
      } else {
        constexpr size_t kStackSz = 8 * 1024 * 1024;
        void* stk = mmap(nullptr, kStackSz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        t_guest_stack_base_ = reinterpret_cast<uint64_t>(stk);
        t_guest_stack_size_ = kStackSz;
      }

      t_fex_thread_ = ctx_->CreateThread(nullptr);
      t_callret_stack_.init(t_fex_thread_);
      {
        std::lock_guard<std::mutex> tlk(threads_mtx_);
        live_threads_.insert(t_fex_thread_);
      }

      auto& st = t_fex_thread_->CurrentFrame->State;
      st.FCW = 0x027Fu; // Windows 53-bit x87 FPU control word
      st.segment_arrays[0] = gdt_;
      st.segment_arrays[1] = gdt_;
      st.cs_idx = is_32bit_ ? 0x23u : 0x33u;
      st.ds_idx = 0x2Bu;
      st.es_idx = 0x2Bu;
      st.ss_idx = 0x2Bu;
      st.gs_cached = reinterpret_cast<uint64_t>(teb64);

      if (is_32bit_ && teb32) {
        st.gregs[FEXCore::X86State::REG_RSP] = teb64->Wow32SavedEsp32;
        teb64->StackBase  = teb32->StackBase;
        teb64->StackLimit = teb32->StackLimit;
        st.fs_cached = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(teb32));
      } else {
        st.gregs[FEXCore::X86State::REG_RSP] = t_guest_stack_base_ + t_guest_stack_size_ - 64ULL;
        teb64->StackBase  = t_guest_stack_base_ + t_guest_stack_size_;
        teb64->StackLimit = t_guest_stack_base_;
      }
      t_fex_thread_->CurrentFrame->Pointers.ThunkCallbackRet = static_cast<uintptr_t>(ret_stub64_);
    }
    return t_fex_thread_;
  }

  std::mutex mtx_;
  std::mutex threads_mtx_;
  std::unordered_set<FEXCore::Core::InternalThreadState*> live_threads_;
  bool is_32bit_ = false;
  bool mono_loaded_ = false;
  uint8_t* stub_arena_ = nullptr;
  size_t stub_used_ = 0;
  uint64_t ret_stub64_ = 0;
  uint32_t ret_stub32_ = 0;
  uint32_t enter32_stub_ = 0;
  uint32_t raise32_fex_ids_[8]{};
  uint32_t raise32_fex_id_count_ = 0;
  fextl::unique_ptr<FEXCore::Context::Context> ctx_;
  std::unique_ptr<UrnFexSignalDelegator> sig_delegator_;
  std::unique_ptr<UrnFexSyscallHandler> syscall_handler_;
  FEXCore::Core::CPUState::gdt_segment gdt_[32]{};
  Host64ThunkEntry thunks64_[kMaxThunks64]{};
  std::atomic<uint32_t> thunk64_count_{0};

  static thread_local FEXCore::Core::InternalThreadState* t_fex_thread_;
  static thread_local fex_detail::GuardedCallRetStack     t_callret_stack_;
  static thread_local uint64_t         t_guest_stack_base_;
  static thread_local size_t           t_guest_stack_size_;
  static thread_local FexCallbackNode*  t_cb_head_;
  static thread_local FexSyscallNode*   t_syscall_head_;
  static thread_local FexRaise32Node*   t_raise32_head_;
};

thread_local FEXCore::Core::InternalThreadState* FexArm64Backend::t_fex_thread_ = nullptr;
thread_local fex_detail::GuardedCallRetStack     FexArm64Backend::t_callret_stack_{};
thread_local uint64_t          FexArm64Backend::t_guest_stack_base_ = 0;
thread_local size_t            FexArm64Backend::t_guest_stack_size_ = 0;
thread_local FexCallbackNode*  FexArm64Backend::t_cb_head_ = nullptr;
thread_local FexSyscallNode*   FexArm64Backend::t_syscall_head_ = nullptr;
thread_local FexRaise32Node*   FexArm64Backend::t_raise32_head_ = nullptr;

void UrnFexSyscallHandler::HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) {
  owner_->dispatch_syscall(Frame);
}

void UrnFexSyscallHandler::InvalidateGuestCodeRange(FEXCore::Core::InternalThreadState* /*Thread*/,
                                                    uint64_t Start,
                                                    uint64_t Length) {
  owner_->flush_code_range(static_cast<uintptr_t>(Start), static_cast<size_t>(Length));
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
