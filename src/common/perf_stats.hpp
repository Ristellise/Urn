#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace urn::perf {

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

// Samples & resets the rolling window, returning a formatted multi-line telemetry HUD string.
// Pass `battery_temp_c` (< 0 if unavailable on desktop Linux).
std::string sample_hud_text(float battery_temp_c = -1.0f);

} // namespace urn::perf
