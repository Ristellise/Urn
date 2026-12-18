#pragma once

#include <cstdint>
#include <ctime>

namespace urn {

// Unified monotonic Win32 millisecond clock (CLOCK_MONOTONIC) shared by
// GetTickCount / GetTickCount64 / winmm!timeGetTime / MSG::time / GetMessageTime / WM_TIMER.
// Keeping all Win32 tick APIs on one epoch avoids cross-API delta bugs
// (e.g. GetTickCount() - msg.time or timeGetTime() - GetMessageTime()).
inline uint64_t win_tick_ms64() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
         static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
}

inline uint32_t win_tick_ms32() {
  return static_cast<uint32_t>(win_tick_ms64());
}

} // namespace urn
