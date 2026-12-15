#pragma once
#include <cstdint>
#include <vector>

namespace urn::win32 {

// Creates an IWICImagingFactory (and IWICImagingFactory2 compatible) 32-bit COM object.
uint32_t create_wic_factory32(uint32_t ppv_out);

// Extracts 32bpp PBGRA (premultiplied BGRA) pixels from any 32-bit IWICBitmapSource*.
bool wic_extract_source_pbgra(uint32_t wic_source32, uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra);

} // namespace urn::win32
