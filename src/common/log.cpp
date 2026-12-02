#include "common/log.hpp"
#include "common/crash_report.hpp"

#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace urn::log {

namespace {
Level g_level = Level::Info;
std::mutex g_log_mutex;
} // namespace

void set_level(Level lvl) {
  g_level = lvl;
}

Level get_level() {
  return g_level;
}

void vprint(Level lvl, const char* tag, const char* fmt, ...) {
  if (static_cast<uint8_t>(lvl) < static_cast<uint8_t>(g_level)) {
    return;
  }

  const char* prefix = "INFO";
  switch (lvl) {
    case Level::Trace: prefix = "TRC "; break;
    case Level::Info:  prefix = "INFO"; break;
    case Level::Warn:  prefix = "WARN"; break;
    case Level::Error: prefix = "ERR "; break;
  }

  char msg[1024];
  int hdr = std::snprintf(msg, sizeof(msg), "[%s][%-8s] ", prefix, tag ? tag : "urn");
  va_list args;
  va_start(args, fmt);
  if (hdr > 0 && static_cast<size_t>(hdr) < sizeof(msg)) {
    std::vsnprintf(msg + hdr, sizeof(msg) - static_cast<size_t>(hdr), fmt, args);
  }
  va_end(args);

  crash::record_log_line(msg);

  std::lock_guard<std::mutex> lock(g_log_mutex);
  std::fprintf(stderr, "%s\n", msg);
}

} // namespace urn::log
