#pragma once
#include <cstdint>

namespace urn::win32 {

// Creates a 32-bit COM IActiveScript / IActiveScriptParse32 instance backed by QuickJS.
// Returns S_OK on success and writes the 32-bit interface pointer to *ppv32.
uint32_t create_jscript_instance32(uint32_t riid32, uint32_t ppv32);

} // namespace urn::win32
