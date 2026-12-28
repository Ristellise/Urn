#include "common/mem_debug.hpp"
#include "common/log.hpp"
#include "common/win_clock.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <malloc.h>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace urn::memdbg {

std::atomic<bool> g_enabled{false};

namespace {

constexpr size_t kMaxComIfaces  = 256;
constexpr size_t kMaxSyncKinds  = 8;

std::atomic<int64_t>  g_vm_live_bytes{0};
std::atomic<int64_t>  g_vm_live_count{0};
std::atomic<uint64_t> g_vm_total_allocs{0};
std::atomic<uint64_t> g_vm_total_frees{0};

std::atomic<int64_t>  g_heap_live_bytes{0};
std::atomic<int64_t>  g_heap_live_count{0};
std::atomic<uint64_t> g_heap_total_allocs{0};
std::atomic<uint64_t> g_heap_total_frees{0};

std::atomic<int64_t>  g_com_live_total{0};
std::atomic<int64_t>  g_com_live_by_iface[kMaxComIfaces]{};
std::atomic<uint64_t> g_com_total_allocs{0};
std::atomic<uint64_t> g_com_total_frees{0};

std::atomic<int64_t>  g_sync_live_total{0};
std::atomic<int64_t>  g_sync_live_by_kind[kMaxSyncKinds]{};

std::mutex  g_cfg_mtx;
std::string g_out_path;
bool        g_thread_started = false;

std::mutex  g_snap_mtx;
bool        g_has_baseline = false;
int64_t     g_base_rss_kb = 0;
int64_t     g_prev_rss_kb = 0;
int64_t     g_base_anon_kb = 0;
int64_t     g_base_gpu_kb = 0;
int64_t     g_last_rss_kb = 0;
int64_t     g_last_anon_kb = 0;
int64_t     g_last_gpu_kb = 0;

struct RollupInfo {
  int64_t rss_kb   = 0;
  int64_t anon_kb  = 0;
  int64_t file_kb  = 0;
  int64_t shmem_kb = 0;
  int64_t swap_kb  = 0;
};

RollupInfo read_smaps_rollup() {
  RollupInfo r{};
  FILE* f = std::fopen("/proc/self/smaps_rollup", "r");
  if (!f) f = std::fopen("/proc/self/status", "r");
  if (!f) return r;
  char line[256];
  while (std::fgets(line, sizeof(line), f)) {
    long long v = 0;
    if (std::sscanf(line, "Rss: %lld kB", &v) == 1)        r.rss_kb = v;
    else if (std::sscanf(line, "VmRSS: %lld kB", &v) == 1) r.rss_kb = v;
    else if (std::sscanf(line, "Anonymous: %lld kB", &v) == 1) r.anon_kb = v;
    else if (std::sscanf(line, "RssAnon: %lld kB", &v) == 1)   r.anon_kb = v;
    else if (std::sscanf(line, "RssFile: %lld kB", &v) == 1)   r.file_kb = v;
    else if (std::sscanf(line, "RssShmem: %lld kB", &v) == 1)  r.shmem_kb = v;
    else if (std::sscanf(line, "Swap: %lld kB", &v) == 1)      r.swap_kb = v;
    else if (std::sscanf(line, "VmSwap: %lld kB", &v) == 1)    r.swap_kb = v;
  }
  std::fclose(f);
  if (r.file_kb == 0 && r.rss_kb > r.anon_kb + r.shmem_kb) {
    r.file_kb = r.rss_kb - r.anon_kb - r.shmem_kb;
  }
  return r;
}

struct VmaBucket {
  std::string label;
  int64_t rss_kb = 0;
  int64_t vsize_kb = 0;
  int32_t count = 0;
};

struct SmapsBreakdown {
  int64_t gpu_dev_kb = 0;
  std::vector<VmaBucket> top;
};

// Classifies /proc/self/smaps into clean human-readable buckets (anon, kgsl/dmabuf GPU,
// JIT rwx, heap, stack, shared libs) so memory leaks pinpoint the exact subsystem!
SmapsBreakdown scan_smaps_buckets() {
  SmapsBreakdown out{};
  FILE* f = std::fopen("/proc/self/smaps", "r");
  if (!f) return out;

  std::unordered_map<std::string, VmaBucket> agg;
  std::string cur_label;
  int64_t cur_vsize_kb = 0;
  bool cur_is_gpu = false;

  char line[512];
  while (std::fgets(line, sizeof(line), f)) {
    uintptr_t lo = 0, hi = 0;
    char perms[8]{};
    unsigned long long off = 0, inode = 0;
    unsigned int dev_maj = 0, dev_min = 0;
    int path_pos = 0;
    if (std::sscanf(line, "%lx-%lx %7s %llx %x:%x %llu %n",
                    &lo, &hi, perms, &off, &dev_maj, &dev_min, &inode, &path_pos) >= 7) {
      cur_vsize_kb = (hi > lo) ? static_cast<int64_t>((hi - lo) >> 10) : 0;
      const char* p = line + path_pos;
      while (*p == ' ' || *p == '\t') ++p;
      std::string name(p);
      while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();

      cur_is_gpu = false;
      if (name.find("kgsl") != std::string::npos || name.find("dmabuf") != std::string::npos ||
          name.find("gpu") != std::string::npos || name.find("/dev/dri") != std::string::npos ||
          name.find("gralloc") != std::string::npos || name.find("ashmem") != std::string::npos) {
        cur_is_gpu = true;
        cur_label = name.empty() ? "[gpu/dmabuf]" : name;
      } else if (name.empty()) {
        if (perms[2] == 'x' && perms[1] == 'w')      cur_label = "[anon:rwx/jit]";
        else if (perms[1] == 'w')                    cur_label = "[anon:rw]";
        else                                         cur_label = "[anon:ro/guard]";
      } else if (name.rfind("[anon:", 0) == 0) {
        cur_label = name;
      } else if (name[0] == '[') {
        cur_label = name;
      } else {
        auto slash = name.find_last_of('/');
        cur_label = (slash != std::string::npos) ? name.substr(slash + 1) : name;
      }
      auto& b = agg[cur_label];
      b.label = cur_label;
      b.vsize_kb += cur_vsize_kb;
      b.count += 1;
      continue;
    }
    long long rss = 0;
    if (!cur_label.empty() && std::sscanf(line, "Rss: %lld kB", &rss) == 1) {
      agg[cur_label].rss_kb += rss;
      if (cur_is_gpu) out.gpu_dev_kb += rss;
    }
  }
  std::fclose(f);

  out.top.reserve(agg.size());
  for (auto& [_, b] : agg) {
    if (b.rss_kb >= 512) out.top.push_back(std::move(b));
  }
  std::sort(out.top.begin(), out.top.end(),
            [](const VmaBucket& a, const VmaBucket& b) { return a.rss_kb > b.rss_kb; });
  if (out.top.size() > 8) out.top.resize(8);
  return out;
}

const char* sync_kind_name(size_t k) {
  switch (k) {
    case 0: return "Event";
    case 1: return "Semaphore";
    case 2: return "Mutex";
    case 3: return "Timer";
    case 4: return "Thread";
    case 5: return "Process";
    default: return "Other";
  }
}

void write_mem_block(const std::string& text) {
#ifdef __ANDROID__
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string line = text.substr(pos, nl - pos);
    __android_log_print(ANDROID_LOG_INFO, "UrnMem", "%s", line.c_str());
    pos = nl + 1;
  }
#else
  log::write_block(log::Level::Info, "mem", text, /*also_file=*/true);
#endif
  std::string path;
  {
    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    path = g_out_path;
  }
  if (!path.empty()) {
    std::ofstream f(path, std::ios::app);
    if (f.is_open()) {
      f << text << "\n\n";
    }
  }
}

void ensure_reporter_thread() {
  std::lock_guard<std::mutex> lk(g_cfg_mtx);
  if (g_thread_started) return;
  g_thread_started = true;
  std::thread([]() {
    uint32_t tick = 0;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(3));
      if (!enabled()) continue;
      ++tick;
      dump_snapshot((tick % 4 == 1) ? "full" : "tick");
    }
  }).detach();
}

} // namespace

void set_enabled(bool on) {
  bool prev = g_enabled.exchange(on, std::memory_order_release);
  if (on && !prev) {
    {
      std::lock_guard<std::mutex> lk(g_snap_mtx);
      g_has_baseline = false;
    }
    ensure_reporter_thread();
    dump_snapshot("start");
  }
}

void set_output_path(const std::string& path) {
  std::lock_guard<std::mutex> lk(g_cfg_mtx);
  g_out_path = path;
}

void record_vm_alloc(size_t bytes) {
  if (!enabled()) return;
  g_vm_live_bytes.fetch_add(static_cast<int64_t>(bytes), std::memory_order_relaxed);
  g_vm_live_count.fetch_add(1, std::memory_order_relaxed);
  g_vm_total_allocs.fetch_add(1, std::memory_order_relaxed);
}

void record_vm_free(size_t bytes) {
  if (!enabled()) return;
  g_vm_live_bytes.fetch_sub(static_cast<int64_t>(bytes), std::memory_order_relaxed);
  g_vm_live_count.fetch_sub(1, std::memory_order_relaxed);
  g_vm_total_frees.fetch_add(1, std::memory_order_relaxed);
}

void record_heap_alloc(size_t bytes) {
  if (!enabled()) return;
  g_heap_live_bytes.fetch_add(static_cast<int64_t>(bytes), std::memory_order_relaxed);
  g_heap_live_count.fetch_add(1, std::memory_order_relaxed);
  g_heap_total_allocs.fetch_add(1, std::memory_order_relaxed);
}

void record_heap_free(size_t bytes) {
  if (!enabled()) return;
  g_heap_live_bytes.fetch_sub(static_cast<int64_t>(bytes), std::memory_order_relaxed);
  g_heap_live_count.fetch_sub(1, std::memory_order_relaxed);
  g_heap_total_frees.fetch_add(1, std::memory_order_relaxed);
}

void record_com_alloc(uint32_t iface_id) {
  if (!enabled()) return;
  g_com_live_total.fetch_add(1, std::memory_order_relaxed);
  g_com_total_allocs.fetch_add(1, std::memory_order_relaxed);
  if (iface_id < kMaxComIfaces) {
    g_com_live_by_iface[iface_id].fetch_add(1, std::memory_order_relaxed);
  }
}

void record_com_free(uint32_t iface_id) {
  if (!enabled()) return;
  g_com_live_total.fetch_sub(1, std::memory_order_relaxed);
  g_com_total_frees.fetch_add(1, std::memory_order_relaxed);
  if (iface_id < kMaxComIfaces) {
    g_com_live_by_iface[iface_id].fetch_sub(1, std::memory_order_relaxed);
  }
}

void record_sync_alloc(uint32_t kind) {
  if (!enabled()) return;
  g_sync_live_total.fetch_add(1, std::memory_order_relaxed);
  if (kind < kMaxSyncKinds) {
    g_sync_live_by_kind[kind].fetch_add(1, std::memory_order_relaxed);
  }
}

void record_sync_free(uint32_t kind) {
  if (!enabled()) return;
  g_sync_live_total.fetch_sub(1, std::memory_order_relaxed);
  if (kind < kMaxSyncKinds) {
    g_sync_live_by_kind[kind].fetch_sub(1, std::memory_order_relaxed);
  }
}

std::string sample_hud_summary() {
  if (!enabled()) return {};
  int64_t rss_kb = 0, anon_kb = 0, gpu_kb = 0, base_kb = 0;
  {
    std::lock_guard<std::mutex> lk(g_snap_mtx);
    rss_kb  = g_last_rss_kb;
    anon_kb = g_last_anon_kb;
    gpu_kb  = g_last_gpu_kb;
    base_kb = g_base_rss_kb;
  }
  if (rss_kb == 0) {
    auto r = read_smaps_rollup();
    rss_kb = r.rss_kb;
    anon_kb = r.anon_kb;
    base_kb = r.rss_kb;
  }
  int64_t delta_mb = (rss_kb - base_kb) / 1024;
  int64_t vm_mb    = g_vm_live_bytes.load(std::memory_order_relaxed) / (1024 * 1024);
  int64_t heap_mb  = g_heap_live_bytes.load(std::memory_order_relaxed) / (1024 * 1024);
  int64_t com_n    = g_com_live_total.load(std::memory_order_relaxed);
  int64_t sync_n   = g_sync_live_total.load(std::memory_order_relaxed);
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "MemDbg: RSS %lldM (%+lldM) | Anon %lldM | GPU %lldM | VM %lldM | Heap %lldM | COM %lld | Sync %lld",
                static_cast<long long>(rss_kb / 1024),
                static_cast<long long>(delta_mb),
                static_cast<long long>(anon_kb / 1024),
                static_cast<long long>(gpu_kb / 1024),
                static_cast<long long>(vm_mb),
                static_cast<long long>(heap_mb),
                static_cast<long long>(com_n),
                static_cast<long long>(sync_n));
  return buf;
}

void dump_snapshot(const char* reason) {
  auto r = read_smaps_rollup();
  bool do_smaps = (reason && (std::strcmp(reason, "full") == 0 || std::strcmp(reason, "start") == 0));

  int64_t base_rss = 0, prev_rss = 0, base_anon = 0;
  {
    std::lock_guard<std::mutex> lk(g_snap_mtx);
    if (!g_has_baseline) {
      g_has_baseline = true;
      g_base_rss_kb  = r.rss_kb;
      g_prev_rss_kb  = r.rss_kb;
      g_base_anon_kb = r.anon_kb;
    }
    base_rss  = g_base_rss_kb;
    prev_rss  = g_prev_rss_kb;
    base_anon = g_base_anon_kb;
    if (std::abs(r.rss_kb - prev_rss) >= 16384) do_smaps = true; // >= 16 MB jump triggers full VMA scan
    g_prev_rss_kb   = r.rss_kb;
    g_last_rss_kb   = r.rss_kb;
    g_last_anon_kb  = r.anon_kb;
  }

  SmapsBreakdown sm{};
  if (do_smaps) {
    sm = scan_smaps_buckets();
    std::lock_guard<std::mutex> lk(g_snap_mtx);
    g_last_gpu_kb = sm.gpu_dev_kb;
    if (g_base_gpu_kb == 0) g_base_gpu_kb = sm.gpu_dev_kb;
  }

#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
  struct mallinfo2 mi = mallinfo2();
  double cpp_used_mb = static_cast<double>(mi.uordblks) / (1024.0 * 1024.0);
  double cpp_free_mb = static_cast<double>(mi.fordblks) / (1024.0 * 1024.0);
  double cpp_mmap_mb = static_cast<double>(mi.hblkhd)   / (1024.0 * 1024.0);
#else
  struct mallinfo mi = mallinfo();
  double cpp_used_mb = static_cast<double>(static_cast<uint32_t>(mi.uordblks)) / (1024.0 * 1024.0);
  double cpp_free_mb = static_cast<double>(static_cast<uint32_t>(mi.fordblks)) / (1024.0 * 1024.0);
  double cpp_mmap_mb = static_cast<double>(static_cast<uint32_t>(mi.hblkhd))   / (1024.0 * 1024.0);
#endif

  double t_s = static_cast<double>(urn::mono_ns()) * 1e-9;
  int64_t d_base_mb = (r.rss_kb - base_rss) / 1024;
  int64_t d_tick_mb = (r.rss_kb - prev_rss) / 1024;
  int64_t d_anon_mb = (r.anon_kb - base_anon) / 1024;

  std::ostringstream oss;
  char buf[512];
  std::snprintf(buf, sizeof(buf),
                "[MEM %.1fs %s] RSS=%.1fMB (%+lldMB total, %+lldMB/tick) | Anon=%.1fMB (%+lldMB) | File=%.1fMB | Shmem=%.1fMB | Swap=%.1fMB",
                t_s, reason ? reason : "tick",
                r.rss_kb / 1024.0, static_cast<long long>(d_base_mb), static_cast<long long>(d_tick_mb),
                r.anon_kb / 1024.0, static_cast<long long>(d_anon_mb),
                r.file_kb / 1024.0, r.shmem_kb / 1024.0, r.swap_kb / 1024.0);
  oss << buf;

  std::snprintf(buf, sizeof(buf),
                "\n  HostHeap: used=%.1fMB free=%.1fMB mmap=%.1fMB"
                " | GuestVM: live=%.1fMB (%lld regs, +%llu/-%llu)"
                " | GuestHeap: live=%.1fMB (%lld blks, +%llu/-%llu)",
                cpp_used_mb, cpp_free_mb, cpp_mmap_mb,
                g_vm_live_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0),
                static_cast<long long>(g_vm_live_count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_vm_total_allocs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_vm_total_frees.load(std::memory_order_relaxed)),
                g_heap_live_bytes.load(std::memory_order_relaxed) / (1024.0 * 1024.0),
                static_cast<long long>(g_heap_live_count.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_heap_total_allocs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_heap_total_frees.load(std::memory_order_relaxed)));
  oss << buf;

  // COM proxy live breakdown (top 6 interface IDs)
  std::vector<std::pair<uint32_t, int64_t>> com_top;
  for (uint32_t i = 0; i < kMaxComIfaces; ++i) {
    int64_t n = g_com_live_by_iface[i].load(std::memory_order_relaxed);
    if (n != 0) com_top.emplace_back(i, n);
  }
  std::sort(com_top.begin(), com_top.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  std::snprintf(buf, sizeof(buf), "\n  COM Proxies: live=%lld (+%llu/-%llu)",
                static_cast<long long>(g_com_live_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_com_total_allocs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_com_total_frees.load(std::memory_order_relaxed)));
  oss << buf;
  size_t show_com = std::min<size_t>(com_top.size(), 6);
  if (show_com > 0) {
    oss << " [";
    for (size_t i = 0; i < show_com; ++i) {
      if (i) oss << " ";
      std::snprintf(buf, sizeof(buf), "id%u=%lld", com_top[i].first, static_cast<long long>(com_top[i].second));
      oss << buf;
    }
    oss << "]";
  }

  // Kernel SyncObjects breakdown
  std::snprintf(buf, sizeof(buf), " | SyncObjs: live=%lld [",
                static_cast<long long>(g_sync_live_total.load(std::memory_order_relaxed)));
  oss << buf;
  bool first_s = true;
  for (size_t k = 0; k < kMaxSyncKinds; ++k) {
    int64_t n = g_sync_live_by_kind[k].load(std::memory_order_relaxed);
    if (n != 0) {
      if (!first_s) oss << " ";
      first_s = false;
      std::snprintf(buf, sizeof(buf), "%s=%lld", sync_kind_name(k), static_cast<long long>(n));
      oss << buf;
    }
  }
  oss << "]";

  if (!sm.top.empty()) {
    std::snprintf(buf, sizeof(buf), "\n  Top VMAs (GPU/Dev=%.1fMB):", sm.gpu_dev_kb / 1024.0);
    oss << buf;
    for (const auto& b : sm.top) {
      std::snprintf(buf, sizeof(buf), "\n    %-28s %7.1f MB RSS  (%7.1f MB virt, %d maps)",
                    b.label.c_str(), b.rss_kb / 1024.0, b.vsize_kb / 1024.0, b.count);
      oss << buf;
    }
  }

  write_mem_block(oss.str());
}

} // namespace urn::memdbg
