#pragma once

#include "cpu/win32_thunk.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace urn::win32 {

class Runtime;

// Initializes the 32-bit WoW32 API bridge (low-4GB trampolines + 32->64 Win32 dispatch table).
void init_wow32_bridge(Runtime& rt);

// Resolves a 32-bit import `(dll_lower, func_name)` into a `< 2 GB` 32-bit trampoline address.
// If `allow_stub` is true and the API is not yet implemented, returns a 32-bit diagnostic trap stub.
void* resolve_wow32_import(std::string_view dll_lower,
                           std::string_view func_name,
                           uint16_t ordinal,
                           bool by_ordinal,
                           bool allow_stub);

// Runs static `.tls` callbacks and `DllMain(DLL_PROCESS_ATTACH)` for a loaded 32-bit PE32 module.
bool run_pe32_module_entry(uint8_t* base, bool is_dll, uint32_t entry_rva, uint32_t tls_callbacks_va);

} // namespace urn::win32
