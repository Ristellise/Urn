#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace urn::utf {

// Guest Windows WCHAR is strictly UTF-16LE (char16_t), NEVER platform wchar_t.
std::string    utf16_to_utf8(std::u16string_view w);
std::u16string utf8_to_utf16(std::string_view s);

// Converts Windows ANSI strings (preserving valid UTF-8; converting Shift-JIS/CP932 otherwise).
std::string    ansi_to_utf8(std::string_view s);
std::u16string ansi_to_utf16(std::string_view s);
std::u16string cp932_to_utf16(std::string_view s);
uint16_t       cp932_char_to_u16(uint32_t ch);
std::string    ascii_lower(std::string_view s);

// Null-safe UTF-16 guest string helpers:
inline constexpr size_t w16len(const char16_t* s) noexcept {
  if (!s) return 0;
  size_t n = 0;
  while (s[n] != 0) ++n;
  return n;
}

inline constexpr std::u16string_view w16view(const char16_t* s) noexcept {
  return s ? std::u16string_view(s, w16len(s)) : std::u16string_view{};
}

inline std::string wstr_to_utf8(const char16_t* s) {
  return (s && s[0] != 0) ? utf16_to_utf8(w16view(s)) : std::string{};
}

inline std::string wstr_to_lower_utf8(const char16_t* s) {
  return ascii_lower(wstr_to_utf8(s));
}

} // namespace urn::utf
