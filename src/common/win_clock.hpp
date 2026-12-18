#pragma once

#include <cstdint>
#include <ctime>
#include <sys/prctl.h>

namespace urn {

// Difference between Windows FILETIME epoch (1601-01-01) and Unix epoch (1970-01-01) in 100ns ticks.
inline constexpr uint64_t kWinEpochDiff100ns = 116444736000000000ULL;

// Monotonic host timestamp in nanoseconds (CLOCK_MONOTONIC).
inline uint64_t mono_ns() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

// Unified monotonic Win32 millisecond clock (CLOCK_MONOTONIC) shared by
// GetTickCount / GetTickCount64 / winmm!timeGetTime / MSG::time / GetMessageTime / WM_TIMER.
inline uint64_t win_tick_ms64() {
  return mono_ns() / 1000000ULL;
}

inline uint32_t win_tick_ms32() {
  return static_cast<uint32_t>(win_tick_ms64());
}

// Converts a Unix CLOCK_REALTIME timespec to Windows 100ns FILETIME ticks.
inline uint64_t timespec_to_filetime_100ns(const struct timespec& ts) {
  return static_cast<uint64_t>(ts.tv_sec) * 10000000ULL +
         static_cast<uint64_t>(ts.tv_nsec) / 100ULL + kWinEpochDiff100ns;
}

// Current UTC wall-clock time in Windows 100ns FILETIME ticks (CLOCK_REALTIME).
inline uint64_t realtime_filetime_100ns() {
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return timespec_to_filetime_100ns(ts);
}

// Sets 1ns Linux timer slack once per calling thread so short sleeps/timers don't coalesce by 50us+.
inline void ensure_low_timerslack() {
  thread_local bool t_set = false;
  if (!t_set) [[unlikely]] {
    t_set = true;
    ::prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
  }
}

} // namespace urn
