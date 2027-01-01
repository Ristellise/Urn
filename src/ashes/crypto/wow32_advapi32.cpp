#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/win64_ctx.hpp"

#include <cstring>
#include <sys/random.h>

namespace urn::win32 {

namespace {

HANDLE hkey32_to_64(uint32_t hk) {
  return (hk >= 0x80000000u)
      ? reinterpret_cast<HANDLE>(static_cast<uintptr_t>(static_cast<int32_t>(hk)))
      : unwrap_h32(hk);
}

uint32_t adv32_RegOpenKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegOpenKeyExW"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])), a[2], a[3], &out64) : 2;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t adv32_RegOpenKeyExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegOpenKeyExA"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])), a[2], a[3], &out64) : 2;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t adv32_RegOpenKeyW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[5] = {a[0], a[1], 0, 0x20019u, a[2]};
  return adv32_RegOpenKeyExW(ea, r);
}
uint32_t adv32_RegOpenKeyA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[5] = {a[0], a[1], 0, 0x20019u, a[2]};
  return adv32_RegOpenKeyExA(ea, r);
}

uint32_t adv32_RegCreateKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, LPWSTR, DWORD, DWORD, void*, HANDLE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegCreateKeyExW"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])), a[2], static_cast<LPWSTR>(p32(a[3])),
                    a[4], a[5], p32(a[6]), &out64, static_cast<DWORD*>(p32(a[8]))) : 2;
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t adv32_RegCreateKeyExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, LPSTR, DWORD, DWORD, void*, HANDLE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegCreateKeyExA"));
  HANDLE out64 = nullptr;
  LONG rc = fn ? fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])), a[2], static_cast<LPSTR>(p32(a[3])),
                    a[4], a[5], p32(a[6]), &out64, static_cast<DWORD*>(p32(a[8]))) : 2;
  if (a[7]) *static_cast<uint32_t*>(p32(a[7])) = (rc == 0 && out64) ? wrap_h32(out64) : 0u;
  return static_cast<uint32_t>(rc);
}
uint32_t adv32_RegCreateKeyW(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[9] = {a[0], a[1], 0, 0, 0, 0xF003Fu, 0, a[2], 0};
  return adv32_RegCreateKeyExW(ea, r);
}
uint32_t adv32_RegCreateKeyA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[9] = {a[0], a[1], 0, 0, 0, 0xF003Fu, 0, a[2], 0};
  return adv32_RegCreateKeyExA(ea, r);
}

uint32_t adv32_RegQueryValueExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryValueExW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<BYTE*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])))) : 2u;
}
uint32_t adv32_RegQueryValueExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryValueExA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<BYTE*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])))) : 2u;
}
uint32_t adv32_RegSetValueExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, DWORD, const BYTE*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegSetValueExW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])),
                                       a[2], a[3], static_cast<const BYTE*>(p32(a[4])), a[5])) : 2u;
}
uint32_t adv32_RegSetValueExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, DWORD, const BYTE*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegSetValueExA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])),
                                       a[2], a[3], static_cast<const BYTE*>(p32(a[4])), a[5])) : 2u;
}
uint32_t adv32_RegSetValueA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR, DWORD, LPCSTR, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegSetValueA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])),
                                       a[2], static_cast<LPCSTR>(p32(a[3])), a[4])) : 2u;
}
uint32_t adv32_RegDeleteKeyW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegDeleteKeyW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])))) : 0u;
}
uint32_t adv32_RegDeleteValueW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegDeleteValueW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCWSTR>(p32(a[1])))) : 2u;
}
uint32_t adv32_RegDeleteValueA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegDeleteValueA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPCSTR>(p32(a[1])))) : 2u;
}
uint32_t adv32_RegEnumKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, DWORD, LPWSTR, DWORD*, DWORD*, LPWSTR, DWORD*, FILETIME*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegEnumKeyExW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), a[1], static_cast<LPWSTR>(p32(a[2])),
                                       static_cast<DWORD*>(p32(a[3])), static_cast<DWORD*>(p32(a[4])),
                                       static_cast<LPWSTR>(p32(a[5])), static_cast<DWORD*>(p32(a[6])),
                                       static_cast<FILETIME*>(p32(a[7])))) : 259u;
}
uint32_t adv32_RegEnumKeyExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, DWORD, LPSTR, DWORD*, DWORD*, LPSTR, DWORD*, FILETIME*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegEnumKeyExA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), a[1], static_cast<LPSTR>(p32(a[2])),
                                       static_cast<DWORD*>(p32(a[3])), static_cast<DWORD*>(p32(a[4])),
                                       static_cast<LPSTR>(p32(a[5])), static_cast<DWORD*>(p32(a[6])),
                                       static_cast<FILETIME*>(p32(a[7])))) : 259u;
}
uint32_t adv32_RegEnumValueW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, DWORD, LPWSTR, DWORD*, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegEnumValueW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), a[1], static_cast<LPWSTR>(p32(a[2])),
                                       static_cast<DWORD*>(p32(a[3])), static_cast<DWORD*>(p32(a[4])),
                                       static_cast<DWORD*>(p32(a[5])), static_cast<BYTE*>(p32(a[6])),
                                       static_cast<DWORD*>(p32(a[7])))) : 259u;
}
uint32_t adv32_RegEnumValueA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, DWORD, LPSTR, DWORD*, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegEnumValueA"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), a[1], static_cast<LPSTR>(p32(a[2])),
                                       static_cast<DWORD*>(p32(a[3])), static_cast<DWORD*>(p32(a[4])),
                                       static_cast<DWORD*>(p32(a[5])), static_cast<BYTE*>(p32(a[6])),
                                       static_cast<DWORD*>(p32(a[7])))) : 259u;
}
uint32_t adv32_RegQueryInfoKeyW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPWSTR, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*,
                                 DWORD*, DWORD*, DWORD*, DWORD*, FILETIME*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryInfoKeyW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), static_cast<LPWSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<DWORD*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])),
                                       static_cast<DWORD*>(p32(a[6])), static_cast<DWORD*>(p32(a[7])),
                                       static_cast<DWORD*>(p32(a[8])), static_cast<DWORD*>(p32(a[9])),
                                       static_cast<DWORD*>(p32(a[10])), static_cast<FILETIME*>(p32(a[11])))) : 2u;
}
uint32_t adv32_RegQueryInfoKeyA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPWSTR, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*,
                                 DWORD*, DWORD*, DWORD*, DWORD*, FILETIME*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryInfoKeyW"));
  return fn ? static_cast<uint32_t>(fn(hkey32_to_64(a[0]), nullptr, nullptr, nullptr,
                                       static_cast<DWORD*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])),
                                       static_cast<DWORD*>(p32(a[6])), static_cast<DWORD*>(p32(a[7])),
                                       static_cast<DWORD*>(p32(a[8])), static_cast<DWORD*>(p32(a[9])),
                                       static_cast<DWORD*>(p32(a[10])), static_cast<FILETIME*>(p32(a[11])))) : 2u;
}
uint32_t adv32_RegCloseKey(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] < 0x80000000u) release_h32(a[0]);
  return 0;
}

uint32_t adv32_InitializeSecurityDescriptor(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::memset(p32(a[0]), 0, 20);
  *static_cast<uint8_t*>(p32(a[0])) = static_cast<uint8_t>(a[1]);
  return 1;
}
uint32_t adv32_SetSecurityDescriptorDacl(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? 1u : 0u;
}
uint32_t adv32_SystemFunction036(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0) return 1;
  auto* dst = static_cast<uint8_t*>(p32(a[0]));
  size_t rem = a[1];
  while (rem > 0) {
    ssize_t r = ::getrandom(dst, rem, 0);
    if (r <= 0) return 0;
    dst += r; rem -= static_cast<size_t>(r);
  }
  return 1;
}

uint32_t adv32_OpenToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0x00700001u;
  return 1;
}
uint32_t adv32_OpenThreadToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0x00700002u;
  return 1;
}
uint32_t adv32_GetTokenInformation(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cls = a[1], buf_va = a[2], len = a[3];
  auto* ret_len = a[4] ? static_cast<uint32_t*>(p32(a[4])) : nullptr;
  auto write_sid = [](uint8_t* s, uint32_t rid) {
    std::memset(s, 0, 12);
    s[0] = 1; s[1] = 1; s[7] = 5;
    std::memcpy(s + 8, &rid, 4);
  };
  if (cls == 1 /*TokenUser*/ || cls == 25 /*TokenIntegrityLevel*/) {
    constexpr uint32_t kNeed = 8 + 12; // 32-bit SID_AND_ATTRIBUTES (8B) + 12B SID
    if (ret_len) *ret_len = kNeed;
    if (!buf_va || len < kNeed) { cpu::set_last_error(122); return 0; }
    auto* b = static_cast<uint8_t*>(p32(buf_va));
    std::memset(b, 0, kNeed);
    uint32_t sid_va = buf_va + 8u;
    std::memcpy(b, &sid_va, 4);
    write_sid(b + 8, (cls == 25) ? 0x2000u : 1000u);
    return 1;
  }
  if (cls == 4 /*TokenOwner*/ || cls == 5 /*TokenPrimaryGroup*/) {
    constexpr uint32_t kNeed = 4 + 12;
    if (ret_len) *ret_len = kNeed;
    if (!buf_va || len < kNeed) { cpu::set_last_error(122); return 0; }
    auto* b = static_cast<uint8_t*>(p32(buf_va));
    std::memset(b, 0, kNeed);
    uint32_t sid_va = buf_va + 4u;
    std::memcpy(b, &sid_va, 4);
    write_sid(b + 4, 1000u);
    return 1;
  }
  if (cls == 2 /*TokenGroups*/ || cls == 3 /*TokenPrivileges*/) {
    constexpr uint32_t kNeed = 16;
    if (ret_len) *ret_len = kNeed;
    if (!buf_va || len < kNeed) { cpu::set_last_error(122); return 0; }
    std::memset(p32(buf_va), 0, kNeed);
    return 1;
  }
  if (cls == 12 || cls == 18 || cls == 20 || cls == 24) {
    if (ret_len) *ret_len = 4;
    if (!buf_va || len < 4) { cpu::set_last_error(122); return 0; }
    uint32_t val = (cls == 12 || cls == 18) ? 1u : 0u;
    *static_cast<uint32_t*>(p32(buf_va)) = val;
    return 1;
  }
  if (ret_len) *ret_len = 0;
  cpu::set_last_error(87);
  return 0;
}
uint32_t adv32_AllocateAndInitializeSid(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[10]) *static_cast<uint32_t*>(p32(a[10])) = to32(low32_calloc(1, 32));
  return 1;
}
uint32_t adv32_FreeSid(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[0])); return 0; }
uint32_t adv32_ConvertSidToStringSidA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const char kSid[] = "S-1-5-21-0-0-0-1000";
  auto* p = static_cast<char*>(low32_malloc(sizeof(kSid)));
  if (!p) return 0;
  std::memcpy(p, kSid, sizeof(kSid));
  *static_cast<uint32_t*>(p32(a[1])) = to32(p);
  return 1;
}
uint32_t adv32_ConvertSidToStringSidW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  const char16_t kSid[] = u"S-1-5-21-0-0-0-1000";
  auto* p = static_cast<char16_t*>(low32_malloc(sizeof(kSid)));
  if (!p) return 0;
  std::memcpy(p, kSid, sizeof(kSid));
  *static_cast<uint32_t*>(p32(a[1])) = to32(p);
  return 1;
}
uint32_t adv32_LookupAccountNameA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) {
    auto* cbs = static_cast<uint32_t*>(p32(a[3]));
    if (!a[2] || *cbs < 16) {
      *cbs = 16;
      if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 8;
      cpu::set_last_error(122);
      return 0;
    }
    std::memset(p32(a[2]), 0, 16);
    static_cast<uint8_t*>(p32(a[2]))[0] = 1;
    *cbs = 16;
  }
  if (a[4] && a[5] && *static_cast<uint32_t*>(p32(a[5])) >= 7) {
    std::strcpy(static_cast<char*>(p32(a[4])), "URN-PC");
    *static_cast<uint32_t*>(p32(a[5])) = 6;
  }
  if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = 1;
  return 1;
}
uint32_t adv32_LookupAccountSidA(const uint32_t* a, cpu::Guest32Regs*) {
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

uint32_t adv32_CryptAcquireContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x00C87001u;
  return 1;
}
uint32_t adv32_CryptGenRandom(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, BYTE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptGenRandom"));
  return fn ? static_cast<uint32_t>(fn(nullptr, a[1], static_cast<BYTE*>(p32(a[2])))) : 0;
}
uint32_t adv32_CryptCreateHash(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, HANDLE, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptCreateHash"));
  HANDLE h64 = nullptr;
  BOOL ok = fn ? fn(nullptr, a[1], nullptr, a[3], &h64) : 0;
  if (ok && a[4]) *static_cast<uint32_t*>(p32(a[4])) = wrap_h32(h64);
  return static_cast<uint32_t>(ok);
}
uint32_t adv32_CryptHashData(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, const BYTE*, DWORD, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptHashData"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<const BYTE*>(p32(a[1])), a[2], a[3])) : 0;
}
uint32_t adv32_CryptGetHashParam(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, BYTE*, DWORD*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptGetHashParam"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1], static_cast<BYTE*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])), a[4])) : 0;
}
uint32_t adv32_CryptDestroyHash(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptDestroyHash"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}
uint32_t adv32_CryptDeriveKey(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, HANDLE, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptDeriveKey"));
  HANDLE h64 = nullptr;
  BOOL ok = fn ? fn(nullptr, a[1], unwrap_h32(a[2]), a[3], &h64) : 0;
  if (ok && a[4]) *static_cast<uint32_t*>(p32(a[4])) = wrap_h32(h64);
  return static_cast<uint32_t>(ok);
}
uint32_t adv32_CryptDecrypt(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, HANDLE, BOOL, DWORD, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptDecrypt"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1] ? unwrap_h32(a[1]) : nullptr,
                                       a[2], a[3], static_cast<BYTE*>(p32(a[4])),
                                       static_cast<DWORD*>(p32(a[5])))) : 0;
}
uint32_t adv32_CryptEncrypt(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, HANDLE, BOOL, DWORD, BYTE*, DWORD*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptEncrypt"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1] ? unwrap_h32(a[1]) : nullptr,
                                       a[2], a[3], static_cast<BYTE*>(p32(a[4])),
                                       static_cast<DWORD*>(p32(a[5])), a[6])) : 0;
}
uint32_t adv32_CryptDestroyKey(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptDestroyKey"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}

uint32_t adv32_Ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t adv32_Ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

} // namespace

void register_wow32_advapi32() {
  reg32_custom("advapi32.dll", "RegOpenKeyExW",              5, adv32_RegOpenKeyExW);
  reg32_custom("advapi32.dll", "RegOpenKeyExA",              5, adv32_RegOpenKeyExA);
  reg32_custom("advapi32.dll", "RegOpenKeyW",                3, adv32_RegOpenKeyW);
  reg32_custom("advapi32.dll", "RegOpenKeyA",                3, adv32_RegOpenKeyA);
  reg32_custom("advapi32.dll", "RegCreateKeyExW",            9, adv32_RegCreateKeyExW);
  reg32_custom("advapi32.dll", "RegCreateKeyExA",            9, adv32_RegCreateKeyExA);
  reg32_custom("advapi32.dll", "RegCreateKeyW",              3, adv32_RegCreateKeyW);
  reg32_custom("advapi32.dll", "RegCreateKeyA",              3, adv32_RegCreateKeyA);
  reg32_custom("advapi32.dll", "RegQueryValueExW",           6, adv32_RegQueryValueExW);
  reg32_custom("advapi32.dll", "RegQueryValueExA",           6, adv32_RegQueryValueExA);
  reg32_custom("advapi32.dll", "RegSetValueExW",             6, adv32_RegSetValueExW);
  reg32_custom("advapi32.dll", "RegSetValueExA",             6, adv32_RegSetValueExA);
  reg32_custom("advapi32.dll", "RegSetValueA",               5, adv32_RegSetValueA);
  reg32_custom("advapi32.dll", "RegDeleteKeyW",              2, adv32_RegDeleteKeyW);
  reg32_custom("advapi32.dll", "RegDeleteKeyA",              2, adv32_Ret0);
  reg32_custom("advapi32.dll", "RegDeleteValueW",            2, adv32_RegDeleteValueW);
  reg32_custom("advapi32.dll", "RegDeleteValueA",            2, adv32_RegDeleteValueA);
  reg32_custom("advapi32.dll", "RegEnumKeyExW",              8, adv32_RegEnumKeyExW);
  reg32_custom("advapi32.dll", "RegEnumKeyExA",              8, adv32_RegEnumKeyExA);
  reg32_custom("advapi32.dll", "RegEnumValueW",              8, adv32_RegEnumValueW);
  reg32_custom("advapi32.dll", "RegEnumValueA",              8, adv32_RegEnumValueA);
  reg32_custom("advapi32.dll", "RegQueryInfoKeyW",          12, adv32_RegQueryInfoKeyW);
  reg32_custom("advapi32.dll", "RegQueryInfoKeyA",          12, adv32_RegQueryInfoKeyA);
  reg32_custom("advapi32.dll", "RegCloseKey",                1, adv32_RegCloseKey);
  reg32_custom("advapi32.dll", "RegFlushKey",                1, adv32_Ret0);

  reg32_custom("advapi32.dll", "InitializeSecurityDescriptor", 2, adv32_InitializeSecurityDescriptor);
  reg32_custom("advapi32.dll", "SetSecurityDescriptorDacl",  4, adv32_SetSecurityDescriptorDacl);
  reg32_custom("advapi32.dll", "SystemFunction036",          2, adv32_SystemFunction036);
  reg32_custom("advapi32.dll", "OpenProcessToken",           3, adv32_OpenToken);
  reg32_custom("advapi32.dll", "OpenThreadToken",            4, adv32_OpenThreadToken);
  reg32_custom("advapi32.dll", "GetTokenInformation",        5, adv32_GetTokenInformation);
  reg32_custom("advapi32.dll", "AdjustTokenPrivileges",      6, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t {
    cpu::set_last_error(0);
    return 1u;
  });
  reg32_custom("advapi32.dll", "DuplicateTokenEx",           6, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 0xCAFE0001u;
    return 1u;
  });
  reg32_custom("advapi32.dll", "GetSecurityDescriptorOwner", 3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0u;
    if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0u;
    return 1u;
  });
  reg32_custom("advapi32.dll", "ImpersonateLoggedOnUser",    1, adv32_Ret1);
  reg32_custom("advapi32.dll", "IsValidSid",                 1, adv32_Ret1);
  reg32_custom("advapi32.dll", "LookupPrivilegeValueA",      3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[2]) { auto* l = static_cast<uint32_t*>(p32(a[2])); l[0] = 1u; l[1] = 0u; }
    return 1u;
  });
  reg32_custom("advapi32.dll", "LookupPrivilegeValueW",      3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[2]) { auto* l = static_cast<uint32_t*>(p32(a[2])); l[0] = 1u; l[1] = 0u; }
    return 1u;
  });
  reg32_custom("advapi32.dll", "RevertToSelf",               0, adv32_Ret1);
  reg32_custom("advapi32.dll", "AllocateAndInitializeSid",  11, adv32_AllocateAndInitializeSid);
  reg32_custom("advapi32.dll", "EqualSid",                   2, adv32_Ret0);
  reg32_custom("advapi32.dll", "FreeSid",                    1, adv32_FreeSid);
  reg32_custom("advapi32.dll", "ConvertSidToStringSidA",     2, adv32_ConvertSidToStringSidA);
  reg32_custom("advapi32.dll", "ConvertSidToStringSidW",     2, adv32_ConvertSidToStringSidW);
  reg32_custom("advapi32.dll", "LookupAccountNameA",         7, adv32_LookupAccountNameA);
  reg32_custom("advapi32.dll", "LookupAccountNameW",         7, adv32_LookupAccountNameA);
  reg32_custom("advapi32.dll", "LookupAccountSidA",          7, adv32_LookupAccountSidA);
  reg32_custom("advapi32.dll", "LookupAccountSidW",          7, adv32_LookupAccountSidA);
  reg32_fwd("advapi32.dll",    "GetUserNameW",               2);
  reg32_fwd("advapi32.dll",    "GetUserNameA",               2);
  reg32_custom("advapi32.dll", "GetFileSecurityA",           5, adv32_Ret0);
  reg32_custom("advapi32.dll", "GetFileSecurityW",           5, adv32_Ret0);
  reg32_custom("advapi32.dll", "SetFileSecurityA",           3, adv32_Ret1);
  reg32_custom("advapi32.dll", "SetFileSecurityW",           3, adv32_Ret1);
  reg32_custom("advapi32.dll", "SetEntriesInAclA",           4, adv32_Ret0);
  reg32_custom("advapi32.dll", "OpenSCManagerA",             3, adv32_Ret0);
  reg32_custom("advapi32.dll", "EnumServicesStatusW",        8, adv32_Ret0);
  reg32_custom("advapi32.dll", "CloseServiceHandle",         1, adv32_Ret1);

  reg32_custom("advapi32.dll", "CryptAcquireContextW",       5, adv32_CryptAcquireContext);
  reg32_custom("advapi32.dll", "CryptAcquireContextA",       5, adv32_CryptAcquireContext);
  reg32_custom("advapi32.dll", "CryptReleaseContext",        2, adv32_Ret1);
  reg32_custom("advapi32.dll", "CryptGenRandom",             3, adv32_CryptGenRandom);
  reg32_custom("advapi32.dll", "CryptCreateHash",            5, adv32_CryptCreateHash);
  reg32_custom("advapi32.dll", "CryptHashData",              4, adv32_CryptHashData);
  reg32_custom("advapi32.dll", "CryptGetHashParam",          5, adv32_CryptGetHashParam);
  reg32_custom("advapi32.dll", "CryptDestroyHash",           1, adv32_CryptDestroyHash);
  reg32_custom("advapi32.dll", "CryptDeriveKey",             5, adv32_CryptDeriveKey);
  reg32_custom("advapi32.dll", "CryptDecrypt",               6, adv32_CryptDecrypt);
  reg32_custom("advapi32.dll", "CryptEncrypt",               7, adv32_CryptEncrypt);
  reg32_custom("advapi32.dll", "CryptDestroyKey",            1, adv32_CryptDestroyKey);
  reg32_fwd("advapi32.dll",    "IsTextUnicode",              3);
  reg32_fwd("bcrypt.dll",      "BCryptGenRandom",            4);
}

} // namespace urn::win32
