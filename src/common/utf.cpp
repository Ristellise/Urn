#include "common/utf.hpp"
#include "ashes/generated/cp932_table.hpp"

#include <cstdint>

namespace urn::utf {

std::string utf16_to_utf8(std::u16string_view w) {
  std::string out;
  out.reserve(w.size());
  for (size_t i = 0; i < w.size(); ++i) {
    uint32_t cp = w[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size()) {
      uint32_t low = w[i + 1];
      if (low >= 0xDC00 && low <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
        ++i;
      }
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

std::u16string utf8_to_utf16(std::string_view s) {
  std::u16string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    uint8_t b0 = static_cast<uint8_t>(s[i]);
    uint32_t cp = 0;
    if (b0 < 0x80) {
      cp = b0;
      i += 1;
    } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((b0 & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
      i += 2;
    } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((b0 & 0x0F) << 12) |
           ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
           (static_cast<uint8_t>(s[i + 2]) & 0x3F);
      i += 3;
    } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = ((b0 & 0x07) << 18) |
           ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
           ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) |
           (static_cast<uint8_t>(s[i + 3]) & 0x3F);
      i += 4;
    } else {
      cp = 0xFFFD;
      i += 1;
    }
    if (cp < 0x10000) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

std::string ansi_to_utf8(std::string_view s) {
  if (s.empty()) return {};
  // Fast path: check if purely ASCII or already valid UTF-8
  bool has_high = false, valid_utf8 = true;
  for (size_t i = 0; i < s.size();) {
    uint8_t b = static_cast<uint8_t>(s[i]);
    if (b < 0x80) { ++i; continue; }
    has_high = true;
    if ((b & 0xE0) == 0xC0 && i + 1 < s.size() && (static_cast<uint8_t>(s[i + 1]) & 0xC0) == 0x80) {
      i += 2;
    } else if ((b & 0xF0) == 0xE0 && i + 2 < s.size() &&
               (static_cast<uint8_t>(s[i + 1]) & 0xC0) == 0x80 &&
               (static_cast<uint8_t>(s[i + 2]) & 0xC0) == 0x80) {
      i += 3;
    } else if ((b & 0xF8) == 0xF0 && i + 3 < s.size() &&
               (static_cast<uint8_t>(s[i + 1]) & 0xC0) == 0x80 &&
               (static_cast<uint8_t>(s[i + 2]) & 0xC0) == 0x80 &&
               (static_cast<uint8_t>(s[i + 3]) & 0xC0) == 0x80) {
      i += 4;
    } else {
      valid_utf8 = false;
      break;
    }
  }
  if (!has_high || valid_utf8) return std::string(s);
  return utf16_to_utf8(cp932_to_utf16(s));
}

std::u16string cp932_to_utf16(std::string_view s) {
  std::u16string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    uint8_t b = static_cast<uint8_t>(s[i]);
    if (b < 0x80) {
      out.push_back(static_cast<char16_t>(b));
      ++i;
    } else if (b >= 0xA1 && b <= 0xDF) {
      out.push_back(static_cast<char16_t>(0xFF61u + (b - 0xA1u)));
      ++i;
    } else if (((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC)) && i + 1 < s.size()) {
      uint8_t b2 = static_cast<uint8_t>(s[i + 1]);
      uint16_t u = cp932_pair_to_u16(b, b2);
      if (u != 0) {
        out.push_back(static_cast<char16_t>(u));
        i += 2;
      } else {
        out.push_back(u'?');
        ++i;
      }
    } else {
      out.push_back(static_cast<char16_t>(b));
      ++i;
    }
  }
  return out;
}

uint16_t cp932_char_to_u16(uint32_t ch) {
  if (ch < 0x80u) return static_cast<uint16_t>(ch);
  if (ch >= 0xA1u && ch <= 0xDFu) return static_cast<uint16_t>(0xFF61u + (ch - 0xA1u));
  if (ch > 0xFFu) {
    uint16_t u = cp932_pair_to_u16(static_cast<uint8_t>((ch >> 8) & 0xFFu),
                                   static_cast<uint8_t>(ch & 0xFFu));
    if (u != 0) return u;
  }
  return static_cast<uint16_t>(ch & 0xFFFFu);
}

std::u16string ansi_to_utf16(std::string_view s) {
  return utf8_to_utf16(ansi_to_utf8(s));
}

std::string ascii_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

} // namespace urn::utf
