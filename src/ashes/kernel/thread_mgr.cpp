#include "ashes/kernel/thread_mgr.hpp"
#include "ashes/kernel/object_table.hpp"
#include "common/win_clock.hpp"

#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "runtime/runtime.hpp"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace urn::win32 {
void run_thread_fls_destructors();
void reset_thread_tls_fls_slots();
}

namespace urn::kernel {

namespace {

const void* const kCurrentThreadPseudo = reinterpret_cast<void*>(static_cast<intptr_t>(-2));

struct ThreadStartCtx {
  GuestThreadSpec spec;
  SyncObject* sync = nullptr;
  std::condition_variable boot_cv;
};

// Warm 32-bit guest thread pool: recycles OS pthread + 4MB host stack + 4MB lowmem32 stack +
// FEX-Core/LDT TEB32 state for games that call CreateThread() every frame (avoids 650us+ per-frame
// pthread_create + mmap(8MB) + FEXCore::CreateThread/DestroyThread overhead!).
struct PooledWorker32 {
  std::mutex mtx;
  std::condition_variable cv;
  bool ready = false;
  bool has_job = false;
  GuestThreadSpec spec{};
  SyncObject* sync = nullptr;
  pthread_t pt{};
  uint32_t win_tid = 0;
};

constexpr size_t kMaxIdlePool32 = 4;
std::mutex g_pool32_mtx;
std::vector<PooledWorker32*> g_idle_pool32;

thread_local SyncObject* t_self_sync = nullptr;
thread_local bool t_exit_done = false;
thread_local bool t_is_32bit_thread = false;

void run_guest32_job(const GuestThreadSpec& spec, SyncObject* sync, uint32_t* out_code) {
  // Caller (`create_guest_thread`) already added the worker's internal reference on `sync`.
  t_self_sync = sync;
  t_exit_done = false;
  t_is_32bit_thread = true;
  {
    std::lock_guard<std::mutex> lk(sync->mtx);
    sync->linux_tid = static_cast<int32_t>(::syscall(SYS_gettid));
  }

  // Wait if created with `CREATE_SUSPENDED` (matches Windows LdrInitializeThunk:
  // suspended threads run zero guest TLS/DllMain code until ResumeThread is called!)
  for (;;) {
    uint64_t seq = current_wait_seq();
    bool susp = false;
    {
      std::lock_guard<std::mutex> lk(sync->mtx);
      susp = sync->started_suspended;
    }
    if (!susp) break;
    wait_on_bus_until(seq, std::chrono::steady_clock::now() + std::chrono::hours(24));
  }

  win32::Runtime::instance().notify_thread_attach();

  uint32_t arg32 = static_cast<uint32_t>(spec.param);
  *out_code = cpu::backend().call_guest32(static_cast<uint32_t>(spec.start_va), &arg32, 1);
}

void* pooled_guest32_pthread(void* raw) {
  urn::ensure_low_timerslack();
  auto* w = static_cast<PooledWorker32*>(raw);
  t_is_32bit_thread = true;

  auto* teb64 = cpu::backend().init_thread_teb64();
  (void)cpu::backend().init_thread_teb32();

  {
    std::lock_guard<std::mutex> lk(w->mtx);
    w->pt = pthread_self();
    w->win_tid = static_cast<uint32_t>(teb64->ClientIdUniqueThread);
    w->ready = true;
  }
  w->cv.notify_all();

  struct PoolAbortGuard {
    PooledWorker32* w = nullptr;
    bool normal_return = false;
    ~PoolAbortGuard() {
      if (!normal_return) {
        // Guest called ExitThread() / pthread_exit(): clean up fully & do not return worker to pool.
        on_current_guest_thread_exit(0);
        delete w;
      }
    }
  } abort_guard{w, false};

  for (;;) {
    GuestThreadSpec spec{};
    SyncObject* sync = nullptr;
    {
      std::unique_lock<std::mutex> lk(w->mtx);
      w->cv.wait(lk, [&] { return w->has_job; });
      spec = w->spec;
      sync = w->sync;
      w->sync = nullptr;
      w->has_job = false;
    }

    uint32_t code = 0;
    run_guest32_job(spec, sync, &code);

    // Clean per-thread Win32 state while keeping OS pthread + 4MB stacks + FEX/TEB32 warm!
    win32::Runtime::instance().notify_thread_detach();
    win32::run_thread_fls_destructors();
    win32::reset_thread_tls_fls_slots();

    if (SyncObject* s = t_self_sync) {
      t_self_sync = nullptr;
      {
        std::lock_guard<std::mutex> lk(s->mtx);
        s->exit_code = code;
        s->signaled = true;
      }
      unregister_live_thread(s);
      s->cv.notify_all();
      notify_wait_bus();
      put_sync_object(s);
    }

    bool keep_pooled = false;
    {
      std::lock_guard<std::mutex> plk(g_pool32_mtx);
      if (g_idle_pool32.size() < kMaxIdlePool32) {
        g_idle_pool32.push_back(w);
        keep_pooled = true;
      }
    }
    if (!keep_pooled) {
      abort_guard.normal_return = true;
      cpu::backend().cleanup_thread_teb32();
      delete w;
      return nullptr;
    }
  }
}

void* guest_pthread_entry(void* raw) {
  urn::ensure_low_timerslack();
  auto* ctx = static_cast<ThreadStartCtx*>(raw);
  SyncObject* sync = ctx->sync;
  const GuestThreadSpec spec = ctx->spec;

  // Hold an extra internal reference for the lifetime of this OS thread so `CloseHandle`
  // by the parent before thread exit never frees `sync` prematurely!
  sync->refs.fetch_add(1, std::memory_order_relaxed);
  t_self_sync = sync;
  t_is_32bit_thread = spec.is_32bit;

  auto* teb64 = cpu::backend().init_thread_teb64();
  if (spec.is_32bit) {
    (void)cpu::backend().init_thread_teb32();
  }

  {
    std::lock_guard<std::mutex> lk(sync->mtx);
    sync->pthread_id = pthread_self();
    sync->win_tid = static_cast<uint32_t>(teb64->ClientIdUniqueThread);
    sync->linux_tid = static_cast<int32_t>(::syscall(SYS_gettid));
    sync->tid_ready = true;
    sync_fast_thread_metadata(sync);
  }
  register_live_thread(sync);
  ctx->boot_cv.notify_all();
  // Note: `ctx` is stack-owned by `create_guest_thread` until `tid_ready == true`; do not touch `ctx` after!

  struct ThreadExitGuard {
    uint32_t code = 0;
    ~ThreadExitGuard() {
      on_current_guest_thread_exit(code);
    }
  } guard{0};

  // Wait if created with `CREATE_SUSPENDED` before running TLS callbacks / DllMain(DLL_THREAD_ATTACH)
  for (;;) {
    uint64_t seq = current_wait_seq();
    bool susp = false;
    {
      std::lock_guard<std::mutex> lk(sync->mtx);
      susp = sync->started_suspended;
    }
    if (!susp) break;
    wait_on_bus_until(seq, std::chrono::steady_clock::now() + std::chrono::hours(24));
  }

  win32::Runtime::instance().notify_thread_attach();

  if (spec.is_32bit) {
    uint32_t arg32 = static_cast<uint32_t>(spec.param);
    guard.code = cpu::backend().call_guest32(static_cast<uint32_t>(spec.start_va), &arg32, 1);
  } else {
    guard.code = static_cast<uint32_t>(cpu::backend().call_guest64(spec.start_va, spec.param));
  }
  return nullptr;
}

} // namespace

void* create_guest_thread(const GuestThreadSpec& spec, uint32_t* out_tid) {
  uint32_t id = 0;
  SyncObject* sync = create_sync_object(SyncKind::Thread, &id);
  sync->manual_reset = true;
  sync->is_32bit_thread = spec.is_32bit;
  sync->started_suspended = spec.create_suspended;
  sync_fast_thread_metadata(sync);

  // Fast path: reuse a warm 32-bit worker thread (OS pthread + FEX/TEB32 already live!)
  if (spec.is_32bit) {
    PooledWorker32* w = nullptr;
    {
      std::lock_guard<std::mutex> plk(g_pool32_mtx);
      if (!g_idle_pool32.empty()) {
        w = g_idle_pool32.back();
        g_idle_pool32.pop_back();
      }
    }
    if (!w) {
      w = new PooledWorker32();
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
      pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
      pthread_t pt{};
      int rc = pthread_create(&pt, &attr, pooled_guest32_pthread, w);
      pthread_attr_destroy(&attr);
      if (rc != 0) {
        delete w;
        close_object_handle(id_to_handle(id));
        return nullptr;
      }
      std::unique_lock<std::mutex> lk(w->mtx);
      w->cv.wait(lk, [&] { return w->ready; });
    }

    {
      std::lock_guard<std::mutex> slk(sync->mtx);
      sync->pthread_id = w->pt;
      sync->win_tid = w->win_tid;
      sync->tid_ready = true;
      sync_fast_thread_metadata(sync);
    }
    register_live_thread(sync);
    // Add worker's internal reference BEFORE waking worker so immediate CloseHandle by parent is safe!
    sync->refs.fetch_add(1, std::memory_order_relaxed);
    if (out_tid) *out_tid = w->win_tid;
    {
      std::lock_guard<std::mutex> lk(w->mtx);
      w->spec = spec;
      w->sync = sync;
      w->has_job = true;
    }
    w->cv.notify_one();
    return id_to_handle(id);
  }

  ThreadStartCtx start_ctx{spec, sync, {}};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 4 * 1024 * 1024); // 4 MB host stack (fixes Bionic 1 MB default)

  pthread_t pt{};
  int rc = pthread_create(&pt, &attr, guest_pthread_entry, &start_ctx);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    close_object_handle(id_to_handle(id));
    return nullptr;
  }

  {
    std::unique_lock<std::mutex> lk(sync->mtx);
    start_ctx.boot_cv.wait(lk, [&] { return sync->tid_ready; });
    if (out_tid) *out_tid = sync->win_tid;
  }
  return id_to_handle(id);
}

void* duplicate_current_thread_handle() {
  if (t_self_sync) {
    return allocate_handle_for_object(t_self_sync);
  }
  uint32_t id = 0;
  SyncObject* obj = create_sync_object(SyncKind::Thread, &id);
  obj->manual_reset = true;
  obj->pthread_id = pthread_self();
  obj->win_tid = static_cast<uint32_t>(cpu::current_teb()->ClientIdUniqueThread);
  obj->tid_ready = true;
  sync_fast_thread_metadata(obj);
  register_live_thread(obj);
  obj->refs.fetch_add(1, std::memory_order_relaxed);
  t_self_sync = obj;
  return id_to_handle(id);
}

void on_current_guest_thread_exit(uint32_t exit_code) {
  if (t_exit_done) return;
  t_exit_done = true;

  win32::Runtime::instance().notify_thread_detach();
  win32::run_thread_fls_destructors();
  if (t_is_32bit_thread || win32::Runtime::instance().is_32bit_process()) {
    cpu::backend().cleanup_thread_teb32();
  } else {
    cpu::backend().cleanup_thread();
  }

  if (SyncObject* s = t_self_sync) {
    t_self_sync = nullptr;
    {
      std::lock_guard<std::mutex> lk(s->mtx);
      s->exit_code = exit_code;
      s->signaled = true;
    }
    unregister_live_thread(s);
    s->cv.notify_all();
    notify_wait_bus();
    put_sync_object(s);
  }
}

[[noreturn]] void exit_current_guest_thread(uint32_t exit_code) {
  on_current_guest_thread_exit(exit_code);
  pthread_exit(nullptr);
}

uint32_t resume_guest_thread(const void* handle) {
  SyncObject* obj = get_sync_object(handle);
  if (!obj || obj->kind != SyncKind::Thread) {
    put_sync_object(obj);
    return 0xFFFFFFFFu;
  }
  uint32_t prev = 0;
  {
    std::lock_guard<std::mutex> lk(obj->mtx);
    if (obj->started_suspended) {
      prev = 1u;
      obj->started_suspended = false;
      sync_fast_thread_metadata(obj);
    }
  }
  put_sync_object(obj);
  if (prev) notify_wait_bus();
  return prev;
}

bool get_guest_thread_exit_code(const void* handle, uint32_t* out_code) {
  SyncObject* obj = get_sync_object(handle);
  if (!obj || obj->kind != SyncKind::Thread) {
    put_sync_object(obj);
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(obj->mtx);
    if (out_code) *out_code = obj->signaled ? obj->exit_code : 259u; // STILL_ACTIVE
  }
  put_sync_object(obj);
  return true;
}

uint32_t get_guest_thread_id(const void* handle) {
  if (handle == kCurrentThreadPseudo) {
    return static_cast<uint32_t>(cpu::current_teb()->ClientIdUniqueThread);
  }
  SyncObject* obj = get_sync_object(handle);
  if (!obj || obj->kind != SyncKind::Thread) {
    put_sync_object(obj);
    return 0;
  }
  uint32_t tid = obj->win_tid;
  put_sync_object(obj);
  return tid;
}

bool get_guest_thread_pthread(const void* handle, pthread_t* out_pt, bool* out_started_suspended) {
  if (handle == kCurrentThreadPseudo) {
    if (out_pt) *out_pt = pthread_self();
    if (out_started_suspended) *out_started_suspended = false;
    return true;
  }
  return lookup_thread_pthread_lockfree(handle, out_pt, out_started_suspended);
}

void set_guest_thread_name(const void* handle, const std::string& utf8_name) {
  pthread_t pt = 0;
  bool dummy = false;
  if (!get_guest_thread_pthread(handle, &pt, &dummy) || pt == 0) return;
  std::string clipped = utf8_name.substr(0, 15); // Linux/Bionic 16-byte comm limit
  pthread_setname_np(pt, clipped.c_str());
}

std::string get_guest_thread_name(const void* handle) {
  pthread_t pt = 0;
  bool dummy = false;
  if (!get_guest_thread_pthread(handle, &pt, &dummy) || pt == 0) return {};
  char buf[32]{};
  pthread_getname_np(pt, buf, sizeof(buf));
  return buf;
}

} // namespace urn::kernel
