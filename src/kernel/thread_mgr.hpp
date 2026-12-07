#pragma once

#include <cstdint>
#include <pthread.h>
#include <string>

namespace urn::kernel {

struct GuestThreadSpec {
  bool is_32bit = false;
  uint64_t start_va = 0;
  uint64_t param = 0;
  bool create_suspended = false;
};

// Spawns a 64-bit or 32-bit guest thread backed by a unified `SyncObject` in `ObjectTable`.
// Returns the 32-bit-compatible `HANDLE` (`0x0005xxxx`), and optionally writes `win_tid`.
void* create_guest_thread(const GuestThreadSpec& spec, uint32_t* out_tid = nullptr);

// Creates or duplicates a real `SyncObject` handle representing the calling thread.
void* duplicate_current_thread_handle();

// Thread lifecycle & inspection:
void     on_current_guest_thread_exit(uint32_t exit_code);
[[noreturn]] void exit_current_guest_thread(uint32_t exit_code);

uint32_t resume_guest_thread(const void* handle);
bool     get_guest_thread_exit_code(const void* handle, uint32_t* out_code);
uint32_t get_guest_thread_id(const void* handle);
bool     get_guest_thread_pthread(const void* handle, pthread_t* out_pt, bool* out_started_suspended);

void        set_guest_thread_name(const void* handle, const std::string& utf8_name);
std::string get_guest_thread_name(const void* handle);

} // namespace urn::kernel
