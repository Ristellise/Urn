#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <pthread.h>
#include <string>
#include <string_view>

namespace urn::kernel {

enum class SyncKind : uint8_t {
  Event,
  Semaphore,
  WaitableTimer,
  Thread,
};

struct SyncObject {
  std::atomic<uint32_t> refs{1};
  uint32_t handle_refs = 1;
  uint32_t handle_id = 0;
  SyncKind kind = SyncKind::Event;
  std::string name;
  bool manual_reset = false;
  bool signaled = false;
  bool is_32bit_thread = false;
  bool started_suspended = false;
  bool tid_ready = false;
  int32_t sem_count = 0;
  int32_t sem_max = 0;
  bool    timer_armed = false;
  int32_t timer_period_ms = 0;
  std::chrono::steady_clock::time_point timer_due{};
  std::mutex mtx;
  std::condition_variable cv;
  std::atomic<uint32_t> waiters{0};
  pthread_t pthread_id = 0;
  uint32_t win_tid = 0;
  int32_t  linux_tid = 0;
  int32_t  thread_prio = 0;
  uint32_t exit_code = 0;
};

// True if `raw` (32-bit zero-extended or 64-bit HANDLE) lies in the unified KernelObject ID range.
inline constexpr bool is_kernel_id(uintptr_t v) {
  return v >= 0x05000000ULL && v < 0x06000000ULL;
}

inline void* id_to_handle(uint32_t id) {
  return reinterpret_cast<void*>(static_cast<uintptr_t>(id));
}

inline uint32_t handle_to_id(const void* h) {
  uintptr_t v = reinterpret_cast<uintptr_t>(h);
  return is_kernel_id(v) ? static_cast<uint32_t>(v) : 0u;
}

// Allocates a new ref-counted SyncObject in the global table and returns its 32-bit handle ID.
SyncObject* create_sync_object(SyncKind kind, uint32_t* out_id = nullptr);

// Increments refcount and returns the SyncObject* (caller must `put_sync_object` when done).
SyncObject* get_sync_object(const void* handle);

// Lock-free shadow lookup for SyncKind::Thread handles (safe during BoehmGC stop-the-world
// pauses even if a suspended thread is currently holding g_table_mtx or SyncObject::mtx!).
void sync_fast_thread_metadata(const SyncObject* obj);
bool lookup_thread_pthread_lockfree(const void* handle, pthread_t* out_pt, bool* out_started_suspended);
void        put_sync_object(SyncObject* obj);

// Duplicates (allocates a distinct handle ID pointing to the same SyncObject*) or closes a handle.
void* allocate_handle_for_object(SyncObject* obj);
void* duplicate_object_handle_new(const void* handle);
bool  duplicate_object_handle(const void* handle);
bool  close_object_handle(const void* handle);
void* find_thread_handle_by_tid(uint32_t win_tid);
void  register_live_thread(SyncObject* obj);
void  unregister_live_thread(SyncObject* obj);

// Unified zero-CPU wait bus shared across SyncObjects AND ThreadMessageQueues:
using SdlWakeHookFn = void (*)();
void     set_sdl_wake_hook(SdlWakeHookFn fn);
uint64_t current_wait_seq();
void     notify_wait_bus();
void     wait_on_bus_until(uint64_t expected_seq, std::chrono::steady_clock::time_point deadline);

// Core Win32 sync & wait operations (shared by 64-bit kernel32 and 32-bit wow32):
void*    create_event(bool manual_reset, bool initial_state,
                      std::string_view name = {}, bool* out_existed = nullptr);
void*    open_event(std::string_view name);
bool     set_event(const void* handle);
bool     reset_event(const void* handle);
bool     pulse_event(const void* handle);
void*    create_semaphore(int32_t initial_count, int32_t max_count,
                          std::string_view name = {}, bool* out_existed = nullptr);
void*    open_semaphore(std::string_view name);
bool     release_semaphore(const void* handle, int32_t release_count, int32_t* out_prev);
void*    create_waitable_timer(bool manual_reset);
bool     set_waitable_timer(const void* handle, const int64_t* due_100ns, int32_t period_ms = 0);
bool     cancel_waitable_timer(const void* handle);

uint32_t wait_single(const void* handle, uint32_t timeout_ms);
uint32_t wait_multiple(uint32_t count, void* const* handles, bool wait_all, uint32_t timeout_ms);

// Unified case-insensitive / case-preserving Win32 Atom Table (Local & Global):
uint16_t    add_atom(std::string_view name);
uint16_t    find_atom(std::string_view name);
std::string get_atom_name(uint16_t atom);
void        delete_atom(uint16_t atom);

} // namespace urn::kernel
