#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace urn::utf {

// Guest Windows WCHAR is strictly UTF-16LE (char16_t), NEVER platform wchar_t.
std::string utf16_to_utf8(std::u16string_view w);
std::u16string utf8_to_utf16(std::string_view s);
// Converts Windows ANSI strings (preserving valid UTF-8; converting Shift-JIS/CP932 otherwise).
std::string ansi_to_utf8(std::string_view s);
std::u16string ansi_to_utf16(std::string_view s);
std::u16string cp932_to_utf16(std::string_view s);
uint16_t cp932_char_to_u16(uint32_t ch);
std::string ascii_lower(std::string_view s);

} // namespace urn::utf
