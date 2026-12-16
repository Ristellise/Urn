#pragma once
#include <cstdint>

namespace urn::win32 {

// Loads a 32-bit MSFT TypeLib from a Windows file path (PE .rsrc TYPELIB resource or standalone .tlb)
// and writes the 32-bit ITypeLib* pointer to *pptlib32.
uint32_t load_typelib32(uint32_t szFile32, uint32_t pptlib32);

} // namespace urn::win32
