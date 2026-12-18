#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sys/syscall.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace urn::stall_trace {

enum class Kind : uint8_t {
  None = 0,
  Wfso = 1,    // WaitForSingleObject completed (a=handle_id, b=req_ms, c=actual_us, d=res)
  Post = 2,    // PostMessageW (a=hwnd, b=msg, c=to_tid, d=q_len)
  WmWait = 3,  // WaitMessage completed (a=dur_us, b=woke_msg, c=q_len, d=iters)
  Present = 4, // SwapChain::Present (a=sync_interval, b=work_us, c=gpu_us, d=pace_us)
  Timer = 5,   // WM_TIMER fired (a=hwnd, b=id, c=interval_ms, d=late_ms)
};

struct Event {
  uint64_t ts_ns = 0;
  uint32_t tid   = 0;
  Kind     kind  = Kind::None;
  uint32_t a = 0, b = 0, c = 0, d = 0;
};

constexpr uint32_t kRingSize = 512; // power of 2
constexpr uint32_t kRingMask = kRingSize - 1;

inline std::atomic<int>& enabled_flag() {
  static std::atomic<int> s_flag{-1};
  return s_flag;
}

inline bool is_enabled() {
  int v = enabled_flag().load(std::memory_order_relaxed);
  if (v < 0) {
    const char* env = std::getenv("URN_TRACE_STALL");
    v = (env && env[0] == '1') ? 1 : 0;
    enabled_flag().store(v, std::memory_order_relaxed);
  }
  return v != 0;
}

inline void set_enabled(bool on) {
  enabled_flag().store(on ? 1 : 0, std::memory_order_relaxed);
}

inline uint64_t now_ns() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline uint32_t cur_linux_tid() {
  thread_local uint32_t t_tid = 0;
  if (!t_tid) t_tid = static_cast<uint32_t>(::syscall(SYS_gettid));
  return t_tid;
}

struct Ring {
  std::atomic<uint64_t> seq{0};
  std::atomic<uint64_t> last_dump_ns{0};
  Event slots[kRingSize]{};
};

inline Ring& ring() {
  static Ring s_ring;
  return s_ring;
}

inline void record(Kind kind, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0) {
  if (!is_enabled()) return;
  Ring& r = ring();
  uint64_t idx = r.seq.fetch_add(1, std::memory_order_relaxed);
  Event& e = r.slots[idx & kRingMask];
  e.ts_ns = now_ns();
  e.tid   = cur_linux_tid();
  e.kind  = kind;
  e.a = a; e.b = b; e.c = c; e.d = d;
}

inline void dump_on_slow_frame(double frame_ms, uint32_t count = 48) {
  if (!is_enabled() || frame_ms < 28.0) return;
  Ring& r = ring();
  uint64_t now = now_ns();
  uint64_t prev = r.last_dump_ns.load(std::memory_order_relaxed);
  if (now - prev < 3000000000ULL) return;
  if (!r.last_dump_ns.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;

  uint64_t end = r.seq.load(std::memory_order_acquire);
  uint64_t n = (end < count) ? end : count;
  uint64_t start = end - n;
  uint64_t base_ns = (n > 0) ? r.slots[start & kRingMask].ts_ns : now;

  auto emit = [](const char* line) {
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_WARN, "UrnPerf", "%s", line);
#else
    std::fprintf(stderr, "[STALL-DUMP] %s\n", line);
#endif
  };

  char buf[256];
  std::snprintf(buf, sizeof(buf), "=== [STALL-DUMP] slow frame=%.1fms (last %llu events) ===",
                frame_ms, static_cast<unsigned long long>(n));
  emit(buf);

  for (uint64_t i = start; i < end; ++i) {
    const Event e = r.slots[i & kRingMask];
    double rel_ms = (e.ts_ns >= base_ns) ? (static_cast<double>(e.ts_ns - base_ns) * 1e-6) : 0.0;
    switch (e.kind) {
      case Kind::Wfso:
        std::snprintf(buf, sizeof(buf), "  +%6.2fms [t=%u] WFSO h=0x%x req=%ums actual=%.2fms res=0x%x",
                      rel_ms, e.tid, e.a, e.b, static_cast<double>(e.c) * 1e-3, e.d);
        break;
      case Kind::Post:
        std::snprintf(buf, sizeof(buf), "  +%6.2fms [t=%u] POST hwnd=0x%x msg=0x%x to_tid=%u q=%u",
                      rel_ms, e.tid, e.a, e.b, e.c, e.d);
        break;
      case Kind::WmWait:
        std::snprintf(buf, sizeof(buf), "  +%6.2fms [t=%u] WM_WAIT dur=%.2fms woke_msg=0x%x q=%u iters=%u",
                      rel_ms, e.tid, static_cast<double>(e.a) * 1e-3, e.b, e.c, e.d);
        break;
      case Kind::Present:
        std::snprintf(buf, sizeof(buf), "  +%6.2fms [t=%u] PRESENT si=%u work=%.2fms gpu=%.2fms pace=%.2fms",
                      rel_ms, e.tid, e.a, static_cast<double>(e.b) * 1e-3,
                      static_cast<double>(e.c) * 1e-3, static_cast<double>(e.d) * 1e-3);
        break;
      case Kind::Timer:
        std::snprintf(buf, sizeof(buf), "  +%6.2fms [t=%u] WM_TIMER hwnd=0x%x id=%u step=%ums late=%ums",
                      rel_ms, e.tid, e.a, e.b, e.c, e.d);
        break;
      default:
        continue;
    }
    emit(buf);
  }
  emit("=== [/STALL-DUMP] ===");
}

} // namespace urn::stall_trace
