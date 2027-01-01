#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "cpu/exec_backend.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <linux/futex.h>
#include <mutex>
#include <shared_mutex>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace urn::win32 {

namespace {

struct alignas(8) RtlCritSecDebug {
  uint16_t Type = 0;
  uint16_t CreatorBackTraceIndex = 0;
  uint32_t pad0 = 0;
  CRITICAL_SECTION* CriticalSection = nullptr;
  void* ProcessLocksFlink = nullptr;
  void* ProcessLocksBlink = nullptr;
  uint32_t EntryCount = 0;
  uint32_t ContentionCount = 0;
  uint64_t Spare[4]{};
};

// In-place 3-state futex CRITICAL_SECTION64 (40 bytes):
//   +0x00 DebugInfo      (non-null dummy debug struct)
//   +0x08 LockCount      (0 = unlocked, 1 = locked uncontended, 2 = locked with waiters)
//   +0x0C RecursionCount (recursive acquire depth by OwningThread)
//   +0x10 OwningThread   (TEB64->ClientIdUniqueThread = gs:[0x48])
// Zero global map, zero heap allocs, zero leaks, and directly compatible with pure-guest
// x86_64 fast-path stubs on FEX-Core ARM64!
static_assert(offsetof(CRITICAL_SECTION, LockCount) == 0x08);
static_assert(offsetof(CRITICAL_SECTION, RecursionCount) == 0x0C);
static_assert(offsetof(CRITICAL_SECTION, OwningThread) == 0x10);

RtlCritSecDebug g_dummy_cs_debug{};

inline uint64_t current_tid64() {
  if (auto* t = cpu::current_teb(); t && t->ClientIdUniqueThread) return t->ClientIdUniqueThread;
  return static_cast<uint64_t>(syscall(SYS_gettid));
}

inline void cs64_enter(CRITICAL_SECTION* cs) {
  if (!cs) return;
  auto* lock_word = reinterpret_cast<uint32_t*>(&cs->LockCount);
  auto* rec_word  = reinterpret_cast<uint32_t*>(&cs->RecursionCount);
  const uint64_t tid = current_tid64();
  if (__atomic_load_n(reinterpret_cast<uint64_t*>(&cs->OwningThread), __ATOMIC_RELAXED) == tid) {
    *rec_word += 1u;
    return;
  }
  uint32_t expected = 0;
  if (__atomic_compare_exchange_n(lock_word, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) [[likely]] {
    cs->OwningThread = reinterpret_cast<HANDLE>(tid);
    *rec_word = 1u;
    return;
  }
  for (int spin = 0; spin < 64; ++spin) {
    expected = 0;
    if (__atomic_compare_exchange_n(lock_word, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      cs->OwningThread = reinterpret_cast<HANDLE>(tid);
      *rec_word = 1u;
      return;
    }
    if (expected == 2u) break;
    std::this_thread::yield();
  }
  for (;;) {
    expected = 0;
    if (__atomic_compare_exchange_n(lock_word, &expected, 2u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      cs->OwningThread = reinterpret_cast<HANDLE>(tid);
      *rec_word = 1u;
      return;
    }
    if (expected == 1u) {
      __atomic_compare_exchange_n(lock_word, &expected, 2u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    if (__atomic_load_n(lock_word, __ATOMIC_ACQUIRE) == 2u) {
      syscall(SYS_futex, lock_word, FUTEX_WAIT_PRIVATE, 2u, nullptr, nullptr, 0);
    }
  }
}

inline bool cs64_try_enter(CRITICAL_SECTION* cs) {
  if (!cs) return false;
  auto* lock_word = reinterpret_cast<uint32_t*>(&cs->LockCount);
  auto* rec_word  = reinterpret_cast<uint32_t*>(&cs->RecursionCount);
  const uint64_t tid = current_tid64();
  if (__atomic_load_n(reinterpret_cast<uint64_t*>(&cs->OwningThread), __ATOMIC_RELAXED) == tid) {
    *rec_word += 1u;
    return true;
  }
  uint32_t expected = 0;
  if (__atomic_compare_exchange_n(lock_word, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    cs->OwningThread = reinterpret_cast<HANDLE>(tid);
    *rec_word = 1u;
    return true;
  }
  return false;
}

inline void cs64_leave(CRITICAL_SECTION* cs) {
  if (!cs) return;
  auto* lock_word = reinterpret_cast<uint32_t*>(&cs->LockCount);
  auto* rec_word  = reinterpret_cast<uint32_t*>(&cs->RecursionCount);
  uint32_t rc = *rec_word;
  if (rc > 1u) {
    *rec_word = rc - 1u;
    return;
  }
  if (rc == 1u) {
    *rec_word = 0u;
    cs->OwningThread = nullptr;
  }
  // Handles both direct calls (rc was 1) and FEX fast_leave_cs64 slow path (rc already 0, LockCount==2)
  if (__atomic_exchange_n(lock_word, 0u, __ATOMIC_RELEASE) == 2u) {
    syscall(SYS_futex, lock_word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  }
}

struct Cs64LockAdapter {
  CRITICAL_SECTION* cs;
  void lock()   { cs64_enter(cs); }
  void unlock() { cs64_leave(cs); }
};

URN_MS_ABI void k32_InitializeCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  std::memset(cs, 0, sizeof(CRITICAL_SECTION));
  cs->DebugInfo = &g_dummy_cs_debug;
}

URN_MS_ABI BOOL k32_InitializeCriticalSectionAndSpinCount(CRITICAL_SECTION* cs, DWORD spin) {
  k32_InitializeCriticalSection(cs);
  if (cs) cs->SpinCount = spin;
  return 1;
}

URN_MS_ABI BOOL k32_InitializeCriticalSectionEx(CRITICAL_SECTION* cs, DWORD spin, DWORD) {
  return k32_InitializeCriticalSectionAndSpinCount(cs, spin);
}

URN_MS_ABI void k32_EnterCriticalSection(CRITICAL_SECTION* cs) {
  cs64_enter(cs);
}

URN_MS_ABI BOOL k32_TryEnterCriticalSection(CRITICAL_SECTION* cs) {
  return cs64_try_enter(cs) ? 1 : 0;
}

URN_MS_ABI void k32_LeaveCriticalSection(CRITICAL_SECTION* cs) {
  cs64_leave(cs);
}

URN_MS_ABI void k32_DeleteCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  std::memset(cs, 0, sizeof(CRITICAL_SECTION));
}

// Lock-free in-place 32-bit futex SRWLOCK (0 = unlocked, bits 0..29 = shared readers,
// bit 30 = exclusive writer, bit 31 = futex waiter(s)). Matches Windows SRWLOCK_INIT={0},
// works identically for 64-bit & 32-bit guests with zero global map, zero mutex, zero leaks!
constexpr uint32_t kSrwReadersMask = 0x3FFFFFFFu;
constexpr uint32_t kSrwExclusive   = 0x40000000u;
constexpr uint32_t kSrwWaiters     = 0x80000000u;

inline void srw_lock_shared(uint32_t* w) {
  for (;;) {
    uint32_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
    if ((cur & kSrwExclusive) == 0u && (cur & kSrwReadersMask) < (kSrwReadersMask - 1u)) {
      if (__atomic_compare_exchange_n(w, &cur, cur + 1u, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
      continue;
    }
    if ((cur & kSrwWaiters) == 0u) {
      if (!__atomic_compare_exchange_n(w, &cur, cur | kSrwWaiters, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        continue;
      cur |= kSrwWaiters;
    }
    syscall(SYS_futex, w, FUTEX_WAIT_PRIVATE, cur, nullptr, nullptr, 0);
  }
}

inline void srw_unlock_shared(uint32_t* w) {
  uint32_t prev = __atomic_fetch_sub(w, 1u, __ATOMIC_RELEASE);
  if ((prev & kSrwReadersMask) == 1u && (prev & kSrwWaiters) != 0u) {
    __atomic_fetch_and(w, ~kSrwWaiters, __ATOMIC_RELAXED);
    syscall(SYS_futex, w, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
  }
}

inline bool srw_try_lock_shared(uint32_t* w) {
  for (;;) {
    uint32_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
    if ((cur & kSrwExclusive) != 0u || (cur & kSrwReadersMask) >= (kSrwReadersMask - 1u)) return false;
    if (__atomic_compare_exchange_n(w, &cur, cur + 1u, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
  }
}

inline void srw_lock_exclusive(uint32_t* w) {
  for (;;) {
    uint32_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
    if ((cur & (kSrwExclusive | kSrwReadersMask)) == 0u) {
      uint32_t next = (cur & kSrwWaiters) | kSrwExclusive;
      if (__atomic_compare_exchange_n(w, &cur, next, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
      continue;
    }
    if ((cur & kSrwWaiters) == 0u) {
      if (!__atomic_compare_exchange_n(w, &cur, cur | kSrwWaiters, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        continue;
      cur |= kSrwWaiters;
    }
    syscall(SYS_futex, w, FUTEX_WAIT_PRIVATE, cur, nullptr, nullptr, 0);
  }
}

inline void srw_unlock_exclusive(uint32_t* w) {
  uint32_t prev = __atomic_exchange_n(w, 0u, __ATOMIC_RELEASE);
  if ((prev & kSrwWaiters) != 0u) {
    syscall(SYS_futex, w, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
  }
}

inline bool srw_try_lock_exclusive(uint32_t* w) {
  uint32_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
  if ((cur & (kSrwExclusive | kSrwReadersMask)) != 0u) return false;
  uint32_t next = (cur & kSrwWaiters) | kSrwExclusive;
  return __atomic_compare_exchange_n(w, &cur, next, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

struct SrwExLockAdapter {
  uint32_t* w;
  void lock()   { srw_lock_exclusive(w); }
  void unlock() { srw_unlock_exclusive(w); }
};
struct SrwShLockAdapter {
  uint32_t* w;
  void lock()   { srw_lock_shared(w); }
  void unlock() { srw_unlock_shared(w); }
};

URN_MS_ABI void k32_InitializeSRWLock(void* srw) {
  if (srw) __atomic_store_n(static_cast<uint32_t*>(srw), 0u, __ATOMIC_RELEASE);
}

URN_MS_ABI void k32_AcquireSRWLockExclusive(void* srw)    { if (srw) srw_lock_exclusive(static_cast<uint32_t*>(srw)); }
URN_MS_ABI void k32_ReleaseSRWLockExclusive(void* srw)    { if (srw) srw_unlock_exclusive(static_cast<uint32_t*>(srw)); }
URN_MS_ABI void k32_AcquireSRWLockShared(void* srw)       { if (srw) srw_lock_shared(static_cast<uint32_t*>(srw)); }
URN_MS_ABI void k32_ReleaseSRWLockShared(void* srw)       { if (srw) srw_unlock_shared(static_cast<uint32_t*>(srw)); }
URN_MS_ABI BYTE k32_TryAcquireSRWLockExclusive(void* srw) { return (srw && srw_try_lock_exclusive(static_cast<uint32_t*>(srw))) ? 1 : 0; }
URN_MS_ABI BYTE k32_TryAcquireSRWLockShared(void* srw)    { return (srw && srw_try_lock_shared(static_cast<uint32_t*>(srw))) ? 1 : 0; }

std::mutex g_init_once_mtx;
std::condition_variable g_init_once_cv;

template <typename Word>
BOOL init_once_begin_core(Word* init_once, DWORD flags, BOOL* pending, Word* ctx_out) {
  if (!init_once || !pending) return 0;
  std::atomic_ref<Word> state(*init_once);
  const bool check_only = (flags & 0x00000001u /*INIT_ONCE_CHECK_ONLY*/) != 0;
  const bool async      = (flags & 0x00000002u /*INIT_ONCE_ASYNC*/) != 0;

  Word cur = state.load(std::memory_order_acquire);
  if ((cur & Word(3)) == Word(2)) {
    *pending = 0;
    if (ctx_out) *ctx_out = cur & ~Word(3);
    return 1;
  }
  if (check_only) {
    *pending = 0;
    return 0;
  }
  if (async) {
    *pending = 1;
    return 1;
  }
  std::unique_lock<std::mutex> lock(g_init_once_mtx);
  for (;;) {
    cur = state.load(std::memory_order_acquire);
    if ((cur & Word(3)) == Word(2)) {
      *pending = 0;
      if (ctx_out) *ctx_out = cur & ~Word(3);
      return 1;
    }
    if ((cur & Word(3)) == Word(0)) {
      state.store(Word(1), std::memory_order_release);
      *pending = 1;
      return 1;
    }
    g_init_once_cv.wait(lock);
  }
}

template <typename Word>
BOOL init_once_complete_core(Word* init_once, DWORD flags, Word ctx_val) {
  if (!init_once) return 0;
  std::atomic_ref<Word> state(*init_once);
  const bool failed = (flags & 0x00000004u /*INIT_ONCE_INIT_FAILED*/) != 0;
  {
    std::lock_guard<std::mutex> lock(g_init_once_mtx);
    if (failed) {
      if ((state.load(std::memory_order_acquire) & Word(3)) != Word(2)) {
        state.store(Word(0), std::memory_order_release);
      }
    } else {
      state.store((ctx_val & ~Word(3)) | Word(2), std::memory_order_release);
    }
  }
  g_init_once_cv.notify_all();
  return 1;
}

URN_MS_ABI BOOL k32_InitOnceBeginInitialize(uint64_t* init_once, DWORD flags, BOOL* pending, void** ctx) {
  uint64_t out = 0;
  BOOL ok = init_once_begin_core<uint64_t>(init_once, flags, pending, ctx ? &out : nullptr);
  if (ok && ctx && pending && *pending == 0) *ctx = reinterpret_cast<void*>(out);
  return ok;
}

URN_MS_ABI BOOL k32_InitOnceComplete(uint64_t* init_once, DWORD flags, void* ctx) {
  return init_once_complete_core<uint64_t>(init_once, flags, reinterpret_cast<uint64_t>(ctx));
}

uint32_t w32_InitOnceBeginInitialize(const uint32_t* a, cpu::Guest32Regs*) {
  auto* io = static_cast<uint32_t*>(p32(a[0]));
  auto* pend = static_cast<BOOL*>(p32(a[2]));
  auto* ctx = static_cast<uint32_t*>(p32(a[3]));
  return static_cast<uint32_t>(init_once_begin_core<uint32_t>(io, a[1], pend, ctx));
}

uint32_t w32_InitOnceComplete(const uint32_t* a, cpu::Guest32Regs*) {
  auto* io = static_cast<uint32_t*>(p32(a[0]));
  return static_cast<uint32_t>(init_once_complete_core<uint32_t>(io, a[1], a[2]));
}

uint32_t w32_InitOnceExecuteOnce(const uint32_t* a, cpu::Guest32Regs*) {
  auto* io = static_cast<uint32_t*>(p32(a[0]));
  if (!io) return 0;
  BOOL pending = 0;
  uint32_t existing = 0;
  if (!init_once_begin_core<uint32_t>(io, 0, &pending, &existing)) return 0;
  if (!pending) {
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = existing;
    return 1;
  }
  auto* ctx_slot = static_cast<uint32_t*>(low32_calloc(1, 4));
  uint32_t ctx_va = ctx_slot ? to32(ctx_slot) : 0;
  uint32_t ok = 1;
  if (a[1]) {
    uint32_t cb_args[3] = {a[0], a[2], ctx_va};
    ok = cpu::backend().call_guest32(a[1], cb_args, 3);
  }
  uint32_t out_val = ctx_slot ? *ctx_slot : 0;
  if (ctx_slot) low32_free(ctx_slot);
  init_once_complete_core<uint32_t>(io, ok ? 0u : 0x00000004u, out_val);
  if (ok && a[3]) *static_cast<uint32_t*>(p32(a[3])) = out_val;
  return ok ? 1u : 0u;
}

URN_MS_ABI BOOL k32_InitOnceExecuteOnce(uint64_t* init_once, void* init_fn, void* param, void** ctx) {
  if (!init_once) return 0;
  std::atomic_ref<uint64_t> state(*init_once);
  uint64_t cur = state.load(std::memory_order_acquire);
  if ((cur & 3ULL) == 2ULL) {
    if (ctx) *ctx = reinterpret_cast<void*>(cur & ~3ULL);
    return 1;
  }

  {
    std::unique_lock<std::mutex> lock(g_init_once_mtx);
    for (;;) {
      cur = state.load(std::memory_order_acquire);
      if ((cur & 3ULL) == 2ULL) {
        if (ctx) *ctx = reinterpret_cast<void*>(cur & ~3ULL);
        return 1;
      }
      if ((cur & 3ULL) == 0ULL) {
        state.store(1ULL, std::memory_order_release);
        break;
      }
      g_init_once_cv.wait(lock);
    }
  }

  void* out_ctx = nullptr;
  BOOL ok = init_fn ? static_cast<BOOL>(cpu::backend().call_guest64(
                          reinterpret_cast<uint64_t>(init_fn),
                          reinterpret_cast<uint64_t>(init_once),
                          reinterpret_cast<uint64_t>(param),
                          reinterpret_cast<uint64_t>(&out_ctx)))
                    : 1;
  {
    std::lock_guard<std::mutex> lock(g_init_once_mtx);
    if (ok) {
      state.store((reinterpret_cast<uint64_t>(out_ctx) & ~3ULL) | 2ULL, std::memory_order_release);
      if (ctx) *ctx = out_ctx;
    } else {
      state.store(0ULL, std::memory_order_release);
    }
  }
  g_init_once_cv.notify_all();
  return ok;
}

std::mutex g_cv_map_mtx;
std::unordered_map<void*, std::condition_variable_any*> g_cv_map;

std::condition_variable_any* get_or_create_cv(void* cv) {
  std::lock_guard<std::mutex> lock(g_cv_map_mtx);
  auto it = g_cv_map.find(cv);
  if (it != g_cv_map.end()) return it->second;
  auto* c = new std::condition_variable_any();
  g_cv_map[cv] = c;
  return c;
}

URN_MS_ABI void k32_InitializeConditionVariable(void* cv) {
  if (!cv) return;
  std::memset(cv, 0, sizeof(void*));
  get_or_create_cv(cv);
}
URN_MS_ABI void k32_WakeConditionVariable(void* cv)    { if (cv) get_or_create_cv(cv)->notify_one(); }
URN_MS_ABI void k32_WakeAllConditionVariable(void* cv) { if (cv) get_or_create_cv(cv)->notify_all(); }

URN_MS_ABI BOOL k32_SleepConditionVariableCS(void* cv, CRITICAL_SECTION* cs, DWORD ms) {
  if (!cv || !cs) return 0;
  auto* c = get_or_create_cv(cv);
  Cs64LockAdapter adapter{cs};
  std::unique_lock<Cs64LockAdapter> lk(adapter, std::adopt_lock);
  bool ok = true;
  if (ms == 0xFFFFFFFFu) c->wait(lk);
  else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
    cpu::set_last_error(kErrorTimeout);
    ok = false;
  }
  lk.release();
  return ok ? 1 : 0;
}

URN_MS_ABI BOOL k32_SleepConditionVariableSRW(void* cv, void* srw, DWORD ms, ULONG flags) {
  if (!cv || !srw) return 0;
  auto* c = get_or_create_cv(cv);
  auto* w = static_cast<uint32_t*>(srw);
  bool ok = true;
  if (flags & 1) {
    SrwShLockAdapter adapter{w};
    std::unique_lock<SrwShLockAdapter> lk(adapter, std::adopt_lock);
    if (ms == 0xFFFFFFFFu) c->wait(lk);
    else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
      cpu::set_last_error(kErrorTimeout);
      ok = false;
    }
    lk.release();
  } else {
    SrwExLockAdapter adapter{w};
    std::unique_lock<SrwExLockAdapter> lk(adapter, std::adopt_lock);
    if (ms == 0xFFFFFFFFu) c->wait(lk);
    else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
      cpu::set_last_error(kErrorTimeout);
      ok = false;
    }
    lk.release();
  }
  return ok ? 1 : 0;
}

// Hot 32 KB flat futex waiter table (8192 buckets, Fibonacci-hashed) separated from
// the cold 8-byte CV fallback buckets so WakeByAddressSingle touches a single 4B cacheline
// with minimal bucket collisions and zero CV table traffic when g_cv_total_waiters == 0!
constexpr size_t kFutexWaitBuckets = 8192;
constexpr size_t kCvWaitBuckets    = 256;

std::atomic<uint32_t> g_futex_waiters[kFutexWaitBuckets]{};
std::atomic<uint32_t> g_cv_total_waiters{0};

struct alignas(64) CvWaitBucket {
  std::atomic<uint32_t> cv_waiters{0};
  std::mutex mtx;
  std::condition_variable cv;
};
CvWaitBucket g_cv_buckets[kCvWaitBuckets];

inline void cpu_pause_hint() {
#if defined(__aarch64__) || defined(_M_ARM64)
  asm volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
  asm volatile("pause" ::: "memory");
#endif
}

inline uint32_t* futex_word_for(const volatile void* addr) {
  return reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(3u));
}

inline size_t futex_bucket_idx(const volatile void* addr) {
  uint64_t w = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(addr) >> 2);
  return static_cast<size_t>((w * 0x9E3779B97F4A7C15ULL) >> (64 - 13));
}

inline CvWaitBucket& cv_bucket_for(const volatile void* addr) {
  uint64_t w = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(addr) >> 3);
  return g_cv_buckets[(w * 0x9E3779B97F4A7C15ULL) >> (64 - 8)];
}

URN_MS_ABI BOOL k32_WaitOnAddress(volatile void* addr, void* cmp, HANDLE sz_h, DWORD timeout_ms) {
  SIZE_T sz = reinterpret_cast<SIZE_T>(sz_h);
  if (!addr || !cmp || (sz != 1 && sz != 2 && sz != 4 && sz != 8)) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  const uintptr_t ua = reinterpret_cast<uintptr_t>(addr);

  // Native Linux futex path for 1, 2 (aligned), and 4-byte (aligned) addresses.
  const bool use_futex = (sz == 4 && (ua & 3u) == 0) ||
                         (sz == 2 && (ua & 1u) == 0) ||
                         (sz == 1);
  if (use_futex) {
    uint32_t* fw = futex_word_for(addr);
    const uint32_t shift = static_cast<uint32_t>(ua & 3u) * 8u;
    const uint32_t mask  = (sz == 4) ? 0xFFFFFFFFu : ((1u << (sz * 8u)) - 1u);
    uint32_t expected_part = 0;
    std::memcpy(&expected_part, cmp, sz);
    expected_part &= mask;

    // Short ~2us user-space spin (matches Windows ntdll!RtlWaitOnAddress) to absorb
    // Unity ring-buffer & JobQueue handoffs without dropping into kernel FUTEX_WAIT / IPI wakes!
    uint32_t word = 0;
    for (int spin = 0; spin < 256; ++spin) {
      word = __atomic_load_n(fw, __ATOMIC_ACQUIRE);
      if (((word >> shift) & mask) != expected_part) return 1;
      if (timeout_ms == 0) {
        cpu::set_last_error(kErrorTimeout);
        return 0;
      }
      cpu_pause_hint();
    }

    struct timespec ts{};
    struct timespec* tsp = nullptr;
    if (timeout_ms != 0xFFFFFFFFu) {
      ts.tv_sec  = timeout_ms / 1000u;
      ts.tv_nsec = static_cast<long>(timeout_ms % 1000u) * 1000000L;
      tsp = &ts;
    }
    auto& waiters = g_futex_waiters[futex_bucket_idx(fw)];
    waiters.fetch_add(1, std::memory_order_seq_cst);
    word = __atomic_load_n(fw, __ATOMIC_ACQUIRE);
    long r = 0;
    if (((word >> shift) & mask) == expected_part) {
      r = syscall(SYS_futex, fw, FUTEX_WAIT_PRIVATE, word, tsp, nullptr, 0);
    }
    waiters.fetch_sub(1, std::memory_order_release);
    if (r == -1 && errno == ETIMEDOUT) {
      cpu::set_last_error(kErrorTimeout);
      return 0;
    }
    return 1;
  }

  // Fallback for 8-byte (or unaligned 2/4-byte) addresses: short user-space spin + bucket CV.
  auto equals = [&]() { return std::memcmp(const_cast<const void*>(addr), cmp, sz) == 0; };
  for (int spin = 0; spin < 256; ++spin) {
    if (!equals()) return 1;
    if (timeout_ms == 0) {
      cpu::set_last_error(kErrorTimeout);
      return 0;
    }
    cpu_pause_hint();
  }

  auto& b = cv_bucket_for(addr);
  g_cv_total_waiters.fetch_add(1, std::memory_order_seq_cst);
  b.cv_waiters.fetch_add(1, std::memory_order_seq_cst);
  std::unique_lock<std::mutex> lock(b.mtx);
  if (!equals()) {
    b.cv_waiters.fetch_sub(1, std::memory_order_release);
    g_cv_total_waiters.fetch_sub(1, std::memory_order_release);
    return 1;
  }
  bool timed_out = false;
  if (timeout_ms == 0xFFFFFFFFu) {
    b.cv.wait(lock);
  } else {
    auto st = b.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms));
    timed_out = (st == std::cv_status::timeout && equals());
  }
  b.cv_waiters.fetch_sub(1, std::memory_order_release);
  g_cv_total_waiters.fetch_sub(1, std::memory_order_release);
  if (timed_out) {
    cpu::set_last_error(kErrorTimeout);
    return 0;
  }
  return 1;
}

URN_MS_ABI void k32_WakeByAddressSingle(void* addr) {
  if (!addr) return;
  uint32_t* fw = futex_word_for(addr);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (g_futex_waiters[futex_bucket_idx(fw)].load(std::memory_order_acquire) != 0) {
    syscall(SYS_futex, fw, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  }
  if (g_cv_total_waiters.load(std::memory_order_acquire) != 0) [[unlikely]] {
    auto& b = cv_bucket_for(addr);
    if (b.cv_waiters.load(std::memory_order_acquire) != 0) {
      std::lock_guard<std::mutex> lock(b.mtx);
      b.cv.notify_all();
    }
  }
}

URN_MS_ABI void k32_WakeByAddressAll(void* addr) {
  if (!addr) return;
  uint32_t* fw = futex_word_for(addr);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (g_futex_waiters[futex_bucket_idx(fw)].load(std::memory_order_acquire) != 0) {
    syscall(SYS_futex, fw, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
  }
  if (g_cv_total_waiters.load(std::memory_order_acquire) != 0) [[unlikely]] {
    auto& b = cv_bucket_for(addr);
    if (b.cv_waiters.load(std::memory_order_acquire) != 0) {
      std::lock_guard<std::mutex> lock(b.mtx);
      b.cv.notify_all();
    }
  }
}

} // namespace

bool sleep_cv_on_cs32(void* cv, void* cs32_raw, DWORD ms) {
  if (!cv || !cs32_raw) return false;
  auto* c = get_or_create_cv(cv);
  struct Cs32Adapter {
    void* cs;
    void lock()   { wow32_cs_enter(cs); }
    void unlock() { wow32_cs_leave(cs); }
  } adapter{cs32_raw};
  std::unique_lock<Cs32Adapter> lk(adapter, std::adopt_lock);
  bool ok = true;
  if (ms == 0xFFFFFFFFu) c->wait(lk);
  else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
    cpu::set_last_error(kErrorTimeout);
    ok = false;
  }
  lk.release();
  return ok;
}

void init_srw_or_cv_map_entry(void* ptr, bool is_cv) {
  if (!ptr) return;
  if (is_cv) get_or_create_cv(ptr);
  else k32_InitializeSRWLock(ptr);
}

void register_k32_cs_srw(Runtime& rt) {
  URN_REG_K32(rt, "InitializeCriticalSection",             k32_InitializeCriticalSection);
  URN_REG_K32(rt, "InitializeCriticalSectionAndSpinCount", k32_InitializeCriticalSectionAndSpinCount);
  URN_REG_K32(rt, "InitializeCriticalSectionEx",           k32_InitializeCriticalSectionEx);
  URN_REG_K32(rt, "EnterCriticalSection",                  k32_EnterCriticalSection);
  URN_REG_K32(rt, "TryEnterCriticalSection",               k32_TryEnterCriticalSection);
  URN_REG_K32(rt, "LeaveCriticalSection",                  k32_LeaveCriticalSection);
  URN_REG_K32(rt, "DeleteCriticalSection",                 k32_DeleteCriticalSection);
  URN_REG_K32(rt, "InitializeSRWLock",                     k32_InitializeSRWLock);
  URN_REG_K32(rt, "AcquireSRWLockExclusive",               k32_AcquireSRWLockExclusive);
  URN_REG_K32(rt, "ReleaseSRWLockExclusive",               k32_ReleaseSRWLockExclusive);
  URN_REG_K32(rt, "AcquireSRWLockShared",                  k32_AcquireSRWLockShared);
  URN_REG_K32(rt, "ReleaseSRWLockShared",                  k32_ReleaseSRWLockShared);
  URN_REG_K32(rt, "TryAcquireSRWLockExclusive",            k32_TryAcquireSRWLockExclusive);
  URN_REG_K32_BOTH(rt, "TryAcquireSRWLockShared",          k32_TryAcquireSRWLockShared);
  URN_REG_K32(rt, "InitOnceExecuteOnce",                   k32_InitOnceExecuteOnce);
  URN_REG_K32(rt, "InitOnceBeginInitialize",               k32_InitOnceBeginInitialize);
  URN_REG_K32(rt, "InitOnceComplete",                      k32_InitOnceComplete);
  reg32_custom("kernel32.dll", "InitOnceExecuteOnce",      4, w32_InitOnceExecuteOnce);
  reg32_custom("kernel32.dll", "InitOnceBeginInitialize",  4, w32_InitOnceBeginInitialize);
  reg32_custom("kernel32.dll", "InitOnceComplete",         3, w32_InitOnceComplete);
  URN_REG_K32(rt, "InitializeConditionVariable",           k32_InitializeConditionVariable);
  URN_REG_K32(rt, "WakeConditionVariable",                 k32_WakeConditionVariable);
  URN_REG_K32(rt, "WakeAllConditionVariable",              k32_WakeAllConditionVariable);
  URN_REG_K32(rt, "SleepConditionVariableCS",              k32_SleepConditionVariableCS);
  URN_REG_K32(rt, "SleepConditionVariableSRW",             k32_SleepConditionVariableSRW);
  URN_REG_K32_BOTH(rt, "WaitOnAddress",                    k32_WaitOnAddress);
  URN_REG_K32_BOTH(rt, "WakeByAddressSingle",              k32_WakeByAddressSingle);
  URN_REG_K32_BOTH(rt, "WakeByAddressAll",                 k32_WakeByAddressAll);

  // Mirror CRITICAL_SECTION & SRWLOCK directly on ntdll.dll for both PE64 and PE32!
  rt.register_api("ntdll.dll", "RtlInitializeCriticalSection",                   &k32_InitializeCriticalSection);
  rt.register_api_both<&k32_InitializeCriticalSectionAndSpinCount>("ntdll.dll",  "RtlInitializeCriticalSectionAndSpinCount");
  rt.register_api_both<&k32_InitializeCriticalSectionEx>("ntdll.dll",            "RtlInitializeCriticalSectionEx");
  rt.register_api("ntdll.dll", "RtlEnterCriticalSection",                        &k32_EnterCriticalSection);
  rt.register_api("ntdll.dll", "RtlTryEnterCriticalSection",                     &k32_TryEnterCriticalSection);
  rt.register_api("ntdll.dll", "RtlLeaveCriticalSection",                        &k32_LeaveCriticalSection);
  rt.register_api("ntdll.dll", "RtlDeleteCriticalSection",                       &k32_DeleteCriticalSection);
  rt.register_api_both<&k32_InitializeSRWLock>("ntdll.dll",                      "RtlInitializeSRWLock");
  rt.register_api_both<&k32_AcquireSRWLockExclusive>("ntdll.dll",                "RtlAcquireSRWLockExclusive");
  rt.register_api_both<&k32_ReleaseSRWLockExclusive>("ntdll.dll",                "RtlReleaseSRWLockExclusive");
  rt.register_api_both<&k32_AcquireSRWLockShared>("ntdll.dll",                   "RtlAcquireSRWLockShared");
  rt.register_api_both<&k32_ReleaseSRWLockShared>("ntdll.dll",                   "RtlReleaseSRWLockShared");
  rt.register_api_both<&k32_TryAcquireSRWLockExclusive>("ntdll.dll",             "RtlTryAcquireSRWLockExclusive");
  rt.register_api_both<&k32_TryAcquireSRWLockShared>("ntdll.dll",                "RtlTryAcquireSRWLockShared");
}

} // namespace urn::win32
