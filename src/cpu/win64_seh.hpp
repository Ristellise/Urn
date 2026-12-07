#pragma once

#include "runtime/runtime.hpp"

namespace urn::cpu {

// Registers RaiseException, RtlVirtualUnwind, RtlUnwindEx, RtlUnwind, RtlRestoreContext
// so MSVC C++ / IL2CPP C# try/catch exceptions work natively via PE .pdata/.xdata tables.
void register_seh_apis(win32::Runtime& rt);

// Unwinds and logs up to `max_frames` Win64 PE frames from the calling thread using .pdata/.xdata.
void dump_guest_stack_trace(const char* label, uint64_t start_rip, uint64_t start_rsp, int max_frames = 16);
std::vector<uint64_t> capture_guest_stack_frames(uint64_t start_rip, uint64_t start_rsp, int max_frames = 32);

} // namespace urn::cpu
