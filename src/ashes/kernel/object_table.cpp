#include "ashes/kernel/object_table.hpp"
#include "common/mem_debug.hpp"
#include "common/stall_trace.hpp"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sys/prctl.h>
#include <thread>
#include <unordered_map>

namespace urn::kernel {

namespace {

constexpr uint32_t kWaitObject0 = 0x00000000u;
constexpr uint32_t kWaitTimeout = 0x00000102u;
constexpr uint32_t kWaitFailed  = 0xFFFFFFFFu;
constexpr uint32_t kInfiniteMs  = 0xFFFFFFFFu;

std::mutex g_table_mtx;
uint32_t g_next_id = 0x05000004u;
std::unordered_map<uint32_t, SyncObject*> g_objects;
std::unordered_map<std::string, SyncObject*> g_named_objects;
std::unordered_map<uint32_t, SyncObject*> g_live_threads;

// Lock-free thread-handle table so BoehmGC SuspendThread/GetThreadContext/ResumeThread NEVER
// acquire g_table_mtx or SyncObject::mtx (preventing signal-vs-mutex deadlocks!).
constexpr size_t kMaxFastThreadHandles = 1024;
struct FastThreadSlot {
  std::atomic<uint32_t>  id{0};
  std::atomic<uintptr_t> obj_ptr{0};
  std::atomic<uintptr_t> pt{0};
  std::atomic<uint8_t>   start_susp{0};
};
FastThreadSlot g_fast_threads[kMaxFastThreadHandles];

void register_fast_thread_locked(uint32_t id, const SyncObject* obj) {
  if (!obj || obj->kind != SyncKind::Thread) return;
  for (size_t i = 0; i < kMaxFastThreadHandles; ++i) {
    if (g_fast_threads[i].id.load(std::memory_order_relaxed) == 0) {
      g_fast_threads[i].obj_ptr.store(reinterpret_cast<uintptr_t>(obj), std::memory_order_relaxed);
      g_fast_threads[i].pt.store(static_cast<uintptr_t>(obj->pthread_id), std::memory_order_relaxed);
      g_fast_threads[i].start_susp.store(obj->started_suspended ? 1u : 0u, std::memory_order_relaxed);
      g_fast_threads[i].id.store(id, std::memory_order_release);
      return;
    }
  }
}

void unregister_fast_thread_locked(uint32_t id) {
  for (size_t i = 0; i < kMaxFastThreadHandles; ++i) {
    if (g_fast_threads[i].id.load(std::memory_order_relaxed) == id) {
      g_fast_threads[i].id.store(0, std::memory_order_release);
      g_fast_threads[i].obj_ptr.store(0, std::memory_order_relaxed);
      g_fast_threads[i].pt.store(0, std::memory_order_relaxed);
      g_fast_threads[i].start_susp.store(0, std::memory_order_relaxed);
      return;
    }
  }
}

uint32_t alloc_handle_id_locked(SyncObject* obj, bool add_ref) {
  uint32_t id = g_next_id;
  g_next_id += 4u;
  if (g_next_id >= 0x05FFF000u) g_next_id = 0x05000004u;
  while (g_objects.contains(id)) id += 4u;
  if (add_ref) {
    obj->refs.fetch_add(1, std::memory_order_relaxed);
    ++obj->handle_refs;
  }
  g_objects[id] = obj;
  if (obj->kind == SyncKind::Thread) register_fast_thread_locked(id, obj);
  return id;
}

std::mutex g_bus_mtx;
std::condition_variable g_bus_cv;
std::atomic<uint64_t> g_bus_seq{1};
std::atomic<uint32_t> g_bus_waiters{0};
std::atomic<SdlWakeHookFn> g_sdl_wake_hook{nullptr};

bool try_consume_object_locked(SyncObject* obj, std::chrono::steady_clock::time_point* earliest_timer) {
  switch (obj->kind) {
    case SyncKind::Semaphore:
      if (obj->sem_count > 0) {
        --obj->sem_count;
        return true;
      }
      return false;
    case SyncKind::WaitableTimer: {
      if (obj->signaled) {
        if (!obj->manual_reset) obj->signaled = false;
        return true;
      }
      if (!obj->timer_armed) return false;
      auto now = std::chrono::steady_clock::now();
      if (now >= obj->timer_due) {
        if (obj->timer_period_ms > 0) {
          // Phase-locked periodic advance (zero cumulative drift!)
          auto step = std::chrono::milliseconds(obj->timer_period_ms);
          obj->timer_due += step;
          if (obj->timer_due <= now) {
            auto behind = (now - obj->timer_due) / step + 1;
            obj->timer_due += step * behind;
          }
          if (obj->manual_reset) obj->signaled = true;
        } else {
          obj->timer_armed = false;
          if (obj->manual_reset) obj->signaled = true;
        }
        return true;
      }
      if (earliest_timer && obj->timer_due < *earliest_timer) {
        *earliest_timer = obj->timer_due;
      }
      return false;
    }
    case SyncKind::Event:
    case SyncKind::Thread:
      if (obj->signaled) {
        if (!obj->manual_reset && obj->kind != SyncKind::Thread) {
          obj->signaled = false;
        }
        return true;
      }
      return false;
  }
  return false;
}

bool try_consume_object(SyncObject* obj, std::chrono::steady_clock::time_point* earliest_timer) {
  std::lock_guard<std::mutex> lk(obj->mtx);
  return try_consume_object_locked(obj, earliest_timer);
}

} // namespace

SyncObject* create_sync_object(SyncKind kind, uint32_t* out_id) {
  auto* obj = new SyncObject();
  obj->kind = kind;
  obj->refs.store(1, std::memory_order_relaxed);
  obj->handle_refs = 1;
  memdbg::record_sync_alloc(static_cast<uint32_t>(kind));
  std::lock_guard<std::mutex> lk(g_table_mtx);
  uint32_t id = alloc_handle_id_locked(obj, /*add_ref=*/false);
  obj->handle_id = id;
  if (out_id) *out_id = id;
  return obj;
}

SyncObject* get_sync_object(const void* handle) {
  uint32_t id = handle_to_id(handle);
  if (!id) return nullptr;
  std::lock_guard<std::mutex> lk(g_table_mtx);
  auto it = g_objects.find(id);
  if (it == g_objects.end()) return nullptr;
  it->second->refs.fetch_add(1, std::memory_order_relaxed);
  return it->second;
}

void put_sync_object(SyncObject* obj) {
  if (!obj) return;
  if (obj->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    memdbg::record_sync_free(static_cast<uint32_t>(obj->kind));
    delete obj;
  }
}

void* allocate_handle_for_object(SyncObject* obj) {
  if (!obj) return nullptr;
  std::lock_guard<std::mutex> lk(g_table_mtx);
  return id_to_handle(alloc_handle_id_locked(obj, /*add_ref=*/true));
}

void* duplicate_object_handle_new(const void* handle) {
  uint32_t id = handle_to_id(handle);
  if (!id) return nullptr;
  std::lock_guard<std::mutex> lk(g_table_mtx);
  auto it = g_objects.find(id);
  if (it == g_objects.end()) return nullptr;
  return id_to_handle(alloc_handle_id_locked(it->second, /*add_ref=*/true));
}

bool duplicate_object_handle(const void* handle) {
  return duplicate_object_handle_new(handle) != nullptr;
}

bool close_object_handle(const void* handle) {
  uint32_t id = handle_to_id(handle);
  if (!id) return false;
  SyncObject* obj = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_table_mtx);
    auto it = g_objects.find(id);
    if (it == g_objects.end()) return false;
    obj = it->second;
    g_objects.erase(it);
    if (obj->kind == SyncKind::Thread) unregister_fast_thread_locked(id);
    if (obj->handle_refs > 0 && --obj->handle_refs == 0 && !obj->name.empty()) {
      auto nit = g_named_objects.find(obj->name);
      if (nit != g_named_objects.end() && nit->second == obj) {
        g_named_objects.erase(nit);
      }
    }
  }
  put_sync_object(obj);
  return true;
}

void sync_fast_thread_metadata(const SyncObject* obj) {
  if (!obj || obj->kind != SyncKind::Thread) return;
  const uintptr_t target = reinterpret_cast<uintptr_t>(obj);
  const uintptr_t pt = static_cast<uintptr_t>(obj->pthread_id);
  const uint8_t ss = obj->started_suspended ? 1u : 0u;
  for (size_t i = 0; i < kMaxFastThreadHandles; ++i) {
    if (g_fast_threads[i].id.load(std::memory_order_acquire) != 0 &&
        g_fast_threads[i].obj_ptr.load(std::memory_order_relaxed) == target) {
      g_fast_threads[i].pt.store(pt, std::memory_order_release);
      g_fast_threads[i].start_susp.store(ss, std::memory_order_release);
    }
  }
}

bool lookup_thread_pthread_lockfree(const void* handle, pthread_t* out_pt, bool* out_started_suspended) {
  uint32_t id = handle_to_id(handle);
  if (!id) return false;
  for (size_t i = 0; i < kMaxFastThreadHandles; ++i) {
    if (g_fast_threads[i].id.load(std::memory_order_acquire) == id) {
      if (out_pt) *out_pt = static_cast<pthread_t>(g_fast_threads[i].pt.load(std::memory_order_acquire));
      if (out_started_suspended) *out_started_suspended = g_fast_threads[i].start_susp.load(std::memory_order_acquire) != 0;
      return true;
    }
  }
  return false;
}

void* find_thread_handle_by_tid(uint32_t win_tid) {
  std::lock_guard<std::mutex> lk(g_table_mtx);
  for (auto& [id, obj] : g_objects) {
    if (obj && obj->kind == SyncKind::Thread && obj->win_tid == win_tid) {
      return id_to_handle(alloc_handle_id_locked(obj, /*add_ref=*/true));
    }
  }
  if (auto it = g_live_threads.find(win_tid); it != g_live_threads.end() && it->second) {
    return id_to_handle(alloc_handle_id_locked(it->second, /*add_ref=*/true));
  }
  return nullptr;
}

void register_live_thread(SyncObject* obj) {
  if (!obj || obj->kind != SyncKind::Thread || obj->win_tid == 0) return;
  SyncObject* replaced = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_table_mtx);
    auto it = g_live_threads.find(obj->win_tid);
    if (it != g_live_threads.end()) {
      if (it->second == obj) return;
      replaced = it->second;
      it->second = obj;
    } else {
      g_live_threads.emplace(obj->win_tid, obj);
    }
    obj->refs.fetch_add(1, std::memory_order_relaxed);
  }
  if (replaced) put_sync_object(replaced);
}

void unregister_live_thread(SyncObject* obj) {
  if (!obj || obj->kind != SyncKind::Thread || obj->win_tid == 0) return;
  SyncObject* removed = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_table_mtx);
    auto it = g_live_threads.find(obj->win_tid);
    if (it != g_live_threads.end() && it->second == obj) {
      removed = it->second;
      g_live_threads.erase(it);
    }
  }
  if (removed) put_sync_object(removed);
}

void set_sdl_wake_hook(SdlWakeHookFn fn) {
  g_sdl_wake_hook.store(fn, std::memory_order_release);
}

uint64_t current_wait_seq() {
  return g_bus_seq.load(std::memory_order_acquire);
}

void notify_wait_bus() {
  if (g_bus_waiters.load(std::memory_order_acquire) > 0) {
    {
      std::lock_guard<std::mutex> lk(g_bus_mtx);
      g_bus_seq.fetch_add(1, std::memory_order_release);
    }
    g_bus_cv.notify_all();
  } else {
    g_bus_seq.fetch_add(1, std::memory_order_release);
  }
  if (auto fn = g_sdl_wake_hook.load(std::memory_order_relaxed)) {
    fn();
  }
}

void wait_on_bus_until(uint64_t expected_seq, std::chrono::steady_clock::time_point deadline) {
  g_bus_waiters.fetch_add(1, std::memory_order_acq_rel);
  {
    std::unique_lock<std::mutex> lk(g_bus_mtx);
    if (g_bus_seq.load(std::memory_order_acquire) == expected_seq) {
      g_bus_cv.wait_until(lk, deadline, [&] {
        return g_bus_seq.load(std::memory_order_acquire) != expected_seq;
      });
    }
  }
  g_bus_waiters.fetch_sub(1, std::memory_order_release);
}

void* create_event(bool manual_reset, bool initial_state,
                   std::string_view name, bool* out_existed) {
  if (out_existed) *out_existed = false;
  if (!name.empty()) {
    std::lock_guard<std::mutex> lk(g_table_mtx);
    std::string key(name);
    if (auto it = g_named_objects.find(key); it != g_named_objects.end() && it->second->kind == SyncKind::Event) {
      if (out_existed) *out_existed = true;
      return id_to_handle(alloc_handle_id_locked(it->second, /*add_ref=*/true));
    }
    auto* ev = new SyncObject();
    ev->kind = SyncKind::Event;
    ev->manual_reset = manual_reset;
    ev->signaled = initial_state;
    ev->name = key;
    uint32_t id = alloc_handle_id_locked(ev, /*add_ref=*/false);
    ev->handle_id = id;
    g_named_objects[std::move(key)] = ev;
    return id_to_handle(id);
  }
  uint32_t id = 0;
  auto* ev = create_sync_object(SyncKind::Event, &id);
  ev->manual_reset = manual_reset;
  ev->signaled = initial_state;
  return id_to_handle(id);
}

void* open_event(std::string_view name) {
  if (name.empty()) return nullptr;
  std::lock_guard<std::mutex> lk(g_table_mtx);
  auto it = g_named_objects.find(std::string(name));
  if (it == g_named_objects.end() || it->second->kind != SyncKind::Event) return nullptr;
  return id_to_handle(alloc_handle_id_locked(it->second, /*add_ref=*/true));
}

bool set_event(const void* handle) {
  SyncObject* ev = get_sync_object(handle);
  if (!ev) return false;
  bool mr = false;
  {
    std::lock_guard<std::mutex> lk(ev->mtx);
    ev->signaled = true;
    mr = ev->manual_reset;
  }
  if (ev->waiters.load(std::memory_order_acquire) > 0) {
    if (mr) ev->cv.notify_all();
    else    ev->cv.notify_one();
  }
  put_sync_object(ev);
  notify_wait_bus();
  return true;
}

bool reset_event(const void* handle) {
  SyncObject* ev = get_sync_object(handle);
  if (!ev) return false;
  {
    std::lock_guard<std::mutex> lk(ev->mtx);
    ev->signaled = false;
  }
  put_sync_object(ev);
  return true;
}

bool pulse_event(const void* handle) {
  SyncObject* ev = get_sync_object(handle);
  if (!ev) return false;
  bool mr = false;
  const uint32_t had_waiters = ev->waiters.load(std::memory_order_acquire)
                             + g_bus_waiters.load(std::memory_order_acquire);
  {
    std::lock_guard<std::mutex> lk(ev->mtx);
    mr = ev->manual_reset;
    if (had_waiters > 0) {
      ev->signaled = true;
    } else {
      ev->signaled = false;
    }
  }
  if (had_waiters > 0) {
    if (ev->waiters.load(std::memory_order_acquire) > 0) {
      if (mr) ev->cv.notify_all();
      else    ev->cv.notify_one();
    }
    notify_wait_bus();
    // Give woken waiter(s) a brief window to observe signaled=true before resetting to false.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(250);
    while (std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard<std::mutex> lk(ev->mtx);
        if (!mr && !ev->signaled) break; // auto-reset waiter already consumed it
        if (mr && ev->waiters.load(std::memory_order_acquire) == 0 &&
            g_bus_waiters.load(std::memory_order_acquire) == 0) break;
      }
      std::this_thread::yield();
    }
    {
      std::lock_guard<std::mutex> lk(ev->mtx);
      ev->signaled = false;
    }
  }
  put_sync_object(ev);
  return true;
}

void* create_semaphore(int32_t initial_count, int32_t max_count,
                       std::string_view name, bool* out_existed) {
  if (out_existed) *out_existed = false;
  if (!name.empty()) {
    std::lock_guard<std::mutex> lk(g_table_mtx);
    std::string key(name);
    if (auto it = g_named_objects.find(key); it != g_named_objects.end() && it->second->kind == SyncKind::Semaphore) {
      if (out_existed) *out_existed = true;
      return id_to_handle(alloc_handle_id_locked(it->second, /*add_ref=*/true));
    }
    auto* sem = new SyncObject();
    sem->kind = SyncKind::Semaphore;
    sem->sem_count = initial_count;
    sem->sem_max   = std::max<int32_t>(1, max_count);
    sem->name = key;
    uint32_t id = alloc_handle_id_locked(sem, /*add_ref=*/false);
    sem->handle_id = id;
    g_named_objects[std::move(key)] = sem;
    return id_to_handle(id);
  }
  uint32_t id = 0;
  auto* sem = create_sync_object(SyncKind::Semaphore, &id);
  sem->sem_count = initial_count;
  sem->sem_max = std::max<int32_t>(1, max_count);
  return id_to_handle(id);
}

void* open_semaphore(std::string_view name) {
  if (name.empty()) return nullptr;
  std::lock_guard<std::mutex> lk(g_table_mtx);
  auto it = g_named_objects.find(std::string(name));
  if (it == g_named_objects.end() || it->second->kind != SyncKind::Semaphore) return nullptr;
  return id_to_handle(alloc_handle_id_locked(it->second, /*add_ref=*/true));
}

bool release_semaphore(const void* handle, int32_t release_count, int32_t* out_prev) {
  SyncObject* sem = get_sync_object(handle);
  if (!sem || sem->kind != SyncKind::Semaphore) {
    put_sync_object(sem);
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(sem->mtx);
    if (out_prev) *out_prev = sem->sem_count;
    sem->sem_count = std::min<int32_t>(sem->sem_max, sem->sem_count + release_count);
  }
  if (sem->waiters.load(std::memory_order_acquire) > 0) {
    if (release_count > 1) sem->cv.notify_all();
    else                   sem->cv.notify_one();
  }
  put_sync_object(sem);
  notify_wait_bus();
  return true;
}

void* create_waitable_timer(bool manual_reset) {
  uint32_t id = 0;
  auto* tm = create_sync_object(SyncKind::WaitableTimer, &id);
  tm->manual_reset = manual_reset;
  tm->signaled = false;
  tm->timer_armed = false;
  tm->timer_period_ms = 0;
  return id_to_handle(id);
}

bool set_waitable_timer(const void* handle, const int64_t* due_100ns, int32_t period_ms) {
  SyncObject* tm = get_sync_object(handle);
  if (!tm || tm->kind != SyncKind::WaitableTimer) {
    put_sync_object(tm);
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(tm->mtx);
    auto now_mono = std::chrono::steady_clock::now();
    int64_t dt = due_100ns ? *due_100ns : 0;
    if (dt < 0) {
      // Negative: relative delay in 100-nanosecond intervals
      tm->timer_due = now_mono + std::chrono::nanoseconds((-dt) * 100LL);
    } else if (dt > 0) {
      // Positive: absolute UTC Windows FILETIME (100ns ticks since 1601-01-01)
      int64_t now_ft = static_cast<int64_t>(urn::realtime_filetime_100ns());
      int64_t diff_100ns = dt - now_ft;
      tm->timer_due = (diff_100ns > 0)
          ? (now_mono + std::chrono::nanoseconds(diff_100ns * 100LL))
          : now_mono;
    } else {
      tm->timer_due = now_mono;
    }
    tm->timer_period_ms = std::max<int32_t>(0, period_ms);
    tm->timer_armed = true;
    tm->signaled = false;
  }
  if (tm->waiters.load(std::memory_order_acquire) > 0) {
    tm->cv.notify_all();
  }
  put_sync_object(tm);
  notify_wait_bus();
  return true;
}

bool cancel_waitable_timer(const void* handle) {
  SyncObject* tm = get_sync_object(handle);
  if (!tm || tm->kind != SyncKind::WaitableTimer) {
    put_sync_object(tm);
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(tm->mtx);
    tm->timer_armed = false;
    tm->timer_period_ms = 0;
  }
  put_sync_object(tm);
  return true;
}

uint32_t wait_single(const void* handle, uint32_t timeout_ms) {
  urn::ensure_low_timerslack();
  SyncObject* obj = get_sync_object(handle);
  if (!obj) return kWaitFailed;

  const auto far_future = std::chrono::steady_clock::now() + std::chrono::hours(24 * 365);
  const auto deadline = (timeout_ms == kInfiniteMs)
      ? far_future
      : (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));

  obj->waiters.fetch_add(1, std::memory_order_acq_rel);
  const bool trace = stall_trace::is_enabled();
  const uint64_t t0 = trace ? stall_trace::now_ns() : 0;
  uint32_t res = kWaitTimeout;
  {
    std::unique_lock<std::mutex> lk(obj->mtx);
    for (;;) {
      auto wake_at = deadline;
      if (try_consume_object_locked(obj, &wake_at)) {
        res = kWaitObject0;
        break;
      }
      if (timeout_ms == 0) {
        res = kWaitTimeout;
        break;
      }
      if (timeout_ms != kInfiniteMs && std::chrono::steady_clock::now() >= deadline) {
        res = kWaitTimeout;
        break;
      }
      obj->cv.wait_until(lk, wake_at);
    }
  }
  obj->waiters.fetch_sub(1, std::memory_order_release);
  if (trace && timeout_ms != 0) {
    uint64_t dt_us = (stall_trace::now_ns() - t0) / 1000ULL;
    if (dt_us >= 500ULL) {
      stall_trace::record(stall_trace::Kind::Wfso, obj->handle_id, timeout_ms,
                          static_cast<uint32_t>(std::min<uint64_t>(dt_us, 0xFFFFFFFFULL)), res);
    }
  }
  put_sync_object(obj);
  return res;
}

uint32_t wait_multiple(uint32_t count, void* const* handles, bool wait_all, uint32_t timeout_ms) {
  urn::ensure_low_timerslack();
  if (count == 0 || count > 64 || !handles) return kWaitFailed;
  if (wait_all) {
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t r = wait_single(handles[i], timeout_ms);
      if (r != kWaitObject0) return r;
    }
    return kWaitObject0;
  }

  const auto far_future = std::chrono::steady_clock::now() + std::chrono::hours(24 * 365);
  const auto deadline = (timeout_ms == kInfiniteMs)
      ? far_future
      : (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));

  for (;;) {
    uint64_t seq = current_wait_seq();
    auto wake_at = deadline;
    bool any_valid = false;

    for (uint32_t i = 0; i < count; ++i) {
      SyncObject* obj = get_sync_object(handles[i]);
      if (!obj) continue;
      any_valid = true;
      bool got = try_consume_object(obj, &wake_at);
      put_sync_object(obj);
      if (got) return kWaitObject0 + i;
    }

    if (!any_valid) return kWaitFailed;
    if (timeout_ms == 0) return kWaitTimeout;
    if (timeout_ms != kInfiniteMs && std::chrono::steady_clock::now() >= deadline) {
      return kWaitTimeout;
    }
    wait_on_bus_until(seq, wake_at);
  }
}

namespace {

struct AtomEntry {
  uint16_t id = 0;
  std::string orig_name;
};

std::mutex g_atom_mtx;
uint16_t g_next_atom_id = 0xC001u;
std::unordered_map<std::string, AtomEntry> g_atoms_by_low;
std::unordered_map<uint16_t, std::string>  g_atoms_by_id;

std::string lower_atom_key(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool parse_int_atom(std::string_view s, uint16_t* out_id) {
  if (s.size() < 2 || s[0] != '#') return false;
  uint32_t v = 0;
  for (size_t i = 1; i < s.size(); ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
    v = v * 10u + static_cast<uint32_t>(s[i] - '0');
    if (v >= 0xC000u) return false;
  }
  if (v == 0) return false;
  *out_id = static_cast<uint16_t>(v);
  return true;
}

} // namespace

uint16_t add_atom(std::string_view name) {
  if (name.empty()) return 0;
  uint16_t int_id = 0;
  if (parse_int_atom(name, &int_id)) return int_id;

  std::string key = lower_atom_key(name);
  std::lock_guard<std::mutex> lk(g_atom_mtx);
  if (auto it = g_atoms_by_low.find(key); it != g_atoms_by_low.end()) {
    return it->second.id;
  }
  uint16_t id = g_next_atom_id++;
  if (g_next_atom_id == 0) g_next_atom_id = 0xC001u;
  g_atoms_by_low[key] = AtomEntry{id, std::string(name)};
  g_atoms_by_id[id]   = std::string(name);
  return id;
}

uint16_t find_atom(std::string_view name) {
  if (name.empty()) return 0;
  uint16_t int_id = 0;
  if (parse_int_atom(name, &int_id)) return int_id;

  std::string key = lower_atom_key(name);
  std::lock_guard<std::mutex> lk(g_atom_mtx);
  auto it = g_atoms_by_low.find(key);
  return (it != g_atoms_by_low.end()) ? it->second.id : 0u;
}

std::string get_atom_name(uint16_t atom) {
  if (atom == 0) return {};
  if (atom < 0xC000u) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%u", static_cast<unsigned>(atom));
    return buf;
  }
  std::lock_guard<std::mutex> lk(g_atom_mtx);
  auto it = g_atoms_by_id.find(atom);
  return (it != g_atoms_by_id.end()) ? it->second : std::string{};
}

void delete_atom(uint16_t /*atom*/) {
  // Keep string atoms persistent across DLL unload/reload so MinGW shared-ptr atoms remain valid.
}

} // namespace urn::kernel
