#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

namespace {

uint32_t ms_FormatMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  DWORD flags = a[0], msg_id = a[2], size = a[5];
  if (!a[4]) return 0;
  const char* desc = nullptr;
  switch (msg_id) {
    case 0:   desc = "The operation completed successfully."; break;
    case 2:   desc = "The system cannot find the file specified."; break;
    case 3:   desc = "The system cannot find the path specified."; break;
    case 5:   desc = "Access is denied."; break;
    case 32:  desc = "The process cannot access the file because it is being used by another process."; break;
    case 80:
    case 183: desc = "Cannot create a file when that file already exists."; break;
    default:  break;
  }
  char tmp[128];
  if (!desc) {
    std::snprintf(tmp, sizeof(tmp), "Win32 error %u", msg_id);
    desc = tmp;
  }
  std::u16string w = utf::utf8_to_utf16(desc);
  if (flags & 0x00000100u) {
    auto* out = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
    if (!out) return 0;
    std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
    *static_cast<uint32_t*>(p32(a[4])) = to32(out);
    return static_cast<uint32_t>(w.size());
  }
  if (size == 0) return 0;
  uint32_t copy = static_cast<uint32_t>(std::min<size_t>(w.size(), size - 1));
  auto* dst = static_cast<char16_t*>(p32(a[4]));
  std::memcpy(dst, w.data(), copy * sizeof(char16_t));
  dst[copy] = 0;
  return copy;
}

uint32_t ms_FormatMessageA(const uint32_t* a, cpu::Guest32Regs*) {
  DWORD flags = a[0], msg_id = a[2], size = a[5];
  if (!a[4]) return 0;
  char tmp[128];
  int len = std::snprintf(tmp, sizeof(tmp), "Win32 error %u", msg_id);
  if (flags & 0x00000100u) {
    auto* out = static_cast<char*>(low32_malloc(static_cast<size_t>(len) + 1));
    if (!out) return 0;
    std::memcpy(out, tmp, static_cast<size_t>(len) + 1);
    *static_cast<uint32_t*>(p32(a[4])) = to32(out);
    return static_cast<uint32_t>(len);
  }
  if (size == 0) return 0;
  uint32_t copy = static_cast<uint32_t>(std::min<size_t>(static_cast<size_t>(len), size - 1));
  auto* dst = static_cast<char*>(p32(a[4]));
  std::memcpy(dst, tmp, copy);
  dst[copy] = '\0';
  return copy;
}

uint32_t ms_GetStringTypeA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[4]) return 0;
  const char* s = static_cast<const char*>(p32(a[2]));
  int32_t n = static_cast<int32_t>(a[3]);
  if (n < 0) n = static_cast<int32_t>(std::strlen(s)) + 1;
  std::u16string w = utf::utf8_to_utf16(std::string_view(s, static_cast<size_t>(n)));
  using Fn = BOOL (URN_MS_ABI *)(DWORD, LPCWSTR, int32_t, WORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetStringTypeW"));
  return fn ? static_cast<uint32_t>(fn(a[1], w.c_str(), static_cast<int32_t>(w.size()), static_cast<WORD*>(p32(a[4])))) : 1;
}

uint32_t ms_LCMapStringA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  const char* src = static_cast<const char*>(p32(a[2]));
  int32_t n = static_cast<int32_t>(a[3]);
  if (n < 0) n = static_cast<int32_t>(std::strlen(src)) + 1;
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return static_cast<uint32_t>(n);
  int32_t copy = std::min<int32_t>(n, static_cast<int32_t>(a[5]));
  auto* dst = static_cast<char*>(p32(a[4]));
  for (int32_t i = 0; i < copy; ++i) {
    char c = src[i];
    if ((a[1] & 0x100u) && c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if ((a[1] & 0x200u) && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    dst[i] = c;
  }
  return static_cast<uint32_t>(copy);
}

uint32_t ms_IsDBCSLeadByte(const uint32_t* a, cpu::Guest32Regs*) {
  uint8_t c = static_cast<uint8_t>(a[0] & 0xFFu);
  return ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) ? 1u : 0u;
}
uint32_t ms_MulDiv(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t num = static_cast<int32_t>(a[0]), mul = static_cast<int32_t>(a[1]), den = static_cast<int32_t>(a[2]);
  if (den == 0) return 0xFFFFFFFFu;
  int64_t prod = static_cast<int64_t>(num) * static_cast<int64_t>(mul);
  int64_t res = (prod >= 0) ? ((prod + (std::abs(static_cast<int64_t>(den)) / 2)) / den)
                            : ((prod - (std::abs(static_cast<int64_t>(den)) / 2)) / den);
  return static_cast<uint32_t>(static_cast<int32_t>(res));
}

uint32_t ms_GetEnvironmentStringsA(const uint32_t*, cpu::Guest32Regs*) {
  static const char kEnv[] = "OS=Windows_NT\0USERPROFILE=C:\\Users\\urn\0TEMP=C:\\Temp\0TMP=C:\\Temp\0";
  auto* p = static_cast<char*>(low32_calloc(1, sizeof(kEnv) + 2));
  std::memcpy(p, kEnv, sizeof(kEnv));
  return to32(p);
}
uint32_t ms_FreeEnvironmentStringsA(const uint32_t* a, cpu::Guest32Regs*) {
  low32_free(p32(a[0]));
  return 1;
}
uint32_t ms_GetConsoleCP(const uint32_t*, cpu::Guest32Regs*) { return 65001u; }

uint32_t ms_GetDateFormatW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t d[] = u"2026/01/01";
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return 11u;
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[5]) - 1, 10);
  std::memcpy(p32(a[4]), d, static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[4]))[copy] = 0;
  return static_cast<uint32_t>(copy + 1);
}
uint32_t ms_GetTimeFormatW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t t[] = u"12:00:00";
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return 9u;
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[5]) - 1, 8);
  std::memcpy(p32(a[4]), t, static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[4]))[copy] = 0;
  return static_cast<uint32_t>(copy + 1);
}

HANDLE hkey32_to_64(uint32_t hk) {
  return (hk >= 0x80000000u)
      ? reinterpret_cast<HANDLE>(static_cast<uintptr_t>(static_cast<int32_t>(hk)))
      : unwrap_h32(hk);
}

uint32_t ms_RegOpenKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegOpenKeyExW"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])), a[2], a[3], &out64) : 2;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t ms_RegOpenKeyExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegOpenKeyExA"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])), a[2], a[3], &out64) : 2;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t ms_RegOpenKeyA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[5] = {a[0], a[1], 0, 0x20019u, a[2]};
  return ms_RegOpenKeyExA(ea, r);
}
uint32_t ms_RegOpenKeyW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[5] = {a[0], a[1], 0, 0x20019u, a[2]};
  return ms_RegOpenKeyExW(ea, r);
}
uint32_t ms_RegCreateKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, LPWSTR, DWORD, DWORD, void*, HANDLE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegCreateKeyExW"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])), a[2], static_cast<LPWSTR>(p32(a[3])),
                    a[4], a[5], nullptr, &out64, static_cast<DWORD*>(p32(a[8]))) : 2;
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t ms_RegCreateKeyExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, LPSTR, DWORD, DWORD, void*, HANDLE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegCreateKeyExA"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])), a[2], static_cast<LPSTR>(p32(a[3])),
                    a[4], a[5], nullptr, &out64, static_cast<DWORD*>(p32(a[8]))) : 2;
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t ms_RegCreateKeyA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[9] = {a[0], a[1], 0, 0, 0, 0xF003Fu, 0, a[2], 0};
  return ms_RegCreateKeyExA(ea, r);
}
uint32_t ms_RegCreateKeyW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[9] = {a[0], a[1], 0, 0, 0, 0xF003Fu, 0, a[2], 0};
  return ms_RegCreateKeyExW(ea, r);
}
uint32_t ms_RegQueryValueExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryValueExW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<BYTE*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])))) : 2u;
}
uint32_t ms_RegQueryValueExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryValueExA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<BYTE*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])))) : 2u;
}
uint32_t ms_RegSetValueExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, DWORD, const BYTE*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegSetValueExW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])),
                                       a[2], a[3], static_cast<const BYTE*>(p32(a[4])), a[5])) : 2u;
}
uint32_t ms_RegSetValueExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, DWORD, const BYTE*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegSetValueExA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])),
                                       a[2], a[3], static_cast<const BYTE*>(p32(a[4])), a[5])) : 2u;
}
uint32_t ms_RegSetValueA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, LPCSTR, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegSetValueA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])),
                                       a[2], static_cast<LPCSTR>(p32(a[3])), a[4])) : 2u;
}
uint32_t ms_RegDeleteValueW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegDeleteValueW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])))) : 2u;
}
uint32_t ms_RegDeleteValueA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegDeleteValueA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])))) : 2u;
}
uint32_t ms_RegQueryInfoKey(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPWSTR, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryInfoKeyW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), nullptr, nullptr, nullptr,
                                       static_cast<DWORD*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])),
                                       static_cast<DWORD*>(p32(a[6])), static_cast<DWORD*>(p32(a[7])),
                                       static_cast<DWORD*>(p32(a[8])), static_cast<DWORD*>(p32(a[9])),
                                       static_cast<DWORD*>(p32(a[10])), p32(a[11]))) : 2u;
}
uint32_t ms_RegNoMoreItems(const uint32_t*, cpu::Guest32Regs*) { return 259u; /*ERROR_NO_MORE_ITEMS*/ }
uint32_t ms_RegCloseKey(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] < 0x80000000u) release_h32(a[0]);
  return 0;
}
uint32_t ms_RegFlushKey(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ms_OpenToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0x00700001u;
  return 1;
}
uint32_t ms_OpenThreadToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0x00700002u;
  return 1;
}
uint32_t ms_AllocateAndInitializeSid(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[10]) *static_cast<uint32_t*>(p32(a[10])) = to32(low32_calloc(1, 32));
  return 1;
}
uint32_t ms_FreeSid(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[0])); return 0; }
uint32_t ms_ConvertSidToStringSidA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const char kSid[] = "S-1-5-21-0-0-0-1000";
  auto* p = static_cast<char*>(low32_malloc(sizeof(kSid)));
  if (!p) return 0;
  std::memcpy(p, kSid, sizeof(kSid));
  *static_cast<uint32_t*>(p32(a[1])) = to32(p);
  return 1;
}
uint32_t ms_ConvertSidToStringSidW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const char16_t kSid[] = u"S-1-5-21-0-0-0-1000";
  auto* p = static_cast<char16_t*>(low32_malloc(sizeof(kSid)));
  if (!p) return 0;
  std::memcpy(p, kSid, sizeof(kSid));
  *static_cast<uint32_t*>(p32(a[1])) = to32(p);
  return 1;
}
uint32_t ms_LookupAccountNameA(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL LookupAccountNameA(sys, acct, Sid, cbSid, Domain, cchDomain, peUse)
  if (a[3]) {
    auto* cbs = static_cast<uint32_t*>(p32(a[3]));
    if (!a[2] || *cbs < 16) {
      *cbs = 16;
      if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 8;
      cpu::set_last_error(122 /*ERROR_INSUFFICIENT_BUFFER*/);
      return 0;
    }
    std::memset(p32(a[2]), 0, 16);
    static_cast<uint8_t*>(p32(a[2]))[0] = 1; // SID revision 1
    *cbs = 16;
  }
  if (a[4] && a[5] && *static_cast<uint32_t*>(p32(a[5])) >= 7) {
    std::strcpy(static_cast<char*>(p32(a[4])), "URN-PC");
    *static_cast<uint32_t*>(p32(a[5])) = 6;
  }
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = 1; // SidTypeUser
  return 1;
}
uint32_t ms_LookupAccountSidA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2] && a[3] && *static_cast<uint32_t*>(p32(a[3])) >= 4) {
    std::strcpy(static_cast<char*>(p32(a[2])), "urn");
    *static_cast<uint32_t*>(p32(a[3])) = 3;
  }
  if (a[4] && a[5] && *static_cast<uint32_t*>(p32(a[5])) >= 7) {
    std::strcpy(static_cast<char*>(p32(a[4])), "URN-PC");
    *static_cast<uint32_t*>(p32(a[5])) = 6;
  }
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = 1;
  return 1;
}
uint32_t ms_Ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ms_Ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t ms_GlobalReAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  return to32(low32_realloc(p32(a[0]), a[1]));
}
uint32_t ms_GetStringTypeExA(const uint32_t* a, cpu::Guest32Regs* r) { return ms_GetStringTypeA(a, r); }
uint32_t ms_GetStringTypeExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(DWORD, LPCWSTR, int32_t, WORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetStringTypeW"));
  return fn ? static_cast<uint32_t>(fn(a[1], static_cast<LPCWSTR>(p32(a[2])), static_cast<int32_t>(a[3]), static_cast<WORD*>(p32(a[4])))) : 1u;
}
uint32_t ms_GetDateFormatA(const uint32_t* a, cpu::Guest32Regs*) {
  const char d[] = "2026/01/01";
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return sizeof(d);
  uint32_t c = static_cast<uint32_t>(std::min<size_t>(sizeof(d) - 1, a[5] - 1));
  std::memcpy(p32(a[4]), d, c);
  static_cast<char*>(p32(a[4]))[c] = '\0';
  return c + 1;
}

uint32_t ms_CreateToolhelp32Snapshot(const uint32_t*, cpu::Guest32Regs*) {
  return 0x00005010u;
}
uint32_t ms_Process32First(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* p = static_cast<uint8_t*>(p32(a[1]));
  uint32_t sz = *reinterpret_cast<uint32_t*>(p);
  if (sz < 296) return 0;
  std::memset(p + 4, 0, 292);
  uint32_t pid = static_cast<uint32_t>(getpid()), cnt = 1;
  std::memcpy(p + 8,  &pid, 4);
  std::memcpy(p + 20, &cnt, 4);
  auto* m = Runtime::instance().main_module();
  std::string nm = m ? m->name : "game.exe";
  std::strncpy(reinterpret_cast<char*>(p + 36), nm.c_str(), 259);
  return 1;
}
uint32_t ms_Process32FirstW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* p = static_cast<uint8_t*>(p32(a[1]));
  uint32_t sz = *reinterpret_cast<uint32_t*>(p);
  if (sz < 556) return 0;
  std::memset(p + 4, 0, 552);
  uint32_t pid = static_cast<uint32_t>(getpid()), cnt = 1;
  std::memcpy(p + 8,  &pid, 4);
  std::memcpy(p + 20, &cnt, 4);
  auto* m = Runtime::instance().main_module();
  std::u16string w = utf::utf8_to_utf16(m ? m->name : "game.exe");
  size_t c = std::min<size_t>(259, w.size());
  std::memcpy(p + 36, w.data(), c * 2);
  return 1;
}
uint32_t ms_Module32First(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* p = static_cast<uint8_t*>(p32(a[1]));
  uint32_t sz = *reinterpret_cast<uint32_t*>(p);
  auto* m = Runtime::instance().main_module();
  if (sz < 548 || !m) return 0;
  std::memset(p + 4, 0, 544);
  uint32_t pid = static_cast<uint32_t>(getpid()), base32 = to32(m->base), msz = static_cast<uint32_t>(m->mapped_size);
  std::memcpy(p + 8,  &pid,    4);
  std::memcpy(p + 20, &base32, 4);
  std::memcpy(p + 24, &msz,    4);
  std::memcpy(p + 28, &base32, 4);
  std::strncpy(reinterpret_cast<char*>(p + 32),  m->name.c_str(),     255);
  std::strncpy(reinterpret_cast<char*>(p + 288), m->win_path.c_str(), 259);
  return 1;
}
uint32_t ms_Module32FirstW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* p = static_cast<uint8_t*>(p32(a[1]));
  uint32_t sz = *reinterpret_cast<uint32_t*>(p);
  auto* m = Runtime::instance().main_module();
  if (sz < 1064 || !m) return 0;
  std::memset(p + 4, 0, 1060);
  uint32_t pid = static_cast<uint32_t>(getpid()), base32 = to32(m->base), msz = static_cast<uint32_t>(m->mapped_size);
  std::memcpy(p + 8,  &pid,    4);
  std::memcpy(p + 20, &base32, 4);
  std::memcpy(p + 24, &msz,    4);
  std::memcpy(p + 28, &base32, 4);
  std::u16string wn = utf::utf8_to_utf16(m->name), wp = utf::utf8_to_utf16(m->win_path);
  std::memcpy(p + 32,  wn.data(), std::min<size_t>(255, wn.size()) * 2);
  std::memcpy(p + 544, wp.data(), std::min<size_t>(259, wp.size()) * 2);
  return 1;
}
uint32_t ms_Thread32First(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* p = static_cast<uint32_t*>(p32(a[1]));
  if (p[0] < 28) return 0;
  p[1] = 0; p[2] = static_cast<uint32_t>(getpid()); p[3] = static_cast<uint32_t>(getpid()); p[4] = 8; p[5] = 0; p[6] = 0;
  return 1;
}
uint32_t ms_NoMoreFiles(const uint32_t*, cpu::Guest32Regs*) {
  cpu::set_last_error(18 /*ERROR_NO_MORE_FILES*/);
  return 0;
}
uint32_t ms_CheckRemoteDebuggerPresent(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 1;
}
uint32_t ms_CreateActCtxW(const uint32_t*, cpu::Guest32Regs*) { return 0x00005020u; }
uint32_t ms_ActivateActCtx(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 1;
  return 1;
}

uint32_t ms_CryptAcquireContextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x00C87001u;
  return 1;
}
uint32_t ms_CryptReleaseContext(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t ms_CryptGenRandom(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, BYTE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptGenRandom"));
  return fn ? static_cast<uint32_t>(fn(nullptr, a[1], static_cast<BYTE*>(p32(a[2])))) : 0;
}
uint32_t ms_CryptCreateHash(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, HANDLE, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptCreateHash"));
  HANDLE h64 = nullptr;
  BOOL ok = fn ? fn(nullptr, a[1], nullptr, a[3], &h64) : 0;
  if (ok && a[4]) *static_cast<uint32_t*>(p32(a[4])) = wrap_h32(h64);
  return static_cast<uint32_t>(ok);
}
uint32_t ms_CryptHashData(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, const BYTE*, DWORD, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptHashData"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<const BYTE*>(p32(a[1])), a[2], a[3])) : 0;
}
uint32_t ms_CryptGetHashParam(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, BYTE*, DWORD*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptGetHashParam"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1], static_cast<BYTE*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])), a[4])) : 0;
}
uint32_t ms_CryptDestroyHash(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptDestroyHash"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}

uint32_t ms_CommandLineToArgvW(const uint32_t* a, cpu::Guest32Regs*) {
  std::u16string cmd = a[0] ? std::u16string(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))
                            : u"C:\\Game\\Game.exe";
  std::vector<std::u16string> args;
  for (size_t i = 0; i < cmd.size();) {
    while (i < cmd.size() && (cmd[i] == u' ' || cmd[i] == u'\t')) ++i;
    if (i >= cmd.size()) break;
    std::u16string tok;
    bool in_q = false;
    while (i < cmd.size()) {
      char16_t c = cmd[i++];
      if (c == u'"') { in_q = !in_q; continue; }
      if (!in_q && (c == u' ' || c == u'\t')) break;
      tok.push_back(c);
    }
    args.push_back(std::move(tok));
  }
  if (args.empty()) args.push_back(u"C:\\Game\\Game.exe");
  size_t ptr_bytes = (args.size() + 1) * sizeof(uint32_t), str_chars = 0;
  for (const auto& s : args) str_chars += s.size() + 1;
  auto* blk = static_cast<uint8_t*>(low32_calloc(1, ptr_bytes + str_chars * sizeof(char16_t)));
  auto* argv = reinterpret_cast<uint32_t*>(blk);
  auto* dst = reinterpret_cast<char16_t*>(blk + ptr_bytes);
  for (size_t k = 0; k < args.size(); ++k) {
    argv[k] = to32(dst);
    std::memcpy(dst, args[k].data(), args[k].size() * sizeof(char16_t));
    dst[args[k].size()] = 0;
    dst += args[k].size() + 1;
  }
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>(args.size());
  return to32(blk);
}

uint32_t ms_CoCreateInstance(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  if (a[0]) {
    const auto* g = static_cast<const uint32_t*>(p32(a[0]));
    if (g[0] == 0xe436ebb3u && (g[1] & 0xFFFFu) == 0x524fu) {
      return create_dshow_filter_graph32(a[3], a[4]);
    }
    // CLSID_DirectDraw7 {3C305196-50DB-11D3-...} / CLSID_DirectDraw {D7B70EE0-4340-11CF-...}
    if (g[0] == 0x3C305196u || g[0] == 0xD7B70EE0u) {
      return create_ddraw7_instance32(a[4]);
    }
    // CLSID_DirectSound8 {3901CC3F-84B5-4FA4-...} / CLSID_DirectSound {47D4D946-62E8-11CF-...}
    if (g[0] == 0x3901CC3Fu || g[0] == 0x47D4D946u) {
      return create_dsound_instance32(a[4]);
    }
    URN_INFO("ole32", "CoCreateInstance(32) CLSID={%08x-%04x-%04x-...} -> REGDB_E_CLASSNOTREG",
             g[0], g[1] & 0xFFFFu, g[1] >> 16);
  }
  return 0x80040154u;
}
uint32_t ms_CoGetContextToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x00C07001u;
  return 0;
}
uint32_t ms_CoTaskMemAlloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_malloc(a[0])); }
uint32_t ms_CoTaskMemFree(const uint32_t* a, cpu::Guest32Regs*)  { low32_free(p32(a[0])); return 0; }

uint32_t ms_SHGetKnownFolderPath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80070057u;
  const auto* g = static_cast<const uint32_t*>(p32(a[0]));
  std::string win_path = "C:\\Users\\urn\\AppData\\Local";
  if (g) {
    if (g[0] == 0x3EB685DBu) win_path = "C:\\Users\\urn\\AppData\\Roaming";
    else if (g[0] == 0xA520A1A4u) win_path = "C:\\Users\\urn\\AppData\\LocalLow";
    else if (g[0] == 0xFDD39AD0u) win_path = "C:\\Users\\urn\\Documents";
    else if (g[0] == 0xFD228CB7u) win_path = "C:\\Windows\\Fonts";
  }
  std::u16string w = utf::utf8_to_utf16(win_path);
  auto* out = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
  std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
  *static_cast<uint32_t*>(p32(a[3])) = to32(out);
  return 0;
}
uint32_t ms_SHGetSpecialFolderPathW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  using Fn = LONG (URN_MS_ABI *)(HANDLE, int32_t, HANDLE, DWORD, LPWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("shell32.dll", "SHGetFolderPathW"));
  return (fn && fn(nullptr, static_cast<int32_t>(a[2]), nullptr, 0, static_cast<LPWSTR>(p32(a[1]))) == 0) ? 1u : 0u;
}
uint32_t ms_SHGetSpecialFolderLocation(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* idl = static_cast<uint32_t*>(low32_calloc(2, sizeof(uint32_t)));
  idl[0] = 0x5049444Cu; idl[1] = a[1];
  *static_cast<uint32_t*>(p32(a[2])) = to32(idl);
  return 0;
}
uint32_t ms_SHGetPathFromIDListW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  const auto* idl = static_cast<const uint32_t*>(p32(a[0]));
  int32_t csidl = (idl[0] == 0x5049444Cu) ? static_cast<int32_t>(idl[1]) : 0x05;
  using Fn = LONG (URN_MS_ABI *)(HANDLE, int32_t, HANDLE, DWORD, LPWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("shell32.dll", "SHGetFolderPathW"));
  return (fn && fn(nullptr, csidl, nullptr, 0, static_cast<LPWSTR>(p32(a[1]))) == 0) ? 1u : 0u;
}
uint32_t ms_DragAcceptFiles(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t ms_timeGetDevCaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] < 8) return 11;
  auto* caps = static_cast<uint32_t*>(p32(a[0]));
  caps[0] = 1; caps[1] = 1000000;
  return 0;
}

} // namespace

void register_wow32_k32_misc() {
  reg32_custom("kernel32.dll", "FormatMessageW",          7, ms_FormatMessageW);
  reg32_custom("kernel32.dll", "FormatMessageA",          7, ms_FormatMessageA);
  reg32_custom("kernel32.dll", "GetStringTypeA",          5, ms_GetStringTypeA);
  reg32_custom("kernel32.dll", "LCMapStringA",            6, ms_LCMapStringA);
  reg32_custom("kernel32.dll", "IsDBCSLeadByte",          1, ms_IsDBCSLeadByte);
  reg32_custom("kernel32.dll", "MulDiv",                  3, ms_MulDiv);
  reg32_custom("kernel32.dll", "GetEnvironmentStrings",   0, ms_GetEnvironmentStringsA);
  reg32_custom("kernel32.dll", "GetEnvironmentStringsA",  0, ms_GetEnvironmentStringsA);
  reg32_custom("kernel32.dll", "FreeEnvironmentStringsA", 1, ms_FreeEnvironmentStringsA);
  reg32_custom("kernel32.dll", "GetConsoleCP",            0, ms_GetConsoleCP);
  reg32_custom("kernel32.dll", "GetConsoleOutputCP",      0, ms_GetConsoleCP);
  reg32_custom("kernel32.dll", "GetDateFormatW",          6, ms_GetDateFormatW);
  reg32_custom("kernel32.dll", "GetTimeFormatW",          6, ms_GetTimeFormatW);

  reg32_fwd("kernel32.dll", "GetDateFormatEx",            7);
  reg32_fwd("kernel32.dll", "GetTimeFormatEx",            6);
  reg32_fwd("kernel32.dll", "FileTimeToLocalFileTime",    2);
  reg32_fwd("kernel32.dll", "FileTimeToSystemTime",       2);
  reg32_fwd("kernel32.dll", "SystemTimeToFileTime",       2);
  reg32_fwd("kernel32.dll", "GetSystemTimePreciseAsFileTime", 1);
  reg32_fwd("kernel32.dll", "GetEnvironmentVariableW",    3);
  reg32_fwd("kernel32.dll", "SetEnvironmentVariableW",    2);
  reg32_fwd("kernel32.dll", "CompareStringEx",            9);
  reg32_fwd("kernel32.dll", "GetLocaleInfoEx",            4);
  reg32_fwd("kernel32.dll", "LCMapStringEx",              9);
  reg32_fwd("kernel32.dll", "GetUserDefaultLocaleName",   2);
  reg32_fwd("kernel32.dll", "IsValidLocaleName",          1);
  reg32_fwd("kernel32.dll", "GetUserDefaultUILanguage",   0);
  reg32_fwd("kernel32.dll", "GetThreadLocale",            0);
  reg32_fwd("kernel32.dll", "SetThreadLocale",            1);
  reg32_fwd("iphlpapi.dll", "if_nametoindex",             1);
  reg32_fwd("iphlpapi.dll", "if_indextoname",             2);

  reg32_custom("advapi32.dll", "RegOpenKeyExW",           5, ms_RegOpenKeyExW);
  reg32_custom("advapi32.dll", "RegOpenKeyExA",           5, ms_RegOpenKeyExA);
  reg32_custom("advapi32.dll", "RegOpenKeyW",             3, ms_RegOpenKeyW);
  reg32_custom("advapi32.dll", "RegOpenKeyA",             3, ms_RegOpenKeyA);
  reg32_custom("advapi32.dll", "RegCreateKeyExW",         9, ms_RegCreateKeyExW);
  reg32_custom("advapi32.dll", "RegCreateKeyExA",         9, ms_RegCreateKeyExA);
  reg32_custom("advapi32.dll", "RegCreateKeyW",           3, ms_RegCreateKeyW);
  reg32_custom("advapi32.dll", "RegCreateKeyA",           3, ms_RegCreateKeyA);
  reg32_custom("advapi32.dll", "RegQueryValueExW",        6, ms_RegQueryValueExW);
  reg32_custom("advapi32.dll", "RegQueryValueExA",        6, ms_RegQueryValueExA);
  reg32_custom("advapi32.dll", "RegSetValueExW",          6, ms_RegSetValueExW);
  reg32_custom("advapi32.dll", "RegSetValueExA",          6, ms_RegSetValueExA);
  reg32_custom("advapi32.dll", "RegSetValueA",            5, ms_RegSetValueA);
  reg32_custom("advapi32.dll", "RegDeleteValueW",         2, ms_RegDeleteValueW);
  reg32_custom("advapi32.dll", "RegDeleteValueA",         2, ms_RegDeleteValueA);
  reg32_custom("advapi32.dll", "RegQueryInfoKeyW",       12, ms_RegQueryInfoKey);
  reg32_custom("advapi32.dll", "RegQueryInfoKeyA",       12, ms_RegQueryInfoKey);
  reg32_custom("advapi32.dll", "RegEnumKeyExW",           8, ms_RegNoMoreItems);
  reg32_custom("advapi32.dll", "RegEnumKeyExA",           8, ms_RegNoMoreItems);
  reg32_custom("advapi32.dll", "RegEnumValueW",           8, ms_RegNoMoreItems);
  reg32_custom("advapi32.dll", "RegEnumValueA",           8, ms_RegNoMoreItems);
  reg32_custom("advapi32.dll", "RegCloseKey",             1, ms_RegCloseKey);
  reg32_custom("advapi32.dll", "RegFlushKey",             1, ms_RegFlushKey);
  reg32_custom("advapi32.dll", "OpenProcessToken",        3, ms_OpenToken);
  reg32_custom("advapi32.dll", "OpenThreadToken",         4, ms_OpenThreadToken);
  reg32_fwd("advapi32.dll",    "GetTokenInformation",     5);
  reg32_custom("advapi32.dll", "AllocateAndInitializeSid",11, ms_AllocateAndInitializeSid);
  reg32_custom("advapi32.dll", "EqualSid",                2, ms_Ret0);
  reg32_custom("advapi32.dll", "FreeSid",                 1, ms_FreeSid);
  reg32_custom("advapi32.dll", "ConvertSidToStringSidA",  2, ms_ConvertSidToStringSidA);
  reg32_custom("advapi32.dll", "ConvertSidToStringSidW",  2, ms_ConvertSidToStringSidW);
  reg32_custom("advapi32.dll", "LookupAccountNameA",      7, ms_LookupAccountNameA);
  reg32_custom("advapi32.dll", "LookupAccountNameW",      7, ms_LookupAccountNameA);
  reg32_custom("advapi32.dll", "LookupAccountSidA",       7, ms_LookupAccountSidA);
  reg32_custom("advapi32.dll", "LookupAccountSidW",       7, ms_LookupAccountSidA);
  reg32_custom("advapi32.dll", "RegDeleteKeyA",           2, ms_RegFlushKey);
  reg32_custom("advapi32.dll", "GetFileSecurityA",        5, ms_Ret0);
  reg32_custom("advapi32.dll", "GetFileSecurityW",        5, ms_Ret0);
  reg32_custom("advapi32.dll", "SetFileSecurityA",        3, ms_Ret1);
  reg32_custom("advapi32.dll", "SetFileSecurityW",        3, ms_Ret1);
  reg32_custom("advapi32.dll", "GetSecurityDescriptorDacl", 4, ms_Ret1);
  reg32_custom("advapi32.dll", "SetEntriesInAclA",        4, ms_RegFlushKey);
  reg32_custom("advapi32.dll", "OpenSCManagerA",          3, ms_Ret0);
  reg32_custom("advapi32.dll", "EnumServicesStatusW",     8, ms_Ret0);
  reg32_custom("advapi32.dll", "CloseServiceHandle",      1, ms_Ret1);
  reg32_custom("advapi32.dll", "CryptAcquireContextW",    5, ms_CryptAcquireContextW);
  reg32_custom("advapi32.dll", "CryptAcquireContextA",    5, ms_CryptAcquireContextW);
  reg32_custom("advapi32.dll", "CryptReleaseContext",     2, ms_CryptReleaseContext);
  reg32_custom("advapi32.dll", "CryptGenRandom",          3, ms_CryptGenRandom);
  reg32_custom("advapi32.dll", "CryptCreateHash",         5, ms_CryptCreateHash);
  reg32_custom("advapi32.dll", "CryptHashData",           4, ms_CryptHashData);
  reg32_custom("advapi32.dll", "CryptGetHashParam",       5, ms_CryptGetHashParam);
  reg32_custom("advapi32.dll", "CryptDestroyHash",        1, ms_CryptDestroyHash);
  reg32_fwd("bcrypt.dll",      "BCryptGenRandom",         4);

  reg32_fwd("kernel32.dll",    "GetPrivateProfileStringW",   6);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileStringA",   6);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileIntW",      4);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileIntA",      4);
  reg32_fwd("kernel32.dll",    "WritePrivateProfileStringW", 4);
  reg32_fwd("kernel32.dll",    "WritePrivateProfileStringA", 4);
  reg32_fwd("kernel32.dll",    "AllocConsole",               0);
  reg32_fwd("kernel32.dll",    "FreeConsole",                0);
  reg32_custom("kernel32.dll", "GlobalReAlloc",              3, ms_GlobalReAlloc);
  reg32_custom("kernel32.dll", "GetStringTypeExA",           5, ms_GetStringTypeExA);
  reg32_custom("kernel32.dll", "GetStringTypeExW",           5, ms_GetStringTypeExW);
  reg32_custom("kernel32.dll", "GetDateFormatA",             6, ms_GetDateFormatA);
  reg32_custom("kernel32.dll", "IsBadStringPtrA",            2, ms_Ret0);
  reg32_custom("kernel32.dll", "IsBadStringPtrW",            2, ms_Ret0);
  reg32_custom("kernel32.dll", "FreeResource",               1, ms_Ret0);
  reg32_custom("kernel32.dll", "VirtualLock",                2, ms_Ret1);
  reg32_custom("kernel32.dll", "VirtualUnlock",              2, ms_Ret1);
  reg32_custom("kernel32.dll", "TerminateThread",            2, ms_Ret1);
  reg32_custom("kernel32.dll", "PostQueuedCompletionStatus", 4, ms_Ret1);
  reg32_custom("kernel32.dll", "GlobalFindAtomA",            1, ms_Ret0);
  reg32_custom("kernel32.dll", "OpenEventA",                 3, ms_Ret0);
  reg32_custom("kernel32.dll", "OpenFileMappingW",           3, ms_Ret0);
  reg32_custom("kernel32.dll", "OpenThread",                 3, ms_Ret0);
  reg32_custom("kernel32.dll", "CreateToolhelp32Snapshot",   2, ms_CreateToolhelp32Snapshot);
  reg32_custom("kernel32.dll", "Process32First",             2, ms_Process32First);
  reg32_custom("kernel32.dll", "Process32Next",              2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Process32FirstW",            2, ms_Process32FirstW);
  reg32_custom("kernel32.dll", "Process32NextW",             2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Module32First",              2, ms_Module32First);
  reg32_custom("kernel32.dll", "Module32Next",               2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Module32FirstW",             2, ms_Module32FirstW);
  reg32_custom("kernel32.dll", "Module32NextW",              2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Thread32First",              2, ms_Thread32First);
  reg32_custom("kernel32.dll", "Thread32Next",               2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Heap32ListFirst",            2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Heap32ListNext",             2, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Heap32First",                3, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Heap32Next",                 1, ms_NoMoreFiles);
  reg32_custom("kernel32.dll", "Toolhelp32ReadProcessMemory",5, ms_Ret0);
  reg32_custom("kernel32.dll", "CheckRemoteDebuggerPresent", 2, ms_CheckRemoteDebuggerPresent);
  reg32_fwd("kernel32.dll",    "GetErrorMode",               0);
  reg32_custom("kernel32.dll", "CreateActCtxW",              1, ms_CreateActCtxW);
  reg32_custom("kernel32.dll", "ActivateActCtx",             2, ms_ActivateActCtx);
  reg32_custom("kernel32.dll", "DeactivateActCtx",           2, ms_Ret1);
  reg32_custom("kernel32.dll", "ReleaseActCtx",              1, ms_Ret0);

  reg32_custom("shell32.dll",  "CommandLineToArgvW",      2, ms_CommandLineToArgvW);
  reg32_custom("shell32.dll",  "SHGetKnownFolderPath",    4, ms_SHGetKnownFolderPath);
  reg32_custom("shell32.dll",  "SHGetSpecialFolderPathW", 4, ms_SHGetSpecialFolderPathW);
  reg32_custom("shell32.dll",  "SHGetSpecialFolderLocation", 3, ms_SHGetSpecialFolderLocation);
  reg32_custom("shell32.dll",  "SHGetPathFromIDListW",    2, ms_SHGetPathFromIDListW);
  reg32_custom("shell32.dll",  "DragAcceptFiles",         2, ms_DragAcceptFiles);
  reg32_fwd("shell32.dll",     "SHGetFolderPathW",        5);
  reg32_fwd("shell32.dll",     "SHGetFolderPathA",        5);
  reg32_fwd("shell32.dll",     "ShellExecuteW",           6);

  reg32_custom("ole32.dll",    "CoTaskMemAlloc",          1, ms_CoTaskMemAlloc);
  reg32_custom("ole32.dll",    "CoTaskMemFree",           1, ms_CoTaskMemFree);
  reg32_custom("ole32.dll",    "CoCreateInstance",        5, ms_CoCreateInstance);
  reg32_custom("ole32.dll",    "CoGetContextToken",       1, ms_CoGetContextToken);
  reg32_fwd("ole32.dll",       "CoGetApartmentType",      2);
  reg32_fwd("ole32.dll",       "CoCreateGuid",            1);

  reg32_custom("combase.dll",  "CoTaskMemAlloc",          1, ms_CoTaskMemAlloc);
  reg32_custom("combase.dll",  "CoTaskMemFree",           1, ms_CoTaskMemFree);
  reg32_custom("combase.dll",  "CoGetContextToken",       1, ms_CoGetContextToken);
  reg32_fwd("combase.dll",     "CoInitializeEx",          2);
  reg32_fwd("combase.dll",     "CoUninitialize",          0);
  reg32_fwd("combase.dll",     "CoGetApartmentType",      2);
  reg32_fwd("combase.dll",     "RoInitialize",            1);
  reg32_fwd("combase.dll",     "RoUninitialize",          0);

  reg32_custom("winmm.dll",    "timeGetDevCaps",          2, ms_timeGetDevCaps);
  for (const char* xi : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
    reg32_fwd(xi, "XInputGetState",              2);
    reg32_fwd(xi, "XInputSetState",              2);
    reg32_fwd(xi, "XInputGetCapabilities",       3);
    reg32_fwd(xi, "XInputEnable",                1);
    reg32_fwd(xi, "XInputGetBatteryInformation", 3);
  }
}

} // namespace urn::win32
