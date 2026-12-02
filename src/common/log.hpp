#pragma once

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

void set_level(Level lvl);
Level get_level();
void open_log_file(const std::filesystem::path& path);
void vprint(Level lvl, const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

} // namespace urn::log

#define URN_TRACE(tag, fmt, ...) ::urn::log::vprint(::urn::log::Level::Trace, tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_INFO(tag, fmt, ...)  ::urn::log::vprint(::urn::log::Level::Info,  tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_WARN(tag, fmt, ...)  ::urn::log::vprint(::urn::log::Level::Warn,  tag, fmt __VA_OPT__(,) __VA_ARGS__)
#define URN_ERROR(tag, fmt, ...) ::urn::log::vprint(::urn::log::Level::Error, tag, fmt __VA_OPT__(,) __VA_ARGS__)
