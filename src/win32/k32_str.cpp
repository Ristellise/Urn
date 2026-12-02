#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace urn::win32 {

namespace {

struct CPINFO {
  DWORD MaxCharSize;
  BYTE  DefaultChar[2];
  BYTE  LeadByte[12];
};

URN_MS_ABI DWORD k32_GetACP() { return 65001; }   // UTF-8
URN_MS_ABI DWORD k32_GetOEMCP() { return 65001; }
URN_MS_ABI BOOL  k32_IsValidCodePage(DWORD /*cp*/) { return 1; }

URN_MS_ABI BOOL k32_GetCPInfo(DWORD cp, CPINFO* info) {
  if (!info) return 0;
  std::memset(info, 0, sizeof(CPINFO));
  info->MaxCharSize = (cp == 65001) ? 4 : 1;
  info->DefaultChar[0] = '?';
  return 1;
}

URN_MS_ABI int32_t k32_MultiByteToWideChar(DWORD /*cp*/, DWORD /*flags*/,
                                           LPCSTR src, int32_t src_len,
                                           LPWSTR dst, int32_t dst_len) {
  if (!src) return 0;
  bool include_nul = (src_len < 0);
  size_t len = include_nul ? std::strlen(src) : static_cast<size_t>(src_len);
  std::u16string w = utf::utf8_to_utf16(std::string_view(src, len));
  size_t needed = w.size() + (include_nul ? 1 : 0);
  if (dst_len == 0 || !dst) return static_cast<int32_t>(needed);
  if (static_cast<size_t>(dst_len) < needed) {
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  if (!w.empty()) std::memcpy(dst, w.data(), w.size() * sizeof(char16_t));
  if (include_nul) dst[w.size()] = 0;
  return static_cast<int32_t>(needed);
}

URN_MS_ABI int32_t k32_WideCharToMultiByte(DWORD /*cp*/, DWORD /*flags*/,
                                           LPCWSTR src, int32_t src_len,
                                           LPSTR dst, int32_t dst_len,
                                           LPCSTR /*def_ch*/, BOOL* used_def) {
  if (used_def) *used_def = 0;
  if (!src) return 0;
  bool include_nul = (src_len < 0);
  size_t len = include_nul ? w16len(src) : static_cast<size_t>(src_len);
  std::string u8 = utf::utf16_to_utf8(std::u16string_view(src, len));
  size_t needed = u8.size() + (include_nul ? 1 : 0);
  if (dst_len == 0 || !dst) return static_cast<int32_t>(needed);
  if (static_cast<size_t>(dst_len) < needed) {
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  if (!u8.empty()) std::memcpy(dst, u8.data(), u8.size());
  if (include_nul) dst[u8.size()] = '\0';
  return static_cast<int32_t>(needed);
}

URN_MS_ABI BOOL k32_GetStringTypeW(DWORD info_type, LPCWSTR src, int32_t count, WORD* char_type) {
  if (!src || !char_type) return 0;
  if (info_type != 1) return 0; // CT_CTYPE1
  size_t n = (count < 0) ? (w16len(src) + 1) : static_cast<size_t>(count);
  for (size_t i = 0; i < n; ++i) {
    char16_t c = src[i];
    WORD mask = 0;
    if (c < 128) {
      unsigned char ch = static_cast<unsigned char>(c);
      if (std::isupper(ch))  mask |= 0x0001; // C1_UPPER
      if (std::islower(ch))  mask |= 0x0002; // C1_LOWER
      if (std::isdigit(ch))  mask |= 0x0004; // C1_DIGIT
      if (std::isspace(ch))  mask |= 0x0008; // C1_SPACE
      if (std::ispunct(ch))  mask |= 0x0010; // C1_PUNCT
      if (std::iscntrl(ch))  mask |= 0x0020; // C1_CNTRL
      if (ch == ' ' || ch == '\t') mask |= 0x0040; // C1_BLANK
      if (std::isxdigit(ch)) mask |= 0x0080; // C1_XDIGIT
      if (std::isalpha(ch))  mask |= 0x0100; // C1_ALPHA
    } else {
      mask |= 0x0100;
    }
    char_type[i] = mask;
  }
  return 1;
}

URN_MS_ABI int32_t k32_LCMapStringEx(LPCWSTR /*locale*/, DWORD flags,
                                     LPCWSTR src, int32_t src_len,
                                     LPWSTR dst, int32_t dst_len,
                                     void* /*ver*/, void* /*res*/, int64_t /*sort*/) {
  if (!src) return 0;
  size_t n = (src_len < 0) ? (w16len(src) + 1) : static_cast<size_t>(src_len);
  if (dst_len == 0 || !dst) return static_cast<int32_t>(n);
  size_t copy = std::min<size_t>(n, static_cast<size_t>(dst_len));
  constexpr DWORD kLower = 0x00000100;
  constexpr DWORD kUpper = 0x00000200;
  for (size_t i = 0; i < copy; ++i) {
    char16_t c = src[i];
    if ((flags & kLower) && c >= 'A' && c <= 'Z') c = static_cast<char16_t>(c - 'A' + 'a');
    else if ((flags & kUpper) && c >= 'a' && c <= 'z') c = static_cast<char16_t>(c - 'a' + 'A');
    dst[i] = c;
  }
  return static_cast<int32_t>(copy);
}

URN_MS_ABI int32_t k32_LCMapStringW(DWORD /*lcid*/, DWORD flags,
                                    LPCWSTR src, int32_t src_len,
                                    LPWSTR dst, int32_t dst_len) {
  return k32_LCMapStringEx(nullptr, flags, src, src_len, dst, dst_len, nullptr, nullptr, 0);
}

URN_MS_ABI int32_t k32_CompareStringEx(LPCWSTR /*locale*/, DWORD flags,
                                       LPCWSTR s1, int32_t c1,
                                       LPCWSTR s2, int32_t c2,
                                       void*, void*, int64_t) {
  size_t n1 = (c1 < 0) ? w16len(s1) : static_cast<size_t>(c1);
  size_t n2 = (c2 < 0) ? w16len(s2) : static_cast<size_t>(c2);
  bool nocase = (flags & 1) != 0;
  size_t n = std::min(n1, n2);
  for (size_t i = 0; i < n; ++i) {
    char16_t a = s1[i], b = s2[i];
    if (nocase) {
      if (a >= 'A' && a <= 'Z') a = static_cast<char16_t>(a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = static_cast<char16_t>(b - 'A' + 'a');
    }
    if (a < b) return 1; // CSTR_LESS_THAN
    if (a > b) return 3; // CSTR_GREATER_THAN
  }
  if (n1 < n2) return 1;
  if (n1 > n2) return 3;
  return 2; // CSTR_EQUAL
}

URN_MS_ABI int32_t k32_CompareStringW(DWORD /*lcid*/, DWORD flags,
                                      LPCWSTR s1, int32_t c1,
                                      LPCWSTR s2, int32_t c2) {
  return k32_CompareStringEx(nullptr, flags, s1, c1, s2, c2, nullptr, nullptr, 0);
}

URN_MS_ABI DWORD k32_GetUserDefaultLCID()   { return 0x0409; } // en-US
URN_MS_ABI DWORD k32_GetSystemDefaultLCID() { return 0x0409; }
URN_MS_ABI DWORD k32_GetThreadLocale()      { return 0x0409; }
URN_MS_ABI BOOL  k32_SetThreadLocale(DWORD) { return 1; }
URN_MS_ABI WORD  k32_GetUserDefaultUILanguage() { return 0x0409; }
URN_MS_ABI int32_t k32_GetUserGeoID(DWORD)  { return 244; } // US
URN_MS_ABI int32_t k32_GetGeoInfoW(int32_t, DWORD, LPWSTR buf, int32_t len, WORD) {
  const char16_t us[] = u"US";
  if (!buf || len < 3) return 3;
  std::memcpy(buf, us, sizeof(us));
  return 3;
}
URN_MS_ABI int32_t k32_GetLocaleInfoA(DWORD, DWORD, LPSTR buf, int32_t len) {
  const char fallback[] = "en-US";
  if (!buf || len == 0) return 6;
  int32_t n = std::min<int32_t>(len - 1, 5);
  std::memcpy(buf, fallback, static_cast<size_t>(n));
  buf[n] = '\0';
  return n + 1;
}

URN_MS_ABI int32_t k32_GetUserDefaultLocaleName(LPWSTR buf, int32_t len) {
  const char16_t loc[] = u"en-US";
  if (!buf || len < 6) return 6;
  std::memcpy(buf, loc, sizeof(loc));
  return 6;
}

URN_MS_ABI int32_t k32_GetLocaleInfoEx(LPCWSTR /*loc*/, DWORD lctype, LPWSTR buf, int32_t len) {
  constexpr DWORD kReturnNumber = 0x20000000u;
  DWORD base = lctype & 0x0000FFFFu;
  if (lctype & kReturnNumber) {
    if (len == 0 || !buf) return 2; // 2 WCHARs = 4 bytes = DWORD
    DWORD val = 0;
    switch (base) {
      case 0x0001: val = 0x0409; break; // LOCALE_ILANGUAGE
      case 0x0011: val = 2; break;      // LOCALE_IDIGITS
      case 0x0012: val = 1; break;      // LOCALE_ILZERO
      case 0x0019: val = 2; break;      // LOCALE_ICURRDIGITS
      case 0x001B: val = 0; break;      // LOCALE_ICURRENCY
      case 0x001C: val = 0; break;      // LOCALE_INEGCURR
      case 0x001F: val = 0; break;      // LOCALE_IDATE
      case 0x0023: val = 0; break;      // LOCALE_ITIME
      case 0x1010: val = 1; break;      // LOCALE_INEGNUMBER
      default:     val = 0; break;
    }
    if (len >= 2) std::memcpy(buf, &val, 4);
    return 2;
  }

  std::u16string_view sv = u"en-US";
  switch (base) {
    case 0x0002: sv = u"English (United States)"; break; // LOCALE_SLOCALIZEDDISPLAYNAME
    case 0x0003: sv = u"English (United States)"; break; // LOCALE_SENGLISHDISPLAYNAME
    case 0x0004: sv = u"English"; break; // LOCALE_SNATIVELANGUAGENAME
    case 0x0006: sv = u"United States"; break; // LOCALE_SLOCALIZEDCOUNTRYNAME
    case 0x0008: sv = u"United States"; break; // LOCALE_SNATIVECOUNTRYNAME
    case 0x000E: sv = u"."; break;       // LOCALE_SDECIMAL
    case 0x000F: sv = u","; break;       // LOCALE_STHOUSAND
    case 0x0010: sv = u"3;0"; break;     // LOCALE_SGROUPING
    case 0x0014: sv = u"$"; break;       // LOCALE_SCURRENCY
    case 0x0015: sv = u"USD"; break;     // LOCALE_SINTLSYMBOL
    case 0x0016: sv = u"."; break;       // LOCALE_SMONDECIMALSEP
    case 0x0017: sv = u","; break;       // LOCALE_SMONTHOUSANDSEP
    case 0x0018: sv = u"3;0"; break;     // LOCALE_SMONGROUPING
    case 0x001D: sv = u"/"; break;       // LOCALE_SDATE
    case 0x001E: sv = u":"; break;       // LOCALE_STIME
    case 0x001F: sv = u"M/d/yyyy"; break;// LOCALE_SSHORTDATE
    case 0x0020: sv = u"dddd, MMMM d, yyyy"; break; // LOCALE_SLONGDATE
    case 0x0028: sv = u"AM"; break;      // LOCALE_S1159
    case 0x0029: sv = u"PM"; break;      // LOCALE_S2359
    case 0x0050: sv = u"+"; break;       // LOCALE_SPOSITIVESIGN
    case 0x0051: sv = u"-"; break;       // LOCALE_SNEGATIVESIGN
    case 0x0059: sv = u"en"; break;      // LOCALE_SISO639LANGNAME
    case 0x005A: sv = u"US"; break;      // LOCALE_SISO3166CTRYNAME
    case 0x005C: sv = u"en-US"; break;   // LOCALE_SNAME
    case 0x006D: sv = u"en"; break;      // LOCALE_SPARENT
    case 0x0069: sv = u"NaN"; break;     // LOCALE_SNAN
    case 0x006A: sv = u"Infinity"; break;// LOCALE_SPOSINFINITY
    case 0x006B: sv = u"-Infinity"; break;// LOCALE_SNEGINFINITY
    case 0x0076: sv = u"%"; break;       // LOCALE_SPERCENT
    case 0x1001: sv = u"English"; break; // LOCALE_SENGLISHLANGUAGENAME
    case 0x1002: sv = u"United States"; break; // LOCALE_SENGLISHCOUNTRYNAME
    case 0x1003: sv = u"h:mm:ss tt"; break; // LOCALE_STIMEFORMAT
    default:     sv = u"en-US"; break;
  }
  int32_t needed = static_cast<int32_t>(sv.size() + 1);
  if (len == 0 || !buf) return needed;
  int32_t copy = std::min<int32_t>(len - 1, static_cast<int32_t>(sv.size()));
  if (copy > 0) std::memcpy(buf, sv.data(), static_cast<size_t>(copy) * sizeof(char16_t));
  buf[copy] = 0;
  return copy + 1;
}

URN_MS_ABI int32_t k32_GetLocaleInfoW(DWORD /*lcid*/, DWORD lctype, LPWSTR buf, int32_t len) {
  return k32_GetLocaleInfoEx(nullptr, lctype, buf, len);
}

URN_MS_ABI BOOL k32_IsValidLocaleName(LPCWSTR) { return 1; }
URN_MS_ABI BOOL k32_IsValidLocale(DWORD, DWORD) { return 1; }

URN_MS_ABI int32_t k32_LCIDToLocaleName(DWORD, LPWSTR buf, int32_t len, DWORD) {
  return k32_GetUserDefaultLocaleName(buf, len);
}

URN_MS_ABI DWORD k32_LocaleNameToLCID(LPCWSTR, DWORD) { return 0x0409; }

URN_MS_ABI DWORD k32_FormatMessageW(DWORD flags, LPCVOID, DWORD msg_id, DWORD, LPWSTR buf, DWORD size, void*) {
  if (!buf) return 0;
  char tmp[64];
  std::snprintf(tmp, sizeof(tmp), "Win32 error %u", msg_id);
  std::u16string w = utf::utf8_to_utf16(tmp);
  if (flags & 0x00000100u) { // FORMAT_MESSAGE_ALLOCATE_BUFFER
    auto* out = static_cast<char16_t*>(std::malloc((w.size() + 1) * sizeof(char16_t)));
    std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
    *reinterpret_cast<LPWSTR*>(buf) = out;
    return static_cast<DWORD>(w.size());
  }
  if (size == 0) return 0;
  DWORD copy = static_cast<DWORD>(std::min<size_t>(w.size(), size - 1));
  std::memcpy(buf, w.data(), copy * sizeof(char16_t));
  buf[copy] = 0;
  return copy;
}

URN_MS_ABI DWORD k32_FormatMessageA(DWORD flags, LPCVOID, DWORD msg_id, DWORD, LPSTR buf, DWORD size, void*) {
  if (!buf) return 0;
  char tmp[64];
  int len = std::snprintf(tmp, sizeof(tmp), "Win32 error %u", msg_id);
  if (flags & 0x00000100u) {
    auto* out = static_cast<char*>(std::malloc(static_cast<size_t>(len) + 1));
    std::memcpy(out, tmp, static_cast<size_t>(len) + 1);
    *reinterpret_cast<LPSTR*>(buf) = out;
    return static_cast<DWORD>(len);
  }
  if (size == 0) return 0;
  DWORD copy = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(len), size - 1));
  std::memcpy(buf, tmp, copy);
  buf[copy] = '\0';
  return copy;
}

} // namespace

void register_k32_str(Runtime& rt) {
  URN_REG_K32(rt, "GetACP",              k32_GetACP);
  URN_REG_K32(rt, "GetOEMCP",            k32_GetOEMCP);
  URN_REG_K32(rt, "IsValidCodePage",     k32_IsValidCodePage);
  URN_REG_K32(rt, "GetCPInfo",           k32_GetCPInfo);
  URN_REG_K32(rt, "MultiByteToWideChar", k32_MultiByteToWideChar);
  URN_REG_K32(rt, "WideCharToMultiByte", k32_WideCharToMultiByte);
  URN_REG_K32(rt, "GetStringTypeW",      k32_GetStringTypeW);
  URN_REG_K32(rt, "LCMapStringW",        k32_LCMapStringW);
  URN_REG_K32(rt, "LCMapStringEx",       k32_LCMapStringEx);
  URN_REG_K32(rt, "CompareStringW",      k32_CompareStringW);
  URN_REG_K32(rt, "CompareStringEx",     k32_CompareStringEx);
  URN_REG_K32(rt, "GetUserDefaultLCID",  k32_GetUserDefaultLCID);
  URN_REG_K32(rt, "GetSystemDefaultLCID",k32_GetSystemDefaultLCID);
  URN_REG_K32(rt, "GetThreadLocale",     k32_GetThreadLocale);
  URN_REG_K32(rt, "SetThreadLocale",     k32_SetThreadLocale);
  URN_REG_K32(rt, "GetUserDefaultUILanguage", k32_GetUserDefaultUILanguage);
  URN_REG_K32(rt, "GetUserGeoID",        k32_GetUserGeoID);
  URN_REG_K32(rt, "GetGeoInfoW",         k32_GetGeoInfoW);
  URN_REG_K32(rt, "GetLocaleInfoA",      k32_GetLocaleInfoA);
  URN_REG_K32(rt, "GetUserDefaultLocaleName", k32_GetUserDefaultLocaleName);
  URN_REG_K32(rt, "GetLocaleInfoW",      k32_GetLocaleInfoW);
  URN_REG_K32(rt, "GetLocaleInfoEx",     k32_GetLocaleInfoEx);
  URN_REG_K32(rt, "IsValidLocaleName",   k32_IsValidLocaleName);
  URN_REG_K32(rt, "IsValidLocale",       k32_IsValidLocale);
  URN_REG_K32(rt, "LCIDToLocaleName",    k32_LCIDToLocaleName);
  URN_REG_K32(rt, "LocaleNameToLCID",    k32_LocaleNameToLCID);
  URN_REG_K32(rt, "FormatMessageW",      k32_FormatMessageW);
  URN_REG_K32(rt, "FormatMessageA",      k32_FormatMessageA);
}

} // namespace urn::win32
