#pragma once

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <filesystem>

namespace urn::log {

enum class Level : uint8_t {
  Trace = 0,
  Info  = 1,
  Warn  = 2,
  Error = 3,
};

extern std::atomic<uint8_t> g_level_raw;
extern std::atomic<bool>    g_trace_all;

void set_level(Level lvl);
Level get_level();
void set_trace_all(bool all);
inline bool is_trace_enabled() { return g_level_raw.load(std::memory_order_relaxed) == 0u; }
inline bool is_trace_all()     { return g_trace_all.load(std::memory_order_relaxed); }

void open_log_file(const std::filesystem::path& path);
void vprint(Level lvl, const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

} // namespace urn::log

#define URN_TRACE(tag, fmt, ...) do { \
  if (::urn::log::is_trace_enabled()) [[unlikely]] { \
    ::urn::log::vprint(::urn::log::Level::Trace, tag, fmt __VA_OPT__(,) __VA_ARGS__); \
  } \
} while (0)
#define URN_INFO(tag, fmt, ...)  ::urn::log::vprint(::urn::log::Level::Info,  tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_WARN(tag, fmt, ...)  ::urn::log::vprint(::urn::log::Level::Warn,  tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_ERROR(tag, fmt, ...) ::urn::log::vprint(::urn::log::Level::Error, tag, fmt __VA_OPT__(,) __VA_ARGS__)
