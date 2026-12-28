#include "common/perf_stats.hpp"
#include "common/log.hpp"
#include "common/mem_debug.hpp"
#include "common/win_clock.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <sched.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <sys/syscall.h>
#include <vector>
#ifdef __ANDROID__
#include <dlfcn.h>
#endif

namespace urn::perf {

static inline int cur_linux_tid() {
  thread_local int t_tid = static_cast<int>(::syscall(SYS_gettid));
  return t_tid;
}

std::atomic<int> g_present_tid{0};

#ifdef __ANDROID__
// Android Dynamic Performance Framework (ADPF, API 31+): tells PowerHAL/EAS our render thread's
// frame budget and actual work duration so the scheduler keeps SDLThread on big/prime cores during
// active animation instead of oscillating on downclocked efficiency cores!
namespace {
struct APerformanceHintManager;
struct APerformanceHintSession;
using FnGetMgr       = APerformanceHintManager* (*)();
using FnCreateSess   = APerformanceHintSession* (*)(APerformanceHintManager*, const int32_t*, size_t, int64_t);
using FnSetThreads   = int (*)(APerformanceHintSession*, const int32_t*, size_t);
using FnReportWork   = int (*)(APerformanceHintSession*, int64_t);
using FnCloseSess    = void (*)(APerformanceHintSession*);

constexpr size_t kMaxAdpfTids = 6;

struct AdpfState {
  bool inited = false;
  FnGetMgr     get_mgr     = nullptr;
  FnCreateSess create_sess = nullptr;
  FnSetThreads set_threads = nullptr;
  FnReportWork report_work = nullptr;
  FnCloseSess  close_sess  = nullptr;
  APerformanceHintManager* mgr  = nullptr;
  APerformanceHintSession* sess = nullptr;
  int32_t bound_tids[kMaxAdpfTids]{};
  size_t  bound_count = 0;
  uint32_t scan_countdown = 0;
  int64_t target_ns = 16666667LL;
};

AdpfState& adpf() {
  static AdpfState s;
  return s;
}

size_t collect_adpf_pipeline_tids(int32_t present_tid, int32_t out_tids[kMaxAdpfTids]) {
  size_t n = 0;
  auto add_tid = [&](int32_t t) {
    if (t <= 0 || n >= kMaxAdpfTids) return;
    for (size_t i = 0; i < n; ++i) if (out_tids[i] == t) return;
    out_tids[n++] = t;
  };
  add_tid(present_tid);

  // Include DXVK command-stream / queue threads and active guest graphics worker threads
  // so Android PowerHAL / EAS boosts ALL frame-critical threads (not only SDLThread!).
  DIR* dir = opendir("/proc/self/task");
  if (!dir) return n;
  while (struct dirent* ent = readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    int32_t tid = std::atoi(ent->d_name);
    if (tid <= 0 || tid == present_tid) continue;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    FILE* f = std::fopen(path, "r");
    if (!f) continue;
    char comm[32]{};
    bool ok = (std::fgets(comm, sizeof(comm), f) != nullptr);
    std::fclose(f);
    if (!ok) continue;
    size_t len = std::strlen(comm);
    while (len > 0 && (comm[len - 1] == '\n' || comm[len - 1] == '\r')) comm[--len] = '\0';
    if (std::strcmp(comm, "dxvk-cs") == 0 ||
        std::strcmp(comm, "dxvk-queue") == 0 ||
        std::strncmp(comm, "UnityGfx", 8) == 0 ||
        std::strncmp(comm, "GfxDevice", 9) == 0 ||
        std::strcmp(comm, "RenderThread") == 0) {
      add_tid(tid);
      if (n >= kMaxAdpfTids) break;
    }
  }
  closedir(dir);
  std::sort(out_tids, out_tids + n);
  return n;
}

void adpf_report_frame(int tid, uint64_t frame_ns, uint64_t actual_work_ns) {
  auto& a = adpf();
  if (!a.inited) {
    a.inited = true;
    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (lib) {
      a.get_mgr     = reinterpret_cast<FnGetMgr>(dlsym(lib, "APerformanceHint_getManager"));
      a.create_sess = reinterpret_cast<FnCreateSess>(dlsym(lib, "APerformanceHint_createSession"));
      a.set_threads = reinterpret_cast<FnSetThreads>(dlsym(lib, "APerformanceHint_setThreads"));
      a.report_work = reinterpret_cast<FnReportWork>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
      a.close_sess  = reinterpret_cast<FnCloseSess>(dlsym(lib, "APerformanceHint_closeSession"));
    }
    const char* env_fps = std::getenv("URN_FPS");
    int fps = (env_fps && *env_fps) ? std::atoi(env_fps) : 60;
    if (fps <= 0) fps = 60;
    a.target_ns = std::clamp<int64_t>(1000000000LL / fps, 4000000LL, 33333333LL);
    if (a.get_mgr) a.mgr = a.get_mgr();
  }
  if (!a.mgr || !a.create_sess || !a.report_work) return;

  // Refresh the pipeline TID list initially and periodically (~every 120 frames) to pick up
  // dxvk-cs / UnityGfxDeviceW threads spawned after the first Present.
  bool need_refresh = (!a.sess) || (a.scan_countdown == 0);
  if (a.scan_countdown > 0) --a.scan_countdown;
  if (need_refresh) {
    a.scan_countdown = 120;
    int32_t tids[kMaxAdpfTids]{};
    size_t cnt = collect_adpf_pipeline_tids(tid, tids);
    bool changed = (cnt != a.bound_count) ||
                   (std::memcmp(tids, a.bound_tids, cnt * sizeof(int32_t)) != 0);
    if (changed && cnt > 0) {
      bool updated = false;
      if (a.sess && a.set_threads) {
        updated = (a.set_threads(a.sess, tids, cnt) == 0);
      }
      if (!updated) {
        if (a.sess && a.close_sess) { a.close_sess(a.sess); a.sess = nullptr; }
        a.sess = a.create_sess(a.mgr, tids, cnt, a.target_ns);
        updated = (a.sess != nullptr);
      }
      if (updated) {
        std::memcpy(a.bound_tids, tids, cnt * sizeof(int32_t));
        a.bound_count = cnt;
        URN_INFO("perf", "[ADPF] PerformanceHintSession active (%zu pipeline tids, target=%.2fms)",
                 cnt, static_cast<double>(a.target_ns) * 1e-6);
      }
    }
  }
  // Report active work on frames up to 250ms (so 10 FPS idle animations don't drop ADPF
  // and demote render threads onto slow efficiency cores right before the player moves!)
  if (a.sess && frame_ns > 0 && frame_ns < 250000000ULL && actual_work_ns > 0) {
    int64_t reported = std::clamp<int64_t>(static_cast<int64_t>(actual_work_ns), 100000LL, 100000000LL);
    a.report_work(a.sess, reported);
  }
}
} // namespace
#endif

std::atomic<bool> g_deep_profile_enabled{false};
std::atomic<bool> g_user_deep_profile{false};

// Separate lightweight counters for the automatic low-FPS / hitch watchdog
std::atomic<uint64_t> g_wd_frames{0};
std::atomic<uint64_t> g_wd_work_ns{0};
std::atomic<uint64_t> g_wd_gpu_ns{0};
std::atomic<uint64_t> g_wd_pace_ns{0};
std::atomic<uint64_t> g_wd_hitch_frame_ns{0};
std::atomic<uint64_t> g_wd_hitch_work_ns{0};
std::atomic<uint64_t> g_wd_hitch_gpu_ns{0};
std::atomic<uint64_t> g_wd_hitch_pace_ns{0};

namespace {

using Clock = std::chrono::steady_clock;

inline uint64_t now_ns() {
  return urn::mono_ns();
}

inline uint64_t thread_cpu_ns() {
  struct timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
  }
  return 0;
}

std::atomic<uint64_t> g_last_hud_sample_ns{0};
std::atomic<uint64_t> g_last_frame_end_ns{0};
std::atomic<uint64_t> g_last_thread_cpu_ns{0};
std::atomic<uint64_t> g_win_frames{0};
std::atomic<uint64_t> g_win_guest_ns{0};
std::atomic<uint64_t> g_win_work_cpu_ns{0};
std::atomic<uint64_t> g_win_gpu_ns{0};
std::atomic<uint64_t> g_win_pace_ns{0};
std::atomic<uint64_t> g_win_max_frame_ns{0};

std::atomic<uint64_t> g_total_draws{0};
std::atomic<uint64_t> g_total_shaders{0};
std::atomic<uint64_t> g_total_syscalls{0};
std::atomic<uint64_t> g_total_io_bytes{0};

std::mutex g_stage_mtx;
std::string g_staging_name;
std::string g_profile_out_path;

// Lock-free per-frame timeline ring buffer (last 64 frames) for spotting wait/VSync/DVFS oscillation
constexpr size_t kFrameRingSize = 64;
struct FrameSample {
  uint64_t seq      = 0;
  uint64_t frame_ns = 0;
  uint64_t work_ns  = 0;
  uint64_t wait_ns  = 0;
  uint64_t gpu_ns   = 0;
  uint64_t pace_ns  = 0;
  int      cpu_id   = -1;
};
FrameSample           g_frame_ring[kFrameRingSize]{};
std::atomic<uint64_t> g_frame_ring_seq{0};

std::string format_recent_frames_strip(size_t max_frames = 16) {
  uint64_t cur = g_frame_ring_seq.load(std::memory_order_acquire);
  if (cur == 0) return {};
  size_t n = std::min<size_t>(max_frames, static_cast<size_t>(std::min<uint64_t>(cur, kFrameRingSize)));
  uint64_t start = cur - n;
  std::string out = "\nFrames(ms total=work+wait+gpu+pace@cpu):";
  char buf[96];
  for (uint64_t s = start; s < cur; ++s) {
    if (((s - start) % 4) == 0) out += "\n  ";
    const auto& f = g_frame_ring[s & (kFrameRingSize - 1)];
    std::snprintf(buf, sizeof(buf), "[%4.1f=w%.1f+wt%.1f+g%.1f+p%.1f@c%d] ",
                  static_cast<double>(f.frame_ns) * 1e-6,
                  static_cast<double>(f.work_ns)  * 1e-6,
                  static_cast<double>(f.wait_ns)  * 1e-6,
                  static_cast<double>(f.gpu_ns)   * 1e-6,
                  static_cast<double>(f.pace_ns)  * 1e-6,
                  f.cpu_id);
    out += buf;
  }
  return out;
}

// Lock-free per-API profiling slots (0..8191 = 32-bit WoW32 thunks, 8192..24575 = 64-bit host/COM thunks)
constexpr size_t   kMaxApiSlots     = 24576;
constexpr uint32_t kDynApiSlotBase  = 8192;

struct ApiPerfSlot {
  char label[48]{};
  bool excluded_cb = false;
  bool is_wait     = false;
  std::atomic<bool>     registered{false};
  std::atomic<uint64_t> win_calls{0};
  std::atomic<uint64_t> win_ns{0};
  std::atomic<uint64_t> main_win_calls{0};
  std::atomic<uint64_t> main_win_ns{0};
  std::atomic<uint64_t> main_max_ns{0};
  std::atomic<uint64_t> tot_calls{0};
  std::atomic<uint64_t> tot_ns{0};
  std::atomic<uint64_t> max_ns{0};
};

ApiPerfSlot           g_api_slots[kMaxApiSlots];
std::atomic<uint32_t> g_api_high_water{0};
std::atomic<uint32_t> g_dyn_api_next{kDynApiSlotBase};
std::atomic<uint64_t> g_win_api_ns_sum{0};

void atomic_add_relaxed(std::atomic<uint64_t>& a, uint64_t v) {
  a.fetch_add(v, std::memory_order_relaxed);
}

void read_proc_cpu_and_mem(uint64_t* out_utime, uint64_t* out_stime, int* out_threads, uint64_t* out_rss_mb) {
  *out_utime = 0;
  *out_stime = 0;
  *out_threads = 1;
  *out_rss_mb = 0;

  std::ifstream st("/proc/self/stat");
  std::string line;
  if (std::getline(st, line)) {
    auto rparen = line.rfind(')');
    if (rparen != std::string::npos && rparen + 2 < line.size()) {
      const char* p = line.c_str() + rparen + 2;
      unsigned long utime = 0, stime = 0, vsize = 0;
      long num_threads = 1, rss_pages = 0;
      char state = 'R';
      long dummy = 0;
      unsigned long udummy = 0;
      if (std::sscanf(p, "%c %ld %ld %ld %ld %ld %lu %lu %lu %lu %lu %lu %lu %ld %ld %ld %ld %ld %ld %lu %lu %ld",
                      &state, &dummy, &dummy, &dummy, &dummy, &dummy, &udummy,
                      &udummy, &udummy, &udummy, &udummy, &utime, &stime,
                      &dummy, &dummy, &dummy, &dummy, &num_threads, &dummy, &udummy, &vsize, &rss_pages) >= 22) {
        *out_utime = static_cast<uint64_t>(utime);
        *out_stime = static_cast<uint64_t>(stime);
        *out_threads = static_cast<int>(num_threads);
        const long page_sz = sysconf(_SC_PAGESIZE);
        if (rss_pages > 0 && page_sz > 0) {
          *out_rss_mb = (static_cast<uint64_t>(rss_pages) * static_cast<uint64_t>(page_sz)) >> 20;
        }
      }
    }
  }
}

struct ThreadCpuSample {
  int tid = 0;
  std::string comm;
  std::string wchan;
  double pct = 0.0;
  double usr_pct = 0.0;
  double sys_pct = 0.0;
};

struct ThreadTicks {
  uint64_t ut = 0;
  uint64_t st = 0;
};

std::vector<ThreadCpuSample> sample_top_threads(double dt_s, uint64_t* out_vol_csw = nullptr, uint64_t* out_inv_csw = nullptr) {
  static std::unordered_map<int, ThreadTicks> s_prev_ticks;
  static std::unordered_map<int, std::pair<uint64_t, uint64_t>> s_prev_csw;
  long clk_tck = sysconf(_SC_CLK_TCK);
  if (clk_tck <= 0) clk_tck = 100;

  std::unordered_map<int, ThreadTicks> cur_ticks;
  std::unordered_map<int, std::pair<uint64_t, uint64_t>> cur_csw;
  std::vector<ThreadCpuSample> out;
  uint64_t d_vol_total = 0, d_inv_total = 0;
  DIR* dir = ::opendir("/proc/self/task");
  if (!dir) return out;
  while (dirent* ent = ::readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    int tid = std::atoi(ent->d_name);
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    std::ifstream f(path);
    std::string line;
    if (!std::getline(f, line)) continue;
    auto lp = line.find('(');
    auto rp = line.rfind(')');
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp || rp + 2 >= line.size()) continue;
    std::string comm = line.substr(lp + 1, rp - lp - 1);
    const char* p = line.c_str() + rp + 2;
    char state = 'R';
    long d = 0;
    unsigned long ud = 0, ut = 0, st = 0;
    if (std::sscanf(p, "%c %ld %ld %ld %ld %ld %lu %lu %lu %lu %lu %lu %lu",
                    &state, &d, &d, &d, &d, &d, &ud, &ud, &ud, &ud, &ud, &ut, &st) >= 13) {
      cur_ticks[tid] = ThreadTicks{static_cast<uint64_t>(ut), static_cast<uint64_t>(st)};
      if (auto it = s_prev_ticks.find(tid); it != s_prev_ticks.end() && ut >= it->second.ut && st >= it->second.st) {
        double up = (static_cast<double>(ut - it->second.ut) / static_cast<double>(clk_tck) / dt_s) * 100.0;
        double sp = (static_cast<double>(st - it->second.st) / static_cast<double>(clk_tck) / dt_s) * 100.0;
        double pct = up + sp;
        if (pct >= 1.0) {
          std::string wchan;
          std::snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", tid);
          std::ifstream wf(path);
          if (std::getline(wf, wchan)) {
            while (!wchan.empty() && (wchan.back() == '\n' || wchan.back() == '\r' || wchan.back() == ' ')) {
              wchan.pop_back();
            }
            if (wchan == "0") wchan.clear();
          }
          out.push_back(ThreadCpuSample{tid, std::move(comm), std::move(wchan), pct, up, sp});
        }
      }
    }
    if (out_vol_csw || out_inv_csw) {
      std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
      std::ifstream sf(path);
      std::string sline;
      uint64_t vc = 0, ic = 0;
      int got = 0;
      while (got < 2 && std::getline(sf, sline)) {
        if (sline.rfind("voluntary_ctxt_switches:", 0) == 0) {
          vc = std::strtoull(sline.c_str() + 24, nullptr, 10); ++got;
        } else if (sline.rfind("nonvoluntary_ctxt_switches:", 0) == 0) {
          ic = std::strtoull(sline.c_str() + 27, nullptr, 10); ++got;
        }
      }
      cur_csw[tid] = {vc, ic};
      if (auto it = s_prev_csw.find(tid); it != s_prev_csw.end()) {
        if (vc >= it->second.first)  d_vol_total += (vc - it->second.first);
        if (ic >= it->second.second) d_inv_total += (ic - it->second.second);
      }
    }
  }
  ::closedir(dir);
  s_prev_ticks.swap(cur_ticks);
  if (out_vol_csw || out_inv_csw) {
    s_prev_csw.swap(cur_csw);
    if (out_vol_csw) *out_vol_csw = d_vol_total;
    if (out_inv_csw) *out_inv_csw = d_inv_total;
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.pct > b.pct; });
  return out;
}

} // namespace

void set_deep_profile(bool enabled) {
  g_user_deep_profile.store(enabled, std::memory_order_relaxed);
  g_deep_profile_enabled.store(enabled, std::memory_order_relaxed);
  if (enabled) {
    uint32_t hw = g_api_high_water.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < hw; ++i) {
      g_api_slots[i].win_calls.store(0, std::memory_order_relaxed);
      g_api_slots[i].win_ns.store(0, std::memory_order_relaxed);
    }
    g_win_api_ns_sum.store(0, std::memory_order_relaxed);
  }
}

void set_profile_output_path(const std::string& path) {
  std::lock_guard<std::mutex> lk(g_stage_mtx);
  g_profile_out_path = path;
}

void register_api_slot(uint32_t slot_id, const char* dll, const char* func) {
  if (slot_id >= kMaxApiSlots || !func) return;
  auto& s = g_api_slots[slot_id];
  if (s.registered.load(std::memory_order_relaxed)) return;
  std::string_view fn(func);
  s.is_wait =
      fn.starts_with("WaitFor") || fn.starts_with("MsgWait") || fn == "WaitOnAddress" ||
      fn.starts_with("Sleep") || fn == "WaitMessage" || fn == "GetMessageW" || fn == "GetMessageA" ||
      fn == "SwitchToThread" || fn.starts_with("NtWait") || fn.starts_with("ZwWait") ||
      fn.starts_with("NtDelay") || fn == "AcquireSRWLockExclusive" || fn == "AcquireSRWLockShared" ||
      fn == "EnterCriticalSection" || fn == "RtlEnterCriticalSection" ||
      fn == "SleepConditionVariableSRW" || fn == "SleepConditionVariableCS";
  s.excluded_cb =
      fn == "DispatchMessageW" || fn == "DispatchMessageA" ||
      fn == "SendMessageW" || fn == "SendMessageA" || fn == "SendMessageTimeoutW" ||
      fn == "SendMessageTimeoutA" || fn.starts_with("CallWindowProc") ||
      fn.starts_with("DialogBox") || fn == "InitOnceExecuteOnce" ||
      fn.find("::Present") != std::string_view::npos ||
      fn == "__dxgisc_m8" || fn == "__dxgisc_m22" || fn == "__d3d9_dev_m17" || fn == "__dx11gsc_m8";
  // Compact label: strip ".dll" suffix for readable HUD output (e.g. "k32!HeapAlloc", "d2d1!__d2d_m25")
  std::string d = dll ? dll : "";
  if (d.size() > 4 && d.ends_with(".dll")) d.resize(d.size() - 4);
  if (d == "kernel32") d = "k32";
  else if (d == "user32") d = "u32";
  else if (d == "gdi32") d = "gdi";
  else if (d == "advapi32") d = "adv";
  std::snprintf(s.label, sizeof(s.label), "%s!%s", d.c_str(), func);
  s.registered.store(true, std::memory_order_release);
  uint32_t hw = g_api_high_water.load(std::memory_order_relaxed);
  while (slot_id + 1 > hw && !g_api_high_water.compare_exchange_weak(hw, slot_id + 1, std::memory_order_release)) {}
}

uint32_t alloc_api_slot(const char* dll, const char* func) {
  if (!func || !*func) return 0xFFFFFFFFu;
  uint32_t slot = g_dyn_api_next.fetch_add(1, std::memory_order_relaxed);
  if (slot >= kMaxApiSlots) return 0xFFFFFFFFu;
  register_api_slot(slot, dll, func);
  return slot;
}

uint64_t api_enter_ns() { return now_ns(); }

void api_leave(uint32_t slot_id, uint64_t t0_ns) {
  if (slot_id >= kMaxApiSlots) return;
  auto& s = g_api_slots[slot_id];
  if (s.excluded_cb) return;
  uint64_t dt = now_ns() - t0_ns;
  s.win_calls.fetch_add(1, std::memory_order_relaxed);
  s.win_ns.fetch_add(dt, std::memory_order_relaxed);
  s.tot_calls.fetch_add(1, std::memory_order_relaxed);
  s.tot_ns.fetch_add(dt, std::memory_order_relaxed);
  if (!s.is_wait) {
    g_win_api_ns_sum.fetch_add(dt, std::memory_order_relaxed);
  } else if (cur_linux_tid() == g_present_tid.load(std::memory_order_relaxed)) {
    s.main_win_calls.fetch_add(1, std::memory_order_relaxed);
    s.main_win_ns.fetch_add(dt, std::memory_order_relaxed);
    uint64_t pm = s.main_max_ns.load(std::memory_order_relaxed);
    while (dt > pm && !s.main_max_ns.compare_exchange_weak(pm, dt, std::memory_order_relaxed)) {}
  }
  uint64_t prev_max = s.max_ns.load(std::memory_order_relaxed);
  while (dt > prev_max && !s.max_ns.compare_exchange_weak(prev_max, dt, std::memory_order_relaxed)) {}
}

uint64_t on_present_begin() {
  int tid = cur_linux_tid();
  if (g_present_tid.load(std::memory_order_relaxed) != tid) {
    g_present_tid.store(tid, std::memory_order_relaxed);
  }
  return now_ns();
}

void on_present_end(uint64_t t_enter_ns,
                    uint64_t t_after_gpu_ns,
                    uint64_t t_after_pace_ns,
                    uint64_t total_draws,
                    uint64_t total_shaders) {
  uint64_t prev_end = g_last_frame_end_ns.exchange(t_after_pace_ns, std::memory_order_relaxed);
  uint64_t guest_ns = (prev_end != 0 && t_enter_ns > prev_end) ? (t_enter_ns - prev_end) : 0;
  uint64_t gpu_ns   = (t_after_gpu_ns > t_enter_ns) ? (t_after_gpu_ns - t_enter_ns) : 0;
  uint64_t pace_ns  = (t_after_pace_ns > t_after_gpu_ns) ? (t_after_pace_ns - t_after_gpu_ns) : 0;
  uint64_t frame_ns = (prev_end != 0 && t_after_pace_ns > prev_end) ? (t_after_pace_ns - prev_end) : (guest_ns + gpu_ns + pace_ns);

  uint64_t cur_tcpu  = thread_cpu_ns();
  uint64_t prev_tcpu = g_last_thread_cpu_ns.exchange(cur_tcpu, std::memory_order_relaxed);
  uint64_t work_ns   = (prev_tcpu != 0 && cur_tcpu > prev_tcpu) ? (cur_tcpu - prev_tcpu) : guest_ns;
  uint64_t guest_wait_ns = (guest_ns > work_ns) ? (guest_ns - work_ns) : 0;

  if (prev_end != 0) {
    uint64_t seq = g_frame_ring_seq.fetch_add(1, std::memory_order_relaxed);
    auto& slot = g_frame_ring[seq & (kFrameRingSize - 1)];
    slot.seq      = seq + 1;
    slot.frame_ns = frame_ns;
    slot.work_ns  = work_ns;
    slot.wait_ns  = guest_wait_ns;
    slot.gpu_ns   = gpu_ns;
    slot.pace_ns  = pace_ns;
    slot.cpu_id   = sched_getcpu();
#ifdef __ANDROID__
    adpf_report_frame(cur_linux_tid(), frame_ns, work_ns + gpu_ns);
#endif
  }

  atomic_add_relaxed(g_win_frames, 1);
  atomic_add_relaxed(g_win_guest_ns, guest_ns);
  atomic_add_relaxed(g_win_work_cpu_ns, work_ns);
  atomic_add_relaxed(g_win_gpu_ns, gpu_ns);
  atomic_add_relaxed(g_win_pace_ns, pace_ns);

  uint64_t cur_max = g_win_max_frame_ns.load(std::memory_order_relaxed);
  while (frame_ns > cur_max &&
         !g_win_max_frame_ns.compare_exchange_weak(cur_max, frame_ns, std::memory_order_relaxed)) {
  }

  // Feed automatic hitch / low-FPS watchdog (only count real active stalls where work+gpu > 25ms,
  // ignoring normal VN cursor-blink / event-idle pauses where the thread simply slept!).
  atomic_add_relaxed(g_wd_frames, 1);
  atomic_add_relaxed(g_wd_work_ns, work_ns);
  atomic_add_relaxed(g_wd_gpu_ns, gpu_ns);
  atomic_add_relaxed(g_wd_pace_ns, pace_ns);
  if (prev_end != 0 && frame_ns > 45000000ULL && frame_ns < 2000000000ULL &&
      (work_ns + gpu_ns) > 25000000ULL) {
    uint64_t prev_h = g_wd_hitch_frame_ns.load(std::memory_order_relaxed);
    if (frame_ns > prev_h) {
      g_wd_hitch_frame_ns.store(frame_ns, std::memory_order_relaxed);
      g_wd_hitch_work_ns.store(work_ns, std::memory_order_relaxed);
      g_wd_hitch_gpu_ns.store(gpu_ns, std::memory_order_relaxed);
      g_wd_hitch_pace_ns.store(pace_ns, std::memory_order_relaxed);
    }
  }

  if (total_draws > 0) g_total_draws.store(total_draws, std::memory_order_relaxed);
  if (total_shaders > 0) g_total_shaders.store(total_shaders, std::memory_order_relaxed);
}

void record_syscall() {
  static thread_local uint32_t t_batch = 0;
  if (++t_batch >= 256u) {
    g_total_syscalls.fetch_add(t_batch, std::memory_order_relaxed);
    t_batch = 0;
  }
}

void record_io_bytes(size_t bytes) {
  if (bytes > 0) g_total_io_bytes.fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);
}

void set_staging_asset(const char* filename) {
  std::lock_guard<std::mutex> lk(g_stage_mtx);
  g_staging_name = filename ? filename : "";
}

void dump_profile_report() {
  std::string out_path;
  {
    std::lock_guard<std::mutex> lk(g_stage_mtx);
    out_path = g_profile_out_path;
  }
  if (out_path.empty()) return;

  struct Row { const char* label; uint64_t calls; uint64_t ns; uint64_t max_ns; };
  std::vector<Row> rows;
  uint64_t grand_ns = 0, grand_calls = 0;
  uint32_t hw = std::min<uint32_t>(g_api_high_water.load(std::memory_order_acquire), kMaxApiSlots);
  for (uint32_t i = 0; i < hw; ++i) {
    uint64_t c = g_api_slots[i].tot_calls.load(std::memory_order_relaxed);
    if (c == 0) continue;
    uint64_t ns = g_api_slots[i].tot_ns.load(std::memory_order_relaxed);
    uint64_t mx = g_api_slots[i].max_ns.load(std::memory_order_relaxed);
    rows.push_back(Row{g_api_slots[i].label, c, ns, mx});
    grand_ns += ns;
    grand_calls += c;
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ns > b.ns; });

  std::FILE* f = std::fopen(out_path.c_str(), "w");
  if (!f) return;
  std::fprintf(f, "=== Urn Deep CPU & API Profile Report ===\n");
  std::fprintf(f, "Total Profiled API Calls : %llu\n", static_cast<unsigned long long>(grand_calls));
  std::fprintf(f, "Total Host API Time      : %.2f ms\n\n", static_cast<double>(grand_ns) * 1e-6);
  std::fprintf(f, "%-36s %11s %10s %9s %9s %6s\n", "API", "Calls", "Total(ms)", "Avg(ns)", "Max(us)", "Share");
  std::fprintf(f, "--------------------------------------------------------------------------------------\n");
  size_t lim = std::min<size_t>(rows.size(), 40);
  for (size_t i = 0; i < lim; ++i) {
    const auto& r = rows[i];
    double tot_ms = static_cast<double>(r.ns) * 1e-6;
    double avg_ns = r.calls ? static_cast<double>(r.ns) / static_cast<double>(r.calls) : 0.0;
    double max_us = static_cast<double>(r.max_ns) * 1e-3;
    double pct    = grand_ns ? (100.0 * static_cast<double>(r.ns) / static_cast<double>(grand_ns)) : 0.0;
    std::fprintf(f, "%-36s %11llu %10.2f %9.0f %9.1f %5.1f%%\n",
                 r.label, static_cast<unsigned long long>(r.calls), tot_ms, avg_ns, max_us, pct);
  }
  std::fclose(f);
}

std::string sample_hud_text(float battery_temp_c) {
  static std::mutex s_sample_mtx;
  std::lock_guard<std::mutex> lk(s_sample_mtx);

  static uint64_t s_prev_wall_ns = 0;
  static uint64_t s_prev_draws = 0;
  static uint64_t s_prev_shaders = 0;
  static uint64_t s_prev_syscalls = 0;
  static uint64_t s_prev_io_bytes = 0;
  static uint32_t s_dump_tick = 0;

  uint64_t cur_wall_ns = now_ns();
  g_last_hud_sample_ns.store(cur_wall_ns, std::memory_order_relaxed);
  double dt_s = (s_prev_wall_ns != 0 && cur_wall_ns > s_prev_wall_ns)
      ? static_cast<double>(cur_wall_ns - s_prev_wall_ns) * 1e-9
      : 0.5;
  if (dt_s < 0.05) dt_s = 0.05;
  s_prev_wall_ns = cur_wall_ns;

  uint64_t frames   = g_win_frames.exchange(0, std::memory_order_relaxed);
  uint64_t guest_ns = g_win_guest_ns.exchange(0, std::memory_order_relaxed);
  uint64_t work_ns  = g_win_work_cpu_ns.exchange(0, std::memory_order_relaxed);
  uint64_t gpu_ns   = g_win_gpu_ns.exchange(0, std::memory_order_relaxed);
  uint64_t pace_ns  = g_win_pace_ns.exchange(0, std::memory_order_relaxed);
  uint64_t max_ns   = g_win_max_frame_ns.exchange(0, std::memory_order_relaxed);

  uint64_t cur_draws    = g_total_draws.load(std::memory_order_relaxed);
  uint64_t cur_shaders  = g_total_shaders.load(std::memory_order_relaxed);
  uint64_t cur_syscalls = g_total_syscalls.load(std::memory_order_relaxed);
  uint64_t cur_io       = g_total_io_bytes.load(std::memory_order_relaxed);

  uint64_t d_draws    = (cur_draws >= s_prev_draws) ? (cur_draws - s_prev_draws) : 0;
  uint64_t d_shaders  = (cur_shaders >= s_prev_shaders) ? (cur_shaders - s_prev_shaders) : 0;
  uint64_t d_syscalls = (cur_syscalls >= s_prev_syscalls) ? (cur_syscalls - s_prev_syscalls) : 0;
  uint64_t d_io       = (cur_io >= s_prev_io_bytes) ? (cur_io - s_prev_io_bytes) : 0;
  s_prev_draws    = cur_draws;
  s_prev_shaders  = cur_shaders;
  s_prev_syscalls = cur_syscalls;
  s_prev_io_bytes = cur_io;

  static uint64_t s_prev_utime = 0, s_prev_stime = 0;
  uint64_t cur_utime = 0, cur_stime = 0, rss_mb = 0;
  int threads = 1;
  read_proc_cpu_and_mem(&cur_utime, &cur_stime, &threads, &rss_mb);
  long clk_tck = sysconf(_SC_CLK_TCK);
  if (clk_tck <= 0) clk_tck = 100;
  long ncores = sysconf(_SC_NPROCESSORS_ONLN);
  if (ncores <= 0) ncores = 1;
  double usr_pct = 0.0, sys_pct = 0.0, cpu_pct = 0.0;
  if ((s_prev_utime != 0 || s_prev_stime != 0) && cur_utime >= s_prev_utime && cur_stime >= s_prev_stime) {
    usr_pct = (static_cast<double>(cur_utime - s_prev_utime) / static_cast<double>(clk_tck) / dt_s) * 100.0;
    sys_pct = (static_cast<double>(cur_stime - s_prev_stime) / static_cast<double>(clk_tck) / dt_s) * 100.0;
    cpu_pct = usr_pct + sys_pct;
  }
  s_prev_utime = cur_utime;
  s_prev_stime = cur_stime;
  double soc_pct = cpu_pct / static_cast<double>(ncores);

  double fps = static_cast<double>(frames) / dt_s;
  double inv_f = (frames > 0) ? (1.0 / static_cast<double>(frames)) : 0.0;
  double guest_wall_ms = static_cast<double>(guest_ns) * 1e-6 * inv_f;
  double work_ms  = static_cast<double>(work_ns) * 1e-6 * inv_f;
  double gpu_ms   = static_cast<double>(gpu_ns) * 1e-6 * inv_f;
  double pace_ms  = static_cast<double>(pace_ns) * 1e-6 * inv_f;
  double wait_ms  = std::max(0.0, guest_wall_ms - work_ms) + pace_ms;
  double avg_ms   = (frames > 0) ? (guest_wall_ms + gpu_ms + pace_ms) : (dt_s * 1000.0);
  double max_ms   = static_cast<double>(max_ns) * 1e-6;
  uint64_t draws_pf = (frames > 0) ? (d_draws / frames) : 0;
  double api_ks   = (static_cast<double>(d_syscalls) / dt_s) * 1e-3;
  double io_mbs   = (static_cast<double>(d_io) / (1024.0 * 1024.0)) / dt_s;

  const char* tag = "PACED";
  if (frames == 0) {
    tag = (io_mbs > 5.0) ? "LOADING IO" : (cpu_pct < 50.0 ? "EVENT IDLE" : "BUSY / INIT");
  } else if (d_shaders > 0 && max_ms > 28.0) {
    tag = "SHADER COMPILE";
  } else if (io_mbs > 25.0 && max_ms > 28.0) {
    tag = "ASSET IO";
  } else if (fps < 56.0) {
    if (wait_ms > avg_ms * 0.50 || (cpu_pct < 65.0 && work_ms < 12.0 && gpu_ms < 12.0)) {
      tag = "EVENT IDLE";
    } else if (work_ms >= gpu_ms) {
      tag = "CPU / FEX BOUND";
    } else {
      tag = "GPU / VSYNC BOUND";
    }
  }

  char temp_str[24] = "";
  if (battery_temp_c > 0.0f) {
    std::snprintf(temp_str, sizeof(temp_str), " · %.1f°C", static_cast<double>(battery_temp_c));
  }

  char line1[160];
  if (frames == 0) {
    std::snprintf(line1, sizeof(line1), " 0.0 FPS · idle (0 frames) [%s]", tag);
  } else {
    std::snprintf(line1, sizeof(line1), "%4.1f FPS · %4.1fms (max %4.1fms) [%s]",
                  fps, avg_ms, max_ms, tag);
  }

  std::string out;
  char buf[512];
  std::snprintf(
      buf, sizeof(buf),
      "%s\n"
      "CPU %2.0f%% (%.1f/%ldc · u%.0f%% s%.0f%%) · %d thr%s · RAM %llu MB\n"
      "Frame: Work %.1fms | GPU %.1fms | Wait %.1fms\n"
      "GPU: %llu draw/f · +%llu shd | API: %.1fk/s",
      line1,
      soc_pct, cpu_pct * 0.01, ncores, usr_pct, sys_pct, threads, temp_str, static_cast<unsigned long long>(rss_mb),
      work_ms, gpu_ms, wait_ms,
      static_cast<unsigned long long>(draws_pf),
      static_cast<unsigned long long>(d_shaders),
      api_ks);
  out = buf;

  if (io_mbs >= 0.2) {
    std::snprintf(buf, sizeof(buf), "\nIO: %.1f MB/s", io_mbs);
    out += buf;
  }

  if (is_deep_profile_enabled()) {
    uint64_t win_api_ns = g_win_api_ns_sum.exchange(0, std::memory_order_relaxed);
    double api_ms_pf = (frames > 0) ? (static_cast<double>(win_api_ns) * 1e-6 * inv_f) : 0.0;
    double jit_ms_pf = std::max(0.0, work_ms - api_ms_pf);
    double api_ms_ps = (static_cast<double>(win_api_ns) * 1e-6) / dt_s;
    if (frames > 0) {
      std::snprintf(buf, sizeof(buf), "\nDeep: JIT %.1fms | HostAPI %.1fms (%.0fms/s)",
                    jit_ms_pf, api_ms_pf, api_ms_ps);
    } else {
      std::snprintf(buf, sizeof(buf), "\nDeep: HostAPI %.0fms/s", api_ms_ps);
    }
    out += buf;

    struct HotRow { const char* label; uint64_t calls; uint64_t ns; uint64_t max_ns; };
    std::vector<HotRow> hot, main_waits, all_waits;
    uint32_t hw = std::min<uint32_t>(g_api_high_water.load(std::memory_order_acquire), kMaxApiSlots);
    for (uint32_t i = 0; i < hw; ++i) {
      uint64_t c = g_api_slots[i].win_calls.exchange(0, std::memory_order_relaxed);
      uint64_t n = g_api_slots[i].win_ns.exchange(0, std::memory_order_relaxed);
      uint64_t mc = g_api_slots[i].main_win_calls.exchange(0, std::memory_order_relaxed);
      uint64_t mn = g_api_slots[i].main_win_ns.exchange(0, std::memory_order_relaxed);
      uint64_t mmx = g_api_slots[i].main_max_ns.exchange(0, std::memory_order_relaxed);
      if (mc > 0) main_waits.push_back(HotRow{g_api_slots[i].label, mc, mn, mmx});
      if (c > 0) {
        uint64_t mx = g_api_slots[i].max_ns.load(std::memory_order_relaxed);
        if (g_api_slots[i].is_wait) all_waits.push_back(HotRow{g_api_slots[i].label, c, n, mx});
        else                        hot.push_back(HotRow{g_api_slots[i].label, c, n, mx});
      }
    }
    std::sort(hot.begin(), hot.end(), [](const HotRow& a, const HotRow& b) { return a.ns > b.ns; });
    size_t top_n = std::min<size_t>(hot.size(), 6);
    for (size_t i = 0; i < top_n; ++i) {
      double ms = static_cast<double>(hot[i].ns) * 1e-6;
      double avg_ns = static_cast<double>(hot[i].ns) / static_cast<double>(hot[i].calls);
      double cps_k = (static_cast<double>(hot[i].calls) / dt_s) * 1e-3;
      std::snprintf(buf, sizeof(buf), "\n  %-22.22s %5.1fk/s %5.1fms (%4.0fns)",
                    hot[i].label, cps_k, ms, avg_ns);
      out += buf;
    }
    if (!main_waits.empty()) {
      std::sort(main_waits.begin(), main_waits.end(), [](const HotRow& a, const HotRow& b) { return a.ns > b.ns; });
      out += "\nMainWaits:";
      size_t wn = std::min<size_t>(main_waits.size(), 5);
      for (size_t i = 0; i < wn; ++i) {
        double ms = static_cast<double>(main_waits[i].ns) * 1e-6;
        double avg_us = static_cast<double>(main_waits[i].ns) / (static_cast<double>(main_waits[i].calls) * 1000.0);
        double max_ms = static_cast<double>(main_waits[i].max_ns) * 1e-6;
        std::snprintf(buf, sizeof(buf), "\n  MW#%-1zu %-20.20s %5llu %6.1fms (avg %.0fus max %.1fms)",
                      i + 1, main_waits[i].label,
                      static_cast<unsigned long long>(main_waits[i].calls), ms, avg_us, max_ms);
        out += buf;
      }
    } else if (!all_waits.empty()) {
      std::sort(all_waits.begin(), all_waits.end(), [](const HotRow& a, const HotRow& b) { return a.ns > b.ns; });
      out += "\nWaits:";
      size_t wn = std::min<size_t>(all_waits.size(), 4);
      for (size_t i = 0; i < wn; ++i) {
        double ms = static_cast<double>(all_waits[i].ns) * 1e-6;
        double avg_us = static_cast<double>(all_waits[i].ns) / (static_cast<double>(all_waits[i].calls) * 1000.0);
        double max_ms = static_cast<double>(all_waits[i].max_ns) * 1e-6;
        std::snprintf(buf, sizeof(buf), "\n  W#%-1zu %-20.20s %5llu %6.1fms (avg %.0fus max %.1fms)",
                      i + 1, all_waits[i].label,
                      static_cast<unsigned long long>(all_waits[i].calls), ms, avg_us, max_ms);
        out += buf;
      }
    }

    uint64_t vol_csw = 0, inv_csw = 0;
    auto top_thr = sample_top_threads(dt_s, &vol_csw, &inv_csw);
    if (!top_thr.empty()) {
      double vol_ks = (static_cast<double>(vol_csw) / dt_s) * 1e-3;
      double inv_ks = (static_cast<double>(inv_csw) / dt_s) * 1e-3;
      std::snprintf(buf, sizeof(buf), "\nCSW: %.1fk/s (vol %.1fk inv %.1fk)", vol_ks + inv_ks, vol_ks, inv_ks);
      out += buf;
      out += "\nThr:";
      size_t show_n = std::min<size_t>(top_thr.size(), 6);
      for (size_t i = 0; i < show_n; ++i) {
        if (i == 3) out += "\n    ";
        if (!top_thr[i].wchan.empty()) {
          std::snprintf(buf, sizeof(buf), " [%s %.0f%%(u%.0f/s%.0f)@%s]",
                        top_thr[i].comm.c_str(), top_thr[i].pct, top_thr[i].usr_pct, top_thr[i].sys_pct,
                        top_thr[i].wchan.c_str());
        } else {
          std::snprintf(buf, sizeof(buf), " [%s %.0f%%(u%.0f/s%.0f)]",
                        top_thr[i].comm.c_str(), top_thr[i].pct, top_thr[i].usr_pct, top_thr[i].sys_pct);
        }
        out += buf;
      }
      double rest_pct = 0.0;
      for (size_t i = show_n; i < top_thr.size(); ++i) rest_pct += top_thr[i].pct;
      if (rest_pct >= 2.0) {
        std::snprintf(buf, sizeof(buf), " [+rest %.0f%%]", rest_pct);
        out += buf;
      }
    }

    out += format_recent_frames_strip(16);

    if ((++s_dump_tick % 8) == 0) {
      dump_profile_report();
    }
  }

  if (memdbg::enabled()) {
    std::string mline = memdbg::sample_hud_summary();
    if (!mline.empty()) {
      out += "\n";
      out += mline;
    }
  }

  return out;
}

void start_cli_profile_reporter() {
  static std::atomic<bool> started{false};
  if (started.exchange(true)) return;
  std::atexit([]() { dump_profile_report(); });
  std::thread([]() {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if (!is_deep_profile_enabled()) continue;
      std::string txt = sample_hud_text(-1.0f);
      log::write_block(log::Level::Info, "prof", txt, /*also_file=*/false);
    }
  }).detach();
}

void start_auto_hitch_watchdog() {
  static std::atomic<bool> started{false};
  if (started.exchange(true)) return;
  std::thread([]() {
    int burst_rem = 0;
    int cooldown  = 0;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      uint64_t frames   = g_wd_frames.exchange(0, std::memory_order_relaxed);
      uint64_t work_ns  = g_wd_work_ns.exchange(0, std::memory_order_relaxed);
      uint64_t gpu_ns   = g_wd_gpu_ns.exchange(0, std::memory_order_relaxed);
      uint64_t pace_ns  = g_wd_pace_ns.exchange(0, std::memory_order_relaxed);
      uint64_t hitch_ns = g_wd_hitch_frame_ns.exchange(0, std::memory_order_relaxed);
      uint64_t h_work   = g_wd_hitch_work_ns.exchange(0, std::memory_order_relaxed);
      uint64_t h_gpu    = g_wd_hitch_gpu_ns.exchange(0, std::memory_order_relaxed);
      uint64_t h_pace   = g_wd_hitch_pace_ns.exchange(0, std::memory_order_relaxed);

      double inv_f   = (frames > 0) ? (1.0 / static_cast<double>(frames)) : 0.0;
      double work_ms = static_cast<double>(work_ns) * 1e-6 * inv_f;
      double gpu_ms  = static_cast<double>(gpu_ns)  * 1e-6 * inv_f;
      double pace_ms = static_cast<double>(pace_ns) * 1e-6 * inv_f;

      // Active low-FPS (exclude idle VN screens where work<10ms & gpu<10ms & no hitch)
      bool low_fps = (frames >= 3 && frames < 48) && (work_ms >= 10.0 || gpu_ms >= 10.0);
      bool hitched = (hitch_ns > 0);

      if ((hitched || low_fps) && burst_rem == 0 && cooldown == 0) {
        char hdr[256];
        std::snprintf(
            hdr, sizeof(hdr),
            "[AUTO-HITCH] fps=%llu avg(work=%.1fms gpu=%.1fms pace=%.1fms) worst=%.1fms(work=%.1f gpu=%.1f pace=%.1f)",
            static_cast<unsigned long long>(frames),
            work_ms, gpu_ms, pace_ms,
            static_cast<double>(hitch_ns) * 1e-6,
            static_cast<double>(h_work) * 1e-6,
            static_cast<double>(h_gpu) * 1e-6,
            static_cast<double>(h_pace) * 1e-6);
        URN_WARN("perf", "%s", hdr);
        uint32_t hw = std::min<uint32_t>(g_api_high_water.load(std::memory_order_acquire), kMaxApiSlots);
        for (uint32_t i = 0; i < hw; ++i) {
          g_api_slots[i].win_calls.exchange(0, std::memory_order_relaxed);
          g_api_slots[i].win_ns.exchange(0, std::memory_order_relaxed);
        }
        g_win_api_ns_sum.exchange(0, std::memory_order_relaxed);
        g_deep_profile_enabled.store(true, std::memory_order_relaxed);
        burst_rem = 3;
        continue;
      }

      // Continuous 1 Hz ADB deep telemetry when debug.urn.prof=1 / user Deep Profile is enabled
      // (skip if Compose HUD already polled sample_hud_text within the last 1.5s)
      if (g_user_deep_profile.load(std::memory_order_relaxed)) {
        uint64_t last_hud = g_last_hud_sample_ns.load(std::memory_order_relaxed);
        if (now_ns() - last_hud >= 1500000000ULL) {
          std::string txt = sample_hud_text(-1.0f);
          log::write_block(log::Level::Info, "perf", txt, /*also_file=*/false);
        }
        continue;
      }

      if (burst_rem > 0) {
        --burst_rem;
        uint64_t api_ns = g_win_api_ns_sum.exchange(0, std::memory_order_relaxed);
        double api_ms_pf = (frames > 0) ? (static_cast<double>(api_ns) * 1e-6 * inv_f) : 0.0;
        double jit_ms_pf = std::max(0.0, work_ms - api_ms_pf);

        struct HotRow { const char* label; uint64_t calls; uint64_t ns; uint64_t max_ns; };
        std::vector<HotRow> hot, waits;
        uint32_t hw = std::min<uint32_t>(g_api_high_water.load(std::memory_order_acquire), kMaxApiSlots);
        for (uint32_t i = 0; i < hw; ++i) {
          uint64_t c = g_api_slots[i].win_calls.exchange(0, std::memory_order_relaxed);
          uint64_t n = g_api_slots[i].win_ns.exchange(0, std::memory_order_relaxed);
          if (c > 0) {
            uint64_t mx = g_api_slots[i].max_ns.load(std::memory_order_relaxed);
            if (g_api_slots[i].is_wait) waits.push_back(HotRow{g_api_slots[i].label, c, n, mx});
            else                        hot.push_back(HotRow{g_api_slots[i].label, c, n, mx});
          }
        }
        std::sort(hot.begin(), hot.end(), [](const HotRow& a, const HotRow& b) { return a.ns > b.ns; });
        std::sort(waits.begin(), waits.end(), [](const HotRow& a, const HotRow& b) { return a.ns > b.ns; });

        std::string rep;
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "[AUTO-PROF %d/3] fps=%llu | Work %.1fms (JIT %.1fms + API %.1fms) | GPU %.1fms | Pace %.1fms | worst %.1fms",
                      3 - burst_rem, static_cast<unsigned long long>(frames),
                      work_ms, jit_ms_pf, api_ms_pf, gpu_ms, pace_ms,
                      static_cast<double>(hitch_ns) * 1e-6);
        rep = buf;
        size_t top_n = std::min<size_t>(hot.size(), 6);
        for (size_t i = 0; i < top_n; ++i) {
          std::snprintf(buf, sizeof(buf), "\n  API#%zu %-26.26s %6llu calls  %5.1fms/s (%5.1fus/call)",
                        i + 1, hot[i].label,
                        static_cast<unsigned long long>(hot[i].calls),
                        static_cast<double>(hot[i].ns) * 1e-6,
                        static_cast<double>(hot[i].ns) / (static_cast<double>(hot[i].calls) * 1000.0));
          rep += buf;
        }
        size_t wn = std::min<size_t>(waits.size(), 5);
        for (size_t i = 0; i < wn; ++i) {
          std::snprintf(buf, sizeof(buf), "\n  WAIT#%zu %-25.25s %6llu calls  %6.1fms/s (avg %5.0fus max %.1fms)",
                        i + 1, waits[i].label,
                        static_cast<unsigned long long>(waits[i].calls),
                        static_cast<double>(waits[i].ns) * 1e-6,
                        static_cast<double>(waits[i].ns) / (static_cast<double>(waits[i].calls) * 1000.0),
                        static_cast<double>(waits[i].max_ns) * 1e-6);
          rep += buf;
        }
        auto top_thr = sample_top_threads(1.0);
        if (!top_thr.empty()) {
          rep += "\n  Threads:";
          for (size_t i = 0; i < std::min<size_t>(top_thr.size(), 4); ++i) {
            if (!top_thr[i].wchan.empty()) {
              std::snprintf(buf, sizeof(buf), " [%d:%s %.0f%%@%s]",
                            top_thr[i].tid, top_thr[i].comm.c_str(), top_thr[i].pct, top_thr[i].wchan.c_str());
            } else {
              std::snprintf(buf, sizeof(buf), " [%d:%s %.0f%%]",
                            top_thr[i].tid, top_thr[i].comm.c_str(), top_thr[i].pct);
            }
            rep += buf;
          }
        }
        rep += format_recent_frames_strip(16);
        log::write_block(log::Level::Warn, "perf", rep);
        if (burst_rem == 0) {
          if (!g_user_deep_profile.load(std::memory_order_relaxed)) {
            g_deep_profile_enabled.store(false, std::memory_order_relaxed);
          }
          cooldown = 5;
        }
      } else if (cooldown > 0) {
        --cooldown;
      }
    }
  }).detach();
}

} // namespace urn::perf
