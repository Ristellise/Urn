#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace urn::log {

enum class Level : uint8_t {
  Trace = 0,
  Info  = 1,
  Warn  = 2,
  Error = 3,
};

extern std::atomic<uint8_t> g_level_raw;
extern std::atomic<bool>    g_trace_all;

void  set_level(Level lvl);
Level get_level();
void  set_trace_all(bool all);

inline bool is_trace_enabled() { return g_level_raw.load(std::memory_order_relaxed) == 0u; }
inline bool is_trace_all()     { return g_trace_all.load(std::memory_order_relaxed); }

void open_log_file(const std::filesystem::path& path);

// On Android, redirects STDERR_FILENO once so foreign native libraries (DXVK, FFmpeg, SDL3)
// route cleanly to logcat tag "UrnDxvk" and urn_latest.log. No-op on desktop Linux.
void init_stderr_forwarder();

// Formatted single/multi-line logger (dynamic fallback if message exceeds stack buffer).
void vprint(Level lvl, const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

// Line-splitting multi-line block logger (prevents Android 4 KB logcat truncation on
// profiler, stall-trace, and crash dumps; set `also_file = false` for high-rate HUD polls).
void write_block(Level lvl, const char* tag, std::string_view text, bool also_file = true);

} // namespace urn::log

#define URN_TRACE(tag, fmt, ...) do { \
  if (::urn::log::is_trace_enabled()) [[unlikely]] { \
    ::urn::log::vprint(::urn::log::Level::Trace, tag, fmt __VA_OPT__(,) __VA_ARGS__); \
  } \
} while (0)
#define URN_INFO(tag, fmt, ...)  ::urn::log::vprint(::urn::log::Level::Info,  tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_WARN(tag, fmt, ...)  ::urn::log::vprint(::urn::log::Level::Warn,  tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_ERROR(tag, fmt, ...) ::urn::log::vprint(::urn::log::Level::Error, tag, fmt __VA_OPT__(,) __VA_ARGS__)
