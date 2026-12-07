#include "common/perf_stats.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <unistd.h>

namespace urn::perf {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t now_ns() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

uint64_t thread_cpu_ns() {
  struct timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
  }
  return 0;
}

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

void atomic_add_relaxed(std::atomic<uint64_t>& a, uint64_t v) {
  a.fetch_add(v, std::memory_order_relaxed);
}

void read_proc_cpu_and_mem(uint64_t* out_cpu_ticks, int* out_threads, uint64_t* out_rss_mb) {
  *out_cpu_ticks = 0;
  *out_threads = 1;
  *out_rss_mb = 0;

  // `/proc/self/stat`: pid (comm) state ppid ... [13]=utime [14]=stime ... [19]=num_threads ... [23]=rss_pages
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
      // Fields after `(comm) `: 3:state 4:ppid 5:pgrp 6:session 7:tty 8:tpgid 9:flags
      // 10:minflt 11:cminflt 12:majflt 13:cmajflt 14:utime 15:stime 16:cutime 17:cstime
      // 18:priority 19:nice 20:num_threads 21:itrealvalue 22:starttime 23:vsize 24:rss
      if (std::sscanf(p, "%c %ld %ld %ld %ld %ld %lu %lu %lu %lu %lu %lu %lu %ld %ld %ld %ld %ld %ld %lu %lu %ld",
                      &state, &dummy, &dummy, &dummy, &dummy, &dummy, &udummy,
                      &udummy, &udummy, &udummy, &udummy, &utime, &stime,
                      &dummy, &dummy, &dummy, &dummy, &num_threads, &dummy, &udummy, &vsize, &rss_pages) >= 22) {
        *out_cpu_ticks = static_cast<uint64_t>(utime + stime);
        *out_threads = static_cast<int>(num_threads);
        const long page_sz = sysconf(_SC_PAGESIZE);
        if (rss_pages > 0 && page_sz > 0) {
          *out_rss_mb = (static_cast<uint64_t>(rss_pages) * static_cast<uint64_t>(page_sz)) >> 20;
        }
      }
    }
  }
}

} // namespace

uint64_t on_present_begin() {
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

  atomic_add_relaxed(g_win_frames, 1);
  atomic_add_relaxed(g_win_guest_ns, guest_ns);
  atomic_add_relaxed(g_win_work_cpu_ns, work_ns);
  atomic_add_relaxed(g_win_gpu_ns, gpu_ns);
  atomic_add_relaxed(g_win_pace_ns, pace_ns);

  uint64_t cur_max = g_win_max_frame_ns.load(std::memory_order_relaxed);
  while (frame_ns > cur_max &&
         !g_win_max_frame_ns.compare_exchange_weak(cur_max, frame_ns, std::memory_order_relaxed)) {
  }

  if (total_draws > 0) g_total_draws.store(total_draws, std::memory_order_relaxed);
  if (total_shaders > 0) g_total_shaders.store(total_shaders, std::memory_order_relaxed);
}

void record_syscall() {
  g_total_syscalls.fetch_add(1, std::memory_order_relaxed);
}

void record_io_bytes(size_t bytes) {
  if (bytes > 0) g_total_io_bytes.fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);
}

void set_staging_asset(const char* filename) {
  std::lock_guard<std::mutex> lk(g_stage_mtx);
  g_staging_name = filename ? filename : "";
}

std::string sample_hud_text(float battery_temp_c) {
  static std::mutex s_sample_mtx;
  std::lock_guard<std::mutex> lk(s_sample_mtx);

  static uint64_t s_prev_wall_ns = 0;
  static uint64_t s_prev_cpu_ticks = 0;
  static uint64_t s_prev_draws = 0;
  static uint64_t s_prev_shaders = 0;
  static uint64_t s_prev_syscalls = 0;
  static uint64_t s_prev_io_bytes = 0;

  uint64_t cur_wall_ns = now_ns();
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

  uint64_t cpu_ticks = 0, rss_mb = 0;
  int threads = 1;
  read_proc_cpu_and_mem(&cpu_ticks, &threads, &rss_mb);
  long clk_tck = sysconf(_SC_CLK_TCK);
  if (clk_tck <= 0) clk_tck = 100;
  double cpu_pct = 0.0;
  if (s_prev_cpu_ticks != 0 && cpu_ticks >= s_prev_cpu_ticks) {
    double cpu_sec = static_cast<double>(cpu_ticks - s_prev_cpu_ticks) / static_cast<double>(clk_tck);
    cpu_pct = (cpu_sec / dt_s) * 100.0;
  }
  s_prev_cpu_ticks = cpu_ticks;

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

  std::string stage_file;
  {
    std::lock_guard<std::mutex> slk(g_stage_mtx);
    stage_file = g_staging_name;
  }

  // Automatic bottleneck diagnosis tag (distinguishes event-driven VN idle from real CPU/GPU bound!)
  const char* tag = "PACED";
  if (frames == 0) {
    tag = (io_mbs > 5.0) ? "LOADING IO" : (cpu_pct < 50.0 ? "EVENT IDLE" : "BUSY / INIT");
  } else if (d_shaders > 0 && max_ms > 28.0) {
    tag = "SHADER COMPILE";
  } else if (io_mbs > 25.0 && max_ms > 28.0) {
    tag = "ASSET IO";
  } else if (fps < 56.0) {
    if (cpu_pct < 65.0 && work_ms < 12.0 && gpu_ms < 12.0) {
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

  char buf[512];
  int off = std::snprintf(
      buf, sizeof(buf),
      "%s\n"
      "CPU %3.0f%% (%d thr)%s · RAM %llu MB\n"
      "Frame: Work %.1fms | GPU %.1fms | Wait %.1fms\n"
      "GPU: %llu draw/f · +%llu shd | API: %.1fk/s",
      line1,
      cpu_pct, threads, temp_str, static_cast<unsigned long long>(rss_mb),
      work_ms, gpu_ms, wait_ms,
      static_cast<unsigned long long>(draws_pf),
      static_cast<unsigned long long>(d_shaders),
      api_ks);

  if (off > 0 && (io_mbs >= 0.2 || !stage_file.empty())) {
    std::snprintf(buf + off, sizeof(buf) - static_cast<size_t>(off),
                  "\nIO: %.1f MB/s%s%s",
                  io_mbs,
                  stage_file.empty() ? "" : " · f2fs: ",
                  stage_file.c_str());
  }
  return buf;
}

} // namespace urn::perf
