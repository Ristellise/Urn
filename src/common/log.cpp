#include "common/log.hpp"
#include "common/crash_report.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <mutex>
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace urn::log {

std::atomic<uint8_t> g_level_raw{static_cast<uint8_t>(Level::Info)};
std::atomic<bool>    g_trace_all{false};

namespace {
std::mutex g_log_mutex;
FILE* g_log_file = nullptr;
const auto g_start_time = std::chrono::steady_clock::now();
} // namespace

void set_level(Level lvl) {
  g_level_raw.store(static_cast<uint8_t>(lvl), std::memory_order_relaxed);
  if (const char* env_all = std::getenv("URN_TRACE_ALL"); env_all && env_all[0] == '1') {
    g_trace_all.store(true, std::memory_order_relaxed);
  }
}

Level get_level() {
  return static_cast<Level>(g_level_raw.load(std::memory_order_relaxed));
}

void set_trace_all(bool all) {
  g_trace_all.store(all, std::memory_order_relaxed);
  if (all) set_level(Level::Trace);
}

void open_log_file(const std::filesystem::path& path) {
  std::lock_guard<std::mutex> lock(g_log_mutex);
  if (g_log_file) {
    std::fclose(g_log_file);
    g_log_file = nullptr;
  }
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  g_log_file = std::fopen(path.c_str(), "w");
  if (g_log_file) {
    std::setvbuf(g_log_file, nullptr, _IOLBF, 0);
  }
}

void vprint(Level lvl, const char* tag, const char* fmt, ...) {
  if (static_cast<uint8_t>(lvl) < g_level_raw.load(std::memory_order_relaxed)) {
    return;
  }

  const char* prefix = "INFO";
  switch (lvl) {
    case Level::Trace: prefix = "TRC "; break;
    case Level::Info:  prefix = "INFO"; break;
    case Level::Warn:  prefix = "WARN"; break;
    case Level::Error: prefix = "ERR "; break;
  }

  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - g_start_time).count();

  char msg[1024];
  int hdr = std::snprintf(msg, sizeof(msg), "[%7lld.%03lld][%s][%-8s] ",
                          static_cast<long long>(ms / 1000),
                          static_cast<long long>(ms % 1000),
                          prefix, tag ? tag : "urn");
  va_list args;
  va_start(args, fmt);
  if (hdr > 0 && static_cast<size_t>(hdr) < sizeof(msg)) {
    std::vsnprintf(msg + hdr, sizeof(msg) - static_cast<size_t>(hdr), fmt, args);
  }
  va_end(args);

  crash::record_log_line(msg);

#ifdef __ANDROID__
  if (lvl >= Level::Warn || (tag && (std::strcmp(tag, "perf") == 0 ||
      std::strcmp(tag, "dxvk") == 0 || std::strcmp(tag, "d3d9") == 0 ||
      std::strcmp(tag, "d3d9_gl") == 0 || std::strcmp(tag, "d2d1") == 0 ||
      std::strcmp(tag, "dsound") == 0))) {
    int prio = (lvl == Level::Error) ? ANDROID_LOG_ERROR
             : (lvl == Level::Warn)  ? ANDROID_LOG_WARN
                                     : ANDROID_LOG_INFO;
    __android_log_print(prio, "Urn", "%s", msg);
  }
#endif

  std::lock_guard<std::mutex> lock(g_log_mutex);
  std::fprintf(stderr, "%s\n", msg);
  if (g_log_file) {
    std::fprintf(g_log_file, "%s\n", msg);
    std::fflush(g_log_file);
  }
}

} // namespace urn::log
