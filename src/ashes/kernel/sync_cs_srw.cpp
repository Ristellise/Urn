#include "runtime/win32_types.hpp"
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

struct CsState {
  static constexpr uint64_t kMagic = 0x55524E43533634ULL; // "URNCS64"
  uint64_t magic = kMagic;
  CRITICAL_SECTION* owner_cs = nullptr;
  std::recursive_mutex mtx;
  RtlCritSecDebug debug_info;
};

std::mutex g_cs_map_mtx;
std::unordered_map<CRITICAL_SECTION*, CsState*> g_cs_map;

CsState* get_or_create_cs_state_slow(CRITICAL_SECTION* cs) {
  std::lock_guard<std::mutex> lock(g_cs_map_mtx);
  auto it = g_cs_map.find(cs);
  CsState* st = nullptr;
  if (it != g_cs_map.end()) {
    st = it->second;
  } else {
    st = new CsState();
    st->owner_cs = cs;
    st->debug_info.CriticalSection = cs;
    g_cs_map[cs] = st;
  }
  cs->DebugInfo = &st->debug_info;
  __atomic_store_n(&cs->LockSemaphore, static_cast<HANDLE>(st), __ATOMIC_RELEASE);
  return st;
}

inline CsState* get_or_create_cs_state(CRITICAL_SECTION* cs) {
  // Lock-free O(1) fast path: avoids global g_cs_map_mtx + unordered_map on 500k+ calls/sec!
  void* cached = __atomic_load_n(&cs->LockSemaphore, __ATOMIC_ACQUIRE);
  if (cached && reinterpret_cast<uintptr_t>(cached) > 0x10000ULL &&
      (reinterpret_cast<uintptr_t>(cached) & 7ULL) == 0) {
    auto* st = static_cast<CsState*>(cached);
    if (st->magic == CsState::kMagic && st->owner_cs == cs) {
      return st;
    }
  }
  return get_or_create_cs_state_slow(cs);
}

std::recursive_mutex* get_or_create_cs_mutex(CRITICAL_SECTION* cs) {
  return &get_or_create_cs_state(cs)->mtx;
}

URN_MS_ABI void k32_InitializeCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  std::memset(cs, 0, sizeof(CRITICAL_SECTION));
  cs->LockCount = -1;
  (void)get_or_create_cs_state_slow(cs);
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
  if (cs) get_or_create_cs_state(cs)->mtx.lock();
}

URN_MS_ABI BOOL k32_TryEnterCriticalSection(CRITICAL_SECTION* cs) {
  return (cs && get_or_create_cs_state(cs)->mtx.try_lock()) ? 1 : 0;
}

URN_MS_ABI void k32_LeaveCriticalSection(CRITICAL_SECTION* cs) {
  if (cs) get_or_create_cs_state(cs)->mtx.unlock();
}

URN_MS_ABI void k32_DeleteCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  std::lock_guard<std::mutex> lock(g_cs_map_mtx);
  __atomic_store_n(&cs->LockSemaphore, static_cast<HANDLE>(nullptr), __ATOMIC_RELEASE);
  cs->DebugInfo = nullptr;
  if (auto it = g_cs_map.find(cs); it != g_cs_map.end()) {
    it->second->magic = 0;
    it->second->owner_cs = nullptr;
    delete it->second;
    g_cs_map.erase(it);
  }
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
  auto* m = get_or_create_cs_mutex(cs);
  std::unique_lock<std::recursive_mutex> lk(*m, std::adopt_lock);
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

constexpr size_t kWaitBuckets = 1024;
struct alignas(64) WaitBucket {
  std::atomic<uint32_t> futex_waiters{0};
  std::atomic<uint32_t> cv_waiters{0};
  std::mutex mtx;
  std::condition_variable cv;
};
WaitBucket g_wait_buckets[kWaitBuckets];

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

inline WaitBucket& wait_bucket_for(const volatile void* addr) {
  uintptr_t w = reinterpret_cast<uintptr_t>(addr) >> 2;
  return g_wait_buckets[(w ^ (w >> 10)) & (kWaitBuckets - 1)];
}

URN_MS_ABI BOOL k32_WaitOnAddress(volatile void* addr, void* cmp, SIZE_T sz, DWORD timeout_ms) {
  if (!addr || !cmp || (sz != 1 && sz != 2 && sz != 4 && sz != 8)) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  const uintptr_t ua = reinterpret_cast<uintptr_t>(addr);
  auto& b = wait_bucket_for(addr);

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

    // Short ~1.5us user-space spin (matches Windows ntdll!RtlWaitOnAddress) to absorb
    // Unity ring-buffer & JobQueue handoffs without dropping into kernel FUTEX_WAIT / IPI wakes!
    uint32_t word = 0;
    for (int spin = 0; spin < 128; ++spin) {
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
    b.futex_waiters.fetch_add(1, std::memory_order_seq_cst);
    word = __atomic_load_n(fw, __ATOMIC_ACQUIRE);
    long r = 0;
    if (((word >> shift) & mask) == expected_part) {
      r = syscall(SYS_futex, fw, FUTEX_WAIT_PRIVATE, word, tsp, nullptr, 0);
    }
    b.futex_waiters.fetch_sub(1, std::memory_order_release);
    if (r == -1 && errno == ETIMEDOUT) {
      cpu::set_last_error(kErrorTimeout);
      return 0;
    }
    return 1;
  }

  // Fallback for 8-byte (or unaligned 2/4-byte) addresses: short user-space spin + bucket CV.
  auto equals = [&]() { return std::memcmp(const_cast<const void*>(addr), cmp, sz) == 0; };
  for (int spin = 0; spin < 128; ++spin) {
    if (!equals()) return 1;
    if (timeout_ms == 0) {
      cpu::set_last_error(kErrorTimeout);
      return 0;
    }
    cpu_pause_hint();
  }

  b.cv_waiters.fetch_add(1, std::memory_order_seq_cst);
  std::unique_lock<std::mutex> lock(b.mtx);
  if (!equals()) {
    b.cv_waiters.fetch_sub(1, std::memory_order_release);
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
  if (timed_out) {
    cpu::set_last_error(kErrorTimeout);
    return 0;
  }
  return 1;
}

URN_MS_ABI void k32_WakeByAddressSingle(void* addr) {
  if (!addr) return;
  auto& b = wait_bucket_for(addr);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (b.futex_waiters.load(std::memory_order_acquire) != 0) {
    syscall(SYS_futex, futex_word_for(addr), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  }
  if (b.cv_waiters.load(std::memory_order_acquire) != 0) {
    std::lock_guard<std::mutex> lock(b.mtx);
    b.cv.notify_all();
  }
}

URN_MS_ABI void k32_WakeByAddressAll(void* addr) {
  if (!addr) return;
  auto& b = wait_bucket_for(addr);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (b.futex_waiters.load(std::memory_order_acquire) != 0) {
    syscall(SYS_futex, futex_word_for(addr), FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
  }
  if (b.cv_waiters.load(std::memory_order_acquire) != 0) {
    std::lock_guard<std::mutex> lock(b.mtx);
    b.cv.notify_all();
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
  URN_REG_K32(rt, "TryAcquireSRWLockShared",               k32_TryAcquireSRWLockShared);
  URN_REG_K32(rt, "InitOnceExecuteOnce",                   k32_InitOnceExecuteOnce);
  URN_REG_K32(rt, "InitializeConditionVariable",           k32_InitializeConditionVariable);
  URN_REG_K32(rt, "WakeConditionVariable",                 k32_WakeConditionVariable);
  URN_REG_K32(rt, "WakeAllConditionVariable",              k32_WakeAllConditionVariable);
  URN_REG_K32(rt, "SleepConditionVariableCS",              k32_SleepConditionVariableCS);
  URN_REG_K32(rt, "SleepConditionVariableSRW",             k32_SleepConditionVariableSRW);
  URN_REG_K32(rt, "WaitOnAddress",                         k32_WaitOnAddress);
  URN_REG_K32(rt, "WakeByAddressSingle",                   k32_WakeByAddressSingle);
  URN_REG_K32(rt, "WakeByAddressAll",                      k32_WakeByAddressAll);
}

} // namespace urn::win32
