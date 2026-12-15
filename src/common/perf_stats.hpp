#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace urn::perf {

extern std::atomic<bool> g_deep_profile_enabled;

inline bool is_deep_profile_enabled() {
  return g_deep_profile_enabled.load(std::memory_order_relaxed);
}

void set_deep_profile(bool enabled);
void set_profile_output_path(const std::string& path);

// Called right as Guest enters SwapChain::Present / IDirect3DDevice9::Present / D2D Present.
// Returns timestamp (ns) to pass into `on_present_end`.
uint64_t on_present_begin();

// Called after GPU Present + optional frame-cap pacing completes.
void on_present_end(uint64_t t_enter_ns,
                    uint64_t t_after_gpu_ns,
                    uint64_t t_after_pace_ns,
                    uint64_t total_draws,
                    uint64_t total_shaders);

// Ultra-cheap relaxed counters for Win32/FEX syscall rate and asset I/O throughput.
void record_syscall();
void record_io_bytes(size_t bytes);
void set_staging_asset(const char* filename);

// Lock-free per-API profiler slots (0..24575). Zero overhead when `is_deep_profile_enabled()` is false.
void     register_api_slot(uint32_t slot_id, const char* dll, const char* func);
uint32_t alloc_api_slot(const char* dll, const char* func);
uint64_t api_enter_ns();
void     api_leave(uint32_t slot_id, uint64_t t0_ns);

// Samples & resets the rolling window, returning a formatted multi-line telemetry HUD string.
// Pass `battery_temp_c` (< 0 if unavailable on desktop Linux).
std::string sample_hud_text(float battery_temp_c = -1.0f);

// Writes a full sorted Deep Profile report (Top APIs + Top Threads) to the configured output path.
void dump_profile_report();

// Starts a lightweight 1 Hz stderr/log reporter for Linux CLI (`--profile`).
void start_cli_profile_reporter();

// Starts an automatic low-FPS / hitch watchdog (Android logcat tag `UrnPerf`):
// stays zero-overhead at steady FPS, and auto-captures a 3s Deep Profile burst
// (JIT vs HostAPI, top 6 slow APIs, top 3 threads) whenever a frame >45ms or
// active FPS drops below 48.
void start_auto_hitch_watchdog();

} // namespace urn::perf
