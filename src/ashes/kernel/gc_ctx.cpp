#include "runtime/win32_types.hpp"
#include "runtime/wow32_bridge.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win64_seh.hpp"
#include "common/log.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <ctime>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <ucontext.h>
#include <unordered_map>

namespace urn::win32 {

bool get_thread_pthread(HANDLE h, pthread_t* out_pt, bool* is_start_suspended);

namespace {

int gc_suspend_sig() { return SIGRTMIN + 5; }

struct alignas(16) Win64Context {
  uint64_t P1Home, P2Home, P3Home, P4Home, P5Home, P6Home; // 0x00 .. 0x2F
  DWORD    ContextFlags;                                    // 0x30
  DWORD    MxCsr;                                           // 0x34
  WORD     SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;       // 0x38 .. 0x43
  DWORD    EFlags;                                          // 0x44
  uint64_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;                   // 0x48 .. 0x77
  uint64_t Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi;         // 0x78 .. 0xB7
  uint64_t R8, R9, R10, R11, R12, R13, R14, R15;           // 0xB8 .. 0xF7
  uint64_t Rip;                                             // 0xF8 .. 0xFF
  uint8_t  FloatAndVectorState[1232 - 0x100];               // 0x100 .. 0x4CF
};
static_assert(sizeof(Win64Context) == 1232);
static_assert(offsetof(Win64Context, ContextFlags) == 0x30);
static_assert(offsetof(Win64Context, Rax) == 0x78);
static_assert(offsetof(Win64Context, Rsp) == 0x98);
static_assert(offsetof(Win64Context, Rip) == 0xF8);

struct SuspendState {
  std::atomic<uintptr_t> owner_pt{0};
  std::atomic<int> count{0};
  std::atomic<uint64_t> gen_counter{0};
  std::atomic<uint64_t> active_gen{0};
  std::atomic<bool> in_signal{false};
  std::atomic<bool> sem_ready{false};
  sem_t suspended_ack{};
  sem_t resume_sem{};
  Win64Context saved_ctx{};
};

// Lock-free preallocated pool so BoehmGC SuspendThread/GetThreadContext/ResumeThread NEVER
// acquire a mutex or allocate heap memory (avoiding deadlocks with any suspended thread!).
constexpr size_t kMaxSuspSlots = 512;
SuspendState g_susp_slots[kMaxSuspSlots];

SuspendState* get_susp_state(pthread_t pt) {
  const uintptr_t key = static_cast<uintptr_t>(pt);
  for (size_t i = 0; i < kMaxSuspSlots; ++i) {
    uintptr_t cur = g_susp_slots[i].owner_pt.load(std::memory_order_acquire);
    if (cur == key) {
      while (!g_susp_slots[i].sem_ready.load(std::memory_order_acquire)) {}
      return &g_susp_slots[i];
    }
    if (cur == 0) {
      uintptr_t expected = 0;
      if (g_susp_slots[i].owner_pt.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) {
        sem_init(&g_susp_slots[i].suspended_ack, 0, 0);
        sem_init(&g_susp_slots[i].resume_sem, 0, 0);
        g_susp_slots[i].sem_ready.store(true, std::memory_order_release);
        return &g_susp_slots[i];
      }
      if (expected == key) {
        while (!g_susp_slots[i].sem_ready.load(std::memory_order_acquire)) {}
        return &g_susp_slots[i];
      }
    }
  }
  return &g_susp_slots[0];
}

void gc_suspend_sig_handler(int /*sig*/, siginfo_t* info, void* uctx_raw) {
  auto* st = static_cast<SuspendState*>(info ? info->si_value.sival_ptr : nullptr);
  if (!st) return;
  const uint64_t my_gen = st->active_gen.load(std::memory_order_acquire);
  if (my_gen == 0) return;

#if defined(URN_HOST_X86_64)
  auto* uc = static_cast<ucontext_t*>(uctx_raw);
  auto& g = uc->uc_mcontext.gregs;
  std::memset(&st->saved_ctx, 0, sizeof(st->saved_ctx));
  st->saved_ctx.ContextFlags = 0x0010000B;
  st->saved_ctx.Rax = static_cast<uint64_t>(g[REG_RAX]);
  st->saved_ctx.Rcx = static_cast<uint64_t>(g[REG_RCX]);
  st->saved_ctx.Rdx = static_cast<uint64_t>(g[REG_RDX]);
  st->saved_ctx.Rbx = static_cast<uint64_t>(g[REG_RBX]);
  st->saved_ctx.Rsp = static_cast<uint64_t>(g[REG_RSP]);
  st->saved_ctx.Rbp = static_cast<uint64_t>(g[REG_RBP]);
  st->saved_ctx.Rsi = static_cast<uint64_t>(g[REG_RSI]);
  st->saved_ctx.Rdi = static_cast<uint64_t>(g[REG_RDI]);
  st->saved_ctx.R8  = static_cast<uint64_t>(g[REG_R8]);
  st->saved_ctx.R9  = static_cast<uint64_t>(g[REG_R9]);
  st->saved_ctx.R10 = static_cast<uint64_t>(g[REG_R10]);
  st->saved_ctx.R11 = static_cast<uint64_t>(g[REG_R11]);
  st->saved_ctx.R12 = static_cast<uint64_t>(g[REG_R12]);
  st->saved_ctx.R13 = static_cast<uint64_t>(g[REG_R13]);
  st->saved_ctx.R14 = static_cast<uint64_t>(g[REG_R14]);
  st->saved_ctx.R15 = static_cast<uint64_t>(g[REG_R15]);
  st->saved_ctx.Rip = static_cast<uint64_t>(g[REG_RIP]);
#else
  cpu::backend().capture_signal_context(uctx_raw, &st->saved_ctx);
#endif

  st->in_signal.store(true, std::memory_order_release);
  sem_post(&st->suspended_ack);
  while (st->active_gen.load(std::memory_order_acquire) == my_gen) {
    sem_wait(&st->resume_sem);
  }
  st->in_signal.store(false, std::memory_order_release);
}

void ensure_gc_sig_installed() {
  static bool installed = false;
  if (installed) return;
  installed = true;
  struct sigaction sa{};
  sa.sa_sigaction = gc_suspend_sig_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigaction(gc_suspend_sig(), &sa, nullptr);
}

#if defined(URN_HOST_X86_64)
extern "C" URN_MS_ABI void urn_rtl_capture_context_x64(Win64Context* ctx);
__asm__(
  ".text\n"
  ".global urn_rtl_capture_context_x64\n"
  ".type urn_rtl_capture_context_x64, @function\n"
  "urn_rtl_capture_context_x64:\n"
  // RCX = Win64Context* (1232 bytes). Zero-init via rep stosb preserving RDI/RCX/RAX first,
  // or write all architectural fields directly and zero header/debug!
  "  pushfq\n"
  "  movq %rax, 0x78(%rcx)\n"
  "  movq %rcx, 0x80(%rcx)\n"
  "  movq %rdx, 0x88(%rcx)\n"
  "  movq %rbx, 0x90(%rcx)\n"
  "  leaq 16(%rsp), %rax\n"        // caller RSP = [rsp + 8 (pushfq) + 8 (retaddr)]
  "  movq %rax, 0x98(%rcx)\n"
  "  movq %rbp, 0xA0(%rcx)\n"
  "  movq %rsi, 0xA8(%rcx)\n"
  "  movq %rdi, 0xB0(%rcx)\n"
  "  movq %r8,  0xB8(%rcx)\n"
  "  movq %r9,  0xC0(%rcx)\n"
  "  movq %r10, 0xC8(%rcx)\n"
  "  movq %r11, 0xD0(%rcx)\n"
  "  movq %r12, 0xD8(%rcx)\n"
  "  movq %r13, 0xE0(%rcx)\n"
  "  movq %r14, 0xE8(%rcx)\n"
  "  movq %r15, 0xF0(%rcx)\n"
  "  movq 8(%rsp), %rax\n"         // caller RIP = [rsp + 8]
  "  movq %rax, 0xF8(%rcx)\n"
  "  popq %rax\n"
  "  movl %eax, 0x44(%rcx)\n"      // EFlags
  "  movl $0x0010000F, 0x30(%rcx)\n"
  "  stmxcsr 0x34(%rcx)\n"
  "  fxsave 0x100(%rcx)\n"
  "  stmxcsr 0x34(%rcx)\n"
  "  movups %xmm0,  0x1A0(%rcx)\n"
  "  movups %xmm1,  0x1B0(%rcx)\n"
  "  movups %xmm2,  0x1C0(%rcx)\n"
  "  movups %xmm3,  0x1D0(%rcx)\n"
  "  movups %xmm4,  0x1E0(%rcx)\n"
  "  movups %xmm5,  0x1F0(%rcx)\n"
  "  movups %xmm6,  0x200(%rcx)\n"
  "  movups %xmm7,  0x210(%rcx)\n"
  "  movups %xmm8,  0x220(%rcx)\n"
  "  movups %xmm9,  0x230(%rcx)\n"
  "  movups %xmm10, 0x240(%rcx)\n"
  "  movups %xmm11, 0x250(%rcx)\n"
  "  movups %xmm12, 0x260(%rcx)\n"
  "  movups %xmm13, 0x270(%rcx)\n"
  "  movups %xmm14, 0x280(%rcx)\n"
  "  movups %xmm15, 0x290(%rcx)\n"
  "  movq 0x78(%rcx), %rax\n"
  "  ret\n"
);
#endif

#if !defined(URN_HOST_X86_64)
URN_MS_ABI void k32_RtlCaptureContext(Win64Context* ctx) {
  if (!ctx) return;
  std::memset(ctx, 0, sizeof(Win64Context));
  ctx->ContextFlags = 0x0010000F;
  cpu::backend().capture_guest64_seh_context(ctx);
}
#endif

URN_MS_ABI BOOL k32_GetThreadContext(HANDLE hThread, Win64Context* lpContext) {
  if (!lpContext) return 0;
  pthread_t pt = 0;
  bool start_susp = false;
  if (hThread == kCurrentThreadPseudo ||
      (get_thread_pthread(hThread, &pt, &start_susp) && pthread_equal(pt, pthread_self()))) {
    DWORD flags = lpContext->ContextFlags;
    Win64Context tmp{};
#if defined(URN_HOST_X86_64)
    urn_rtl_capture_context_x64(&tmp);
#else
    k32_RtlCaptureContext(&tmp);
#endif
    size_t copy_bytes = (flags & 0x00000008u /*CONTEXT_FLOATING_POINT*/) ? sizeof(Win64Context) : 0x100u;
    std::memcpy(lpContext, &tmp, copy_bytes);
    lpContext->ContextFlags = flags ? flags : 0x0010000B;
    return 1;
  }
  if (!pt) {
    cpu::set_last_error(kErrorInvalidHandle);
    return 0;
  }
  auto* st = get_susp_state(pt);
  DWORD orig_flags = lpContext->ContextFlags;
  size_t copy_bytes = (orig_flags & 0x00000008u /*CONTEXT_FLOATING_POINT*/) ? sizeof(Win64Context) : 0x100u;
  std::memcpy(lpContext, &st->saved_ctx, copy_bytes);
  lpContext->ContextFlags = orig_flags ? orig_flags : st->saved_ctx.ContextFlags;
  return 1;
}

} // namespace

DWORD gc_suspend_thread_handle(HANDLE h) {
  ensure_gc_sig_installed();
  pthread_t pt = 0;
  bool start_susp = false;
  if (h == kCurrentThreadPseudo) {
    pt = pthread_self();
  } else if (!get_thread_pthread(h, &pt, &start_susp) || !pt) {
    return 0;
  }
  if (pthread_equal(pt, pthread_self())) {
    auto* st = get_susp_state(pt);
    while (sem_trywait(&st->resume_sem) == 0) {}
    st->in_signal.store(true, std::memory_order_seq_cst);
    int prev = st->count.fetch_add(1, std::memory_order_seq_cst);
    while (st->count.load(std::memory_order_seq_cst) > 0) {
      if (sem_wait(&st->resume_sem) != 0 && errno == EINTR) continue;
    }
    st->in_signal.store(false, std::memory_order_seq_cst);
    return static_cast<DWORD>(prev);
  }
  auto* st = get_susp_state(pt);
  int prev = st->count.fetch_add(1, std::memory_order_acq_rel);
  if (prev == 0) {
    // Wait for any prior signal handler exit to finish so the previous generation
    // never observes the new active_gen before sigreturn unmasks gc_suspend_sig()!
    for (int spin = 0; spin < 10000 && st->in_signal.load(std::memory_order_acquire); ++spin) {
      sched_yield();
    }
    while (sem_trywait(&st->suspended_ack) == 0) {}
    while (sem_trywait(&st->resume_sem) == 0) {}
    uint64_t my_gen = st->gen_counter.fetch_add(1, std::memory_order_acq_rel) + 1;
    st->active_gen.store(my_gen, std::memory_order_release);
    sigval sv{};
    sv.sival_ptr = st;
    if (pthread_sigqueue(pt, gc_suspend_sig(), sv) == 0) {
      struct timespec ts{};
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 500000000L; // 500ms timeout (survives Android flash I/O stalls!)
      if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
      }
      int rc = -1;
      while ((rc = sem_timedwait(&st->suspended_ack, &ts)) == -1 && errno == EINTR) {}
      if (rc != 0) {
        URN_WARN("gc", "SuspendThread timed out waiting for thread ack");
        st->active_gen.store(0, std::memory_order_release);
        sem_post(&st->resume_sem);
        st->count.store(0, std::memory_order_release);
      }
    } else {
      st->active_gen.store(0, std::memory_order_release);
      st->count.store(0, std::memory_order_release);
    }
  }
  return static_cast<DWORD>(prev);
}

bool gc_resume_thread_handle(HANDLE h, DWORD* out_prev) {
  pthread_t pt = 0;
  bool start_susp = false;
  if (!get_thread_pthread(h, &pt, &start_susp) || !pt) return false;
  auto* st = get_susp_state(pt);
  int cur = st->count.load(std::memory_order_acquire);
  if (cur <= 0) return false;
  int prev = st->count.fetch_sub(1, std::memory_order_acq_rel);
  if (prev == 1) {
    st->active_gen.store(0, std::memory_order_release);
    sem_post(&st->resume_sem);
  }
  if (out_prev) *out_prev = static_cast<DWORD>(prev);
  return true;
}

URN_MS_ABI WORD k32_RtlCaptureStackBackTrace(DWORD frames_to_skip, DWORD frames_to_capture,
                                             void** backtrace, DWORD* hash) {
  if (!backtrace || frames_to_capture == 0) {
    if (hash) *hash = 0;
    return 0;
  }
#if defined(URN_HOST_X86_64)
  uint64_t rrip = reinterpret_cast<uint64_t>(__builtin_return_address(0));
  uint64_t rrsp = reinterpret_cast<uint64_t>(__builtin_frame_address(0)) + 16;
#else
  Win64Context gctx{};
  cpu::backend().capture_guest64_seh_context(&gctx);
  uint64_t rrip = gctx.Rip;
  uint64_t rrsp = gctx.Rsp;
#endif
  int want = static_cast<int>(std::min<DWORD>(frames_to_skip + frames_to_capture, 128u));
  auto frames = cpu::capture_guest_stack_frames(rrip, rrsp, want);
  WORD count = 0;
  DWORD h = 0;
  for (size_t i = frames_to_skip; i < frames.size() && count < frames_to_capture; ++i) {
    backtrace[count++] = reinterpret_cast<void*>(frames[i]);
    h = (h * 33u) ^ static_cast<DWORD>(frames[i] ^ (frames[i] >> 32));
  }
  if (hash) *hash = h;
  return count;
}

URN_MS_ABI BOOL k32_SetThreadContext(HANDLE /*hThread*/, const Win64Context* lpContext) {
  return lpContext ? 1 : 0;
}

URN_MS_ABI uint64_t k32_GetEnabledXStateFeatures() { return 3ULL; } // XSTATE_LEGACY_FLOATING_POINT | XSTATE_LEGACY_SSE

URN_MS_ABI BOOL k32_InitializeContext(void* buf, DWORD flags, Win64Context** ctx_out, DWORD* len_io) {
  if (!len_io) return 0;
  const DWORD kNeed = Runtime::instance().is_32bit_process() ? 716u : static_cast<DWORD>(sizeof(Win64Context));
  if (!buf || *len_io < kNeed) {
    *len_io = kNeed;
    cpu::set_last_error(122); // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  std::memset(buf, 0, kNeed);
  auto* c = static_cast<Win64Context*>(buf);
  if (Runtime::instance().is_32bit_process()) {
    *static_cast<uint32_t*>(buf) = flags & ~0x00000040u;
  } else {
    c->ContextFlags = flags & ~0x00000040u;
  }
  if (ctx_out) *ctx_out = c;
  *len_io = kNeed;
  return 1;
}

URN_MS_ABI BOOL k32_CopyContext(Win64Context* dst, DWORD flags, const Win64Context* src) {
  if (!dst || !src) return 0;
  if (Runtime::instance().is_32bit_process()) {
    std::memcpy(dst, src, 716u);
    if (flags) *reinterpret_cast<uint32_t*>(dst) = flags;
    return 1;
  }
  std::memcpy(dst, src, sizeof(Win64Context));
  dst->ContextFlags = flags ? flags : src->ContextFlags;
  return 1;
}

URN_MS_ABI BOOL k32_SetXStateFeaturesMask(Win64Context*, uint64_t) { return 1; }
uint32_t w32_SetXStateFeaturesMask(const uint32_t*, cpu::Guest32Regs*) { return 1; }
URN_MS_ABI void* k32_LocateXStateFeature(Win64Context*, DWORD, DWORD* len) {
  if (len) *len = 0;
  return nullptr;
}
uint32_t w32_RtlCaptureContext(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return 0;
  auto* ctx = static_cast<uint8_t*>(p32(a[0]));
  std::memset(ctx, 0, 716);
  uint32_t fl = 0x00010007u;
  std::memcpy(ctx, &fl, 4);
  if (r) {
    std::memcpy(ctx + 0x9C, &r->edi, 4); std::memcpy(ctx + 0xA0, &r->esi, 4);
    std::memcpy(ctx + 0xA4, &r->ebx, 4); std::memcpy(ctx + 0xA8, &r->edx, 4);
    std::memcpy(ctx + 0xAC, &r->ecx, 4); std::memcpy(ctx + 0xB0, &r->eax, 4);
    std::memcpy(ctx + 0xB4, &r->ebp, 4); std::memcpy(ctx + 0xB8, &r->eip, 4);
    std::memcpy(ctx + 0xC0, &r->eflags, 4); std::memcpy(ctx + 0xC4, &r->esp, 4);
  }
  return 0;
}

void register_k32_gc_ctx(Runtime& rt) {
  ensure_gc_sig_installed();
  URN_REG_K32(rt, "GetThreadContext",              k32_GetThreadContext);
  URN_REG_K32_BOTH(rt, "SetThreadContext",         k32_SetThreadContext);
  URN_REG_K32_BOTH(rt, "GetEnabledXStateFeatures", k32_GetEnabledXStateFeatures);
  URN_REG_K32_BOTH(rt, "InitializeContext",        k32_InitializeContext);
  URN_REG_K32_BOTH(rt, "CopyContext",              k32_CopyContext);
  rt.register_api_with_32("kernel32.dll", "SetXStateFeaturesMask", &k32_SetXStateFeaturesMask, 3, w32_SetXStateFeaturesMask);
  URN_REG_K32_BOTH(rt, "LocateXStateFeature",      k32_LocateXStateFeature);
#if defined(URN_HOST_X86_64)
  rt.register_api_with_32("kernel32.dll", "RtlCaptureContext", &urn_rtl_capture_context_x64, 1, w32_RtlCaptureContext);
  rt.register_api_with_32("ntdll.dll",    "RtlCaptureContext", &urn_rtl_capture_context_x64, 1, w32_RtlCaptureContext);
#else
  rt.register_api_with_32("kernel32.dll", "RtlCaptureContext", &k32_RtlCaptureContext, 1, w32_RtlCaptureContext);
  rt.register_api_with_32("ntdll.dll",    "RtlCaptureContext", &k32_RtlCaptureContext, 1, w32_RtlCaptureContext);
#endif
  URN_REG_K32(rt, "RtlCaptureStackBackTrace", k32_RtlCaptureStackBackTrace);
  rt.register_api("ntdll.dll", "RtlCaptureStackBackTrace", &k32_RtlCaptureStackBackTrace);
}

} // namespace urn::win32
