#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace urn::memdbg {

extern std::atomic<bool> g_enabled;

inline bool enabled() {
  return g_enabled.load(std::memory_order_relaxed);
}

void set_enabled(bool on);
void set_output_path(const std::string& path);

// Fast lock-free instrumentation hooks (single relaxed bool branch when disabled).
void record_vm_alloc(size_t bytes);
void record_vm_free(size_t bytes);
void record_heap_alloc(size_t bytes);
void record_heap_free(size_t bytes);
void record_com_alloc(uint32_t iface_id);
void record_com_free(uint32_t iface_id);
void record_sync_alloc(uint32_t kind);
void record_sync_free(uint32_t kind);

// Optional concise 1-line breakdown for the live HUD when enabled (empty if disabled).
std::string sample_hud_summary();

// Force an immediate full snapshot to log + urn_mem.txt (e.g. on exit or spike).
void dump_snapshot(const char* reason = "tick");

} // namespace urn::memdbg
