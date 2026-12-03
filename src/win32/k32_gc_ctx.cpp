#include "win32/win32_types.hpp"
#include "cpu/win64_seh.hpp"
#include "common/log.hpp"

#include <atomic>
#include <csignal>
#include <cstring>
#include <ctime>
#include <mutex>
#include <pthread.h>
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
};
static_assert(offsetof(Win64Context, ContextFlags) == 0x30);
static_assert(offsetof(Win64Context, Rax) == 0x78);
static_assert(offsetof(Win64Context, Rsp) == 0x98);
static_assert(offsetof(Win64Context, Rip) == 0xF8);

struct SuspendState {
  std::atomic<int> count{0};
  std::atomic<bool> in_signal{false};
  sem_t suspended_ack{};
  sem_t resume_sem{};
  Win64Context saved_ctx{};
};

std::mutex g_susp_mtx;
std::unordered_map<pthread_t, SuspendState*> g_susp_map;

SuspendState* get_susp_state(pthread_t pt) {
  std::lock_guard<std::mutex> lock(g_susp_mtx);
  auto it = g_susp_map.find(pt);
  if (it != g_susp_map.end()) return it->second;
  auto* st = new SuspendState();
  sem_init(&st->suspended_ack, 0, 0);
  sem_init(&st->resume_sem, 0, 0);
  g_susp_map[pt] = st;
  return st;
}

void gc_suspend_sig_handler(int /*sig*/, siginfo_t* info, void* uctx_raw) {
  auto* st = static_cast<SuspendState*>(info ? info->si_value.sival_ptr : nullptr);
  if (!st) return;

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
  (void)uctx_raw;
#endif

  st->in_signal.store(true, std::memory_order_release);
  sem_post(&st->suspended_ack);
  while (sem_wait(&st->resume_sem) == -1) {
    // retry on EINTR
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

URN_MS_ABI void k32_RtlCaptureContext(Win64Context* ctx) {
  if (!ctx) return;
  std::memset(ctx, 0, sizeof(Win64Context));
  ctx->ContextFlags = 0x0010000B;
#if defined(URN_HOST_X86_64)
  uint64_t rsp_val = 0, rbp_val = 0;
  __asm__ volatile("mov %%rsp, %0\n\tmov %%rbp, %1" : "=r"(rsp_val), "=r"(rbp_val));
  ctx->Rsp = rsp_val;
  ctx->Rbp = rbp_val;
  ctx->Rip = reinterpret_cast<uint64_t>(__builtin_return_address(0));
#endif
}

URN_MS_ABI BOOL k32_GetThreadContext(HANDLE hThread, Win64Context* lpContext) {
  if (!lpContext) return 0;
  pthread_t pt = 0;
  bool start_susp = false;
  if (hThread == kCurrentThreadPseudo ||
      (get_thread_pthread(hThread, &pt, &start_susp) && pthread_equal(pt, pthread_self()))) {
    DWORD flags = lpContext->ContextFlags;
    k32_RtlCaptureContext(lpContext);
    lpContext->ContextFlags = flags ? flags : 0x0010000B;
    return 1;
  }
  if (!pt) {
    cpu::set_last_error(kErrorInvalidHandle);
    return 0;
  }
  auto* st = get_susp_state(pt);
  DWORD orig_flags = lpContext->ContextFlags;
  std::memcpy(lpContext, &st->saved_ctx, sizeof(Win64Context));
  lpContext->ContextFlags = orig_flags ? orig_flags : st->saved_ctx.ContextFlags;
  return 1;
}

} // namespace

DWORD gc_suspend_thread_handle(HANDLE h) {
  ensure_gc_sig_installed();
  pthread_t pt = 0;
  bool start_susp = false;
  if (!get_thread_pthread(h, &pt, &start_susp) || !pt || pthread_equal(pt, pthread_self())) {
    return 0;
  }
  auto* st = get_susp_state(pt);
  int prev = st->count.fetch_add(1);
  if (prev == 0) {
    sigval sv{};
    sv.sival_ptr = st;
    if (pthread_sigqueue(pt, gc_suspend_sig(), sv) == 0) {
      struct timespec ts{};
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 50000000L; // 50ms safety timeout
      if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
      }
      if (sem_timedwait(&st->suspended_ack, &ts) != 0) {
        URN_WARN("gc", "SuspendThread timed out waiting for thread ack");
        st->count.store(0);
      }
    } else {
      st->count.store(0);
    }
  }
  return static_cast<DWORD>(prev);
}

bool gc_resume_thread_handle(HANDLE h, DWORD* out_prev) {
  pthread_t pt = 0;
  bool start_susp = false;
  if (!get_thread_pthread(h, &pt, &start_susp) || !pt) return false;
  auto* st = get_susp_state(pt);
  int cur = st->count.load();
  if (cur <= 0) return false;
  int prev = st->count.fetch_sub(1);
  if (prev == 1 && st->in_signal.load(std::memory_order_acquire)) {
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
  uint64_t rrip = reinterpret_cast<uint64_t>(__builtin_return_address(0));
  uint64_t rrsp = reinterpret_cast<uint64_t>(__builtin_frame_address(0)) + 16;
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

void register_k32_gc_ctx(Runtime& rt) {
  ensure_gc_sig_installed();
  URN_REG_K32(rt, "GetThreadContext",         k32_GetThreadContext);
  URN_REG_K32(rt, "RtlCaptureContext",        k32_RtlCaptureContext);
  URN_REG_K32(rt, "RtlCaptureStackBackTrace", k32_RtlCaptureStackBackTrace);
  rt.register_api("ntdll.dll", "RtlCaptureContext",        reinterpret_cast<void*>(&k32_RtlCaptureContext));
  rt.register_api("ntdll.dll", "RtlCaptureStackBackTrace", reinterpret_cast<void*>(&k32_RtlCaptureStackBackTrace));
}

} // namespace urn::win32
