#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace urn::cpu {

// Allocates a 16-byte-aligned RWX <2 GB x86-32 stub preceded by 8 bytes of NOP
// hot-patch padding and flushes guest JIT / instruction caches.
uint32_t emit_x86_32_stub(const uint8_t* code, size_t len);

// Emits a pure guest x86-32 `__stdcall` stub returning a constant 32-bit value
// (`mov edi, edi; xor eax, eax | mov eax, imm32; ret nargs*4`).
uint32_t emit_x86_32_stdcall_ret_const(uint32_t ret_val, uint16_t nargs);

// Emits a pure guest x86-32 fast-path stub for hot Win32 APIs (CriticalSection,
// TEB32 thread/process IDs, Interlocked atomics) so uncontended calls stay
// inside x86-32 / FEX JIT without guest->host VM exits.
// Returns 0 if `key` has no fast-path stub.
uint32_t emit_x86_32_fast_api(std::string_view key, uint32_t slow_thunk_va);

// Emits a reusable x86-32 `__stdcall(fn_va, this_ptr, arg1)` -> `__thiscall`
// adapter (`mov eax,[esp+4]; mov ecx,[esp+8]; push [esp+12]; call eax; ret 12`).
uint32_t emit_x86_32_thiscall1_trampoline();

// Pure-guest x86-32 MSVC CRT helpers (portable across Linux x86_64 & Android FEX-Core ARM64):
//   _EH_prolog, _ftol, floor/ceil, x87 ST(0) _CI* intrinsics, and cdecl double-return bridges.
uint32_t emit_x86_32_eh_prolog();
uint32_t emit_x86_32_ftol();
uint32_t emit_x86_32_fpu_round(bool is_ceil);
uint32_t emit_x86_32_ci_unary(uint32_t host_thunk_va);
uint32_t emit_x86_32_ci_binary(uint32_t host_thunk_va);
uint32_t emit_x86_32_cdecl_ret_double(uint32_t host_thunk_va, uint32_t ndwords);

} // namespace urn::cpu
