#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <spawn.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern char** environ;

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

void* host64_fn(const char* dll, const char* fn) {
  auto* m = Runtime::instance().find_loaded_module(dll);
  return m ? Runtime::instance().get_proc_address(m, fn, 0, false, false) : nullptr;
}

// ---------------------------------------------------------------------------
// 32-bit advapi32.dll registry / security / RtlGenRandom (9 functions)
// ---------------------------------------------------------------------------
uint32_t w32_RegCreateKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  // LONG RegCreateKeyExW(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD, REGSAM, SA*, PHKEY, LPDWORD)
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPCWSTR, DWORD, LPWSTR, DWORD, DWORD, void*, HANDLE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(host64_fn("advapi32.dll", "RegCreateKeyExW"));
  HANDLE out64 = nullptr;
  LONG r = fn ? fn(unwrap_h32(a[0]), static_cast<LPCWSTR>(p32(a[1])), a[2],
                   static_cast<LPWSTR>(p32(a[3])), a[4], a[5], p32(a[6]),
                   a[7] ? &out64 : nullptr, static_cast<DWORD*>(p32(a[8]))) : 2;
  if (r == 0 && a[7]) *static_cast<uint32_t*>(p32(a[7])) = wrap_h32(out64);
  return static_cast<uint32_t>(r);
}

uint32_t w32_RegSetValueExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPCWSTR, DWORD, DWORD, const uint8_t*, DWORD);
  auto fn = reinterpret_cast<Fn>(host64_fn("advapi32.dll", "RegSetValueExW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<LPCWSTR>(p32(a[1])),
                                       a[2], a[3], static_cast<const uint8_t*>(p32(a[4])), a[5])) : 2;
}

uint32_t w32_RegDeleteKeyW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(host64_fn("advapi32.dll", "RegDeleteKeyW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<LPCWSTR>(p32(a[1])))) : 2;
}

uint32_t w32_RegDeleteValueW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(host64_fn("advapi32.dll", "RegDeleteValueW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<LPCWSTR>(p32(a[1])))) : 2;
}

uint32_t w32_RegEnumKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, DWORD, LPWSTR, DWORD*, DWORD*, LPWSTR, DWORD*, FILETIME*);
  auto fn = reinterpret_cast<Fn>(host64_fn("advapi32.dll", "RegEnumKeyExW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1], static_cast<LPWSTR>(p32(a[2])),
                                       static_cast<DWORD*>(p32(a[3])), static_cast<DWORD*>(p32(a[4])),
                                       static_cast<LPWSTR>(p32(a[5])), static_cast<DWORD*>(p32(a[6])),
                                       static_cast<FILETIME*>(p32(a[7])))) : 259;
}

uint32_t w32_RegQueryInfoKeyW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPWSTR, DWORD*, DWORD*, DWORD*, DWORD*, DWORD*,
                                DWORD*, DWORD*, DWORD*, DWORD*, FILETIME*);
  auto fn = reinterpret_cast<Fn>(host64_fn("advapi32.dll", "RegQueryInfoKeyW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<LPWSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<DWORD*>(p32(a[4])), static_cast<DWORD*>(p32(a[5])),
                                       static_cast<DWORD*>(p32(a[6])), static_cast<DWORD*>(p32(a[7])),
                                       static_cast<DWORD*>(p32(a[8])), static_cast<DWORD*>(p32(a[9])),
                                       static_cast<DWORD*>(p32(a[10])), static_cast<FILETIME*>(p32(a[11])))) : 2;
}

uint32_t w32_InitializeSecurityDescriptor(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::memset(p32(a[0]), 0, 20);
  *static_cast<uint8_t*>(p32(a[0])) = static_cast<uint8_t>(a[1]);
  return 1;
}

uint32_t w32_SetSecurityDescriptorDacl(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? 1 : 0;
}

uint32_t w32_SystemFunction036(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOLEAN RtlGenRandom(PVOID buf, ULONG len)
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

// ---------------------------------------------------------------------------
// 32-bit dbghelp.dll!MiniDumpWriteDump
// ---------------------------------------------------------------------------
uint32_t w32_MiniDumpWriteDump(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
  auto fn = reinterpret_cast<Fn>(host64_fn("dbghelp.dll", "MiniDumpWriteDump"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1], unwrap_h32(a[2]),
                                       static_cast<int>(a[3]), p32(a[4]), p32(a[5]), p32(a[6]))) : 0;
}

// ---------------------------------------------------------------------------
// 32-bit kernel32.dll remaining 47 functions
// ---------------------------------------------------------------------------
uint32_t w32_CreatePipe(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  int fds[2] = {-1, -1};
  if (::pipe2(fds, O_CLOEXEC) != 0) return 0;
  *static_cast<uint32_t*>(p32(a[0])) = wrap_h32(register_host_fd_handle(fds[0], "pipe:r"));
  *static_cast<uint32_t*>(p32(a[1])) = wrap_h32(register_host_fd_handle(fds[1], "pipe:w"));
  return 1;
}

uint32_t w32_PeekNamedPipe(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, void*, DWORD, DWORD*, DWORD*, DWORD*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "PeekNamedPipe"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), a[2],
                                       static_cast<DWORD*>(p32(a[3])), static_cast<DWORD*>(p32(a[4])),
                                       static_cast<DWORD*>(p32(a[5])))) : 0;
}

uint32_t w32_CreateProcessW(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL CreateProcessW(app, cmd, psa, tsa, inherit, flags, env, cwd, si, pi)
  std::string cmd;
  if (a[1]) cmd = utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1])))));
  else if (a[0]) cmd = utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0])))));
  URN_INFO("k32_32", "CreateProcessW('%s')", cmd.c_str());
  cpu::set_last_error(kErrorFileNotFound);
  return 0;
}

uint32_t w32_GetExitCodeThread(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, DWORD*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "GetExitCodeThread"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<DWORD*>(p32(a[1])))) : 0;
}

uint32_t w32_FatalAppExitA(const uint32_t* a, cpu::Guest32Regs*) {
  URN_ERROR("k32_32", "FatalAppExitA: %s", a[1] ? static_cast<const char*>(p32(a[1])) : "");
  std::_Exit(1);
}

struct FindDataW {
  DWORD dwFileAttributes;
  FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
  DWORD nFileSizeHigh, nFileSizeLow, dwReserved0, dwReserved1;
  char16_t cFileName[260];
  char16_t cAlternateFileName[14];
};

uint32_t w32_FindFirstFileExW(const uint32_t* a, cpu::Guest32Regs*) {
  // HANDLE FindFirstFileExW(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags)
  using Fn = HANDLE (URN_MS_ABI*)(LPCWSTR, FindDataW*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "FindFirstFileW"));
  HANDLE h = fn ? fn(static_cast<LPCWSTR>(p32(a[0])), static_cast<FindDataW*>(p32(a[2]))) : kInvalidHandle;
  return (h == kInvalidHandle) ? 0xFFFFFFFFu : wrap_h32(h);
}

void find_data_w_to_a(const FindDataW& w, uint8_t* dst32) {
  std::memset(dst32, 0, 320); // sizeof(WIN32_FIND_DATAA) = 320
  std::memcpy(dst32, &w, 44); // attributes + 3 FILETIMEs + sizes + reserved (identical!)
  std::string fn = utf::utf16_to_utf8(std::u16string_view(w.cFileName, w16len(w.cFileName)));
  std::strncpy(reinterpret_cast<char*>(dst32 + 44), fn.c_str(), 259);
}

uint32_t w32_FindFirstFileExA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[2]) return 0xFFFFFFFFu;
  std::u16string wp = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  FindDataW fd{};
  using Fn = HANDLE (URN_MS_ABI*)(LPCWSTR, FindDataW*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "FindFirstFileW"));
  HANDLE h = fn ? fn(wp.c_str(), &fd) : kInvalidHandle;
  if (h == kInvalidHandle) return 0xFFFFFFFFu;
  find_data_w_to_a(fd, static_cast<uint8_t*>(p32(a[2])));
  return wrap_h32(h);
}

uint32_t w32_FindNextFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  FindDataW fd{};
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, FindDataW*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "FindNextFileW"));
  BOOL ok = fn ? fn(unwrap_h32(a[0]), &fd) : 0;
  if (ok) find_data_w_to_a(fd, static_cast<uint8_t*>(p32(a[1])));
  return ok;
}

uint32_t w32_SearchPathW(const uint32_t* a, cpu::Guest32Regs*) {
  // DWORD SearchPathW(lpPath, lpFileName, lpExtension, nBufferLength, lpBuffer, lpFilePart)
  if (!a[1]) return 0;
  std::string fn = utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1])))));
  std::string ext = a[2] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[2])), w16len(static_cast<LPCWSTR>(p32(a[2]))))) : "";
  if (!ext.empty() && fn.find('.') == std::string::npos) fn += ext;
  std::string base = a[0] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0])))))
                          : Runtime::instance().vfs.current_win_dir();
  if (!base.empty() && base.back() != '\\' && base.back() != '/') base.push_back('\\');
  std::string cand = base + fn;
  std::error_code ec;
  if (!fs::exists(Runtime::instance().vfs.to_host_path(cand, false), ec)) {
    cpu::set_last_error(kErrorFileNotFound);
    return 0;
  }
  std::u16string w = utf::utf8_to_utf16(cand);
  if (!a[4] || a[3] <= w.size()) return static_cast<uint32_t>(w.size() + 1);
  auto* dst = static_cast<char16_t*>(p32(a[4]));
  std::memcpy(dst, w.data(), (w.size() + 1) * sizeof(char16_t));
  if (a[5]) {
    size_t sl = w.find_last_of(u"\\/");
    *static_cast<uint32_t*>(p32(a[5])) = to32(dst + (sl == std::u16string::npos ? 0 : sl + 1));
  }
  return static_cast<uint32_t>(w.size());
}

uint32_t w32_DeviceIoControl(const uint32_t*, cpu::Guest32Regs*) {
  cpu::set_last_error(1 /*ERROR_INVALID_FUNCTION*/);
  return 0;
}

uint32_t w32_SetEnvironmentVariableA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::u16string wn = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  std::u16string wv = a[1] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[1]))) : std::u16string{};
  using Fn = BOOL (URN_MS_ABI*)(LPCWSTR, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "SetEnvironmentVariableW"));
  return fn ? static_cast<uint32_t>(fn(wn.c_str(), a[1] ? wv.c_str() : nullptr)) : 0;
}

uint32_t w32_EnumSystemLocalesA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* buf = static_cast<char*>(low32_malloc(16));
  for (const char* s : {"00000409", "00000411", "00000804"}) {
    std::strcpy(buf, s);
    uint32_t ca[1] = {to32(buf)};
    if (cpu::call_guest32(a[0], ca, 1) == 0) break;
  }
  low32_free(buf);
  return 1;
}

uint32_t w32_EnumSystemLocalesW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* buf = static_cast<char16_t*>(low32_malloc(32));
  for (const char16_t* s : {u"00000409", u"00000411", u"00000804"}) {
    std::memcpy(buf, s, 9 * sizeof(char16_t));
    uint32_t ca[1] = {to32(buf)};
    if (cpu::call_guest32(a[0], ca, 1) == 0) break;
  }
  low32_free(buf);
  return 1;
}

uint32_t w32_IsValidLocale(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_GetSystemDefaultUILanguage(const uint32_t*, cpu::Guest32Regs*) { return 0x0411u; }
uint32_t w32_LoadLibraryExA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  using Fn = HMODULE (URN_MS_ABI*)(LPCSTR);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "LoadLibraryA"));
  HMODULE m = fn ? fn(static_cast<LPCSTR>(p32(a[0]))) : nullptr;
  return to32(m);
}
uint32_t w32_FreeLibraryAndExitThread(const uint32_t* a, cpu::Guest32Regs*) {
  using ExFn = void (URN_MS_ABI*)(DWORD);
  if (auto fn = reinterpret_cast<ExFn>(host64_fn("kernel32.dll", "ExitThread"))) fn(a[1]);
  return 0;
}
uint32_t w32_FlushInstructionCache(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t w32_MapViewOfFileEx(const uint32_t* a, cpu::Guest32Regs*) {
  // LPVOID MapViewOfFileEx(hMap, access, offHi, offLo, bytes, baseAddr) -> forward to MapViewOfFile
  using Fn = LPVOID (URN_MS_ABI*)(HANDLE, DWORD, DWORD, DWORD, size_t);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "MapViewOfFile"));
  void* view = fn ? fn(unwrap_h32(a[0]), a[1], a[2], a[3], a[4]) : nullptr;
  if (!view) return 0;
  if (is_low32_ptr(view)) return to32(view);
  size_t sz = a[4] ? a[4] : 65536;
  void* low = low32_malloc(sz);
  if (low) std::memcpy(low, view, sz);
  return to32(low);
}

struct MEMORY_BASIC_INFORMATION32 {
  uint32_t BaseAddress;
  uint32_t AllocationBase;
  uint32_t AllocationProtect;
  uint32_t RegionSize;
  uint32_t State;
  uint32_t Protect;
  uint32_t Type;
};
static_assert(sizeof(MEMORY_BASIC_INFORMATION32) == 28);

uint32_t w32_VirtualQuery(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] < sizeof(MEMORY_BASIC_INFORMATION32)) return 0;
  auto* mbi = static_cast<MEMORY_BASIC_INFORMATION32*>(p32(a[1]));
  uint32_t page = a[0] & ~0xFFFu;
  mbi->BaseAddress = page;
  mbi->AllocationBase = page;
  mbi->AllocationProtect = 0x04; // PAGE_READWRITE
  mbi->RegionSize = 0x10000;
  mbi->State = 0x1000; // MEM_COMMIT
  mbi->Protect = 0x04;
  mbi->Type = 0x20000; // MEM_PRIVATE
  return sizeof(MEMORY_BASIC_INFORMATION32);
}

uint32_t w32_GlobalSize(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(low32_msize(p32(a[0]))) : 0;
}

uint32_t w32_HeapWalk(const uint32_t*, cpu::Guest32Regs*) {
  cpu::set_last_error(259 /*ERROR_NO_MORE_ITEMS*/);
  return 0;
}

uint32_t w32_IsBadPtr(const uint32_t* a, cpu::Guest32Regs*) {
  return (a[0] == 0) ? 1u : 0u;
}

uint32_t w32_GlobalAddAtomA(const uint32_t* a, cpu::Guest32Regs*) {
  static std::mutex s_mtx;
  static std::unordered_map<std::string, uint16_t> s_atoms;
  static uint16_t s_next = 0xC001u;
  if (!a[0]) return 0;
  std::string s(static_cast<const char*>(p32(a[0])));
  std::lock_guard<std::mutex> lock(s_mtx);
  auto [it, ins] = s_atoms.emplace(s, s_next);
  if (ins) ++s_next;
  return it->second;
}

uint32_t w32_OpenMutexW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI*)(DWORD, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "OpenMutexW"));
  HANDLE h = fn ? fn(a[0], static_cast<BOOL>(a[1]), static_cast<LPCWSTR>(p32(a[2]))) : nullptr;
  return h ? wrap_h32(h) : 0;
}

uint32_t w32_WaitForSingleObjectEx(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = DWORD (URN_MS_ABI*)(HANDLE, DWORD, BOOL);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "WaitForSingleObjectEx"));
  return fn ? fn(unwrap_h32(a[0]), a[1], static_cast<BOOL>(a[2])) : 0;
}

uint32_t w32_SleepConditionVariableCS(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(void*, void*, DWORD);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "SleepConditionVariableCS"));
  return fn ? static_cast<uint32_t>(fn(p32(a[0]), p32(a[1]), a[2])) : 0;
}

uint32_t w32_TryAcquireSRWLockExclusive(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = uint8_t (URN_MS_ABI*)(void*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "TryAcquireSRWLockExclusive"));
  return fn ? fn(p32(a[0])) : 1;
}

uint32_t w32_SetProcessAffinityMask(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_SetThreadIdealProcessor(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_WriteConsoleA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1] && a[2]) {
    std::fwrite(p32(a[1]), 1, a[2], stdout);
    std::fflush(stdout);
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = a[2];
  return 1;
}
uint32_t w32_SetConsoleTitleW(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_GenerateConsoleCtrlEvent(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t w32_lstrlenW(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(w16len(static_cast<LPCWSTR>(p32(a[0])))) : 0;
}

uint32_t w32_lstrcmpW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s1 = static_cast<LPCWSTR>(p32(a[0]));
  auto* s2 = static_cast<LPCWSTR>(p32(a[1]));
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  while (*s1 && *s1 == *s2) { ++s1; ++s2; }
  return static_cast<uint32_t>(static_cast<int32_t>(*s1) - static_cast<int32_t>(*s2));
}

uint32_t w32_lstrcmpiW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s1 = static_cast<LPCWSTR>(p32(a[0]));
  auto* s2 = static_cast<LPCWSTR>(p32(a[1]));
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  auto lo = [](char16_t c) -> char16_t { return (c >= 'A' && c <= 'Z') ? static_cast<char16_t>(c + 32) : c; };
  while (*s1 && lo(*s1) == lo(*s2)) { ++s1; ++s2; }
  return static_cast<uint32_t>(static_cast<int32_t>(lo(*s1)) - static_cast<int32_t>(lo(*s2)));
}

} // namespace

void register_wow32_k32_sweep() {
  // advapi32.dll (9)
  reg32_custom("advapi32.dll", "RegCreateKeyExW",               9, w32_RegCreateKeyExW);
  reg32_custom("advapi32.dll", "RegSetValueExW",                6, w32_RegSetValueExW);
  reg32_custom("advapi32.dll", "RegDeleteKeyW",                 2, w32_RegDeleteKeyW);
  reg32_custom("advapi32.dll", "RegDeleteValueW",               2, w32_RegDeleteValueW);
  reg32_custom("advapi32.dll", "RegEnumKeyExW",                 8, w32_RegEnumKeyExW);
  reg32_custom("advapi32.dll", "RegQueryInfoKeyW",             12, w32_RegQueryInfoKeyW);
  reg32_custom("advapi32.dll", "InitializeSecurityDescriptor",  2, w32_InitializeSecurityDescriptor);
  reg32_custom("advapi32.dll", "SetSecurityDescriptorDacl",     4, w32_SetSecurityDescriptorDacl);
  reg32_custom("advapi32.dll", "SystemFunction036",             2, w32_SystemFunction036);

  // dbghelp.dll (1)
  reg32_custom("dbghelp.dll",  "MiniDumpWriteDump",             7, w32_MiniDumpWriteDump);

  // kernel32.dll (47)
  reg32_fwd("kernel32.dll",    "AttachConsole",                 1);
  reg32_fwd("kernel32.dll",    "FreeConsole",                   0);
  reg32_fwd("kernel32.dll",    "SetConsoleCtrlHandler",         2);
  reg32_fwd("kernel32.dll",    "ReadConsoleW",                  5);
  reg32_fwd("kernel32.dll",    "WriteConsoleW",                 5);
  reg32_fwd("kernel32.dll",    "ExpandEnvironmentStringsW",     3);
  reg32_fwd("kernel32.dll",    "GetEnvironmentVariableA",       3);
  reg32_fwd("kernel32.dll",    "GetExitCodeProcess",            2);
  reg32_fwd("kernel32.dll",    "GetProcessId",                  1);
  reg32_fwd("kernel32.dll",    "SetFileAttributesW",            2);
  reg32_custom("kernel32.dll", "CreatePipe",                    4, w32_CreatePipe);
  reg32_custom("kernel32.dll", "PeekNamedPipe",                 6, w32_PeekNamedPipe);
  reg32_custom("kernel32.dll", "CreateProcessW",               10, w32_CreateProcessW);
  reg32_custom("kernel32.dll", "GetExitCodeThread",             2, w32_GetExitCodeThread);
  reg32_custom("kernel32.dll", "FatalAppExitA",                 2, w32_FatalAppExitA);
  reg32_custom("kernel32.dll", "FindFirstFileExW",              6, w32_FindFirstFileExW);
  reg32_custom("kernel32.dll", "FindFirstFileExA",              6, w32_FindFirstFileExA);
  reg32_custom("kernel32.dll", "FindNextFileA",                 2, w32_FindNextFileA);
  reg32_custom("kernel32.dll", "SearchPathW",                   6, w32_SearchPathW);
  reg32_custom("kernel32.dll", "DeviceIoControl",               8, w32_DeviceIoControl);
  reg32_custom("kernel32.dll", "SetEnvironmentVariableA",       2, w32_SetEnvironmentVariableA);
  reg32_custom("kernel32.dll", "EnumSystemLocalesA",            2, w32_EnumSystemLocalesA);
  reg32_custom("kernel32.dll", "EnumSystemLocalesW",            2, w32_EnumSystemLocalesW);
  reg32_custom("kernel32.dll", "IsValidLocale",                 2, w32_IsValidLocale);
  reg32_custom("kernel32.dll", "GetSystemDefaultUILanguage",    0, w32_GetSystemDefaultUILanguage);
  reg32_custom("kernel32.dll", "LoadLibraryExA",                3, w32_LoadLibraryExA);
  reg32_custom("kernel32.dll", "FreeLibraryAndExitThread",      2, w32_FreeLibraryAndExitThread);
  reg32_custom("kernel32.dll", "FlushInstructionCache",         3, w32_FlushInstructionCache);
  reg32_custom("kernel32.dll", "MapViewOfFileEx",               6, w32_MapViewOfFileEx);
  reg32_custom("kernel32.dll", "VirtualQuery",                  3, w32_VirtualQuery);
  reg32_custom("kernel32.dll", "GlobalSize",                    1, w32_GlobalSize);
  reg32_custom("kernel32.dll", "HeapWalk",                      2, w32_HeapWalk);
  reg32_custom("kernel32.dll", "IsBadCodePtr",                  1, w32_IsBadPtr);
  reg32_custom("kernel32.dll", "IsBadWritePtr",                 2, w32_IsBadPtr);
  reg32_custom("kernel32.dll", "GlobalAddAtomA",                1, w32_GlobalAddAtomA);
  reg32_custom("kernel32.dll", "OpenMutexW",                    3, w32_OpenMutexW);
  reg32_custom("kernel32.dll", "WaitForSingleObjectEx",         3, w32_WaitForSingleObjectEx);
  reg32_custom("kernel32.dll", "SleepConditionVariableCS",      3, w32_SleepConditionVariableCS);
  reg32_custom("kernel32.dll", "TryAcquireSRWLockExclusive",    1, w32_TryAcquireSRWLockExclusive);
  reg32_custom("kernel32.dll", "SetProcessAffinityMask",        2, w32_SetProcessAffinityMask);
  reg32_custom("kernel32.dll", "SetThreadIdealProcessor",       2, w32_SetThreadIdealProcessor);
  reg32_custom("kernel32.dll", "WriteConsoleA",                 5, w32_WriteConsoleA);
  reg32_custom("kernel32.dll", "SetConsoleTitleW",              1, w32_SetConsoleTitleW);
  reg32_custom("kernel32.dll", "GenerateConsoleCtrlEvent",      2, w32_GenerateConsoleCtrlEvent);
  reg32_custom("kernel32.dll", "lstrlenW",                      1, w32_lstrlenW);
  reg32_custom("kernel32.dll", "lstrcmpW",                      2, w32_lstrcmpW);
  reg32_custom("kernel32.dll", "lstrcmpiW",                     2, w32_lstrcmpiW);
}

} // namespace urn::win32
