// Microsoft OpenMP 2.0 Runtime (`vcomp140.dll` / `vcomp120.dll` / `vcomp110.dll` / `vcomp100.dll`)
// Real persistent pthread worker pool with generation barrier, static & dynamic loop scheduling,
// critical sections, and atomic helpers — portable across Linux x86_64 and Android arm64-v8a.
#include "runtime/win32_types.hpp"
#include "common/log.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

constexpr int kMaxVcompArgs = 16;

struct OmpDynamicState {
  std::atomic<int64_t> next_iter{0};
  int64_t first = 0;
  int64_t last = 0;
  int64_t step = 1;
  int64_t total_iters = 0;
  int64_t chunk = 1;
  bool    is_unsigned = false;
  bool    active = false;
};

struct OmpTeam {
  int nthreads = 1;
  void* wrapper = nullptr;
  int nargs = 0;
  uint64_t args[kMaxVcompArgs]{};

  // Reusable sense-reversing barrier
  std::mutex bar_mtx;
  std::condition_variable bar_cv;
  int bar_arrived = 0;
  uint64_t bar_gen = 0;

  // Dynamic loop states indexed by epoch (race-free even with OpenMP `nowait`!)
  std::mutex dyn_mtx;
  std::vector<std::unique_ptr<OmpDynamicState>> dyn_epochs;

  // Single-construct gate
  std::atomic<uint64_t> single_epoch{0};

  void barrier() {
    if (nthreads <= 1) return;
    std::unique_lock<std::mutex> lk(bar_mtx);
    uint64_t g = bar_gen;
    if (++bar_arrived >= nthreads) {
      bar_arrived = 0;
      bar_gen++;
      bar_cv.notify_all();
    } else {
      bar_cv.wait(lk, [&] { return bar_gen != g; });
    }
  }
};

thread_local int      t_omp_tid = 0;
thread_local int      t_omp_nthreads = 1;
thread_local int      t_omp_next_threads = 0;
thread_local OmpTeam* t_omp_team = nullptr;
thread_local uint64_t         t_omp_dyn_seen = 0;
thread_local OmpDynamicState* t_omp_dyn_cur = nullptr;
thread_local uint64_t         t_omp_single_seen = 0;

std::atomic<int> g_omp_default_threads{0};

int default_omp_threads() {
  int v = g_omp_default_threads.load(std::memory_order_relaxed);
  if (v > 0) return v;
  unsigned hw = std::thread::hardware_concurrency();
  return static_cast<int>(std::clamp<unsigned>(hw ? hw : 4u, 1u, 8u));
}

void invoke_omp_wrapper(void* wrapper, int nargs, const uint64_t* a) {
  if (!wrapper) return;
#if defined(URN_HOST_X86_64)
  using Fn16 = void(URN_MS_ABI*)(
      uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
      uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  (void)nargs;
  reinterpret_cast<Fn16>(wrapper)(
      a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
      a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
#else
  (void)nargs;
  cpu::backend().call_guest64(reinterpret_cast<uint64_t>(wrapper),
                              a[0], a[1], a[2], a[3], a[4], a[5]);
#endif
}

// Persistent OpenMP worker pool so repeated `_vcomp_fork` calls avoid `pthread_create` overhead.
struct OmpWorker {
  std::mutex mtx;
  std::condition_variable cv;
  OmpTeam* team = nullptr;
  int tid = 0;
  bool has_job = false;
  bool done = false;
};

struct OmpWorkerPool {
  std::mutex mtx;
  std::vector<OmpWorker*> workers;

  static void* worker_main(void* raw) {
    auto* w = static_cast<OmpWorker*>(raw);
    (void)cpu::backend().init_thread_teb64();
    for (;;) {
      OmpTeam* team = nullptr;
      int tid = 0;
      {
        std::unique_lock<std::mutex> lk(w->mtx);
        w->cv.wait(lk, [&] { return w->has_job; });
        team = w->team;
        tid = w->tid;
        w->has_job = false;
      }
      t_omp_tid = tid;
      t_omp_nthreads = team->nthreads;
      t_omp_team = team;
      t_omp_dyn_seen = 0;
      t_omp_single_seen = 0;

      invoke_omp_wrapper(team->wrapper, team->nargs, team->args);

      t_omp_tid = 0;
      t_omp_nthreads = 1;
      t_omp_team = nullptr;
      {
        std::lock_guard<std::mutex> lk(w->mtx);
        w->done = true;
      }
      w->cv.notify_one();
    }
    return nullptr;
  }

  std::vector<OmpWorker*> acquire(int count) {
    std::lock_guard<std::mutex> lk(mtx);
    while (static_cast<int>(workers.size()) < count) {
      auto* w = new OmpWorker();
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
      pthread_t pt{};
      if (pthread_create(&pt, &attr, &worker_main, w) == 0) {
        pthread_detach(pt);
        workers.push_back(w);
      } else {
        delete w;
        pthread_attr_destroy(&attr);
        break;
      }
      pthread_attr_destroy(&attr);
    }
    std::vector<OmpWorker*> out;
    out.reserve(count);
    for (int i = 0; i < count && i < static_cast<int>(workers.size()); ++i) {
      out.push_back(workers[i]);
    }
    return out;
  }
};

OmpWorkerPool& omp_pool() {
  static OmpWorkerPool* s = new OmpWorkerPool();
  return *s;
}

std::mutex g_omp_fork_mtx;

// _vcomp_fork(BOOL ifval, int nargs, void* wrapper, arg0, arg1, ..., arg15)
URN_MS_ABI void vc_fork(BOOL ifval, int32_t nargs, void* wrapper,
                        uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                        uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11,
                        uint64_t a12, uint64_t a13, uint64_t a14, uint64_t a15) {
  int req = t_omp_next_threads > 0 ? t_omp_next_threads : default_omp_threads();
  t_omp_next_threads = 0;
  if (!ifval || t_omp_team != nullptr) req = 1;
#if !defined(URN_HOST_X86_64)
  // On ARM64 FEX, call_guest64 currently marshals 6 args; if > 6 args, run serially or keep <= 6.
  if (nargs > 6) req = 1;
#endif
  req = std::clamp(req, 1, 8);

  OmpTeam team;
  team.wrapper = wrapper;
  team.nargs = std::clamp(nargs, 0, kMaxVcompArgs);
  uint64_t all_args[kMaxVcompArgs] = {
      a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15};
  std::memcpy(team.args, all_args, sizeof(all_args));

  OmpTeam* prev_team = t_omp_team;
  int prev_tid = t_omp_tid;
  int prev_n = t_omp_nthreads;
  uint64_t prev_dyn = t_omp_dyn_seen;
  uint64_t prev_single = t_omp_single_seen;

  if (req <= 1 || !g_omp_fork_mtx.try_lock()) {
    team.nthreads = 1;
    t_omp_team = &team;
    t_omp_tid = 0;
    t_omp_nthreads = 1;
    t_omp_dyn_seen = 0;
    t_omp_single_seen = 0;
    invoke_omp_wrapper(wrapper, team.nargs, team.args);
  } else {
    auto workers = omp_pool().acquire(req - 1);
    team.nthreads = static_cast<int>(workers.size()) + 1;
    for (size_t i = 0; i < workers.size(); ++i) {
      std::lock_guard<std::mutex> lk(workers[i]->mtx);
      workers[i]->team = &team;
      workers[i]->tid = static_cast<int>(i + 1);
      workers[i]->done = false;
      workers[i]->has_job = true;
      workers[i]->cv.notify_one();
    }

    t_omp_team = &team;
    t_omp_tid = 0;
    t_omp_nthreads = team.nthreads;
    t_omp_dyn_seen = 0;
    t_omp_single_seen = 0;
    invoke_omp_wrapper(wrapper, team.nargs, team.args);

    for (auto* w : workers) {
      std::unique_lock<std::mutex> lk(w->mtx);
      w->cv.wait(lk, [&] { return w->done; });
    }
    g_omp_fork_mtx.unlock();
  }

  t_omp_team = prev_team;
  t_omp_tid = prev_tid;
  t_omp_nthreads = prev_n;
  t_omp_dyn_seen = prev_dyn;
  t_omp_single_seen = prev_single;
}

URN_MS_ABI void vc_barrier() {
  if (t_omp_team) t_omp_team->barrier();
}

URN_MS_ABI void vc_set_num_threads(int32_t n) {
  if (n > 0) t_omp_next_threads = n;
}

URN_MS_ABI void vc_omp_set_num_threads(int32_t n) {
  if (n > 0) g_omp_default_threads.store(n, std::memory_order_relaxed);
}

URN_MS_ABI int32_t vc_omp_get_num_procs() {
  unsigned hw = std::thread::hardware_concurrency();
  return static_cast<int32_t>(hw ? hw : 4u);
}

URN_MS_ABI int32_t vc_omp_get_max_threads() { return default_omp_threads(); }
URN_MS_ABI int32_t vc_omp_get_num_threads() { return t_omp_nthreads; }
URN_MS_ABI int32_t vc_omp_get_thread_num()  { return t_omp_tid; }
URN_MS_ABI int32_t vc_omp_in_parallel()     { return (t_omp_nthreads > 1) ? 1 : 0; }
URN_MS_ABI double  vc_omp_get_wtime() {
  auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration<double>(now).count();
}
URN_MS_ABI double  vc_omp_get_wtick() { return 1e-6; }

// _vcomp_for_static_init(int first, int last, int step, int chunk,
//                        unsigned* loops, int* begin, int* end, int* next, int* last_iter)
URN_MS_ABI void vc_for_static_init(int32_t first, int32_t last, int32_t step, int32_t chunk,
                                   uint32_t* out_loops, int32_t* out_begin, int32_t* out_end,
                                   int32_t* out_next, int32_t* out_last_iter) {
  int tid = t_omp_tid;
  int nth = std::max(1, t_omp_nthreads);

  if (step == 0 || (step > 0 && first > last) || (step < 0 && first < last)) {
    if (out_loops) *out_loops = 0;
    return;
  }

  int64_t total_iters = (static_cast<int64_t>(last) - static_cast<int64_t>(first)) / step + 1;
  int64_t true_last = static_cast<int64_t>(first) + (total_iters - 1) * step;
  if (out_last_iter) *out_last_iter = static_cast<int32_t>(true_last);

  if (chunk <= 0) {
    // Default static schedule: divide iterations evenly across threads (1 chunk per thread).
    int64_t per = total_iters / nth;
    int64_t rem = total_iters % nth;
    int64_t my_count = per + (tid < rem ? 1 : 0);
    if (my_count <= 0) {
      if (out_loops) *out_loops = 0;
      return;
    }
    int64_t my_start_idx = tid * per + std::min<int64_t>(tid, rem);
    if (out_loops) *out_loops = 1;
    if (out_begin) *out_begin = static_cast<int32_t>(first + my_start_idx * step);
    if (out_end)   *out_end   = static_cast<int32_t>(first + (my_start_idx + my_count - 1) * step);
    if (out_next)  *out_next  = static_cast<int32_t>(total_iters * step);
  } else {
    // Chunked static round-robin schedule.
    int64_t total_chunks = (total_iters + chunk - 1) / chunk;
    if (tid >= total_chunks) {
      if (out_loops) *out_loops = 0;
      return;
    }
    int64_t my_loops = (total_chunks - 1 - tid) / nth + 1;
    int64_t my_start_idx = static_cast<int64_t>(tid) * chunk;
    int64_t my_end_idx = std::min<int64_t>(my_start_idx + chunk - 1, total_iters - 1);
    if (out_loops) *out_loops = static_cast<uint32_t>(my_loops);
    if (out_begin) *out_begin = static_cast<int32_t>(first + my_start_idx * step);
    if (out_end)   *out_end   = static_cast<int32_t>(first + my_end_idx * step);
    if (out_next)  *out_next  = static_cast<int32_t>(static_cast<int64_t>(nth) * chunk * step);
  }
}

URN_MS_ABI void vc_for_static_simple_init(uint32_t first, uint32_t last, int32_t step, BOOL is_unsigned,
                                          uint32_t* out_begin, uint32_t* out_end) {
  int tid = t_omp_tid;
  int nth = std::max(1, t_omp_nthreads);
  int64_t f = is_unsigned ? static_cast<int64_t>(first) : static_cast<int64_t>(static_cast<int32_t>(first));
  int64_t l = is_unsigned ? static_cast<int64_t>(last)  : static_cast<int64_t>(static_cast<int32_t>(last));
  if (step == 0 || (step > 0 && f > l) || (step < 0 && f < l)) {
    if (out_begin) *out_begin = first;
    if (out_end)   *out_end   = first - static_cast<uint32_t>(step);
    return;
  }
  int64_t total = (l - f) / step + 1;
  int64_t per = total / nth;
  int64_t rem = total % nth;
  int64_t my_count = per + (tid < rem ? 1 : 0);
  int64_t start_idx = tid * per + std::min<int64_t>(tid, rem);
  if (out_begin) *out_begin = static_cast<uint32_t>(f + start_idx * step);
  if (out_end)   *out_end   = static_cast<uint32_t>(f + (start_idx + my_count - 1) * step);
}

URN_MS_ABI void vc_for_static_end() {}

// _vcomp_for_dynamic_init(unsigned flags, unsigned first, unsigned last, int step, unsigned chunk)
URN_MS_ABI void vc_for_dynamic_init(uint32_t flags, uint32_t first, uint32_t last,
                                    int32_t step, uint32_t chunk) {
  if (!t_omp_team) return;
  OmpTeam* team = t_omp_team;
  bool is_uns = (flags & 0x01u) != 0;
  int64_t f = is_uns ? static_cast<int64_t>(first) : static_cast<int64_t>(static_cast<int32_t>(first));
  int64_t l = is_uns ? static_cast<int64_t>(last)  : static_cast<int64_t>(static_cast<int32_t>(last));
  int64_t st = step ? step : 1;
  int64_t ch = chunk ? chunk : 1;

  uint64_t want_epoch = ++t_omp_dyn_seen;
  std::lock_guard<std::mutex> lk(team->dyn_mtx);
  if (team->dyn_epochs.size() < want_epoch) {
    auto st_obj = std::make_unique<OmpDynamicState>();
    st_obj->first = f;
    st_obj->last = l;
    st_obj->step = st;
    st_obj->chunk = ch;
    st_obj->is_unsigned = is_uns;
    if ((st > 0 && f > l) || (st < 0 && f < l)) {
      st_obj->total_iters = 0;
    } else {
      st_obj->total_iters = (l - f) / st + 1;
    }
    st_obj->next_iter.store(0, std::memory_order_relaxed);
    st_obj->active = true;
    team->dyn_epochs.push_back(std::move(st_obj));
  }
  t_omp_dyn_cur = team->dyn_epochs[want_epoch - 1].get();
}

// _vcomp_for_dynamic_next(unsigned* begin, unsigned* end) -> 1 if chunk claimed, 0 if done
URN_MS_ABI int32_t vc_for_dynamic_next(uint32_t* out_begin, uint32_t* out_end) {
  if (!t_omp_dyn_cur || !t_omp_dyn_cur->active) return 0;
  auto& d = *t_omp_dyn_cur;
  int64_t idx = d.next_iter.fetch_add(d.chunk, std::memory_order_relaxed);
  if (idx >= d.total_iters) return 0;
  int64_t end_idx = std::min<int64_t>(idx + d.chunk - 1, d.total_iters - 1);
  if (out_begin) *out_begin = static_cast<uint32_t>(d.first + idx * d.step);
  if (out_end)   *out_end   = static_cast<uint32_t>(d.first + end_idx * d.step);
  return 1;
}

std::mutex g_vc_cs_map_mtx;
std::unordered_map<void*, std::mutex*> g_vc_cs_map;

std::mutex* get_vc_critsect(void** pcs) {
  std::lock_guard<std::mutex> lk(g_vc_cs_map_mtx);
  if (!*pcs) {
    auto* m = new std::mutex();
    *pcs = m;
    g_vc_cs_map[m] = m;
  }
  return static_cast<std::mutex*>(*pcs);
}

URN_MS_ABI void vc_enter_critsect(void** pcs) {
  if (!pcs) return;
  get_vc_critsect(pcs)->lock();
}
URN_MS_ABI void vc_leave_critsect(void** pcs) {
  if (!pcs || !*pcs) return;
  static_cast<std::mutex*>(*pcs)->unlock();
}
URN_MS_ABI void vc_flush() { std::atomic_thread_fence(std::memory_order_seq_cst); }
URN_MS_ABI int32_t vc_master_begin() { return (t_omp_tid == 0) ? 1 : 0; }
URN_MS_ABI void vc_master_end() {}
URN_MS_ABI int32_t vc_single_begin(int32_t) {
  if (!t_omp_team) return 1;
  uint64_t want = ++t_omp_single_seen;
  uint64_t expected = want - 1;
  return t_omp_team->single_epoch.compare_exchange_strong(expected, want) ? 1 : 0;
}
URN_MS_ABI void vc_single_end() {}

// 32-bit cdecl OpenMP adapters (all x86-32 vcomp exports use cdecl, so nargs = 0).
uint32_t vc32_fork(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t nargs = a[1];
  uint32_t fn = a[2];
  if (fn && nargs <= 64) {
    cpu::call_guest32(fn, nargs > 0 ? &a[3] : nullptr, nargs);
  }
  return 0;
}
uint32_t vc32_barrier(const uint32_t*, cpu::Guest32Regs*) { vc_barrier(); return 0; }
uint32_t vc32_set_num_threads(const uint32_t* a, cpu::Guest32Regs*) {
  vc_set_num_threads(static_cast<int32_t>(a[0]));
  return 0;
}
uint32_t vc32_for_static_init(const uint32_t* a, cpu::Guest32Regs*) {
  vc_for_static_init(static_cast<int32_t>(a[0]), static_cast<int32_t>(a[1]),
                     static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]),
                     reinterpret_cast<uint32_t*>(p32(a[4])),
                     reinterpret_cast<int32_t*>(p32(a[5])),
                     reinterpret_cast<int32_t*>(p32(a[6])),
                     reinterpret_cast<int32_t*>(p32(a[7])),
                     reinterpret_cast<int32_t*>(p32(a[8])));
  return 0;
}
uint32_t vc32_for_static_simple_init(const uint32_t* a, cpu::Guest32Regs*) {
  vc_for_static_simple_init(a[0], a[1], static_cast<int32_t>(a[2]), static_cast<BOOL>(a[3]),
                            reinterpret_cast<uint32_t*>(p32(a[4])),
                            reinterpret_cast<uint32_t*>(p32(a[5])));
  return 0;
}
uint32_t vc32_for_static_end(const uint32_t*, cpu::Guest32Regs*) { vc_for_static_end(); return 0; }
uint32_t vc32_for_dynamic_init(const uint32_t* a, cpu::Guest32Regs*) {
  vc_for_dynamic_init(a[0], a[1], a[2], static_cast<int32_t>(a[3]), a[4]);
  return 0;
}
uint32_t vc32_for_dynamic_next(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(vc_for_dynamic_next(reinterpret_cast<uint32_t*>(p32(a[0])),
                                                   reinterpret_cast<uint32_t*>(p32(a[1]))));
}
std::unordered_map<uint32_t, std::mutex*> g_vc32_cs_map;
uint32_t g_vc32_cs_next = 1;
uint32_t vc32_enter_critsect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pcs = reinterpret_cast<uint32_t*>(p32(a[0]));
  if (!pcs) return 0;
  std::mutex* m = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_vc_cs_map_mtx);
    if (*pcs == 0) {
      uint32_t id = g_vc32_cs_next++;
      m = new std::mutex();
      g_vc32_cs_map[id] = m;
      *pcs = id;
    } else {
      auto it = g_vc32_cs_map.find(*pcs);
      if (it != g_vc32_cs_map.end()) m = it->second;
    }
  }
  if (m) m->lock();
  return 0;
}
uint32_t vc32_leave_critsect(const uint32_t* a, cpu::Guest32Regs*) {
  auto* pcs = reinterpret_cast<uint32_t*>(p32(a[0]));
  if (!pcs || *pcs == 0) return 0;
  std::mutex* m = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_vc_cs_map_mtx);
    auto it = g_vc32_cs_map.find(*pcs);
    if (it != g_vc32_cs_map.end()) m = it->second;
  }
  if (m) m->unlock();
  return 0;
}
uint32_t vc32_flush(const uint32_t*, cpu::Guest32Regs*) { vc_flush(); return 0; }
uint32_t vc32_master_begin(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_master_begin()); }
uint32_t vc32_master_end(const uint32_t*, cpu::Guest32Regs*) { vc_master_end(); return 0; }
uint32_t vc32_single_begin(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_single_begin(static_cast<int32_t>(a[0]))); }
uint32_t vc32_single_end(const uint32_t*, cpu::Guest32Regs*) { vc_single_end(); return 0; }
uint32_t vc32_omp_get_num_procs(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_omp_get_num_procs()); }
uint32_t vc32_omp_set_num_threads(const uint32_t* a, cpu::Guest32Regs*) { vc_omp_set_num_threads(static_cast<int32_t>(a[0])); return 0; }
uint32_t vc32_omp_get_max_threads(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_omp_get_max_threads()); }
uint32_t vc32_omp_get_num_threads(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_omp_get_num_threads()); }
uint32_t vc32_omp_get_thread_num(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_omp_get_thread_num()); }
uint32_t vc32_omp_in_parallel(const uint32_t*, cpu::Guest32Regs*) { return static_cast<uint32_t>(vc_omp_in_parallel()); }
uint32_t vc32_omp_get_wtime(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t vc32_omp_get_wtick(const uint32_t*, cpu::Guest32Regs*) { return 0; }

} // namespace

void register_vcomp_apis(Runtime& rt) {
  for (const char* dll : {"vcomp140.dll", "vcomp120.dll", "vcomp110.dll",
                          "vcomp100.dll", "vcomp90.dll", "vcomp.dll"}) {
    rt.register_api_with_32(dll, "_vcomp_fork",                  &vc_fork,                   0, vc32_fork);
    rt.register_api_with_32(dll, "_vcomp_barrier",               &vc_barrier,                0, vc32_barrier);
    rt.register_api_with_32(dll, "_vcomp_set_num_threads",       &vc_set_num_threads,        0, vc32_set_num_threads);
    rt.register_api_with_32(dll, "_vcomp_for_static_init",       &vc_for_static_init,        0, vc32_for_static_init);
    rt.register_api_with_32(dll, "_vcomp_for_static_simple_init",&vc_for_static_simple_init, 0, vc32_for_static_simple_init);
    rt.register_api_with_32(dll, "_vcomp_for_static_end",        &vc_for_static_end,         0, vc32_for_static_end);
    rt.register_api_with_32(dll, "_vcomp_for_dynamic_init",      &vc_for_dynamic_init,       0, vc32_for_dynamic_init);
    rt.register_api_with_32(dll, "_vcomp_for_dynamic_next",      &vc_for_dynamic_next,       0, vc32_for_dynamic_next);
    rt.register_api_with_32(dll, "_vcomp_enter_critsect",        &vc_enter_critsect,         0, vc32_enter_critsect);
    rt.register_api_with_32(dll, "_vcomp_leave_critsect",        &vc_leave_critsect,         0, vc32_leave_critsect);
    rt.register_api_with_32(dll, "_vcomp_flush",                 &vc_flush,                  0, vc32_flush);
    rt.register_api_with_32(dll, "_vcomp_master_begin",          &vc_master_begin,           0, vc32_master_begin);
    rt.register_api_with_32(dll, "_vcomp_master_end",            &vc_master_end,             0, vc32_master_end);
    rt.register_api_with_32(dll, "_vcomp_single_begin",          &vc_single_begin,           0, vc32_single_begin);
    rt.register_api_with_32(dll, "_vcomp_single_end",            &vc_single_end,             0, vc32_single_end);
    rt.register_api_with_32(dll, "omp_get_num_procs",            &vc_omp_get_num_procs,      0, vc32_omp_get_num_procs);
    rt.register_api_with_32(dll, "omp_set_num_threads",          &vc_omp_set_num_threads,    0, vc32_omp_set_num_threads);
    rt.register_api_with_32(dll, "omp_get_max_threads",          &vc_omp_get_max_threads,    0, vc32_omp_get_max_threads);
    rt.register_api_with_32(dll, "omp_get_num_threads",          &vc_omp_get_num_threads,    0, vc32_omp_get_num_threads);
    rt.register_api_with_32(dll, "omp_get_thread_num",           &vc_omp_get_thread_num,     0, vc32_omp_get_thread_num);
    rt.register_api_with_32(dll, "omp_in_parallel",              &vc_omp_in_parallel,        0, vc32_omp_in_parallel);
    rt.register_api_with_32(dll, "omp_get_wtime",                &vc_omp_get_wtime,          0, vc32_omp_get_wtime);
    rt.register_api_with_32(dll, "omp_get_wtick",                &vc_omp_get_wtick,          0, vc32_omp_get_wtick);
  }
}

} // namespace urn::win32
