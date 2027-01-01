// Vista+ Win32 Threadpool (`PTP_WORK`, `PTP_TIMER`, `PTP_WAIT`, `PTP_POOL`, `PTP_CLEANUP_GROUP`),
// I/O Completion Ports (`CreateIoCompletionPort`, `GetQueuedCompletionStatus`, `PostQueuedCompletionStatus`),
// `QueueUserAPC`, and `SetThreadExecutionState`.
//
// Works cleanly on both PE64 (via `call_guest64`) and PE32 (via `call_guest32`), initializing real
// guest TEB state on every pooled worker pthread so callbacks can freely use TLS, SEH, and Win32 APIs.
#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"
#include "cpu/exec_backend.hpp"
#include "ashes/kernel/object_table.hpp"
#include "runtime/runtime.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

using SteadyClock = std::chrono::steady_clock;

struct TpCallbackInstance {
  HANDLE free_lib = nullptr;
  HANDLE set_event = nullptr;
  HANDLE rel_sem = nullptr;
  LONG   rel_sem_count = 0;
  HANDLE rel_mutex = nullptr;
  void*  leave_cs = nullptr;
};

void finish_callback_instance(TpCallbackInstance& inst) {
  auto& rt = Runtime::instance();
  if (inst.leave_cs) {
    using Fn = void(URN_MS_ABI*)(void*);
    if (auto fn = reinterpret_cast<Fn>(rt.get_host_proc_address("kernel32.dll", "LeaveCriticalSection")))
      fn(inst.leave_cs);
  }
  if (inst.rel_mutex) {
    using Fn = BOOL(URN_MS_ABI*)(HANDLE);
    if (auto fn = reinterpret_cast<Fn>(rt.get_host_proc_address("kernel32.dll", "ReleaseMutex")))
      fn(inst.rel_mutex);
  }
  if (inst.rel_sem) {
    using Fn = BOOL(URN_MS_ABI*)(HANDLE, LONG, LONG*);
    if (auto fn = reinterpret_cast<Fn>(rt.get_host_proc_address("kernel32.dll", "ReleaseSemaphore")))
      fn(inst.rel_sem, inst.rel_sem_count, nullptr);
  }
  if (inst.set_event) {
    using Fn = BOOL(URN_MS_ABI*)(HANDLE);
    if (auto fn = reinterpret_cast<Fn>(rt.get_host_proc_address("kernel32.dll", "SetEvent")))
      fn(inst.set_event);
  }
  if (inst.free_lib) {
    using Fn = BOOL(URN_MS_ABI*)(HANDLE);
    if (auto fn = reinterpret_cast<Fn>(rt.get_host_proc_address("kernel32.dll", "FreeLibrary")))
      fn(inst.free_lib);
  }
}

void invoke_tp_cb(uintptr_t fn_va, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, bool has_a3, bool is32) {
  if (!fn_va) return;
  if (is32) {
    uint32_t args[4] = {
      static_cast<uint32_t>(a0),
      static_cast<uint32_t>(a1),
      static_cast<uint32_t>(a2),
      static_cast<uint32_t>(a3),
    };
    cpu::backend().call_guest32(static_cast<uint32_t>(fn_va), args, has_a3 ? 4u : 3u);
  } else {
    cpu::backend().call_guest64(fn_va, a0, a1, a2, has_a3 ? a3 : 0, 0, 0);
  }
}

// --- Shared Worker Pool ---
struct TpJob {
  std::function<void()> run;
};

struct GlobalTpPool {
  std::mutex mtx;
  std::condition_variable cv;
  std::deque<TpJob> queue;
  std::vector<pthread_t> workers;
  bool started = false;
  bool stopping = false;

  static void* worker_entry(void* raw) {
    auto* self = static_cast<GlobalTpPool*>(raw);
    (void)cpu::backend().init_thread_teb64();
    auto* mm = Runtime::instance().main_module();
    if (mm && !mm->is_64bit) {
      (void)cpu::backend().init_thread_teb32();
    }
    for (;;) {
      TpJob job;
      {
        std::unique_lock<std::mutex> lk(self->mtx);
        self->cv.wait(lk, [&] { return self->stopping || !self->queue.empty(); });
        if (self->stopping && self->queue.empty()) break;
        job = std::move(self->queue.front());
        self->queue.pop_front();
      }
      if (job.run) job.run();
    }
    return nullptr;
  }

  void ensure_started(size_t min_threads = 4) {
    std::lock_guard<std::mutex> lk(mtx);
    if (started) return;
    started = true;
    unsigned hw = std::thread::hardware_concurrency();
    size_t n = std::max<size_t>(min_threads, std::min<size_t>(hw ? hw : 4, 8));
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
    for (size_t i = 0; i < n; ++i) {
      pthread_t pt{};
      if (pthread_create(&pt, &attr, &worker_entry, this) == 0) {
        pthread_detach(pt);
        workers.push_back(pt);
      }
    }
    pthread_attr_destroy(&attr);
  }

  void enqueue(std::function<void()> fn) {
    ensure_started();
    {
      std::lock_guard<std::mutex> lk(mtx);
      queue.push_back(TpJob{std::move(fn)});
    }
    cv.notify_one();
  }
};

GlobalTpPool& tp_pool() {
  static GlobalTpPool* s = new GlobalTpPool();
  return *s;
}

// --- PTP_WORK ---
struct TpWorkObj {
  uintptr_t cb = 0;
  uintptr_t ctx = 0;
  bool is32 = false;
  std::mutex mtx;
  std::condition_variable cv;
  uint32_t pending = 0;
  uint32_t running = 0;
  bool cancel_pending = false;
  bool closed = false;
  std::atomic<uint32_t> refs{1};
};

void tp_work_release(TpWorkObj* w) {
  if (w && w->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete w;
}

// --- PTP_TIMER ---
struct TpTimerObj {
  uintptr_t cb = 0;
  uintptr_t ctx = 0;
  bool is32 = false;
  std::mutex mtx;
  std::condition_variable cv;
  bool armed = false;
  bool closed = false;
  SteadyClock::time_point next_due{};
  uint32_t period_ms = 0;
  uint32_t running = 0;
  uint64_t generation = 0;
  std::atomic<uint32_t> refs{1};
};

void tp_timer_release(TpTimerObj* t) {
  if (t && t->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    t->~TpTimerObj();
    low32_free(t);
  }
}

struct TimerManager {
  std::mutex mtx;
  std::condition_variable cv;
  std::vector<TpTimerObj*> timers;
  bool started = false;

  static void* loop(void* raw) {
    auto* self = static_cast<TimerManager*>(raw);
    for (;;) {
      std::vector<std::pair<TpTimerObj*, uint64_t>> fire;
      {
        std::unique_lock<std::mutex> lk(self->mtx);
        SteadyClock::time_point earliest = SteadyClock::now() + std::chrono::hours(1);
        bool any = false;
        auto now = SteadyClock::now();
        for (auto it = self->timers.begin(); it != self->timers.end();) {
          TpTimerObj* t = *it;
          std::lock_guard<std::mutex> tlk(t->mtx);
          if (t->closed) {
            it = self->timers.erase(it);
            tp_timer_release(t);
            continue;
          }
          if (t->armed) {
            if (t->next_due <= now) {
              t->refs.fetch_add(1, std::memory_order_relaxed);
              t->running++;
              fire.emplace_back(t, t->generation);
              if (t->period_ms > 0) {
                t->next_due = now + std::chrono::milliseconds(t->period_ms);
                if (!any || t->next_due < earliest) { earliest = t->next_due; any = true; }
              } else {
                t->armed = false;
              }
            } else {
              if (!any || t->next_due < earliest) { earliest = t->next_due; any = true; }
            }
          }
          ++it;
        }
        if (fire.empty()) {
          if (any) self->cv.wait_until(lk, earliest);
          else self->cv.wait(lk);
          continue;
        }
      }
      for (auto& [t, gen] : fire) {
        tp_pool().enqueue([t, gen]() {
          bool run_it = false;
          {
            std::lock_guard<std::mutex> lk(t->mtx);
            run_it = !t->closed && (t->generation == gen);
          }
          if (run_it) {
            TpCallbackInstance inst{};
            invoke_tp_cb(t->cb, reinterpret_cast<uintptr_t>(&inst), t->ctx,
                         reinterpret_cast<uintptr_t>(t), 0, false, t->is32);
            finish_callback_instance(inst);
          }
          {
            std::lock_guard<std::mutex> lk(t->mtx);
            if (t->running > 0) --t->running;
          }
          t->cv.notify_all();
          tp_timer_release(t);
        });
      }
    }
    return nullptr;
  }

  void ensure_started() {
    std::lock_guard<std::mutex> lk(mtx);
    if (started) return;
    started = true;
    pthread_t pt{};
    if (pthread_create(&pt, nullptr, &loop, this) == 0) pthread_detach(pt);
  }

  void track(TpTimerObj* t) {
    ensure_started();
    std::lock_guard<std::mutex> lk(mtx);
    t->refs.fetch_add(1, std::memory_order_relaxed);
    timers.push_back(t);
    cv.notify_one();
  }

  void wake() { cv.notify_one(); }
};

TimerManager& timer_mgr() {
  static TimerManager* s = new TimerManager();
  return *s;
}

SteadyClock::time_point filetime_to_due(const FILETIME* ft) {
  auto now = SteadyClock::now();
  if (!ft) return now;
  int64_t val = static_cast<int64_t>(
      (static_cast<uint64_t>(ft->dwHighDateTime) << 32) | ft->dwLowDateTime);
  if (val == 0) return now;
  if (val < 0) {
    // Relative time in 100ns units
    uint64_t ns100 = static_cast<uint64_t>(-val);
    return now + std::chrono::microseconds(ns100 / 10);
  }
  // Absolute Windows FILETIME (100ns since 1601-01-01)
  constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
  auto sys_now = std::chrono::system_clock::now();
  uint64_t now_100ns = kEpochDiff100ns +
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                sys_now.time_since_epoch()).count()) * 10ULL;
  if (static_cast<uint64_t>(val) <= now_100ns) return now;
  return now + std::chrono::microseconds((static_cast<uint64_t>(val) - now_100ns) / 10);
}

// --- PTP_WAIT ---
struct TpWaitObj {
  uintptr_t cb = 0;
  uintptr_t ctx = 0;
  bool is32 = false;
  std::mutex mtx;
  std::condition_variable cv;
  uint64_t generation = 0;
  uint32_t running = 0;
  bool armed = false;
  bool closed = false;
  std::atomic<uint32_t> refs{1};
};

void tp_wait_release(TpWaitObj* w) {
  if (w && w->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    w->~TpWaitObj();
    low32_free(w);
  }
}

// --- Win32 Exports: Threadpool ---
URN_MS_ABI void* k32_CreateThreadpoolWork(void* pfnwk, void* pv, void* /*pcbe*/) {
  auto* w = new TpWorkObj();
  w->cb = reinterpret_cast<uintptr_t>(pfnwk);
  w->ctx = reinterpret_cast<uintptr_t>(pv);
  w->is32 = false;
  return w;
}

URN_MS_ABI void k32_SubmitThreadpoolWork(void* pwk) {
  auto* w = static_cast<TpWorkObj*>(pwk);
  if (!w) return;
  {
    std::lock_guard<std::mutex> lk(w->mtx);
    if (w->closed) return;
    w->pending++;
    w->refs.fetch_add(1, std::memory_order_relaxed);
  }
  tp_pool().enqueue([w]() {
    bool should_run = false;
    {
      std::lock_guard<std::mutex> lk(w->mtx);
      if (w->pending > 0) --w->pending;
      if (!w->closed && !w->cancel_pending) {
        w->running++;
        should_run = true;
      }
    }
    if (should_run) {
      TpCallbackInstance inst{};
      invoke_tp_cb(w->cb, reinterpret_cast<uintptr_t>(&inst), w->ctx,
                   reinterpret_cast<uintptr_t>(w), 0, false, w->is32);
      finish_callback_instance(inst);
      {
        std::lock_guard<std::mutex> lk(w->mtx);
        if (w->running > 0) --w->running;
      }
    }
    w->cv.notify_all();
    tp_work_release(w);
  });
}

URN_MS_ABI void k32_WaitForThreadpoolWorkCallbacks(void* pwk, BOOL cancel_pending) {
  auto* w = static_cast<TpWorkObj*>(pwk);
  if (!w) return;
  std::unique_lock<std::mutex> lk(w->mtx);
  if (cancel_pending) w->cancel_pending = true;
  w->cv.wait(lk, [&] { return w->pending == 0 && w->running == 0; });
  w->cancel_pending = false;
}

URN_MS_ABI void k32_CloseThreadpoolWork(void* pwk) {
  auto* w = static_cast<TpWorkObj*>(pwk);
  if (!w) return;
  {
    std::lock_guard<std::mutex> lk(w->mtx);
    w->closed = true;
  }
  tp_work_release(w);
}

URN_MS_ABI BOOL k32_TrySubmitThreadpoolCallback(void* pfns, void* pv, void* /*pcbe*/) {
  if (!pfns) return 0;
  uintptr_t fn = reinterpret_cast<uintptr_t>(pfns);
  uintptr_t ctx = reinterpret_cast<uintptr_t>(pv);
  bool is32 = Runtime::instance().is_32bit_process();
  tp_pool().enqueue([fn, ctx, is32]() {
    TpCallbackInstance inst{};
    invoke_tp_cb(fn, reinterpret_cast<uintptr_t>(&inst), ctx, 0, 0, false, is32);
    finish_callback_instance(inst);
  });
  return 1;
}

URN_MS_ABI void* k32_CreateThreadpoolTimer(void* pfnti, void* pv, void* /*pcbe*/) {
  auto* t = new (low32_calloc(1, sizeof(TpTimerObj))) TpTimerObj();
  t->cb = reinterpret_cast<uintptr_t>(pfnti);
  t->ctx = reinterpret_cast<uintptr_t>(pv);
  t->is32 = Runtime::instance().is_32bit_process();
  timer_mgr().track(t);
  return t;
}

URN_MS_ABI void k32_SetThreadpoolTimer(void* pti, FILETIME* due, DWORD ms_period, DWORD /*ms_win*/) {
  auto* t = static_cast<TpTimerObj*>(pti);
  if (!t) return;
  {
    std::lock_guard<std::mutex> lk(t->mtx);
    t->generation++;
    if (!due) {
      t->armed = false;
      t->period_ms = 0;
    } else {
      t->armed = true;
      t->next_due = filetime_to_due(due);
      t->period_ms = ms_period;
    }
  }
  timer_mgr().wake();
}

URN_MS_ABI BOOL k32_SetThreadpoolTimerEx(void* pti, FILETIME* due, DWORD ms_period, DWORD ms_win) {
  auto* t = static_cast<TpTimerObj*>(pti);
  if (!t) return 0;
  bool was_set = false;
  {
    std::lock_guard<std::mutex> lk(t->mtx);
    was_set = t->armed;
  }
  k32_SetThreadpoolTimer(pti, due, ms_period, ms_win);
  return was_set ? 1 : 0;
}

URN_MS_ABI BOOL k32_IsThreadpoolTimerSet(void* pti) {
  auto* t = static_cast<TpTimerObj*>(pti);
  if (!t) return 0;
  std::lock_guard<std::mutex> lk(t->mtx);
  return t->armed ? 1 : 0;
}

URN_MS_ABI void k32_WaitForThreadpoolTimerCallbacks(void* pti, BOOL cancel_pending) {
  auto* t = static_cast<TpTimerObj*>(pti);
  if (!t) return;
  std::unique_lock<std::mutex> lk(t->mtx);
  if (cancel_pending) {
    t->armed = false;
    t->generation++;
  }
  t->cv.wait(lk, [&] { return t->running == 0; });
}

URN_MS_ABI void k32_CloseThreadpoolTimer(void* pti) {
  auto* t = static_cast<TpTimerObj*>(pti);
  if (!t) return;
  {
    std::lock_guard<std::mutex> lk(t->mtx);
    t->armed = false;
    t->closed = true;
    t->generation++;
  }
  timer_mgr().wake();
  tp_timer_release(t);
}

URN_MS_ABI void* k32_CreateThreadpoolWait(void* pfnwa, void* pv, void* /*pcbe*/) {
  auto* w = new (low32_calloc(1, sizeof(TpWaitObj))) TpWaitObj();
  w->cb = reinterpret_cast<uintptr_t>(pfnwa);
  w->ctx = reinterpret_cast<uintptr_t>(pv);
  w->is32 = Runtime::instance().is_32bit_process();
  return w;
}

URN_MS_ABI void k32_SetThreadpoolWait(void* pwa, HANDLE h, FILETIME* timeout) {
  auto* w = static_cast<TpWaitObj*>(pwa);
  if (!w) return;
  if (w->is32 && h) h = unwrap_h32(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)));
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(w->mtx);
    gen = ++w->generation;
    if (!h) {
      w->armed = false;
      return;
    }
    w->armed = true;
    w->refs.fetch_add(1, std::memory_order_relaxed);
  }
  bool has_to = (timeout != nullptr);
  SteadyClock::time_point due = has_to ? filetime_to_due(timeout) : SteadyClock::time_point{};

  tp_pool().enqueue([w, h, has_to, due, gen]() {
    DWORD wait_res = 0; // WAIT_OBJECT_0
    using FnWait = DWORD(URN_MS_ABI*)(HANDLE, DWORD);
    auto fn_wait = reinterpret_cast<FnWait>(
        Runtime::instance().get_host_proc_address("kernel32.dll", "WaitForSingleObject"));
    for (;;) {
      {
        std::lock_guard<std::mutex> lk(w->mtx);
        if (w->closed || w->generation != gen) {
          tp_wait_release(w);
          return;
        }
      }
      DWORD slice = 50u;
      if (has_to) {
        auto now = SteadyClock::now();
        if (now >= due) {
          wait_res = 0x00000102u; // WAIT_TIMEOUT
          break;
        }
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(due - now).count();
        slice = static_cast<DWORD>(std::min<int64_t>(rem, 50));
      }
      DWORD r = fn_wait ? fn_wait(h, slice) : 0u;
      if (r == 0u || r == 0x80u || r == 0xFFFFFFFFu) {
        wait_res = (r == 0xFFFFFFFFu) ? 0u : r;
        break;
      }
      if (has_to && SteadyClock::now() >= due) {
        wait_res = 0x00000102u;
        break;
      }
    }
    bool run_it = false;
    {
      std::lock_guard<std::mutex> lk(w->mtx);
      if (!w->closed && w->generation == gen) {
        w->armed = false;
        w->running++;
        run_it = true;
      }
    }
    if (run_it) {
      TpCallbackInstance inst{};
      invoke_tp_cb(w->cb, reinterpret_cast<uintptr_t>(&inst), w->ctx,
                   reinterpret_cast<uintptr_t>(w), wait_res, true, w->is32);
      finish_callback_instance(inst);
      {
        std::lock_guard<std::mutex> lk(w->mtx);
        if (w->running > 0) --w->running;
      }
      w->cv.notify_all();
    }
    tp_wait_release(w);
  });
}

URN_MS_ABI BOOL k32_SetThreadpoolWaitEx(void* pwa, HANDLE h, FILETIME* timeout, void*) {
  auto* w = static_cast<TpWaitObj*>(pwa);
  if (!w) return 0;
  bool was = false;
  {
    std::lock_guard<std::mutex> lk(w->mtx);
    was = w->armed;
  }
  k32_SetThreadpoolWait(pwa, h, timeout);
  return was ? 1 : 0;
}

URN_MS_ABI void k32_WaitForThreadpoolWaitCallbacks(void* pwa, BOOL cancel_pending) {
  auto* w = static_cast<TpWaitObj*>(pwa);
  if (!w) return;
  std::unique_lock<std::mutex> lk(w->mtx);
  if (cancel_pending) {
    w->armed = false;
    w->generation++;
  }
  w->cv.wait(lk, [&] { return w->running == 0; });
}

URN_MS_ABI void k32_CloseThreadpoolWait(void* pwa) {
  auto* w = static_cast<TpWaitObj*>(pwa);
  if (!w) return;
  {
    std::lock_guard<std::mutex> lk(w->mtx);
    w->armed = false;
    w->closed = true;
    w->generation++;
  }
  tp_wait_release(w);
}

URN_MS_ABI void k32_FreeLibraryWhenCallbackReturns(void* pci, HANDLE mod) {
  if (pci) static_cast<TpCallbackInstance*>(pci)->free_lib = mod;
}
URN_MS_ABI void k32_SetEventWhenCallbackReturns(void* pci, HANDLE ev) {
  if (pci) static_cast<TpCallbackInstance*>(pci)->set_event = ev;
}
URN_MS_ABI void k32_ReleaseSemaphoreWhenCallbackReturns(void* pci, HANDLE sem, DWORD count) {
  if (pci) {
    auto* c = static_cast<TpCallbackInstance*>(pci);
    c->rel_sem = sem;
    c->rel_sem_count = static_cast<LONG>(count);
  }
}
URN_MS_ABI void k32_ReleaseMutexWhenCallbackReturns(void* pci, HANDLE mut) {
  if (pci) static_cast<TpCallbackInstance*>(pci)->rel_mutex = mut;
}
URN_MS_ABI void k32_LeaveCriticalSectionWhenCallbackReturns(void* pci, void* cs) {
  if (pci) static_cast<TpCallbackInstance*>(pci)->leave_cs = cs;
}
URN_MS_ABI BOOL k32_CallbackMayRunLong(void*) { return 1; }
URN_MS_ABI void k32_DisassociateCurrentThreadFromCallback(void*) {}

URN_MS_ABI void* k32_CreateThreadpool(void*) { return new int(1); }
URN_MS_ABI void  k32_CloseThreadpool(void* p) { delete static_cast<int*>(p); }
URN_MS_ABI void  k32_SetThreadpoolThreadMaximum(void*, DWORD) {}
URN_MS_ABI BOOL  k32_SetThreadpoolThreadMinimum(void*, DWORD) { return 1; }
URN_MS_ABI void* k32_CreateThreadpoolCleanupGroup() { return low32_calloc(1, 8); }
URN_MS_ABI void  k32_CloseThreadpoolCleanupGroup(void* p) { if (p) low32_free(p); }
URN_MS_ABI void  k32_CloseThreadpoolCleanupGroupMembers(void*, BOOL, void*) {}

// --- I/O Completion Ports ---
struct IocpPacket {
  DWORD     bytes = 0;
  uintptr_t key = 0;
  void*     overlapped = nullptr;
};

struct IocpObj {
  std::mutex mtx;
  std::condition_variable cv;
  std::deque<IocpPacket> queue;
  bool closed = false;
};

std::mutex g_iocp_mtx;
std::unordered_map<HANDLE, IocpObj*> g_iocps;

URN_MS_ABI HANDLE k32_CreateIoCompletionPort(HANDLE file_h, HANDLE existing_port, uintptr_t /*key*/, DWORD /*conc*/) {
  if (existing_port) return existing_port;
  auto* port = new IocpObj();
  {
    std::lock_guard<std::mutex> lk(g_iocp_mtx);
    g_iocps[port] = port;
  }
  (void)file_h;
  return port;
}

URN_MS_ABI BOOL k32_PostQueuedCompletionStatus(HANDLE port_h, DWORD bytes, uintptr_t key, void* ov) {
  IocpObj* port = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_iocp_mtx);
    auto it = g_iocps.find(port_h);
    if (it == g_iocps.end()) { cpu::set_last_error(6u /*ERROR_INVALID_HANDLE*/); return 0; }
    port = it->second;
  }
  {
    std::lock_guard<std::mutex> lk(port->mtx);
    port->queue.push_back(IocpPacket{bytes, key, ov});
  }
  port->cv.notify_one();
  return 1;
}

URN_MS_ABI BOOL k32_GetQueuedCompletionStatus(HANDLE port_h, DWORD* bytes_out, uintptr_t* key_out,
                                              void** ov_out, DWORD timeout_ms) {
  IocpObj* port = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_iocp_mtx);
    auto it = g_iocps.find(port_h);
    if (it == g_iocps.end()) { cpu::set_last_error(6u); return 0; }
    port = it->second;
  }
  std::unique_lock<std::mutex> lk(port->mtx);
  auto pred = [&] { return port->closed || !port->queue.empty(); };
  if (timeout_ms == 0xFFFFFFFFu) {
    port->cv.wait(lk, pred);
  } else {
    port->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
  }
  if (port->queue.empty()) {
    if (ov_out) *ov_out = nullptr;
    cpu::set_last_error(258u /*WAIT_TIMEOUT*/);
    return 0;
  }
  IocpPacket pkt = port->queue.front();
  port->queue.pop_front();
  if (bytes_out) *bytes_out = pkt.bytes;
  if (key_out)   *key_out   = pkt.key;
  if (ov_out)    *ov_out    = pkt.overlapped;
  return 1;
}

URN_MS_ABI DWORD k32_SetThreadExecutionState(DWORD flags) {
  static std::atomic<DWORD> s_state{0x80000000u /*ES_CONTINUOUS*/};
  DWORD prev = s_state.load(std::memory_order_relaxed);
  if (flags & 0x80000000u) s_state.store(flags, std::memory_order_relaxed);
  return prev;
}

URN_MS_ABI DWORD k32_QueueUserAPC(void* pfnAPC, HANDLE /*hThread*/, HANDLE dwData) {
  if (!pfnAPC) return 0;
  uintptr_t fn = reinterpret_cast<uintptr_t>(pfnAPC);
  uintptr_t data = reinterpret_cast<uintptr_t>(dwData);
  bool is32 = Runtime::instance().is_32bit_process();
  tp_pool().enqueue([fn, data, is32]() {
    if (is32) {
      uint32_t cargs[1] = {static_cast<uint32_t>(data)};
      cpu::backend().call_guest32(static_cast<uint32_t>(fn), cargs, 1);
    } else {
      cpu::backend().call_guest64(fn, data, 0, 0, 0, 0, 0);
    }
  });
  return 1;
}

struct WinOverlappedEntry {
  uintptr_t lpCompletionKey;
  void*     lpOverlapped;
  uintptr_t Internal;
  DWORD     dwNumberOfBytesTransferred;
  DWORD     pad;
};

URN_MS_ABI BOOL k32_GetQueuedCompletionStatusEx(HANDLE port, WinOverlappedEntry* entries,
                                                ULONG count, ULONG* removed, DWORD timeout_ms, BOOL /*alertable*/) {
  if (!entries || count == 0 || !removed) return 0;
  DWORD bytes = 0;
  uintptr_t key = 0;
  void* ov = nullptr;
  BOOL ok = k32_GetQueuedCompletionStatus(port, &bytes, &key, &ov, timeout_ms);
  if (!ok) {
    *removed = 0;
    return 0;
  }
  entries[0].lpCompletionKey = key;
  entries[0].lpOverlapped = ov;
  entries[0].Internal = 0;
  entries[0].dwNumberOfBytesTransferred = bytes;
  *removed = 1;
  return 1;
}

URN_MS_ABI BOOL k32_SetFileCompletionNotificationModes(HANDLE, uint8_t) { return 1; }

// Thin 32-bit handle-wrapping adapters for Vista Threadpool & IOCP
uint32_t w32_CreateThreadpool(const uint32_t* a, cpu::Guest32Regs*) {
  return wrap_h32(k32_CreateThreadpool(p32(a[0])));
}
uint32_t w32_CloseThreadpool(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  k32_CloseThreadpool(h);
  return 0;
}
uint32_t w32_SetThreadpoolThreadMaximum(const uint32_t* a, cpu::Guest32Regs*) {
  k32_SetThreadpoolThreadMaximum(unwrap_h32(a[0]), a[1]);
  return 0;
}
uint32_t w32_SetThreadpoolThreadMinimum(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(k32_SetThreadpoolThreadMinimum(unwrap_h32(a[0]), a[1]));
}
uint32_t w32_CreateThreadpoolWork(const uint32_t* a, cpu::Guest32Regs*) {
  auto* w = new TpWorkObj();
  w->cb = a[0];
  w->ctx = a[1];
  w->is32 = true;
  return wrap_h32(w);
}
uint32_t w32_SubmitThreadpoolWork(const uint32_t* a, cpu::Guest32Regs*) {
  k32_SubmitThreadpoolWork(unwrap_h32(a[0]));
  return 0;
}
uint32_t w32_WaitForThreadpoolWorkCallbacks(const uint32_t* a, cpu::Guest32Regs*) {
  k32_WaitForThreadpoolWorkCallbacks(unwrap_h32(a[0]), static_cast<BOOL>(a[1]));
  return 0;
}
uint32_t w32_CloseThreadpoolWork(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  k32_CloseThreadpoolWork(h);
  return 0;
}
uint32_t w32_CreateIoCompletionPort(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE fh = (a[0] == 0xFFFFFFFFu) ? kInvalidHandle : unwrap_h32(a[0]);
  HANDLE ep = a[1] ? unwrap_h32(a[1]) : nullptr;
  HANDLE res = k32_CreateIoCompletionPort(fh, ep, static_cast<uintptr_t>(a[2]), a[3]);
  if (ep && res == ep) return a[1];
  return wrap_h32(res);
}
uint32_t w32_GetQueuedCompletionStatus(const uint32_t* a, cpu::Guest32Regs*) {
  DWORD bytes = 0;
  uintptr_t key = 0;
  void* ov = nullptr;
  BOOL ok = k32_GetQueuedCompletionStatus(unwrap_h32(a[0]), &bytes, &key, &ov, a[4]);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = bytes;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = static_cast<uint32_t>(key);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ov));
  return static_cast<uint32_t>(ok);
}
uint32_t w32_GetQueuedCompletionStatusEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0 || !a[3]) return 0;
  DWORD bytes = 0;
  uintptr_t key = 0;
  void* ov = nullptr;
  BOOL ok = k32_GetQueuedCompletionStatus(unwrap_h32(a[0]), &bytes, &key, &ov, a[4]);
  if (!ok) {
    *static_cast<uint32_t*>(p32(a[3])) = 0;
    return 0;
  }
  auto* ent = static_cast<uint32_t*>(p32(a[1]));
  ent[0] = static_cast<uint32_t>(key);
  ent[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ov));
  ent[2] = 0;
  ent[3] = bytes;
  *static_cast<uint32_t*>(p32(a[3])) = 1;
  return 1;
}

} // namespace

void register_k32_threadpool(Runtime& rt) {
  URN_REG_K32(rt, "CreateThreadpoolWork",              k32_CreateThreadpoolWork);
  URN_REG_K32(rt, "SubmitThreadpoolWork",              k32_SubmitThreadpoolWork);
  URN_REG_K32(rt, "WaitForThreadpoolWorkCallbacks",    k32_WaitForThreadpoolWorkCallbacks);
  URN_REG_K32(rt, "CloseThreadpoolWork",               k32_CloseThreadpoolWork);
  URN_REG_K32_BOTH(rt, "TrySubmitThreadpoolCallback",             k32_TrySubmitThreadpoolCallback);
  URN_REG_K32_BOTH(rt, "CreateThreadpoolTimer",                   k32_CreateThreadpoolTimer);
  URN_REG_K32_BOTH(rt, "SetThreadpoolTimer",                      k32_SetThreadpoolTimer);
  URN_REG_K32_BOTH(rt, "SetThreadpoolTimerEx",                    k32_SetThreadpoolTimerEx);
  URN_REG_K32_BOTH(rt, "IsThreadpoolTimerSet",                    k32_IsThreadpoolTimerSet);
  URN_REG_K32_BOTH(rt, "WaitForThreadpoolTimerCallbacks",         k32_WaitForThreadpoolTimerCallbacks);
  URN_REG_K32_BOTH(rt, "CloseThreadpoolTimer",                    k32_CloseThreadpoolTimer);
  URN_REG_K32_BOTH(rt, "CreateThreadpoolWait",                    k32_CreateThreadpoolWait);
  URN_REG_K32_BOTH(rt, "SetThreadpoolWait",                       k32_SetThreadpoolWait);
  URN_REG_K32_BOTH(rt, "SetThreadpoolWaitEx",                     k32_SetThreadpoolWaitEx);
  URN_REG_K32_BOTH(rt, "WaitForThreadpoolWaitCallbacks",          k32_WaitForThreadpoolWaitCallbacks);
  URN_REG_K32_BOTH(rt, "CloseThreadpoolWait",                     k32_CloseThreadpoolWait);
  URN_REG_K32_BOTH(rt, "FreeLibraryWhenCallbackReturns",          k32_FreeLibraryWhenCallbackReturns);
  URN_REG_K32_BOTH(rt, "SetEventWhenCallbackReturns",             k32_SetEventWhenCallbackReturns);
  URN_REG_K32_BOTH(rt, "ReleaseSemaphoreWhenCallbackReturns",     k32_ReleaseSemaphoreWhenCallbackReturns);
  URN_REG_K32_BOTH(rt, "ReleaseMutexWhenCallbackReturns",         k32_ReleaseMutexWhenCallbackReturns);
  URN_REG_K32_BOTH(rt, "LeaveCriticalSectionWhenCallbackReturns", k32_LeaveCriticalSectionWhenCallbackReturns);
  URN_REG_K32(rt, "CallbackMayRunLong",                           k32_CallbackMayRunLong);
  URN_REG_K32_BOTH(rt, "DisassociateCurrentThreadFromCallback",   k32_DisassociateCurrentThreadFromCallback);
  URN_REG_K32(rt, "CreateThreadpool",                  k32_CreateThreadpool);
  URN_REG_K32(rt, "CloseThreadpool",                   k32_CloseThreadpool);
  URN_REG_K32(rt, "SetThreadpoolThreadMaximum",        k32_SetThreadpoolThreadMaximum);
  URN_REG_K32(rt, "SetThreadpoolThreadMinimum",        k32_SetThreadpoolThreadMinimum);
  URN_REG_K32_BOTH(rt, "CreateThreadpoolCleanupGroup",            k32_CreateThreadpoolCleanupGroup);
  URN_REG_K32_BOTH(rt, "CloseThreadpoolCleanupGroup",             k32_CloseThreadpoolCleanupGroup);
  URN_REG_K32_BOTH(rt, "CloseThreadpoolCleanupGroupMembers",      k32_CloseThreadpoolCleanupGroupMembers);
  URN_REG_K32(rt, "CreateIoCompletionPort",            k32_CreateIoCompletionPort);
  URN_REG_K32(rt, "PostQueuedCompletionStatus",        k32_PostQueuedCompletionStatus);
  URN_REG_K32(rt, "GetQueuedCompletionStatus",         k32_GetQueuedCompletionStatus);
  URN_REG_K32(rt, "GetQueuedCompletionStatusEx",       k32_GetQueuedCompletionStatusEx);
  URN_REG_K32(rt, "SetFileCompletionNotificationModes",k32_SetFileCompletionNotificationModes);
  URN_REG_K32(rt, "SetThreadExecutionState",           k32_SetThreadExecutionState);
  URN_REG_K32_BOTH(rt, "QueueUserAPC",                            k32_QueueUserAPC);

  reg32_custom("kernel32.dll", "CreateThreadpool",               1, w32_CreateThreadpool);
  reg32_custom("kernel32.dll", "CloseThreadpool",                1, w32_CloseThreadpool);
  reg32_custom("kernel32.dll", "SetThreadpoolThreadMaximum",     2, w32_SetThreadpoolThreadMaximum);
  reg32_custom("kernel32.dll", "SetThreadpoolThreadMinimum",     2, w32_SetThreadpoolThreadMinimum);
  reg32_custom("kernel32.dll", "CreateThreadpoolWork",           3, w32_CreateThreadpoolWork);
  reg32_custom("kernel32.dll", "SubmitThreadpoolWork",           1, w32_SubmitThreadpoolWork);
  reg32_custom("kernel32.dll", "WaitForThreadpoolWorkCallbacks", 2, w32_WaitForThreadpoolWorkCallbacks);
  reg32_custom("kernel32.dll", "CloseThreadpoolWork",            1, w32_CloseThreadpoolWork);
  reg32_fwd("kernel32.dll",    "CallbackMayRunLong",             1);
  reg32_custom("kernel32.dll", "CreateIoCompletionPort",         4, w32_CreateIoCompletionPort);
  reg32_custom("kernel32.dll", "GetQueuedCompletionStatus",      5, w32_GetQueuedCompletionStatus);
  reg32_custom("kernel32.dll", "GetQueuedCompletionStatusEx",    6, w32_GetQueuedCompletionStatusEx);
  reg32_fwd("kernel32.dll",    "SetFileCompletionNotificationModes", 2);
}

} // namespace urn::win32
