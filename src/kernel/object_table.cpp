#include "kernel/object_table.hpp"

#include <algorithm>
#include <condition_variable>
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

std::mutex g_bus_mtx;
std::condition_variable g_bus_cv;
std::atomic<uint64_t> g_bus_seq{1};
std::atomic<SdlWakeHookFn> g_sdl_wake_hook{nullptr};

bool try_consume_object(SyncObject* obj, std::chrono::steady_clock::time_point* earliest_timer) {
  std::lock_guard<std::mutex> lk(obj->mtx);
  switch (obj->kind) {
    case SyncKind::Semaphore:
      if (obj->sem_count > 0) {
        --obj->sem_count;
        return true;
      }
      return false;
    case SyncKind::WaitableTimer: {
      auto now = std::chrono::steady_clock::now();
      if (now >= obj->timer_due) {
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

} // namespace

SyncObject* create_sync_object(SyncKind kind, uint32_t* out_id) {
  auto* obj = new SyncObject();
  obj->kind = kind;
  obj->refs.store(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_table_mtx);
  uint32_t id = g_next_id;
  g_next_id += 4u;
  if (g_next_id >= 0x05FFF000u) g_next_id = 0x05000004u;
  while (g_objects.contains(id)) id += 4u;
  obj->handle_id = id;
  g_objects[id] = obj;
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
    delete obj;
  }
}

bool duplicate_object_handle(const void* handle) {
  uint32_t id = handle_to_id(handle);
  if (!id) return false;
  std::lock_guard<std::mutex> lk(g_table_mtx);
  auto it = g_objects.find(id);
  if (it == g_objects.end()) return false;
  it->second->refs.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool close_object_handle(const void* handle) {
  uint32_t id = handle_to_id(handle);
  if (!id) return false;
  SyncObject* to_drop = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_table_mtx);
    auto it = g_objects.find(id);
    if (it == g_objects.end()) return false;
    uint32_t prev = it->second->refs.fetch_sub(1, std::memory_order_acq_rel);
    if (prev <= 1) {
      to_drop = it->second;
      g_objects.erase(it);
    }
  }
  delete to_drop;
  return true;
}

void* find_thread_handle_by_tid(uint32_t win_tid) {
  std::lock_guard<std::mutex> lk(g_table_mtx);
  for (auto& [id, obj] : g_objects) {
    if (obj && obj->kind == SyncKind::Thread && obj->win_tid == win_tid) {
      obj->refs.fetch_add(1, std::memory_order_relaxed);
      return id_to_handle(id);
    }
  }
  return nullptr;
}

void set_sdl_wake_hook(SdlWakeHookFn fn) {
  g_sdl_wake_hook.store(fn, std::memory_order_release);
}

uint64_t current_wait_seq() {
  return g_bus_seq.load(std::memory_order_acquire);
}

void notify_wait_bus() {
  {
    std::lock_guard<std::mutex> lk(g_bus_mtx);
    g_bus_seq.fetch_add(1, std::memory_order_release);
  }
  g_bus_cv.notify_all();
  if (auto fn = g_sdl_wake_hook.load(std::memory_order_acquire)) {
    fn();
  }
}

void wait_on_bus_until(uint64_t expected_seq, std::chrono::steady_clock::time_point deadline) {
  std::unique_lock<std::mutex> lk(g_bus_mtx);
  if (g_bus_seq.load(std::memory_order_relaxed) != expected_seq) return;
  g_bus_cv.wait_until(lk, deadline, [&] {
    return g_bus_seq.load(std::memory_order_relaxed) != expected_seq;
  });
}

void* create_event(bool manual_reset, bool initial_state) {
  uint32_t id = 0;
  auto* ev = create_sync_object(SyncKind::Event, &id);
  ev->manual_reset = manual_reset;
  ev->signaled = initial_state;
  return id_to_handle(id);
}

bool set_event(const void* handle) {
  SyncObject* ev = get_sync_object(handle);
  if (!ev) return false;
  {
    std::lock_guard<std::mutex> lk(ev->mtx);
    ev->signaled = true;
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

void* create_semaphore(int32_t initial_count, int32_t max_count) {
  uint32_t id = 0;
  auto* sem = create_sync_object(SyncKind::Semaphore, &id);
  sem->sem_count = initial_count;
  sem->sem_max = std::max<int32_t>(1, max_count);
  return id_to_handle(id);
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
  put_sync_object(sem);
  notify_wait_bus();
  return true;
}

void* create_waitable_timer(bool manual_reset) {
  uint32_t id = 0;
  auto* tm = create_sync_object(SyncKind::WaitableTimer, &id);
  tm->manual_reset = manual_reset;
  tm->signaled = true;
  tm->timer_due = std::chrono::steady_clock::now();
  return id_to_handle(id);
}

bool set_waitable_timer(const void* handle, const int64_t* due_100ns) {
  SyncObject* tm = get_sync_object(handle);
  if (!tm || tm->kind != SyncKind::WaitableTimer) {
    put_sync_object(tm);
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(tm->mtx);
    int64_t dt = due_100ns ? *due_100ns : 0;
    tm->timer_due = (dt < 0)
        ? (std::chrono::steady_clock::now() + std::chrono::nanoseconds((-dt) * 100LL))
        : std::chrono::steady_clock::now();
    tm->signaled = false;
  }
  put_sync_object(tm);
  notify_wait_bus();
  return true;
}

uint32_t wait_single(const void* handle, uint32_t timeout_ms) {
  void* arr[1] = {const_cast<void*>(handle)};
  return wait_multiple(1u, arr, false, timeout_ms);
}

uint32_t wait_multiple(uint32_t count, void* const* handles, bool wait_all, uint32_t timeout_ms) {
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

} // namespace urn::kernel
