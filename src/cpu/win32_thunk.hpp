#pragma once

#include <cstdint>
#include <functional>

namespace urn::cpu {

struct Guest32Regs {
  uint32_t eax;
  uint32_t ebx;
  uint32_t ecx;
  uint32_t edx;
  uint32_t esi;
  uint32_t edi;
  uint32_t ebp;
  uint32_t esp;
  uint32_t eip;
  uint32_t eflags;
};

using Thunk32HandlerFn = void (*)(uint32_t thunk_id, Guest32Regs* regs);

// Initializes the low-4GB RWX bridge & thunk arena and registers the global dispatch callback.
void init_win32_thunk_bridge(Thunk32HandlerFn handler);

// Allocates a 16-byte 32-bit trampoline at a `< 2 GB` address that transitions to 64-bit
// and invokes the registered Thunk32HandlerFn with `thunk_id` and guest registers.
uint32_t alloc_win32_thunk_trampoline(uint32_t thunk_id);
uint8_t* win32_thunk_arena_base();
size_t   win32_thunk_arena_size();

// Invokes a 32-bit x86 guest function (`__stdcall` or `__cdecl`) from 64-bit host C++.
// Re-entrant: safe to call recursively from inside a 32->64 Win32 API thunk (e.g. WndProc, DllMain).
uint32_t call_guest32(uint32_t fn32,
                      const uint32_t* args = nullptr,
                      int nargs = 0,
                      bool is_cdecl = false,
                      uint32_t* out_edx = nullptr);

} // namespace urn::cpu
