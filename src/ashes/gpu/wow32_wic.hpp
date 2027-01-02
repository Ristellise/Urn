#pragma once
#include <cstdint>
#include <vector>

namespace urn::win32 {

// Creates a dual-ABI IWICImagingFactory (and IWICImagingFactory2 compatible) COM object.
int32_t  create_wic_factory(void** ppv_out);
uint32_t create_wic_factory32(uint32_t ppv_out);

// Extracts 32bpp PBGRA (premultiplied BGRA) pixels from any 64-bit or 32-bit IWICBitmapSource*.
bool wic_extract_source_pbgra(void* wic_source, uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra);

inline bool wic_extract_source_pbgra(uint32_t wic_source32, uint32_t& out_w, uint32_t& out_h,
                                     std::vector<uint8_t>& out_pbgra) {
  return wic_extract_source_pbgra(
      reinterpret_cast<void*>(static_cast<uintptr_t>(wic_source32)), out_w, out_h, out_pbgra);
}

// Decodes PNG/JPEG/BMP/GIF/WebP bytes in memory into 32bpp BGRA via FFmpeg.
bool wic_decode_bytes_bgra(const uint8_t* bytes, size_t len, uint32_t& out_w, uint32_t& out_h,
                           std::vector<uint8_t>& out_bgra);

} // namespace urn::win32
