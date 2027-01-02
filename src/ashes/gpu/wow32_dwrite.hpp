#pragma once
#include <cstdint>
#include <vector>

namespace urn::win32 {

class Runtime;

void register_dwrite64_apis(Runtime& rt);
void register_wow32_dwrite();

// Renders text using a DWrite IDWriteTextFormat* (if text != nullptr) or IDWriteTextLayout*
// into a premultiplied BGRA buffer of size out_w x out_h. Works on both 64-bit and 32-bit!
bool dwrite_render_text_pbgra(const void* format_or_layout,
                              const char16_t* text, uint32_t text_len,
                              float max_w, float max_h,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                              uint32_t& out_w, uint32_t& out_h,
                              std::vector<uint8_t>& out_pbgra);

inline bool dwrite_render_text_pbgra(uint32_t format_or_layout32,
                                     const char16_t* text, uint32_t text_len,
                                     float max_w, float max_h,
                                     uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                     uint32_t& out_w, uint32_t& out_h,
                                     std::vector<uint8_t>& out_pbgra) {
  return dwrite_render_text_pbgra(
      reinterpret_cast<const void*>(static_cast<uintptr_t>(format_or_layout32)),
      text, text_len, max_w, max_h, r, g, b, a, out_w, out_h, out_pbgra);
}

} // namespace urn::win32
