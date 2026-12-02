#pragma once

#include <string>
#include <string_view>

namespace urn::utf {

// Guest Windows WCHAR is strictly UTF-16LE (char16_t), NEVER platform wchar_t.
std::string utf16_to_utf8(std::u16string_view w);
std::u16string utf8_to_utf16(std::string_view s);
std::string ascii_lower(std::string_view s);

} // namespace urn::utf
