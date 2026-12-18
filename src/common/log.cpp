#include "common/log.hpp"
#include "common/crash_report.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#ifdef __ANDROID__
#include <android/log.h>
#include <unistd.h>
#endif

namespace urn::log {

std::atomic<uint8_t> g_level_raw{static_cast<uint8_t>(Level::Info)};
std::atomic<bool>    g_trace_all{false};

namespace {

std::mutex g_log_mutex;
FILE*      g_log_file = nullptr;
const auto g_start_time = std::chrono::steady_clock::now();

const char* level_prefix(Level lvl) {
  switch (lvl) {
    case Level::Trace: return "TRC ";
    case Level::Info:  return "INFO";
    case Level::Warn:  return "WARN";
    case Level::Error: return "ERR ";
  }
  return "INFO";
}

long long elapsed_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - g_start_time).count();
}

#ifdef __ANDROID__
int to_android_prio(Level lvl) {
  switch (lvl) {
    case Level::Trace: return ANDROID_LOG_VERBOSE;
    case Level::Info:  return ANDROID_LOG_INFO;
    case Level::Warn:  return ANDROID_LOG_WARN;
    case Level::Error: return ANDROID_LOG_ERROR;
  }
  return ANDROID_LOG_INFO;
}

bool is_perf_tag(const char* tag) {
  return tag && (std::strcmp(tag, "perf") == 0 ||
                 std::strcmp(tag, "prof") == 0 ||
                 std::strcmp(tag, "stall") == 0);
}

bool should_emit_logcat(Level lvl) {
  if (lvl >= Level::Info) return true;
  static int s_logcat_trace = -1;
  if (s_logcat_trace < 0) {
    const char* env = std::getenv("URN_LOGCAT_TRACE");
    s_logcat_trace = (env && env[0] == '1') ? 1 : 0;
  }
  return s_logcat_trace != 0;
}

void emit_android_lines(int prio, const char* logcat_tag, std::string_view text) {
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    if (end > pos && text[end - 1] == '\r') --end;
    if (end > pos) {
      std::string line(text.substr(pos, end - pos));
      __android_log_print(prio, logcat_tag, "%s", line.c_str());
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
}
#endif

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

void init_stderr_forwarder() {
#ifdef __ANDROID__
  static std::once_flag s_once;
  std::call_once(s_once, [] {
    int fds[2]{-1, -1};
    if (pipe(fds) != 0) return;
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    std::thread([rfd = fds[0]] {
      char buf[1024];
      std::string line;
      int presenter_lines = 0;
      for (;;) {
        ssize_t n = read(rfd, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
          if (buf[i] == '\n') {
            if (!line.empty()) {
              bool is_pres = (line.find("Presenter:") != std::string::npos ||
                              line.find("  Format:") != std::string::npos ||
                              line.find("  Color space:") != std::string::npos ||
                              line.find("  Present mode:") != std::string::npos ||
                              line.find("  Buffer size:") != std::string::npos ||
                              line.find("  Image count:") != std::string::npos ||
                              line.find("  Timing:") != std::string::npos);
              if (!is_pres || ++presenter_lines <= 16) {
                __android_log_print(ANDROID_LOG_INFO, "UrnDxvk", "%s", line.c_str());
                std::lock_guard<std::mutex> lock(g_log_mutex);
                if (g_log_file) {
                  long long ms = elapsed_ms();
                  std::fprintf(g_log_file, "[%7lld.%03lld][EXT ][dxvk    ] %s\n",
                               ms / 1000, ms % 1000, line.c_str());
                }
              }
              line.clear();
            }
          } else if (buf[i] != '\r') {
            if (line.size() < 900) line.push_back(buf[i]);
          }
        }
      }
      close(rfd);
    }).detach();
  });
#endif
}

void vprint(Level lvl, const char* tag, const char* fmt, ...) {
  if (static_cast<uint8_t>(lvl) < g_level_raw.load(std::memory_order_relaxed)) {
    return;
  }

  const char* safe_tag = tag ? tag : "urn";
  const long long ms = elapsed_ms();

  char stack_buf[1024];
  int hdr = std::snprintf(stack_buf, sizeof(stack_buf), "[%7lld.%03lld][%s][%-8s] ",
                          ms / 1000, ms % 1000, level_prefix(lvl), safe_tag);
  if (hdr < 0) hdr = 0;

  va_list args;
  va_start(args, fmt);
  va_list args_copy;
  va_copy(args_copy, args);
  int body_len = std::vsnprintf(
      stack_buf + hdr,
      (static_cast<size_t>(hdr) < sizeof(stack_buf)) ? (sizeof(stack_buf) - static_cast<size_t>(hdr)) : 0,
      fmt, args);
  va_end(args);

  std::string heap_buf;
  const char* full_cstr = stack_buf;
  size_t full_len = 0;
  if (body_len >= 0 && static_cast<size_t>(hdr + body_len) >= sizeof(stack_buf)) {
    heap_buf.resize(static_cast<size_t>(hdr + body_len));
    std::memcpy(heap_buf.data(), stack_buf, static_cast<size_t>(hdr));
    std::vsnprintf(heap_buf.data() + hdr, static_cast<size_t>(body_len) + 1, fmt, args_copy);
    full_cstr = heap_buf.c_str();
    full_len  = heap_buf.size();
  } else {
    full_len = static_cast<size_t>(hdr + (body_len > 0 ? body_len : 0));
  }
  va_end(args_copy);

  crash::record_log_line(full_cstr);

#ifdef __ANDROID__
  if (should_emit_logcat(lvl)) {
    const bool perf = is_perf_tag(safe_tag);
    const char* ltag = perf ? "UrnPerf" : "Urn";
    // Strip the redundant "[  12.345][INFO][perf    ] " prefix on UrnPerf lines for crisp logcat output
    std::string_view payload = perf
        ? std::string_view(full_cstr + hdr, full_len - static_cast<size_t>(hdr))
        : std::string_view(full_cstr, full_len);
    emit_android_lines(to_android_prio(lvl), ltag, payload);
  }
#else
  (void)full_len;
#endif

  std::lock_guard<std::mutex> lock(g_log_mutex);
#ifndef __ANDROID__
  std::fprintf(stderr, "%s\n", full_cstr);
#endif
  if (g_log_file) {
    std::fprintf(g_log_file, "%s\n", full_cstr);
    std::fflush(g_log_file);
  }
}

void write_block(Level lvl, const char* tag, std::string_view text, bool also_file) {
  if (static_cast<uint8_t>(lvl) < g_level_raw.load(std::memory_order_relaxed) || text.empty()) {
    return;
  }
  const char* safe_tag = tag ? tag : "urn";

#ifdef __ANDROID__
  if (should_emit_logcat(lvl)) {
    emit_android_lines(to_android_prio(lvl), is_perf_tag(safe_tag) ? "UrnPerf" : "Urn", text);
  }
#endif

  if (!also_file) {
#ifndef __ANDROID__
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::fwrite(text.data(), 1, text.size(), stderr);
    if (text.back() != '\n') std::fputc('\n', stderr);
#endif
    return;
  }

  const long long ms = elapsed_ms();
  const char* pfx = level_prefix(lvl);
  std::lock_guard<std::mutex> lock(g_log_mutex);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    if (end > pos && text[end - 1] == '\r') --end;
    if (end > pos) {
      std::string_view ln = text.substr(pos, end - pos);
#ifndef __ANDROID__
      std::fprintf(stderr, "[%7lld.%03lld][%s][%-8s] %.*s\n",
                   ms / 1000, ms % 1000, pfx, safe_tag,
                   static_cast<int>(ln.size()), ln.data());
#endif
      if (g_log_file) {
        std::fprintf(g_log_file, "[%7lld.%03lld][%s][%-8s] %.*s\n",
                     ms / 1000, ms % 1000, pfx, safe_tag,
                     static_cast<int>(ln.size()), ln.data());
      }
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  if (g_log_file) std::fflush(g_log_file);
}

} // namespace urn::log
