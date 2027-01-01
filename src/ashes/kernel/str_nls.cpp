#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace urn::win32 {

namespace {

struct CPINFO {
  DWORD MaxCharSize;
  BYTE  DefaultChar[2];
  BYTE  LeadByte[12];
};

DWORD active_code_page() {
  static DWORD s_cp = []() -> DWORD {
    if (const char* env = std::getenv("URN_ACP"); env && env[0]) {
      unsigned long v = std::strtoul(env, nullptr, 10);
      if (v > 0) return static_cast<DWORD>(v);
    }
    // Shift-JIS (CP932) is an ASCII superset and matches Japanese Win32/PE32 titles
    // whose CRT (mbstowcs/_mbclen) cannot handle GetACP()==65001.
    return 932u;
  }();
  return s_cp;
}

void fill_cp_lead_bytes(DWORD real_cp, DWORD& max_char_size, uint8_t lead[12]) {
  std::memset(lead, 0, 12);
  if (real_cp == 65001u) {
    max_char_size = 4;
  } else if (real_cp == 932u) {
    max_char_size = 2;
    lead[0] = 0x81; lead[1] = 0x9F;
    lead[2] = 0xE0; lead[3] = 0xFC;
  } else if (real_cp == 936u || real_cp == 949u || real_cp == 950u) {
    max_char_size = 2;
    lead[0] = 0x81; lead[1] = 0xFE;
  } else {
    max_char_size = 1;
  }
}

URN_MS_ABI DWORD k32_GetACP() { return active_code_page(); }
URN_MS_ABI DWORD k32_GetOEMCP() { return active_code_page(); }
URN_MS_ABI BOOL  k32_IsValidCodePage(DWORD /*cp*/) { return 1; }

URN_MS_ABI BOOL k32_GetCPInfo(DWORD cp, CPINFO* info) {
  if (!info) return 0;
  std::memset(info, 0, sizeof(CPINFO));
  DWORD real_cp = (cp == 0 || cp == 1 || cp == 3) ? active_code_page() : cp;
  fill_cp_lead_bytes(real_cp, info->MaxCharSize, info->LeadByte);
  info->DefaultChar[0] = '?';
  return 1;
}

URN_MS_ABI int32_t k32_MultiByteToWideChar(DWORD cp, DWORD /*flags*/,
                                           LPCSTR src, int32_t src_len,
                                           LPWSTR dst, int32_t dst_len) {
  if (!src) return 0;
  bool include_nul = (src_len < 0);
  size_t len = include_nul ? std::strlen(src) : static_cast<size_t>(src_len);
  std::string_view sv(src, len);
  std::u16string w = (cp == 65001u) ? utf::utf8_to_utf16(sv)
                   : (cp == 932u)   ? utf::cp932_to_utf16(sv)
                                    : utf::ansi_to_utf16(sv);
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

struct LocaleEntry {
  DWORD lcid;
  int32_t geo_id;
  DWORD acp;
  const char* bcp47;
  const char* iso639;
  const char* iso3166;
  const char* display;
  const char* eng_lang;
  const char* eng_ctry;
  const char* abbrev_lang;
  const char* abbrev_ctry;
};

constexpr LocaleEntry kLocaleTable[] = {
    {0x0409, 244, 1252, "en-US", "en", "US", "English (United States)",        "English",    "United States",  "ENU", "USA"},
    {0x0809, 242, 1252, "en-GB", "en", "GB", "English (United Kingdom)",       "English",    "United Kingdom", "ENG", "GBR"},
    {0x0411, 122,  932, "ja-JP", "ja", "JP", "Japanese (Japan)",               "Japanese",   "Japan",          "JPN", "JPN"},
    {0x0804,  45,  936, "zh-CN", "zh", "CN", "Chinese (Simplified, China)",    "Chinese",    "China",          "CHS", "CHN"},
    {0x0404, 237,  950, "zh-TW", "zh", "TW", "Chinese (Traditional, Taiwan)",  "Chinese",    "Taiwan",         "CHT", "TWN"},
    {0x0412, 134,  949, "ko-KR", "ko", "KR", "Korean (Korea)",                 "Korean",     "Korea",          "KOR", "KOR"},
    {0x040C,  84, 1252, "fr-FR", "fr", "FR", "French (France)",                "French",     "France",         "FRA", "FRA"},
    {0x0407,  94, 1252, "de-DE", "de", "DE", "German (Germany)",               "German",     "Germany",        "DEU", "DEU"},
    {0x0C0A, 217, 1252, "es-ES", "es", "ES", "Spanish (Spain)",                "Spanish",    "Spain",          "ESN", "ESP"},
    {0x0410, 118, 1252, "it-IT", "it", "IT", "Italian (Italy)",                "Italian",    "Italy",          "ITA", "ITA"},
    {0x0416,  32, 1252, "pt-BR", "pt", "BR", "Portuguese (Brazil)",            "Portuguese", "Brazil",         "PTB", "BRA"},
    {0x0419, 203, 1251, "ru-RU", "ru", "RU", "Russian (Russia)",               "Russian",    "Russia",         "RUS", "RUS"},
    {0x0415, 191, 1250, "pl-PL", "pl", "PL", "Polish (Poland)",                "Polish",     "Poland",         "PLK", "POL"},
    {0x041F, 235, 1254, "tr-TR", "tr", "TR", "Turkish (Turkey)",               "Turkish",    "Turkey",         "TRK", "TUR"},
    {0x041E, 227,  874, "th-TH", "th", "TH", "Thai (Thailand)",                "Thai",       "Thailand",       "THA", "THA"},
    {0x042A, 251, 1258, "vi-VN", "vi", "VN", "Vietnamese (Vietnam)",           "Vietnamese", "Vietnam",        "VIT", "VNM"},
};

const LocaleEntry& detect_host_locale() {
  static const LocaleEntry* s_cached = []() -> const LocaleEntry* {
    const char* raw = std::getenv("URN_LANG");
    if (!raw || !*raw) raw = std::getenv("LC_ALL");
    if (!raw || !*raw) raw = std::getenv("LC_CTYPE");
    if (!raw || !*raw) raw = std::getenv("LANG");
    if (raw && *raw) {
      std::string s(raw);
      if (auto dot = s.find('.'); dot != std::string::npos) s.resize(dot);
      if (auto at = s.find('@'); at != std::string::npos) s.resize(at);
      for (char& c : s) {
        if (c == '_') c = '-';
      }
      std::string low = utf::ascii_lower(s);
      for (const auto& e : kLocaleTable) {
        if (utf::ascii_lower(e.bcp47) == low) return &e;
      }
      for (const auto& e : kLocaleTable) {
        if (low.starts_with(e.iso639)) return &e;
      }
    }
    return &kLocaleTable[0]; // en-US fallback
  }();
  return *s_cached;
}

const LocaleEntry& find_locale_by_lcid(DWORD lcid) {
  if (lcid == 0 || lcid == 0x0400 || lcid == 0x0800) return detect_host_locale();
  for (const auto& e : kLocaleTable) {
    if (e.lcid == lcid) return e;
  }
  for (const auto& e : kLocaleTable) {
    if ((e.lcid & 0x3FFu) == (lcid & 0x3FFu)) return e;
  }
  return detect_host_locale();
}

const LocaleEntry& find_locale_by_name(LPCWSTR loc_name) {
  if (!loc_name || !*loc_name) return detect_host_locale();
  std::string s = utf::wstr_to_lower_utf8(loc_name);
  for (char& c : s) {
    if (c == '_') c = '-';
  }
  for (const auto& e : kLocaleTable) {
    if (utf::ascii_lower(e.bcp47) == s) return e;
  }
  for (const auto& e : kLocaleTable) {
    if (s == e.iso639 || s.starts_with(std::string(e.iso639) + "-")) return e;
  }
  return detect_host_locale();
}

thread_local DWORD t_thread_lcid = 0;

URN_MS_ABI DWORD k32_GetUserDefaultLCID()       { return detect_host_locale().lcid; }
URN_MS_ABI DWORD k32_GetSystemDefaultLCID()     { return detect_host_locale().lcid; }
URN_MS_ABI DWORD k32_GetThreadLocale()          { return t_thread_lcid ? t_thread_lcid : detect_host_locale().lcid; }
URN_MS_ABI BOOL  k32_SetThreadLocale(DWORD id)  { t_thread_lcid = id; return 1; }
URN_MS_ABI WORD  k32_GetUserDefaultUILanguage() { return static_cast<WORD>(detect_host_locale().lcid); }
URN_MS_ABI WORD  k32_GetSystemDefaultUILanguage() { return static_cast<WORD>(detect_host_locale().lcid); }
URN_MS_ABI int32_t k32_GetUserGeoID(DWORD)      { return detect_host_locale().geo_id; }
URN_MS_ABI int32_t k32_GetGeoInfoW(int32_t geo, DWORD, LPWSTR buf, int32_t len, WORD) {
  const LocaleEntry* ent = &detect_host_locale();
  for (const auto& e : kLocaleTable) {
    if (e.geo_id == geo) { ent = &e; break; }
  }
  std::u16string w = utf::utf8_to_utf16(ent->iso3166);
  int32_t need = static_cast<int32_t>(w.size() + 1);
  if (!buf || len == 0) return need;
  int32_t copy = std::min<int32_t>(len - 1, static_cast<int32_t>(w.size()));
  std::memcpy(buf, w.data(), static_cast<size_t>(copy) * sizeof(char16_t));
  buf[copy] = 0;
  return copy + 1;
}
URN_MS_ABI int32_t k32_GetLocaleInfoEx(LPCWSTR loc, DWORD lctype, LPWSTR buf, int32_t len);
URN_MS_ABI int32_t k32_GetLocaleInfoW(DWORD lcid, DWORD lctype, LPWSTR buf, int32_t len);

URN_MS_ABI int32_t k32_GetLocaleInfoA(DWORD lcid, DWORD lctype, LPSTR buf, int32_t len) {
  constexpr DWORD kReturnNumber = 0x20000000u;
  if (lctype & kReturnNumber) {
    DWORD val = 0;
    k32_GetLocaleInfoW(lcid, lctype, reinterpret_cast<LPWSTR>(&val), 2);
    if (!buf || len == 0) return 4;
    if (len >= 4) std::memcpy(buf, &val, 4);
    return 4;
  }
  char16_t wtmp[256]{};
  int32_t wn = k32_GetLocaleInfoW(lcid, lctype, wtmp, 256);
  if (wn <= 0) return 0;
  std::string s = utf::utf16_to_utf8(std::u16string_view(wtmp, static_cast<size_t>(wn - 1)));
  int32_t need = static_cast<int32_t>(s.size() + 1);
  if (!buf || len == 0) return need;
  int32_t copy = std::min<int32_t>(len - 1, static_cast<int32_t>(s.size()));
  if (copy > 0) std::memcpy(buf, s.data(), static_cast<size_t>(copy));
  buf[copy] = '\0';
  return copy + 1;
}

URN_MS_ABI int32_t k32_GetUserDefaultLocaleName(LPWSTR buf, int32_t len) {
  std::u16string loc = utf::utf8_to_utf16(detect_host_locale().bcp47);
  int32_t need = static_cast<int32_t>(loc.size() + 1);
  if (!buf || len == 0) return need;
  int32_t copy = std::min<int32_t>(len - 1, static_cast<int32_t>(loc.size()));
  std::memcpy(buf, loc.data(), static_cast<size_t>(copy) * sizeof(char16_t));
  buf[copy] = 0;
  return copy + 1;
}

URN_MS_ABI int32_t k32_GetLocaleInfoEx(LPCWSTR loc, DWORD lctype, LPWSTR buf, int32_t len) {
  const LocaleEntry& ent = find_locale_by_name(loc);
  constexpr DWORD kReturnNumber = 0x20000000u;
  DWORD base = lctype & 0x0000FFFFu;
  if (lctype & kReturnNumber) {
    if (len == 0 || !buf) return 2; // 2 WCHARs = 4 bytes = DWORD
    DWORD val = 0;
    switch (base) {
      case 0x0001: val = ent.lcid; break; // LOCALE_ILANGUAGE
      case 0x000B: val = ent.acp; break;  // LOCALE_IDEFAULTCODEPAGE (OEM)
      case 0x0011: val = 2; break;        // LOCALE_IDIGITS
      case 0x0012: val = 1; break;        // LOCALE_ILZERO
      case 0x0013: val = 0; break;        // LOCALE_IMEASURE
      case 0x0019: val = 2; break;        // LOCALE_ICURRDIGITS
      case 0x001B: val = 0; break;        // LOCALE_ICURRENCY
      case 0x001C: val = 0; break;        // LOCALE_INEGCURR
      case 0x001F: val = 0; break;        // LOCALE_IDATE
      case 0x0023: val = 0; break;        // LOCALE_ITIME
      case 0x1004: val = ent.acp; break;  // LOCALE_IDEFAULTANSICODEPAGE
      case 0x1010: val = 1; break;        // LOCALE_INEGNUMBER
      case 0x1011: val = (ent.lcid == 0x0411) ? 10001u : 10000u; break; // LOCALE_IDEFAULTMACCODEPAGE
      default:     val = 0; break;
    }
    if (len >= 2) std::memcpy(buf, &val, 4);
    return 2;
  }

  std::u16string tmp;
  switch (base) {
    case 0x0001: { char h[16]; std::snprintf(h, sizeof(h), "%04X", ent.lcid); tmp = utf::utf8_to_utf16(h); break; }
    case 0x0002: tmp = utf::utf8_to_utf16(ent.display); break;
    case 0x0003: tmp = utf::utf8_to_utf16(ent.abbrev_lang); break;
    case 0x0004: tmp = utf::utf8_to_utf16(ent.eng_lang); break;
    case 0x0006: case 0x0008: tmp = utf::utf8_to_utf16(ent.eng_ctry); break;
    case 0x0007: tmp = utf::utf8_to_utf16(ent.abbrev_ctry); break;
    case 0x000B: case 0x1004: tmp = utf::utf8_to_utf16(std::to_string(ent.acp)); break;
    case 0x1001: tmp = utf::utf8_to_utf16(ent.eng_lang); break;
    case 0x1002: tmp = utf::utf8_to_utf16(ent.eng_ctry); break;
    case 0x1011: tmp = utf::utf8_to_utf16((ent.lcid == 0x0411) ? "10001" : "10000"); break;
    case 0x000E: tmp = u"."; break;
    case 0x000F: tmp = u","; break;
    case 0x0010: tmp = u"3;0"; break;
    case 0x0014: tmp = (ent.lcid == 0x0411) ? u"¥" : u"$"; break;
    case 0x0015: tmp = (ent.lcid == 0x0411) ? u"JPY" : u"USD"; break;
    case 0x0016: tmp = u"."; break;
    case 0x0017: tmp = u","; break;
    case 0x0018: tmp = u"3;0"; break;
    case 0x001D: tmp = u"/"; break;
    case 0x001E: tmp = u":"; break;
    case 0x001F: tmp = u"M/d/yyyy"; break;
    case 0x0020: tmp = u"dddd, MMMM d, yyyy"; break;
    case 0x0028: tmp = u"AM"; break;
    case 0x0029: tmp = u"PM"; break;
    case 0x0050: tmp = u"+"; break;
    case 0x0051: tmp = u"-"; break;
    case 0x0059: case 0x006D: tmp = utf::utf8_to_utf16(ent.iso639); break;
    case 0x005A: tmp = utf::utf8_to_utf16(ent.iso3166); break;
    case 0x005C: tmp = utf::utf8_to_utf16(ent.bcp47); break;
    case 0x0069: tmp = u"NaN"; break;
    case 0x006A: tmp = u"Infinity"; break;
    case 0x006B: tmp = u"-Infinity"; break;
    case 0x0076: tmp = u"%"; break;
    case 0x1003: tmp = u"h:mm:ss tt"; break;
    default:     tmp = utf::utf8_to_utf16(ent.bcp47); break;
  }
  int32_t needed = static_cast<int32_t>(tmp.size() + 1);
  if (len == 0 || !buf) return needed;
  int32_t copy = std::min<int32_t>(len - 1, static_cast<int32_t>(tmp.size()));
  if (copy > 0) std::memcpy(buf, tmp.data(), static_cast<size_t>(copy) * sizeof(char16_t));
  buf[copy] = 0;
  return copy + 1;
}

URN_MS_ABI int32_t k32_GetLocaleInfoW(DWORD lcid, DWORD lctype, LPWSTR buf, int32_t len) {
  std::u16string loc = utf::utf8_to_utf16(find_locale_by_lcid(lcid).bcp47);
  return k32_GetLocaleInfoEx(loc.c_str(), lctype, buf, len);
}

URN_MS_ABI BOOL k32_IsValidLocaleName(LPCWSTR) { return 1; }
URN_MS_ABI BOOL k32_IsValidLocale(DWORD, DWORD) { return 1; }

URN_MS_ABI int32_t k32_LCIDToLocaleName(DWORD lcid, LPWSTR buf, int32_t len, DWORD) {
  std::u16string loc = utf::utf8_to_utf16(find_locale_by_lcid(lcid).bcp47);
  int32_t need = static_cast<int32_t>(loc.size() + 1);
  if (!buf || len == 0) return need;
  int32_t copy = std::min<int32_t>(len - 1, static_cast<int32_t>(loc.size()));
  std::memcpy(buf, loc.data(), static_cast<size_t>(copy) * sizeof(char16_t));
  buf[copy] = 0;
  return copy + 1;
}

URN_MS_ABI DWORD k32_LocaleNameToLCID(LPCWSTR loc, DWORD) {
  return find_locale_by_name(loc).lcid;
}

struct SYSTEMTIME_S {
  WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
};

struct tm systemtime_or_now(const SYSTEMTIME_S* st) {
  struct tm t{};
  if (st) {
    t.tm_year = st->wYear - 1900;
    t.tm_mon  = st->wMonth > 0 ? st->wMonth - 1 : 0;
    t.tm_mday = st->wDay ? st->wDay : 1;
    t.tm_wday = st->wDayOfWeek;
    t.tm_hour = st->wHour;
    t.tm_min  = st->wMinute;
    t.tm_sec  = st->wSecond;
  } else {
    time_t now = std::time(nullptr);
    localtime_r(&now, &t);
  }
  return t;
}

URN_MS_ABI int32_t k32_GetDateFormatEx(LPCWSTR, DWORD, const SYSTEMTIME_S* st, LPCWSTR,
                                       LPWSTR out_buf, int32_t cch, LPCWSTR) {
  struct tm t = systemtime_or_now(st);
  char tmp[64]{};
  std::strftime(tmp, sizeof(tmp), "%Y/%m/%d", &t);
  std::u16string w = utf::utf8_to_utf16(tmp);
  int32_t need = static_cast<int32_t>(w.size() + 1);
  if (!out_buf || cch == 0) return need;
  int32_t copy = std::min<int32_t>(cch - 1, static_cast<int32_t>(w.size()));
  std::memcpy(out_buf, w.data(), static_cast<size_t>(copy) * 2);
  out_buf[copy] = 0;
  return copy + 1;
}

URN_MS_ABI int32_t k32_GetDateFormatW(DWORD, DWORD fl, const SYSTEMTIME_S* st, LPCWSTR fmt,
                                      LPWSTR out_buf, int32_t cch) {
  return k32_GetDateFormatEx(nullptr, fl, st, fmt, out_buf, cch, nullptr);
}

URN_MS_ABI int32_t k32_GetTimeFormatEx(LPCWSTR, DWORD, const SYSTEMTIME_S* st, LPCWSTR,
                                       LPWSTR out_buf, int32_t cch) {
  struct tm t = systemtime_or_now(st);
  char tmp[64]{};
  std::strftime(tmp, sizeof(tmp), "%H:%M:%S", &t);
  std::u16string w = utf::utf8_to_utf16(tmp);
  int32_t need = static_cast<int32_t>(w.size() + 1);
  if (!out_buf || cch == 0) return need;
  int32_t copy = std::min<int32_t>(cch - 1, static_cast<int32_t>(w.size()));
  std::memcpy(out_buf, w.data(), static_cast<size_t>(copy) * 2);
  out_buf[copy] = 0;
  return copy + 1;
}

URN_MS_ABI int32_t k32_GetTimeFormatW(DWORD, DWORD fl, const SYSTEMTIME_S* st, LPCWSTR fmt,
                                      LPWSTR out_buf, int32_t cch) {
  return k32_GetTimeFormatEx(nullptr, fl, st, fmt, out_buf, cch);
}

URN_MS_ABI BOOL k32_EnumSystemLocalesEx(void* cb_raw, DWORD, int64_t lparam, void*) {
  if (!cb_raw) return 0;
  for (const auto& e : kLocaleTable) {
    std::u16string w = utf::utf8_to_utf16(e.bcp47);
    BOOL cont = static_cast<BOOL>(cpu::backend().call_guest64(
        reinterpret_cast<uint64_t>(cb_raw),
        reinterpret_cast<uint64_t>(w.data()),
        1ULL,
        static_cast<uint64_t>(lparam)));
    if (!cont) break;
  }
  return 1;
}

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

URN_MS_ABI BOOL k32_IsBadStringPtrA(const char* p, size_t max_chars) {
  if (!max_chars) return 0;
  return (reinterpret_cast<uintptr_t>(p) < 0x10000u) ? 1 : 0;
}

URN_MS_ABI BOOL k32_IsBadStringPtrW(const char16_t* p, size_t max_chars) {
  if (!max_chars) return 0;
  return (reinterpret_cast<uintptr_t>(p) < 0x10000u) ? 1 : 0;
}

URN_MS_ABI BOOL k32_IsBadReadPtr(const void* p, size_t cb) {
  if (!cb) return 0;
  return (reinterpret_cast<uintptr_t>(p) < 0x10000u) ? 1 : 0;
}

URN_MS_ABI BOOL k32_IsBadWritePtr(void* p, size_t cb) {
  if (!cb) return 0;
  return (reinterpret_cast<uintptr_t>(p) < 0x10000u) ? 1 : 0;
}

URN_MS_ABI BOOL k32_IsBadCodePtr(const void* p) {
  return (reinterpret_cast<uintptr_t>(p) < 0x10000u) ? 1 : 0;
}

URN_MS_ABI BOOL k32_Beep(DWORD, DWORD) { return 1; }

URN_MS_ABI int32_t k32_CompareStringA(DWORD, DWORD flags, const char* s1, int32_t cch1,
                                      const char* s2, int32_t cch2) {
  if (!s1 || !s2) return 0;
  size_t l1 = (cch1 < 0) ? std::strlen(s1) : static_cast<size_t>(cch1);
  size_t l2 = (cch2 < 0) ? std::strlen(s2) : static_cast<size_t>(cch2);
  bool nocase = (flags & 1u) != 0;
  size_t n = std::min(l1, l2);
  for (size_t i = 0; i < n; ++i) {
    unsigned char a = static_cast<unsigned char>(s1[i]);
    unsigned char b = static_cast<unsigned char>(s2[i]);
    if (nocase) {
      if (a >= 'A' && a <= 'Z') a += 32;
      if (b >= 'A' && b <= 'Z') b += 32;
    }
    if (a < b) return 1;
    if (a > b) return 3;
  }
  return (l1 < l2) ? 1 : (l1 > l2) ? 3 : 2;
}

struct WinCpInfoExW {
  DWORD MaxCharSize;
  uint8_t DefaultChar[2];
  uint8_t LeadByte[12];
  char16_t UnicodeDefaultChar;
  DWORD CodePage;
  char16_t CodePageName[260];
};

URN_MS_ABI BOOL k32_GetCPInfoExW(DWORD cp, DWORD, WinCpInfoExW* info) {
  if (!info) return 0;
  std::memset(info, 0, sizeof(*info));
  DWORD real_cp = (cp == 0 || cp == 1 || cp == 3) ? active_code_page() : cp;
  info->CodePage = real_cp;
  fill_cp_lead_bytes(real_cp, info->MaxCharSize, info->LeadByte);
  info->DefaultChar[0] = '?';
  info->UnicodeDefaultChar = u'?';
  std::u16string nm = (real_cp == 65001u) ? u"65001 (UTF-8)"
                    : (real_cp == 932u)   ? u"932 (ANSI/OEM - Japanese Shift-JIS)"
                                          : u"1252 (ANSI - Latin I)";
  std::memcpy(info->CodePageName, nm.data(), (nm.size() + 1) * sizeof(char16_t));
  return 1;
}

URN_MS_ABI DWORD k32_VerLanguageNameW(DWORD, LPWSTR szLang, DWORD cchLang) {
  const char16_t* s = u"English (United States)";
  DWORD len = 23;
  if (!szLang || cchLang == 0) return len;
  DWORD copy = std::min(len, cchLang - 1);
  std::memcpy(szLang, s, copy * sizeof(char16_t));
  szLang[copy] = 0;
  return copy;
}

URN_MS_ABI LPSTR k32_lstrcpyA(LPSTR dst, LPCSTR src) {
  if (!dst || !src) return dst;
  return std::strcpy(dst, src);
}
URN_MS_ABI LPWSTR k32_lstrcpyW(LPWSTR dst, LPCWSTR src) {
  if (!dst || !src) return dst;
  size_t n = w16len(src);
  std::memcpy(dst, src, (n + 1) * sizeof(char16_t));
  return dst;
}
URN_MS_ABI int k32_lstrlenA(LPCSTR s) { return s ? static_cast<int>(std::strlen(s)) : 0; }
URN_MS_ABI int k32_lstrlenW(LPCWSTR s) { return s ? static_cast<int>(w16len(s)) : 0; }
URN_MS_ABI LPSTR k32_lstrcatA(LPSTR dst, LPCSTR src) {
  if (!dst || !src) return dst;
  return std::strcat(dst, src);
}
URN_MS_ABI LPWSTR k32_lstrcatW(LPWSTR dst, LPCWSTR src) {
  if (!dst || !src) return dst;
  size_t dn = w16len(dst), sn = w16len(src);
  std::memcpy(dst + dn, src, (sn + 1) * sizeof(char16_t));
  return dst;
}

URN_MS_ABI BOOL k32_GetStringTypeExW(DWORD /*locale*/, DWORD info_type, LPCWSTR src, int32_t count, WORD* char_type) {
  return k32_GetStringTypeW(info_type, src, count, char_type);
}

bool is_dbcs_lead_byte_for_cp(DWORD cp, uint8_t c) {
  DWORD real_cp = (cp == 0 || cp == 1 || cp == 3) ? active_code_page() : cp;
  switch (real_cp) {
    case 932: case 51932:
      return (c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC);
    case 936: case 949: case 950: case 51936: case 51949: case 51950:
      return c >= 0x81 && c <= 0xFE;
    default:
      return false;
  }
}

URN_MS_ABI BOOL k32_IsDBCSLeadByteEx(DWORD code_page, DWORD test_char) {
  return is_dbcs_lead_byte_for_cp(code_page, static_cast<uint8_t>(test_char & 0xFFu)) ? 1 : 0;
}

URN_MS_ABI BOOL k32_IsDBCSLeadByte(DWORD test_char) {
  return is_dbcs_lead_byte_for_cp(active_code_page(), static_cast<uint8_t>(test_char & 0xFFu)) ? 1 : 0;
}

URN_MS_ABI int32_t k32_GetNumberFormatEx(LPCWSTR /*loc*/, DWORD /*flags*/, LPCWSTR val,
                                         const void* /*fmt*/, LPWSTR out, int32_t cch) {
  if (!val) return 0;
  int32_t len = static_cast<int32_t>(w16len(val));
  if (!out || cch == 0) return len + 1;
  if (cch <= len) { cpu::set_last_error(122); return 0; }
  std::memcpy(out, val, static_cast<size_t>(len + 1) * sizeof(char16_t));
  return len + 1;
}

URN_MS_ABI int32_t k32_GetCurrencyFormatEx(LPCWSTR loc, DWORD flags, LPCWSTR val,
                                           const void* fmt, LPWSTR out, int32_t cch) {
  return k32_GetNumberFormatEx(loc, flags, val, fmt, out, cch);
}

URN_MS_ABI int32_t k32_ResolveLocaleName(LPCWSTR name, LPWSTR out, int32_t cch) {
  const char16_t* src = (name && name[0]) ? name : u"en-US";
  int32_t len = static_cast<int32_t>(w16len(src));
  if (!out || cch == 0) return len + 1;
  if (cch <= len) { cpu::set_last_error(122); return 0; }
  std::memcpy(out, src, static_cast<size_t>(len + 1) * sizeof(char16_t));
  return len + 1;
}

URN_MS_ABI BOOL k32_GetThreadPreferredUILanguages(DWORD /*flags*/, DWORD* num_langs,
                                                  LPWSTR buf, DWORD* buf_len) {
  const char16_t kLang[] = u"en-US\0"; // double-NUL terminated
  constexpr DWORD kNeed = 7;
  if (num_langs) *num_langs = 1;
  if (!buf_len) return 0;
  if (!buf || *buf_len < kNeed) {
    *buf_len = kNeed;
    return buf ? 0 : 1;
  }
  std::memcpy(buf, kLang, kNeed * sizeof(char16_t));
  *buf_len = kNeed;
  return 1;
}

uint32_t w32_EnumSystemLocalesEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  static const char16_t* kNames[] = {u"en-US", u"ja-JP", u"zh-CN"};
  auto* tmp = static_cast<char16_t*>(low32_calloc(16, sizeof(char16_t)));
  if (!tmp) return 1;
  uint32_t tmp32 = to32(tmp);
  for (const char16_t* nm : kNames) {
    size_t n = w16len(nm);
    std::memcpy(tmp, nm, (n + 1) * sizeof(char16_t));
    uint32_t cb_args[3] = {tmp32, 0x00000001u, a[2]};
    if (!cpu::backend().call_guest32(a[0], cb_args, 3)) break;
  }
  low32_free(tmp);
  return 1;
}

void register_k32_str(Runtime& rt) {
  URN_REG_K32(rt, "GetACP",              k32_GetACP);
  URN_REG_K32(rt, "GetOEMCP",            k32_GetOEMCP);
  URN_REG_K32(rt, "IsValidCodePage",     k32_IsValidCodePage);
  URN_REG_K32_BOTH(rt, "IsDBCSLeadByteEx", k32_IsDBCSLeadByteEx);
  URN_REG_K32_BOTH(rt, "IsDBCSLeadByte",   k32_IsDBCSLeadByte);
  URN_REG_K32(rt, "GetCPInfo",           k32_GetCPInfo);
  URN_REG_K32(rt, "MultiByteToWideChar", k32_MultiByteToWideChar);
  URN_REG_K32(rt, "WideCharToMultiByte", k32_WideCharToMultiByte);
  URN_REG_K32(rt, "GetStringTypeW",      k32_GetStringTypeW);
  URN_REG_K32(rt, "GetStringTypeExW",    k32_GetStringTypeExW);
  URN_REG_K32(rt, "LCMapStringW",        k32_LCMapStringW);
  URN_REG_K32(rt, "LCMapStringEx",       k32_LCMapStringEx);
  URN_REG_K32(rt, "CompareStringW",      k32_CompareStringW);
  URN_REG_K32(rt, "CompareStringA",      k32_CompareStringA);
  URN_REG_K32(rt, "CompareStringEx",     k32_CompareStringEx);
  URN_REG_K32(rt, "Beep",                k32_Beep);
  URN_REG_K32(rt, "GetUserDefaultLCID",  k32_GetUserDefaultLCID);
  URN_REG_K32(rt, "GetSystemDefaultLCID",k32_GetSystemDefaultLCID);
  URN_REG_K32(rt, "GetThreadLocale",     k32_GetThreadLocale);
  URN_REG_K32(rt, "SetThreadLocale",     k32_SetThreadLocale);
  URN_REG_K32(rt, "GetUserDefaultUILanguage", k32_GetUserDefaultUILanguage);
  URN_REG_K32(rt, "GetSystemDefaultUILanguage", k32_GetSystemDefaultUILanguage);
  URN_REG_K32_BOTH(rt, "GetUserGeoID",   k32_GetUserGeoID);
  URN_REG_K32_BOTH(rt, "GetGeoInfoW",    k32_GetGeoInfoW);
  URN_REG_K32(rt, "GetLocaleInfoA",      k32_GetLocaleInfoA);
  URN_REG_K32(rt, "GetUserDefaultLocaleName",   k32_GetUserDefaultLocaleName);
  URN_REG_K32_BOTH(rt, "GetSystemDefaultLocaleName", k32_GetUserDefaultLocaleName);
  URN_REG_K32(rt, "GetLocaleInfoW",      k32_GetLocaleInfoW);
  URN_REG_K32(rt, "GetLocaleInfoEx",     k32_GetLocaleInfoEx);
  URN_REG_K32(rt, "IsValidLocaleName",   k32_IsValidLocaleName);
  URN_REG_K32(rt, "IsValidLocale",       k32_IsValidLocale);
  URN_REG_K32_BOTH(rt, "LCIDToLocaleName",    k32_LCIDToLocaleName);
  URN_REG_K32_BOTH(rt, "LocaleNameToLCID",    k32_LocaleNameToLCID);
  URN_REG_K32_BOTH(rt, "ResolveLocaleName",   k32_ResolveLocaleName);
  URN_REG_K32_BOTH(rt, "GetNumberFormatEx",   k32_GetNumberFormatEx);
  URN_REG_K32_BOTH(rt, "GetCurrencyFormatEx", k32_GetCurrencyFormatEx);
  URN_REG_K32_BOTH(rt, "GetThreadPreferredUILanguages", k32_GetThreadPreferredUILanguages);
  URN_REG_K32(rt, "GetDateFormatW",      k32_GetDateFormatW);
  URN_REG_K32(rt, "GetDateFormatEx",     k32_GetDateFormatEx);
  URN_REG_K32(rt, "GetTimeFormatW",      k32_GetTimeFormatW);
  URN_REG_K32(rt, "GetTimeFormatEx",     k32_GetTimeFormatEx);
  URN_REG_K32(rt, "EnumSystemLocalesEx", k32_EnumSystemLocalesEx);
  reg32_custom("kernel32.dll", "EnumSystemLocalesEx", 4, w32_EnumSystemLocalesEx);
  URN_REG_K32(rt, "FormatMessageW",      k32_FormatMessageW);
  URN_REG_K32(rt, "FormatMessageA",      k32_FormatMessageA);
  URN_REG_K32(rt, "IsBadStringPtrA",     k32_IsBadStringPtrA);
  URN_REG_K32(rt, "IsBadStringPtrW",     k32_IsBadStringPtrW);
  URN_REG_K32(rt, "IsBadReadPtr",        k32_IsBadReadPtr);
  URN_REG_K32(rt, "IsBadWritePtr",       k32_IsBadWritePtr);
  URN_REG_K32(rt, "IsBadCodePtr",        k32_IsBadCodePtr);
  URN_REG_K32_BOTH(rt, "GetCPInfoExW",               k32_GetCPInfoExW);
  URN_REG_K32_BOTH(rt, "VerLanguageNameW",           k32_VerLanguageNameW);
  URN_REG_K32(rt, "lstrcpyA",            k32_lstrcpyA);
  URN_REG_K32(rt, "lstrcpyW",            k32_lstrcpyW);
  URN_REG_K32(rt, "lstrlenA",            k32_lstrlenA);
  URN_REG_K32(rt, "lstrlenW",            k32_lstrlenW);
  URN_REG_K32(rt, "lstrcatA",            k32_lstrcatA);
  URN_REG_K32(rt, "lstrcatW",            k32_lstrcatW);
}

} // namespace urn::win32
