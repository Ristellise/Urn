#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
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
uint32_t ms_IsDBCSLeadByteEx(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cp = a[0];
  uint8_t c = static_cast<uint8_t>(a[1] & 0xFFu);
  if (cp == 0 || cp == 932) return ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) ? 1u : 0u;
  if (cp == 936 || cp == 949 || cp == 950) return (c >= 0x81 && c <= 0xFE) ? 1u : 0u;
  return 0u;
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

uint32_t ms_GetTimeFormatA(const uint32_t* a, cpu::Guest32Regs*) {
  const char t[] = "12:00:00";
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return sizeof(t);
  uint32_t c = static_cast<uint32_t>(std::min<size_t>(sizeof(t) - 1, a[5] - 1));
  std::memcpy(p32(a[4]), t, c);
  static_cast<char*>(p32(a[4]))[c] = '\0';
  return c + 1;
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

} // namespace

void register_wow32_k32_str_nls() {
  reg32_custom("kernel32.dll", "FormatMessageW",          7, ms_FormatMessageW);
  reg32_custom("kernel32.dll", "FormatMessageA",          7, ms_FormatMessageA);
  reg32_custom("kernel32.dll", "GetStringTypeA",          5, ms_GetStringTypeA);
  reg32_custom("kernel32.dll", "LCMapStringA",            6, ms_LCMapStringA);
  reg32_custom("kernel32.dll", "IsDBCSLeadByte",          1, ms_IsDBCSLeadByte);
  reg32_custom("kernel32.dll", "IsDBCSLeadByteEx",        2, ms_IsDBCSLeadByteEx);
  reg32_custom("kernel32.dll", "MulDiv",                  3, ms_MulDiv);
  reg32_custom("kernel32.dll", "GetEnvironmentStrings",   0, ms_GetEnvironmentStringsA);
  reg32_custom("kernel32.dll", "GetEnvironmentStringsA",  0, ms_GetEnvironmentStringsA);
  reg32_custom("kernel32.dll", "FreeEnvironmentStringsA", 1, ms_FreeEnvironmentStringsA);
  reg32_custom("kernel32.dll", "GetConsoleCP",            0, ms_GetConsoleCP);
  reg32_custom("kernel32.dll", "GetConsoleOutputCP",      0, ms_GetConsoleCP);
  reg32_custom("kernel32.dll", "GetDateFormatW",          6, ms_GetDateFormatW);
  reg32_custom("kernel32.dll", "GetTimeFormatW",          6, ms_GetTimeFormatW);
  reg32_custom("kernel32.dll", "GetTimeFormatA",          6, ms_GetTimeFormatA);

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

  reg32_fwd("kernel32.dll",    "GetPrivateProfileStringW",   6);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileStringA",   6);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileIntW",      4);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileIntA",      4);
  reg32_fwd("kernel32.dll",    "WritePrivateProfileStringW", 4);
  reg32_fwd("kernel32.dll",    "WritePrivateProfileStringA", 4);
  reg32_fwd("kernel32.dll",    "GetConsoleProcessList",      2);
  reg32_fwd("kernel32.dll",    "GetConsoleTitleW",           2);
  reg32_fwd("kernel32.dll",    "GetConsoleTitleA",           2);
  reg32_fwd("kernel32.dll",    "SetConsoleTitleW",           1);
  reg32_fwd("kernel32.dll",    "SetConsoleTitleA",           1);
  reg32_fwd("kernel32.dll",    "SetConsoleMode",             2);
  reg32_fwd("kernel32.dll",    "GetNumberOfConsoleInputEvents", 2);
  reg32_fwd("kernel32.dll",    "ReadConsoleInputA",          4);
  reg32_fwd("kernel32.dll",    "ReadConsoleInputW",          4);
  reg32_fwd("kernel32.dll",    "PeekConsoleInputA",          4);
  reg32_fwd("kernel32.dll",    "PeekConsoleInputW",          4);
  reg32_fwd("kernel32.dll",    "ReadConsoleA",               5);
  reg32_fwd("kernel32.dll",    "ReadConsoleW",               5);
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
}

} // namespace urn::win32
