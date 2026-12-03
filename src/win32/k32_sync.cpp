#include "win32/win32_types.hpp"
#include "cpu/win64_seh.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <linux/futex.h>
#include <mutex>
#include <pthread.h>
#include <shared_mutex>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace urn::win32 {

namespace {

// --- CRITICAL_SECTION ---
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
  std::recursive_mutex mtx;
  RtlCritSecDebug debug_info;
};

std::mutex g_cs_map_mtx;
std::unordered_map<CRITICAL_SECTION*, CsState*> g_cs_map;

CsState* get_or_create_cs_state(CRITICAL_SECTION* cs) {
  std::lock_guard<std::mutex> lock(g_cs_map_mtx);
  auto it = g_cs_map.find(cs);
  if (it != g_cs_map.end()) return it->second;
  auto* st = new CsState();
  st->debug_info.CriticalSection = cs;
  g_cs_map[cs] = st;
  return st;
}

std::recursive_mutex* get_or_create_cs_mutex(CRITICAL_SECTION* cs) {
  return &get_or_create_cs_state(cs)->mtx;
}

URN_MS_ABI void k32_InitializeCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  std::memset(cs, 0, sizeof(CRITICAL_SECTION));
  cs->LockCount = -1;
  auto* st = get_or_create_cs_state(cs);
  cs->DebugInfo = &st->debug_info;
}

URN_MS_ABI BOOL k32_InitializeCriticalSectionAndSpinCount(CRITICAL_SECTION* cs, DWORD spin) {
  k32_InitializeCriticalSection(cs);
  if (cs) cs->SpinCount = spin;
  return 1;
}

URN_MS_ABI BOOL k32_InitializeCriticalSectionEx(CRITICAL_SECTION* cs, DWORD spin, DWORD /*flags*/) {
  return k32_InitializeCriticalSectionAndSpinCount(cs, spin);
}

URN_MS_ABI void k32_EnterCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  get_or_create_cs_state(cs)->mtx.lock();
}

URN_MS_ABI BOOL k32_TryEnterCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return 0;
  return get_or_create_cs_state(cs)->mtx.try_lock() ? 1 : 0;
}

URN_MS_ABI void k32_LeaveCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  get_or_create_cs_state(cs)->mtx.unlock();
}

URN_MS_ABI void k32_DeleteCriticalSection(CRITICAL_SECTION* cs) {
  if (!cs) return;
  std::lock_guard<std::mutex> lock(g_cs_map_mtx);
  if (auto it = g_cs_map.find(cs); it != g_cs_map.end()) {
    delete it->second;
    g_cs_map.erase(it);
  }
  cs->DebugInfo = nullptr;
}

// --- SRWLOCK ---
std::mutex g_srw_map_mtx;
std::unordered_map<void*, std::shared_mutex*> g_srw_map;

std::shared_mutex* get_or_create_srw(void* srw) {
  std::lock_guard<std::mutex> lock(g_srw_map_mtx);
  auto it = g_srw_map.find(srw);
  if (it != g_srw_map.end()) return it->second;
  auto* m = new std::shared_mutex();
  g_srw_map[srw] = m;
  return m;
}

URN_MS_ABI void k32_InitializeSRWLock(void* srw) {
  if (!srw) return;
  std::memset(srw, 0, sizeof(void*));
  get_or_create_srw(srw);
}

URN_MS_ABI void k32_AcquireSRWLockExclusive(void* srw) { get_or_create_srw(srw)->lock(); }
URN_MS_ABI void k32_ReleaseSRWLockExclusive(void* srw) { get_or_create_srw(srw)->unlock(); }
URN_MS_ABI void k32_AcquireSRWLockShared(void* srw)    { get_or_create_srw(srw)->lock_shared(); }
URN_MS_ABI void k32_ReleaseSRWLockShared(void* srw)    { get_or_create_srw(srw)->unlock_shared(); }
URN_MS_ABI BYTE k32_TryAcquireSRWLockExclusive(void* srw) { return get_or_create_srw(srw)->try_lock() ? 1 : 0; }
URN_MS_ABI BYTE k32_TryAcquireSRWLockShared(void* srw)    { return get_or_create_srw(srw)->try_lock_shared() ? 1 : 0; }

// --- InitOnceExecuteOnce (per-variable state machine, safe for nested/recursive C++ static init!) ---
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
        state.store(1ULL, std::memory_order_release); // mark IN_PROGRESS
        break;
      }
      g_init_once_cv.wait(lock);
    }
  }

  // Execute guest callback OUTSIDE `g_init_once_mtx` via `call_guest64` so nested static initializers
  // never deadlock and FEX ARM64 never executes guest x86_64 code as host ARM64!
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

// --- CONDITION_VARIABLE ---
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

URN_MS_ABI void k32_WakeConditionVariable(void* cv) {
  if (cv) get_or_create_cv(cv)->notify_one();
}

URN_MS_ABI void k32_WakeAllConditionVariable(void* cv) {
  if (cv) get_or_create_cv(cv)->notify_all();
}

URN_MS_ABI BOOL k32_SleepConditionVariableCS(void* cv, CRITICAL_SECTION* cs, DWORD ms) {
  if (!cv || !cs) return 0;
  auto* c = get_or_create_cv(cv);
  auto* m = get_or_create_cs_mutex(cs);
  std::unique_lock<std::recursive_mutex> lk(*m, std::adopt_lock);
  bool ok = true;
  if (ms == 0xFFFFFFFFu) {
    c->wait(lk);
  } else {
    if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
      cpu::set_last_error(kErrorTimeout);
      ok = false;
    }
  }
  lk.release(); // caller still holds cs
  return ok ? 1 : 0;
}

URN_MS_ABI BOOL k32_SleepConditionVariableSRW(void* cv, void* srw, DWORD ms, ULONG flags) {
  if (!cv || !srw) return 0;
  auto* c = get_or_create_cv(cv);
  auto* m = get_or_create_srw(srw);
  bool ok = true;
  if (flags & 1) { // CONDITION_VARIABLE_LOCKMODE_SHARED
    std::shared_lock<std::shared_mutex> lk(*m, std::adopt_lock);
    if (ms == 0xFFFFFFFFu) c->wait(lk);
    else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
      cpu::set_last_error(kErrorTimeout);
      ok = false;
    }
    lk.release();
  } else {
    std::unique_lock<std::shared_mutex> lk(*m, std::adopt_lock);
    if (ms == 0xFFFFFFFFu) c->wait(lk);
    else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
      cpu::set_last_error(kErrorTimeout);
      ok = false;
    }
    lk.release();
  }
  return ok ? 1 : 0;
}

// --- WaitOnAddress / WakeByAddress (used heavily by Unity baselib.dll!) ---
constexpr size_t kWaitBuckets = 256;
struct WaitBucket {
  std::mutex mtx;
  std::condition_variable cv;
};
WaitBucket g_wait_buckets[kWaitBuckets];

WaitBucket& wait_bucket_for(const volatile void* addr) {
  uintptr_t v = reinterpret_cast<uintptr_t>(addr);
  return g_wait_buckets[(v >> 4) & (kWaitBuckets - 1)];
}

URN_MS_ABI BOOL k32_WaitOnAddress(volatile void* addr, void* cmp, SIZE_T sz, DWORD timeout_ms) {
  if (!addr || !cmp || (sz != 1 && sz != 2 && sz != 4 && sz != 8)) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  if (sz == 4 && (reinterpret_cast<uintptr_t>(addr) & 3u) == 0) {
    uint32_t expected = 0;
    std::memcpy(&expected, cmp, 4);
    struct timespec ts{};
    struct timespec* tsp = nullptr;
    if (timeout_ms != 0xFFFFFFFFu) {
      ts.tv_sec  = timeout_ms / 1000u;
      ts.tv_nsec = static_cast<long>(timeout_ms % 1000u) * 1000000L;
      tsp = &ts;
    }
    long r = syscall(SYS_futex, const_cast<void*>(addr), FUTEX_WAIT_PRIVATE, expected, tsp, nullptr, 0);
    if (r == -1 && errno == ETIMEDOUT) {
      cpu::set_last_error(kErrorTimeout);
      return 0;
    }
    return 1;
  }
  auto& b = wait_bucket_for(addr);
  std::unique_lock<std::mutex> lock(b.mtx);
  auto equals = [&]() -> bool {
    return std::memcmp(const_cast<const void*>(addr), cmp, sz) == 0;
  };
  if (!equals()) return 1;
  if (timeout_ms == 0xFFFFFFFFu) {
    b.cv.wait(lock);
    return 1;
  }
  auto st = b.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms));
  if (st == std::cv_status::timeout && equals()) {
    cpu::set_last_error(kErrorTimeout);
    return 0;
  }
  return 1;
}

URN_MS_ABI void k32_WakeByAddressSingle(void* addr) {
  if (!addr) return;
  if ((reinterpret_cast<uintptr_t>(addr) & 3u) == 0) {
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  }
  auto& b = wait_bucket_for(addr);
  std::lock_guard<std::mutex> lock(b.mtx);
  b.cv.notify_all();
}

URN_MS_ABI void k32_WakeByAddressAll(void* addr) {
  if (!addr) return;
  if ((reinterpret_cast<uintptr_t>(addr) & 3u) == 0) {
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
  }
  auto& b = wait_bucket_for(addr);
  std::lock_guard<std::mutex> lock(b.mtx);
  b.cv.notify_all();
}

// --- Events & Threads ---
struct SyncObj {
  uint32_t magic = 0x53594E43; // 'SYNC'
  std::atomic<int> refs{1};
  bool is_thread = false;
  bool is_semaphore = false;
  bool is_timer = false;
  bool manual_reset = false;
  bool signaled = false;
  bool started_suspended = false;
  bool tid_ready = false;
  LONG sem_count = 0;
  LONG sem_max = 0;
  std::chrono::steady_clock::time_point timer_due{};
  std::mutex mtx;
  std::condition_variable cv;
  pthread_t tid = 0;
  DWORD win_tid = 0;
  DWORD exit_code = 0;
};

std::mutex g_sync_handles_mtx;
std::unordered_map<HANDLE, SyncObj*> g_sync_handles;
thread_local SyncObj* t_current_thread_sync = nullptr;
thread_local bool t_thread_exit_notified = false;

// Zero-CPU event-driven notification channel for WaitForMultipleObjectsEx:
// avoids the old 4,000 Hz (`250 us`) busy-polling loop that kept mobile CPU cores awake!
std::mutex g_multi_wait_mtx;
std::condition_variable g_multi_wait_cv;
std::atomic<uint64_t> g_multi_wait_seq{0};
std::atomic<uint32_t> g_active_multi_waiters{0};

void notify_multi_waiters() {
  if (g_active_multi_waiters.load(std::memory_order_acquire) > 0) {
    {
      std::lock_guard<std::mutex> lk(g_multi_wait_mtx);
      g_multi_wait_seq.fetch_add(1, std::memory_order_release);
    }
    g_multi_wait_cv.notify_all();
  }
}

URN_MS_ABI BOOL k32_SetEvent(HANDLE h);

URN_MS_ABI HANDLE k32_CreateEventW(void* /*sa*/, BOOL manual_reset, BOOL initial_state, LPCWSTR /*name*/) {
  auto* ev = new SyncObj();
  ev->manual_reset = (manual_reset != 0);
  ev->signaled = (initial_state != 0);
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  g_sync_handles[ev] = ev;
  return ev;
}

URN_MS_ABI HANDLE k32_CreateEventA(void* sa, BOOL manual_reset, BOOL initial_state, LPCSTR /*name*/) {
  return k32_CreateEventW(sa, manual_reset, initial_state, nullptr);
}

URN_MS_ABI HANDLE k32_CreateMutexW(void* sa, BOOL initial_owner, LPCWSTR name) {
  return k32_CreateEventW(sa, 0, initial_owner ? 0 : 1, name);
}

URN_MS_ABI HANDLE k32_CreateMutexA(void* sa, BOOL initial_owner, LPCSTR /*name*/) {
  return k32_CreateEventW(sa, 0, initial_owner ? 0 : 1, nullptr);
}

URN_MS_ABI BOOL k32_ReleaseMutex(HANDLE h) {
  return k32_SetEvent(h);
}

URN_MS_ABI HANDLE k32_CreateEventExW(void* sa, LPCWSTR name, DWORD flags, DWORD /*access*/) {
  return k32_CreateEventW(sa, (flags & 1) ? 1 : 0, (flags & 2) ? 1 : 0, name);
}

URN_MS_ABI BOOL k32_SetEvent(HANDLE h) {
  SyncObj* ev = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it == g_sync_handles.end()) return 0;
    ev = it->second;
    std::lock_guard<std::mutex> el(ev->mtx);
    ev->signaled = true;
  }
  if (ev->manual_reset) ev->cv.notify_all();
  else ev->cv.notify_one();
  notify_multi_waiters();
  return 1;
}

URN_MS_ABI BOOL k32_ResetEvent(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  auto it = g_sync_handles.find(h);
  if (it == g_sync_handles.end()) return 0;
  std::lock_guard<std::mutex> el(it->second->mtx);
  it->second->signaled = false;
  return 1;
}

URN_MS_ABI HANDLE k32_CreateSemaphoreExW(void* /*sa*/, LONG initial_count, LONG max_count,
                                         LPCWSTR /*name*/, DWORD /*flags*/, DWORD /*access*/) {
  auto* obj = new SyncObj();
  obj->is_semaphore = true;
  obj->sem_count = initial_count;
  obj->sem_max = max_count;
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  g_sync_handles[obj] = obj;
  return obj;
}

URN_MS_ABI HANDLE k32_CreateSemaphoreW(void* sa, LONG initial_count, LONG max_count, LPCWSTR name) {
  return k32_CreateSemaphoreExW(sa, initial_count, max_count, name, 0, 0);
}

URN_MS_ABI BOOL k32_ReleaseSemaphore(HANDLE h, LONG release_count, LONG* prev_count) {
  SyncObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it == g_sync_handles.end() || !it->second->is_semaphore) return 0;
    obj = it->second;
  }
  {
    std::lock_guard<std::mutex> lock(obj->mtx);
    if (prev_count) *prev_count = obj->sem_count;
    obj->sem_count += release_count;
    if (obj->sem_count > obj->sem_max) obj->sem_count = obj->sem_max;
  }
  if (release_count == 1) obj->cv.notify_one();
  else obj->cv.notify_all();
  notify_multi_waiters();
  return 1;
}

URN_MS_ABI HANDLE k32_CreateWaitableTimerExW(void*, LPCWSTR, DWORD flags, DWORD) {
  auto* obj = new SyncObj();
  obj->is_timer = true;
  obj->manual_reset = (flags & 1) != 0;
  obj->signaled = true;
  obj->timer_due = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  g_sync_handles[obj] = obj;
  return obj;
}

URN_MS_ABI HANDLE k32_CreateWaitableTimerW(void* sa, BOOL manual_reset, LPCWSTR name) {
  return k32_CreateWaitableTimerExW(sa, name, manual_reset ? 1u : 0u, 0);
}

URN_MS_ABI BOOL k32_SetWaitableTimer(HANDLE h, const int64_t* due_time, LONG /*period*/, void*, void*, BOOL) {
  SyncObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it == g_sync_handles.end() || !it->second->is_timer) return 0;
    obj = it->second;
  }
  std::lock_guard<std::mutex> lock(obj->mtx);
  int64_t dt100ns = due_time ? *due_time : 0;
  if (dt100ns < 0) {
    obj->timer_due = std::chrono::steady_clock::now() + std::chrono::nanoseconds((-dt100ns) * 100LL);
  } else {
    obj->timer_due = std::chrono::steady_clock::now();
  }
  obj->signaled = false;
  notify_multi_waiters();
  return 1;
}

URN_MS_ABI BOOL k32_CancelWaitableTimer(HANDLE) { return 1; }

URN_MS_ABI DWORD k32_WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL /*alertable*/) {
  SyncObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it == g_sync_handles.end()) return 0xFFFFFFFFu;
    obj = it->second;
  }
  if (obj->is_timer) {
    std::chrono::steady_clock::time_point due;
    {
      std::lock_guard<std::mutex> lock(obj->mtx);
      due = obj->timer_due;
    }
    auto now = std::chrono::steady_clock::now();
    if (due > now) {
      if (ms == 0) return 0x00000102u;
      auto target = (ms == 0xFFFFFFFFu) ? due : std::min(due, now + std::chrono::milliseconds(ms));
      std::this_thread::sleep_until(target);
      if (std::chrono::steady_clock::now() < due) return 0x00000102u;
    }
    return 0;
  }
  std::unique_lock<std::mutex> lock(obj->mtx);
  auto pred = [&]() { return obj->is_semaphore ? (obj->sem_count > 0) : obj->signaled; };
  if (ms == 0xFFFFFFFFu) {
    obj->cv.wait(lock, pred);
  } else {
    if (!obj->cv.wait_for(lock, std::chrono::milliseconds(ms), pred)) {
      return 0x00000102u; // WAIT_TIMEOUT
    }
  }
  if (obj->is_semaphore) {
    --obj->sem_count;
  } else if (!obj->manual_reset && !obj->is_thread) {
    obj->signaled = false;
  }
  return 0; // WAIT_OBJECT_0
}

URN_MS_ABI DWORD k32_WaitForSingleObject(HANDLE h, DWORD ms) {
  return k32_WaitForSingleObjectEx(h, ms, 0);
}

using Win64ThreadStartFn = DWORD (URN_MS_ABI *)(LPVOID param);

struct ThreadLaunchArgs {
  Win64ThreadStartFn fn;
  LPVOID param;
  SyncObj* sync;
};

void* urn_pthread_trampoline(void* raw) {
  auto* args = static_cast<ThreadLaunchArgs*>(raw);
  auto* teb = cpu::backend().init_thread_teb64();
  SyncObj* sync = args->sync;
  t_current_thread_sync = sync;
  {
    std::lock_guard<std::mutex> lock(sync->mtx);
    sync->win_tid = static_cast<DWORD>(teb->ClientIdUniqueThread);
    sync->tid_ready = true;
  }
  sync->cv.notify_all();

  // Guaranteed to signal the thread handle even if guest calls ExitThread / FreeLibraryAndExitThread (pthread_exit)!
  struct ExitGuard {
    DWORD code = 0;
    ~ExitGuard() {
      on_current_thread_exit(code);
    }
  };
  ExitGuard guard{0};
  Runtime::instance().notify_thread_attach();

  {
    std::unique_lock<std::mutex> lock(sync->mtx);
    sync->cv.wait(lock, [&]() { return !sync->started_suspended; });
  }
  auto fn = args->fn;
  auto param = args->param;
  delete args;
  guard.code = static_cast<DWORD>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(fn),
      reinterpret_cast<uint64_t>(param)));
  return nullptr;
}

URN_MS_ABI HANDLE k32_CreateThread(void* /*sa*/, SIZE_T /*stack_sz*/, void* start_addr,
                                   LPVOID param, DWORD flags, DWORD* out_tid) {
  auto* obj = new SyncObj();
  obj->is_thread = true;
  obj->manual_reset = true;
  obj->started_suspended = (flags & 0x00000004u) != 0; // CREATE_SUSPENDED
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    g_sync_handles[obj] = obj;
  }
  auto* args = new ThreadLaunchArgs{reinterpret_cast<Win64ThreadStartFn>(start_addr), param, obj};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int rc = pthread_create(&obj->tid, &attr, urn_pthread_trampoline, args);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    delete args;
    return nullptr;
  }
  {
    std::unique_lock<std::mutex> lock(obj->mtx);
    obj->cv.wait(lock, [&]() { return obj->tid_ready; });
  }
  if (out_tid) *out_tid = obj->win_tid;
  return obj;
}

URN_MS_ABI DWORD k32_ResumeThread(HANDLE h) {
  DWORD gc_prev = 0;
  if (gc_resume_thread_handle(h, &gc_prev)) {
    return gc_prev;
  }
  SyncObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it == g_sync_handles.end() || !it->second->is_thread) return 0;
    obj = it->second;
  }
  DWORD prev = 0;
  {
    std::lock_guard<std::mutex> lock(obj->mtx);
    if (obj->started_suspended) {
      prev = 1;
      obj->started_suspended = false;
    }
  }
  obj->cv.notify_all();
  return prev;
}

URN_MS_ABI DWORD k32_GetThreadId(HANDLE h) {
  if (h == kCurrentThreadPseudo) {
    return static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueThread);
  }
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  auto it = g_sync_handles.find(h);
  if (it != g_sync_handles.end() && it->second->is_thread) {
    return it->second->win_tid;
  }
  return 0;
}

URN_MS_ABI BOOL k32_DuplicateHandle(HANDLE /*src_proc*/, HANDLE src_handle,
                                    HANDLE /*dst_proc*/, HANDLE* dst_handle,
                                    DWORD /*access*/, BOOL /*inherit*/, DWORD /*opts*/) {
  if (!dst_handle) return 0;
  if (src_handle == kCurrentThreadPseudo) {
    if (t_current_thread_sync) {
      t_current_thread_sync->refs.fetch_add(1);
      *dst_handle = t_current_thread_sync;
      return 1;
    }
    auto* obj = new SyncObj();
    obj->is_thread = true;
    obj->manual_reset = true;
    obj->tid = pthread_self();
    obj->win_tid = static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueThread);
    t_current_thread_sync = obj;
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    g_sync_handles[obj] = obj;
    *dst_handle = obj;
    return 1;
  }
  *dst_handle = src_handle;
  return 1;
}

URN_MS_ABI LONG k32_SetThreadDescription(HANDLE h, LPCWSTR desc) {
  if (!desc) return 0;
  std::string utf8 = utf::utf16_to_utf8(std::u16string_view(desc, w16len(desc)));
  if (utf8.size() > 15) utf8.resize(15); // Linux/Android pthread_setname_np 16-byte limit incl. NUL
  pthread_t pt = 0;
  if (h == kCurrentThreadPseudo) {
    pt = pthread_self();
  } else {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it != g_sync_handles.end() && it->second->is_thread) {
      pt = it->second->tid;
    }
  }
  if (pt != 0) {
    pthread_setname_np(pt, utf8.c_str());
  }
  return 0; // S_OK
}

URN_MS_ABI LONG k32_GetThreadDescription(HANDLE h, LPWSTR* out_desc) {
  if (!out_desc) return static_cast<LONG>(0x80070057u); // E_INVALIDARG
  char name[32]{};
  pthread_t pt = 0;
  if (h == kCurrentThreadPseudo) {
    pt = pthread_self();
  } else {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it != g_sync_handles.end() && it->second->is_thread) {
      pt = it->second->tid;
    }
  }
  if (pt != 0) {
    pthread_getname_np(pt, name, sizeof(name));
  }
  std::u16string w = utf::utf8_to_utf16(name);
  auto* buf = static_cast<char16_t*>(std::malloc((w.size() + 1) * sizeof(char16_t)));
  if (buf) {
    std::memcpy(buf, w.data(), (w.size() + 1) * sizeof(char16_t));
  }
  *out_desc = buf;
  return 0; // S_OK
}

URN_MS_ABI DWORD k32_SuspendThread(HANDLE h) {
  return gc_suspend_thread_handle(h);
}

URN_MS_ABI BOOL k32_GetExitCodeThread(HANDLE h, DWORD* out_code) {
  SyncObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
    auto it = g_sync_handles.find(h);
    if (it == g_sync_handles.end() || !it->second->is_thread) return 0;
    obj = it->second;
  }
  std::lock_guard<std::mutex> lock(obj->mtx);
  if (out_code) *out_code = obj->signaled ? obj->exit_code : 259u; // STILL_ACTIVE
  return 1;
}

URN_MS_ABI DWORD k32_WaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL wait_all,
                                              DWORD ms, BOOL alertable) {
  if (count == 0 || !handles) return 0xFFFFFFFFu;
  if (count == 1) return k32_WaitForSingleObjectEx(handles[0], ms, alertable);
  if (wait_all) {
    for (DWORD i = 0; i < count; ++i) {
      DWORD r = k32_WaitForSingleObjectEx(handles[i], ms, alertable);
      if (r != 0) return r;
    }
    return 0;
  }

  // Fast non-blocking poll first (`ms == 0` or already signaled)
  auto poll_handles = [&](std::chrono::steady_clock::time_point* earliest_timer) -> DWORD {
    bool any_valid = false;
    for (DWORD i = 0; i < count; ++i) {
      DWORD r = k32_WaitForSingleObjectEx(handles[i], 0, 0);
      if (r == 0) return i;
      if (r != 0xFFFFFFFFu) {
        any_valid = true;
        if (earliest_timer) {
          std::lock_guard<std::mutex> hl(g_sync_handles_mtx);
          auto it = g_sync_handles.find(handles[i]);
          if (it != g_sync_handles.end() && it->second->is_timer) {
            std::lock_guard<std::mutex> tl(it->second->mtx);
            if (it->second->timer_due < *earliest_timer) *earliest_timer = it->second->timer_due;
          }
        }
      }
    }
    return any_valid ? 0x00000102u /*WAIT_TIMEOUT*/ : 0xFFFFFFFFu;
  };

  DWORD fast = poll_handles(nullptr);
  if (fast != 0x00000102u || ms == 0) return fast;

  const auto far_future = std::chrono::steady_clock::now() + std::chrono::hours(24 * 365);
  const auto deadline = (ms == 0xFFFFFFFFu)
      ? far_future
      : (std::chrono::steady_clock::now() + std::chrono::milliseconds(ms));

  g_active_multi_waiters.fetch_add(1, std::memory_order_acq_rel);
  struct WaiterGuard {
    ~WaiterGuard() { g_active_multi_waiters.fetch_sub(1, std::memory_order_acq_rel); }
  } guard;

  while (true) {
    uint64_t seq = g_multi_wait_seq.load(std::memory_order_acquire);
    auto wake_at = deadline;
    DWORD res = poll_handles(&wake_at);
    if (res != 0x00000102u) return res;

    auto now = std::chrono::steady_clock::now();
    if (ms != 0xFFFFFFFFu && now >= deadline) return 0x00000102u;

    std::unique_lock<std::mutex> lk(g_multi_wait_mtx);
    if (g_multi_wait_seq.load(std::memory_order_relaxed) != seq) continue;
    if (wake_at < far_future) {
      g_multi_wait_cv.wait_until(lk, wake_at, [&] {
        return g_multi_wait_seq.load(std::memory_order_relaxed) != seq;
      });
    } else {
      g_multi_wait_cv.wait(lk, [&] {
        return g_multi_wait_seq.load(std::memory_order_relaxed) != seq;
      });
    }
  }
}

URN_MS_ABI DWORD k32_WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD ms) {
  return k32_WaitForMultipleObjectsEx(count, handles, wait_all, ms, 0);
}

URN_MS_ABI void k32_Sleep(DWORD ms) {
  if (ms == 0) std::this_thread::yield();
  else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

URN_MS_ABI DWORD k32_SleepEx(DWORD ms, BOOL /*alertable*/) {
  k32_Sleep(ms);
  return 0;
}

URN_MS_ABI BOOL k32_SwitchToThread() {
  std::this_thread::yield();
  return 1;
}

} // namespace

bool get_thread_pthread(HANDLE h, pthread_t* out_pt, bool* is_start_suspended) {
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  auto it = g_sync_handles.find(h);
  if (it == g_sync_handles.end() || !it->second->is_thread) return false;
  if (out_pt) *out_pt = it->second->tid;
  if (is_start_suspended) *is_start_suspended = it->second->started_suspended;
  return true;
}

HANDLE lookup_thread_handle_by_tid(DWORD os_tid) {
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  for (auto& [h, obj] : g_sync_handles) {
    if (obj && obj->is_thread && (static_cast<DWORD>(obj->tid) == os_tid || os_tid == static_cast<DWORD>(::gettid()))) {
      obj->refs.fetch_add(1);
      return h;
    }
  }
  return nullptr;
}

bool sleep_cv_on_recursive_mutex(void* cv, std::recursive_mutex* m, DWORD ms) {
  if (!cv || !m) return false;
  auto* c = get_or_create_cv(cv);
  std::unique_lock<std::recursive_mutex> lk(*m, std::adopt_lock);
  bool ok = true;
  if (ms == 0xFFFFFFFFu) {
    c->wait(lk);
  } else if (c->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout) {
    cpu::set_last_error(kErrorTimeout);
    ok = false;
  }
  lk.release();
  return ok;
}

void init_srw_or_cv_map_entry(void* ptr, bool is_cv) {
  if (!ptr) return;
  if (is_cv) get_or_create_cv(ptr);
  else get_or_create_srw(ptr);
}

void on_current_thread_exit(DWORD exit_code) {
  if (t_thread_exit_notified) return;
  t_thread_exit_notified = true;
  Runtime::instance().notify_thread_detach();
  run_thread_fls_destructors();
  cpu::backend().cleanup_thread();
  if (SyncObj* s = t_current_thread_sync) {
    {
      std::lock_guard<std::mutex> lock(s->mtx);
      s->exit_code = exit_code;
      s->signaled = true;
    }
    s->cv.notify_all();
    notify_multi_waiters();
  }
}

bool close_sync_handle(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_sync_handles_mtx);
  auto it = g_sync_handles.find(h);
  if (it == g_sync_handles.end()) return false;
  if (it->second->refs.fetch_sub(1) > 1) return true;
  if (!it->second->is_thread) {
    delete it->second;
  }
  g_sync_handles.erase(it);
  return true;
}

void register_k32_sync(Runtime& rt) {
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
  URN_REG_K32(rt, "CreateEventW",                          k32_CreateEventW);
  URN_REG_K32(rt, "CreateEventA",                          k32_CreateEventA);
  URN_REG_K32(rt, "CreateEventExW",                        k32_CreateEventExW);
  URN_REG_K32(rt, "CreateMutexW",                          k32_CreateMutexW);
  URN_REG_K32(rt, "CreateMutexA",                          k32_CreateMutexA);
  URN_REG_K32(rt, "ReleaseMutex",                          k32_ReleaseMutex);
  URN_REG_K32(rt, "CreateSemaphoreW",                      k32_CreateSemaphoreW);
  URN_REG_K32(rt, "CreateSemaphoreExW",                    k32_CreateSemaphoreExW);
  URN_REG_K32(rt, "ReleaseSemaphore",                      k32_ReleaseSemaphore);
  URN_REG_K32(rt, "CreateWaitableTimerW",                  k32_CreateWaitableTimerW);
  URN_REG_K32(rt, "CreateWaitableTimerExW",                k32_CreateWaitableTimerExW);
  URN_REG_K32(rt, "SetWaitableTimer",                      k32_SetWaitableTimer);
  URN_REG_K32(rt, "CancelWaitableTimer",                   k32_CancelWaitableTimer);
  URN_REG_K32(rt, "SetEvent",                              k32_SetEvent);
  URN_REG_K32(rt, "ResetEvent",                            k32_ResetEvent);
  URN_REG_K32(rt, "WaitForSingleObject",                   k32_WaitForSingleObject);
  URN_REG_K32(rt, "WaitForSingleObjectEx",                 k32_WaitForSingleObjectEx);
  URN_REG_K32(rt, "WaitForMultipleObjects",                k32_WaitForMultipleObjects);
  URN_REG_K32(rt, "WaitForMultipleObjectsEx",              k32_WaitForMultipleObjectsEx);
  URN_REG_K32(rt, "CreateThread",                          k32_CreateThread);
  URN_REG_K32(rt, "ResumeThread",                          k32_ResumeThread);
  URN_REG_K32(rt, "SuspendThread",                         k32_SuspendThread);
  URN_REG_K32(rt, "GetThreadId",                           k32_GetThreadId);
  URN_REG_K32(rt, "SetThreadDescription",                  k32_SetThreadDescription);
  URN_REG_K32(rt, "GetThreadDescription",                  k32_GetThreadDescription);
  URN_REG_K32(rt, "DuplicateHandle",                       k32_DuplicateHandle);
  URN_REG_K32(rt, "GetExitCodeThread",                     k32_GetExitCodeThread);
  URN_REG_K32(rt, "Sleep",                                 k32_Sleep);
  URN_REG_K32(rt, "SleepEx",                               k32_SleepEx);
  URN_REG_K32(rt, "SwitchToThread",                        k32_SwitchToThread);
}

} // namespace urn::win32
