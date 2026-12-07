#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern char** environ;

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

void* host64_fn(const char* dll, const char* fn) {
  return Runtime::instance().get_host_proc_address(dll, fn);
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

struct PROCESS_INFORMATION32 {
  uint32_t hProcess;
  uint32_t hThread;
  uint32_t dwProcessId;
  uint32_t dwThreadId;
};
static_assert(sizeof(PROCESS_INFORMATION32) == 16);

uint32_t w32_CreateProcessW(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL CreateProcessW(app, cmd, psa, tsa, inherit, flags, env, cwd, si, pi)
  std::string app = a[0] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))) : "";
  std::string cmd = a[1] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1]))))) : app;
  URN_INFO("k32_32", "CreateProcessW(app='%s', cmd='%s')", app.c_str(), cmd.c_str());

  // Unwrap URL launches (`explorer https://...` or `cmd /c start https://...`) to SDL_OpenURL
  auto url_pos = cmd.find("http://");
  if (url_pos == std::string::npos) url_pos = cmd.find("https://");
  if (url_pos != std::string::npos) {
    std::string url = cmd.substr(url_pos);
    while (!url.empty() && (url.back() == '"' || url.back() == ' ')) url.pop_back();
    SDL_OpenURL(url.c_str());
    if (a[9]) {
      using EvFn = HANDLE (URN_MS_ABI*)(void*, BOOL, BOOL, LPCWSTR);
      auto ev_fn = reinterpret_cast<EvFn>(host64_fn("kernel32.dll", "CreateEventW"));
      uint32_t sig_h = ev_fn ? wrap_h32(ev_fn(nullptr, 1, 1, nullptr)) : 0x10000u;
      *static_cast<PROCESS_INFORMATION32*>(p32(a[9])) = PROCESS_INFORMATION32{sig_h, sig_h, 1000, 1001};
    }
    return 1;
  }

  // Real POSIX spawn if target native host executable exists
  std::string target = !app.empty() ? app : cmd;
  if (!target.empty() && target.front() == '"') {
    size_t q = target.find('"', 1);
    target = (q != std::string::npos) ? target.substr(1, q - 1) : target.substr(1);
  }
  fs::path hp = Runtime::instance().vfs.to_host_path(target, false);
  std::error_code ec;
  if (fs::is_regular_file(hp, ec) && ::access(hp.c_str(), X_OK) == 0) {
    pid_t pid = 0;
    std::string hp_s = hp.string();
    char* argv[] = {hp_s.data(), nullptr};
    if (::posix_spawn(&pid, hp_s.c_str(), nullptr, nullptr, argv, environ) == 0) {
      using EvFn = HANDLE (URN_MS_ABI*)(void*, BOOL, BOOL, LPCWSTR);
      auto ev_fn = reinterpret_cast<EvFn>(host64_fn("kernel32.dll", "CreateEventW"));
      uint32_t ph = ev_fn ? wrap_h32(ev_fn(nullptr, 1, 1, nullptr)) : 0x10000u;
      if (a[9]) {
        *static_cast<PROCESS_INFORMATION32*>(p32(a[9])) =
            PROCESS_INFORMATION32{ph, ph, static_cast<uint32_t>(pid), static_cast<uint32_t>(pid)};
      }
      return 1;
    }
  }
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

uint32_t w32_FindFirstFileA(const uint32_t* a, cpu::Guest32Regs* r) {
  uint32_t ea[6] = {a[0], 0, a[1], 0, 0, 0};
  return w32_FindFirstFileExA(ea, r);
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
uint32_t w32_FlushInstructionCache(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) {
    cpu::backend().flush_code_range(static_cast<uintptr_t>(a[1]), a[2] ? static_cast<size_t>(a[2]) : 4096u);
  }
  return 1;
}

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
  uint32_t q = a[0];
  uint32_t page = q & ~0xFFFu;

  if (auto* t32 = cpu::current_teb32()) {
    if (q >= t32->StackLimit && q < t32->StackBase) {
      mbi->BaseAddress       = page;
      mbi->AllocationBase    = t32->StackLimit;
      mbi->AllocationProtect = 0x04;    // PAGE_READWRITE
      mbi->RegionSize        = t32->StackBase - page;
      mbi->State             = 0x1000;  // MEM_COMMIT
      mbi->Protect           = 0x04;    // PAGE_READWRITE
      mbi->Type              = 0x20000; // MEM_PRIVATE
      return sizeof(MEMORY_BASIC_INFORMATION32);
    }
  }

  std::ifstream maps("/proc/self/maps");
  std::string line;
  uintptr_t next_lo = 0x7FFF0000u;
  while (std::getline(maps, line)) {
    uintptr_t lo = 0, hi = 0;
    char perms[8]{};
    if (std::sscanf(line.c_str(), "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
    if (q >= lo && q < hi) {
      bool r = perms[0] == 'r', w = perms[1] == 'w', x = perms[2] == 'x';
      uint32_t win_prot = (x && w) ? 0x40u : (x && r) ? 0x20u : x ? 0x10u : w ? 0x04u : r ? 0x02u : 0x01u;
      uint32_t alloc_base = static_cast<uint32_t>(lo);
      if (auto* mod = Runtime::instance().find_module_containing_address(q)) {
        alloc_base = to32(mod->base);
      }
      uint32_t clamped_hi = static_cast<uint32_t>(std::min<uintptr_t>(hi, 0x7FFF0000u));
      mbi->BaseAddress       = page;
      mbi->AllocationBase    = alloc_base;
      mbi->AllocationProtect = win_prot;
      mbi->RegionSize        = clamped_hi - page;
      mbi->State             = (win_prot == 0x01u) ? 0x2000u /*MEM_RESERVE*/ : 0x1000u /*MEM_COMMIT*/;
      mbi->Protect           = win_prot;
      mbi->Type              = 0x20000;
      return sizeof(MEMORY_BASIC_INFORMATION32);
    }
    if (lo > page && lo < next_lo) {
      next_lo = lo;
      break;
    }
  }
  mbi->BaseAddress       = page;
  mbi->AllocationBase    = 0;
  mbi->AllocationProtect = 0;
  mbi->RegionSize        = static_cast<uint32_t>(next_lo - page);
  mbi->State             = 0x10000; // MEM_FREE
  mbi->Protect           = 0x01;    // PAGE_NOACCESS
  mbi->Type              = 0;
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

uint32_t w32_InitializeSRWLock(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) {
    *static_cast<uint32_t*>(p32(a[0])) = 0; // 4-byte SRWLOCK on x86!
    init_srw_or_cv_map_entry(p32(a[0]), false);
  }
  return 0;
}

uint32_t w32_InitializeConditionVariable(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) {
    *static_cast<uint32_t*>(p32(a[0])) = 0; // 4-byte CONDITION_VARIABLE on x86!
    init_srw_or_cv_map_entry(p32(a[0]), true);
  }
  return 0;
}

uint32_t w32_SleepConditionVariableCS(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  auto* m = get_wow32_cs_mutex(p32(a[1]));
  return sleep_cv_on_recursive_mutex(p32(a[0]), m, a[2]) ? 1u : 0u;
}

// 32-bit x86 processor / group-affinity structs (4-byte KAFFINITY / ULONG_PTR!)
struct GROUP_AFFINITY32 {
  uint32_t Mask;
  uint16_t Group;
  uint16_t Reserved[3];
};
static_assert(sizeof(GROUP_AFFINITY32) == 12);

struct SYSTEM_LOGICAL_PROCESSOR_INFORMATION32 {
  uint32_t ProcessorMask;
  uint32_t Relationship;
  uint64_t Reserved[2];
};
static_assert(sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION32) == 24);

uint32_t w32_SetThreadPriority(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, int32_t);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "SetThreadPriority"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<int32_t>(a[1]))) : 1u;
}

uint32_t w32_GetThreadPriority(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = int32_t (URN_MS_ABI*)(HANDLE);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "GetThreadPriority"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 0u;
}

uint32_t w32_GetThreadGroupAffinity(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* ga = static_cast<GROUP_AFFINITY32*>(p32(a[1]));
  std::memset(ga, 0, sizeof(*ga));
  long ncpu = std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN));
  ga->Mask = (ncpu >= 32) ? 0xFFFFFFFFu : ((1u << ncpu) - 1u);
  ga->Group = 0;
  return 1;
}

uint32_t w32_SetThreadGroupAffinity(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2]) {
    uint32_t ga_args[2] = {a[0], a[2]};
    w32_GetThreadGroupAffinity(ga_args, nullptr);
  }
  return 1;
}

uint32_t w32_GetNumaNodeProcessorMaskEx(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t ga_args[2] = {0, a[1]};
  return w32_GetThreadGroupAffinity(ga_args, nullptr);
}

uint32_t w32_GetLogicalProcessorInformation(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  auto* len = static_cast<uint32_t*>(p32(a[1]));
  long ncpu = std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN));
  uint32_t count = static_cast<uint32_t>(std::min(ncpu, 32L));
  uint32_t need = count * sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION32);
  if (!a[0] || *len < need) {
    *len = need;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  auto* out = static_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION32*>(p32(a[0]));
  std::memset(out, 0, need);
  for (uint32_t i = 0; i < count; ++i) {
    out[i].ProcessorMask = (1u << i);
    out[i].Relationship = 0; // RelationProcessorCore
  }
  *len = need;
  return 1;
}

uint32_t w32_GetLogicalProcessorInformationEx(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  auto* len = static_cast<uint32_t*>(p32(a[2]));
  // Single RelationProcessorPackage/Core record on 32-bit x86: Relationship(4)+Size(4)+Flags(1)+Eff(1)+Res(20)+GroupCount(2)+pad(2)+GROUP_AFFINITY32(12) = 48 bytes
  constexpr uint32_t kRecSize = 48;
  if (!a[1] || *len < kRecSize) {
    *len = kRecSize;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  auto* out = static_cast<uint8_t*>(p32(a[1]));
  std::memset(out, 0, kRecSize);
  uint32_t rel = (a[0] == 0xFFFFu) ? 0u : a[0];
  std::memcpy(out + 0, &rel, 4);
  std::memcpy(out + 4, &kRecSize, 4);
  uint16_t gc = 1;
  std::memcpy(out + 30, &gc, 2);
  long ncpu = std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN));
  uint32_t mask = (ncpu >= 32) ? 0xFFFFFFFFu : ((1u << ncpu) - 1u);
  std::memcpy(out + 32, &mask, 4);
  *len = kRecSize;
  return 1;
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

uint32_t w32_lstrlenA(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(std::strlen(static_cast<const char*>(p32(a[0])))) : 0;
}
uint32_t w32_lstrcpyA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::strcpy(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])));
  return a[0];
}
uint32_t w32_lstrcpynA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  int32_t n = static_cast<int32_t>(a[2]);
  auto* dst = static_cast<char*>(p32(a[0]));
  auto* src = static_cast<const char*>(p32(a[1]));
  int32_t i = 0;
  for (; i < n - 1 && src[i]; ++i) dst[i] = src[i];
  dst[i] = '\0';
  return a[0];
}
uint32_t w32_lstrcatA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::strcat(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])));
  return a[0];
}
uint32_t w32_lstrcmpA(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s1 = static_cast<const char*>(p32(a[0]));
  auto* s2 = static_cast<const char*>(p32(a[1]));
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  return static_cast<uint32_t>(std::strcmp(s1, s2));
}
uint32_t w32_lstrcmpiA(const uint32_t* a, cpu::Guest32Regs*) {
  auto* s1 = static_cast<const char*>(p32(a[0]));
  auto* s2 = static_cast<const char*>(p32(a[1]));
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  return static_cast<uint32_t>(strcasecmp(s1, s2));
}
uint32_t w32_lstrcpyW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  auto* dst = static_cast<char16_t*>(p32(a[0]));
  const auto* src = static_cast<LPCWSTR>(p32(a[1]));
  size_t n = w16len(src);
  std::memcpy(dst, src, (n + 1) * sizeof(char16_t));
  return a[0];
}
uint32_t w32_lstrcpynW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || static_cast<int32_t>(a[2]) <= 0) return 0;
  size_t cap = static_cast<size_t>(a[2]);
  auto* dst = static_cast<char16_t*>(p32(a[0]));
  const auto* src = static_cast<LPCWSTR>(p32(a[1]));
  size_t n = std::min<size_t>(w16len(src), cap - 1);
  if (n > 0) std::memcpy(dst, src, n * sizeof(char16_t));
  dst[n] = 0;
  return a[0];
}
uint32_t w32_lstrcatW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  auto* dst = static_cast<char16_t*>(p32(a[0]));
  const auto* src = static_cast<LPCWSTR>(p32(a[1]));
  size_t dn = w16len(dst), sn = w16len(src);
  std::memcpy(dst + dn, src, (sn + 1) * sizeof(char16_t));
  return a[0];
}
uint32_t w32_CompareStringA(const uint32_t* a, cpu::Guest32Regs*) {
  const char* s1 = a[2] ? static_cast<const char*>(p32(a[2])) : "";
  const char* s2 = a[4] ? static_cast<const char*>(p32(a[4])) : "";
  int32_t l1 = static_cast<int32_t>(a[3]), l2 = static_cast<int32_t>(a[5]);
  size_t n1 = (l1 < 0) ? std::strlen(s1) : static_cast<size_t>(l1);
  size_t n2 = (l2 < 0) ? std::strlen(s2) : static_cast<size_t>(l2);
  bool icase = (a[1] & 1u /*NORM_IGNORECASE*/) != 0;
  size_t m = std::min(n1, n2);
  int cmp = icase ? strncasecmp(s1, s2, m) : std::memcmp(s1, s2, m);
  if (cmp == 0) cmp = (n1 < n2) ? -1 : (n1 > n2) ? 1 : 0;
  return (cmp < 0) ? 1u : (cmp > 0) ? 3u : 2u; // CSTR_LESS_THAN=1, CSTR_EQUAL=2, CSTR_GREATER_THAN=3
}

struct UNICODE_STRING32 { uint16_t Length, MaximumLength; uint32_t Buffer; };
struct OBJECT_ATTRIBUTES32 {
  uint32_t Length, RootDirectory, ObjectName, Attributes, SecurityDescriptor, SecurityQualityOfService;
};
struct IO_STATUS_BLOCK32 { uint32_t Status; uint32_t Information; };

uint32_t w32_NtCreateFile(const uint32_t* a, cpu::Guest32Regs*) {
  auto* oa = static_cast<const OBJECT_ATTRIBUTES32*>(p32(a[2]));
  if (!a[0] || !oa || !oa->ObjectName) return 0xC000000Du;
  auto* us = static_cast<const UNICODE_STRING32*>(p32(oa->ObjectName));
  if (!us || !us->Buffer) return 0xC000000Du;
  std::u16string path(static_cast<const char16_t*>(p32(us->Buffer)), us->Length / 2);
  if (path.starts_with(u"\\??\\")) path.erase(0, 4);
  else if (path.starts_with(u"\\Device\\")) return 0xC0000034u;
  static const DWORD kDispMap[6] = {2, 3, 1, 4, 5, 2};
  DWORD disp = (a[7] < 6) ? kDispMap[a[7]] : 3u;
  using Fn = HANDLE (URN_MS_ABI*)(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "CreateFileW"));
  HANDLE h = fn ? fn(path.c_str(), a[1], a[6], nullptr, disp, a[5], nullptr) : kInvalidHandle;
  if (h == kInvalidHandle) return 0xC0000034u;
  *static_cast<uint32_t*>(p32(a[0])) = wrap_h32(h);
  if (a[3]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[3])) = IO_STATUS_BLOCK32{0, 1};
  return 0;
}

uint32_t w32_NtOpenFile(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cf[11] = {a[0], a[1], a[2], a[3], 0, 0x80, a[4], 1, a[5], 0, 0};
  return w32_NtCreateFile(cf, nullptr);
}

uint32_t w32_NtReadFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, void*, DWORD, DWORD*, void*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "ReadFile"));
  DWORD rd = 0;
  BOOL ok = fn ? fn(unwrap_h32(a[0]), p32(a[5]), a[6], &rd, nullptr) : 0;
  if (a[4]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[4])) = IO_STATUS_BLOCK32{ok ? 0u : 0xC0000011u, rd};
  return ok ? 0u : 0xC0000011u;
}

uint32_t w32_NtClose(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "CloseHandle"));
  return (fn && fn(unwrap_h32(a[0]))) ? 0u : 0xC0000008u;
}

uint32_t w32_NtQueryInformationFile(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[1])) = IO_STATUS_BLOCK32{0, 0};
  return 0;
}

uint32_t w32_NtSetInformationFile(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[1])) = IO_STATUS_BLOCK32{0, 0};
  return 0;
}

uint32_t w32_NtQuerySystemInformation(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cls = a[0], buf = a[1], len = a[2], ret_len = a[3];
  if (buf && len > 0) std::memset(p32(buf), 0, len);
  if (cls == 0 /*SystemBasicInformation*/ && buf && len >= 44) {
    auto* b = static_cast<uint32_t*>(p32(buf));
    b[2] = 4096;        // PageSize
    b[6] = 65536;       // AllocationGranularity
    b[7] = 0x00010000u; // MinimumUserModeAddress
    b[8] = 0x7FFEFFFFu; // MaximumUserModeAddress
    b[9] = 0xFu;        // ActiveProcessorsAffinityMask
    reinterpret_cast<uint8_t*>(b)[40] = 4; // NumberOfProcessors
    if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = 44;
    return 0;
  }
  if (cls == 35 /*SystemKernelDebuggerInformation*/ && buf && len >= 2) {
    auto* b = static_cast<uint8_t*>(p32(buf));
    b[0] = 0; // KernelDebuggerEnabled = FALSE
    b[1] = 1; // KernelDebuggerNotPresent = TRUE
    if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = 2;
    return 0;
  }
  if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = len;
  return 0;
}

uint32_t w32_NtAllocateVirtualMemory(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[1] || !a[3]) return 0xC000000Du; // STATUS_INVALID_PARAMETER
  uint32_t base_io = *static_cast<uint32_t*>(p32(a[1]));
  uint32_t size_io = *static_cast<uint32_t*>(p32(a[3]));
  void* thk = resolve_wow32_import("kernel32.dll", "VirtualAlloc", 0, false, true);
  (void)thk; (void)r;
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  int prot = PROT_READ | PROT_WRITE | ((a[5] & 0xF0u) ? PROT_EXEC : 0);
  if (base_io != 0 && !(a[4] & 0x2000u)) {
    uintptr_t lo = static_cast<uintptr_t>(base_io) & ~(ps - 1);
    size_t ln = ((static_cast<uintptr_t>(base_io) + size_io - lo) + ps - 1) & ~(ps - 1);
    mprotect(reinterpret_cast<void*>(lo), ln, prot);
    *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(ln);
    return 0;
  }
  size_t map_sz = ((size_io ? static_cast<size_t>(size_io) : ps) + ps - 1) & ~(ps - 1);
  void* mem = (base_io == 0) ? alloc_low32_aligned_64k(map_sz, 0, prot)
                             : alloc_low32_pages(map_sz, base_io, prot);
  if (!mem) return 0xC0000017u; // STATUS_NO_MEMORY
  *static_cast<uint32_t*>(p32(a[1])) = to32(mem);
  *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(map_sz);
  return 0;
}

uint32_t w32_NtFreeVirtualMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0xC000000Du;
  uint32_t addr = *static_cast<uint32_t*>(p32(a[1]));
  uint32_t sz   = *static_cast<uint32_t*>(p32(a[2]));
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  if ((a[3] & 0x8000u) && addr && sz) munmap(p32(addr), sz);
  else if ((a[3] & 0x4000u) && addr && sz) {
    uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
    size_t ln = ((static_cast<uintptr_t>(addr) + sz - lo) + ps - 1) & ~(ps - 1);
    madvise(reinterpret_cast<void*>(lo), ln, MADV_DONTNEED);
  }
  return 0;
}

uint32_t w32_NtMapViewOfSection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[6]) return 0xC000000Du;
  uint64_t off = a[5] ? *static_cast<const uint64_t*>(p32(a[5])) : 0;
  uint32_t sz  = *static_cast<uint32_t*>(p32(a[6]));
  DWORD acc = ((a[9] & 0xCCu) != 0) ? 0x02u : 0x04u;
  using Fn = void* (URN_MS_ABI *)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "MapViewOfFile"));
  void* v = fn ? fn(unwrap_h32(a[0]), acc, static_cast<DWORD>(off >> 32), static_cast<DWORD>(off), sz) : nullptr;
  if (!v) return 0xC0000008u;
  *static_cast<uint32_t*>(p32(a[2])) = to32(v);
  return 0;
}

uint32_t w32_NtUnmapViewOfSection(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(const void*);
  auto fn = reinterpret_cast<Fn>(host64_fn("kernel32.dll", "UnmapViewOfFile"));
  if (fn && a[1]) fn(p32(a[1]));
  return 0;
}

uint32_t w32_NtContinue(const uint32_t* a, cpu::Guest32Regs* regs) {
  if (!a[0] || !regs) return 0xC000000Du;
  const auto* c = static_cast<const uint8_t*>(p32(a[0]));
  uint32_t flags = *reinterpret_cast<const uint32_t*>(c);
  if (flags & 0x02u /*CONTEXT_INTEGER*/) {
    std::memcpy(&regs->edi, c + 0x9C, 4);
    std::memcpy(&regs->esi, c + 0xA0, 4);
    std::memcpy(&regs->ebx, c + 0xA4, 4);
    std::memcpy(&regs->edx, c + 0xA8, 4);
    std::memcpy(&regs->ecx, c + 0xAC, 4);
    std::memcpy(&regs->eax, c + 0xB0, 4);
  }
  if (flags & 0x01u /*CONTEXT_CONTROL*/) {
    std::memcpy(&regs->ebp,    c + 0xB4, 4);
    std::memcpy(&regs->eip,    c + 0xB8, 4);
    std::memcpy(&regs->eflags, c + 0xC0, 4);
    std::memcpy(&regs->esp,    c + 0xC4, 4);
  }
  return regs->eax;
}
uint32_t w32_RtlInitUnicodeString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  if (a[1]) {
    uint16_t b = static_cast<uint16_t>(w16len(static_cast<LPCWSTR>(p32(a[1]))) * 2);
    us->Length = b; us->MaximumLength = b + 2; us->Buffer = a[1];
  } else {
    us->Length = us->MaximumLength = 0; us->Buffer = 0;
  }
  return 0;
}
uint32_t w32_RtlInitString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  if (a[1]) {
    uint16_t b = static_cast<uint16_t>(std::strlen(static_cast<const char*>(p32(a[1]))));
    us->Length = b; us->MaximumLength = b + 1; us->Buffer = a[1];
  } else {
    us->Length = us->MaximumLength = 0; us->Buffer = 0;
  }
  return 0;
}
uint32_t w32_ZwProtectVirtualMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0xC000000Du;
  uint32_t addr = *static_cast<uint32_t*>(p32(a[1]));
  uint32_t sz   = *static_cast<uint32_t*>(p32(a[2]));
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
  size_t ln = ((static_cast<uintptr_t>(addr) + sz - lo) + ps - 1) & ~(ps - 1);
  int prot = PROT_READ | ((a[3] & 0xCCu) ? PROT_WRITE : 0) | ((a[3] & 0xF0u) ? PROT_EXEC : 0);
  mprotect(reinterpret_cast<void*>(lo), ln, prot);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0x40u;
  return 0;
}
uint32_t w32_RtlFreeUnicodeString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  if (us->Buffer && low32_msize(p32(us->Buffer)) > 0) low32_free(p32(us->Buffer));
  us->Length = us->MaximumLength = 0; us->Buffer = 0;
  return 0;
}
uint32_t w32_RtlDosPathNameToNtPathName_U(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  const auto* src = static_cast<LPCWSTR>(p32(a[0]));
  std::u16string s(src, w16len(src));
  for (auto& c : s) { if (c == u'/') c = u'\\'; }
  std::u16string nt = s.starts_with(u"\\??\\") ? s : (u"\\??\\" + s);
  auto* buf = static_cast<char16_t*>(low32_malloc((nt.size() + 1) * 2));
  if (!buf) return 0;
  std::memcpy(buf, nt.data(), (nt.size() + 1) * 2);
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[1]));
  us->Length        = static_cast<uint16_t>(nt.size() * 2);
  us->MaximumLength = static_cast<uint16_t>((nt.size() + 1) * 2);
  us->Buffer        = to32(buf);
  if (a[2]) {
    auto slash = nt.find_last_of(u'\\');
    *static_cast<uint32_t*>(p32(a[2])) = (slash != std::u16string::npos && slash + 1 < nt.size())
        ? (us->Buffer + static_cast<uint32_t>((slash + 1) * 2)) : 0u;
  }
  if (a[3]) std::memset(p32(a[3]), 0, 12);
  return 1;
}
uint32_t w32_RtlFormatCurrentUserKeyPath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0xC000000Du;
  const char16_t kPath[] = u"\\Registry\\User\\S-1-5-21-0-0-0-1000";
  size_t len = w16len(kPath);
  auto* buf = static_cast<char16_t*>(low32_malloc((len + 1) * 2));
  if (!buf) return 0xC0000017u;
  std::memcpy(buf, kPath, (len + 1) * 2);
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  us->Length = static_cast<uint16_t>(len * 2);
  us->MaximumLength = static_cast<uint16_t>((len + 1) * 2);
  us->Buffer = to32(buf);
  return 0;
}
uint32_t w32_LdrGetProcedureAddress(const uint32_t* a, cpu::Guest32Regs*) {
  // NTSTATUS LdrGetProcedureAddress(HMODULE mod, ANSI_STRING* name, ULONG ord, void** out)
  if (!a[3]) return 0xC000000Du;
  *static_cast<uint32_t*>(p32(a[3])) = 0;
  auto* mod = Runtime::instance().find_module_by_handle(p32(a[0]));
  if (!mod) return 0xC0000135u;
  bool by_ord = (a[1] == 0);
  std::string sym;
  if (!by_ord) {
    auto* as = static_cast<const UNICODE_STRING32*>(p32(a[1]));
    if (as->Buffer && as->Length > 0) sym.assign(static_cast<const char*>(p32(as->Buffer)), as->Length);
  }
  void* res = mod->is_synthetic
      ? resolve_wow32_import(mod->name_lower, sym, static_cast<uint16_t>(a[2]), by_ord, false)
      : Runtime::instance().get_proc_address(mod, sym, static_cast<uint16_t>(a[2]), by_ord, false);
  if (!res) {
    URN_INFO("proc32", "LdrGetProcedureAddress(%s, '%s') -> NOT_FOUND",
             mod->name.c_str(), by_ord ? ("ord_" + std::to_string(a[2])).c_str() : sym.c_str());
    return 0xC0000139u; // STATUS_ENTRYPOINT_NOT_FOUND
  }
  *static_cast<uint32_t*>(p32(a[3])) = to32(res);
  return 0;
}
uint32_t w32_NtNotFound(const uint32_t*, cpu::Guest32Regs*) { return 0xC0000034u; }
uint32_t w32_NtNoop0(const uint32_t*, cpu::Guest32Regs*) { return 0; }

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
  reg32_custom("kernel32.dll", "FindFirstFileA",                2, w32_FindFirstFileA);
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
  reg32_custom("kernel32.dll", "InitializeSRWLock",              1, w32_InitializeSRWLock);
  reg32_fwd("kernel32.dll",    "AcquireSRWLockExclusive",        1);
  reg32_fwd("kernel32.dll",    "ReleaseSRWLockExclusive",        1);
  reg32_fwd("kernel32.dll",    "AcquireSRWLockShared",           1);
  reg32_fwd("kernel32.dll",    "ReleaseSRWLockShared",           1);
  reg32_custom("kernel32.dll", "InitializeConditionVariable",    1, w32_InitializeConditionVariable);
  reg32_fwd("kernel32.dll",    "WakeConditionVariable",          1);
  reg32_fwd("kernel32.dll",    "WakeAllConditionVariable",       1);
  reg32_fwd("kernel32.dll",    "SleepConditionVariableSRW",      4);
  reg32_custom("kernel32.dll", "SleepConditionVariableCS",       3, w32_SleepConditionVariableCS);
  reg32_custom("kernel32.dll", "TryAcquireSRWLockExclusive",     1, w32_TryAcquireSRWLockExclusive);
  reg32_custom("kernel32.dll", "SetThreadPriority",              2, w32_SetThreadPriority);
  reg32_custom("kernel32.dll", "GetThreadPriority",              1, w32_GetThreadPriority);
  reg32_custom("kernel32.dll", "SetThreadGroupAffinity",         3, w32_SetThreadGroupAffinity);
  reg32_custom("kernel32.dll", "GetThreadGroupAffinity",         2, w32_GetThreadGroupAffinity);
  reg32_custom("kernel32.dll", "GetNumaNodeProcessorMaskEx",     2, w32_GetNumaNodeProcessorMaskEx);
  reg32_custom("kernel32.dll", "GetLogicalProcessorInformation", 2, w32_GetLogicalProcessorInformation);
  reg32_custom("kernel32.dll", "GetLogicalProcessorInformationEx", 3, w32_GetLogicalProcessorInformationEx);
  reg32_custom("kernel32.dll", "SetProcessAffinityMask",        2, w32_SetProcessAffinityMask);
  reg32_custom("kernel32.dll", "SetThreadIdealProcessor",       2, w32_SetThreadIdealProcessor);
  reg32_custom("kernel32.dll", "WriteConsoleA",                 5, w32_WriteConsoleA);
  reg32_custom("kernel32.dll", "SetConsoleTitleW",              1, w32_SetConsoleTitleW);
  reg32_custom("kernel32.dll", "GenerateConsoleCtrlEvent",      2, w32_GenerateConsoleCtrlEvent);
  reg32_custom("kernel32.dll", "lstrlenA",                      1, w32_lstrlenA);
  reg32_custom("kernel32.dll", "lstrcpyA",                      2, w32_lstrcpyA);
  reg32_custom("kernel32.dll", "lstrcpynA",                     3, w32_lstrcpynA);
  reg32_custom("kernel32.dll", "lstrcatA",                      2, w32_lstrcatA);
  reg32_custom("kernel32.dll", "lstrcmpA",                      2, w32_lstrcmpA);
  reg32_custom("kernel32.dll", "lstrcmpiA",                     2, w32_lstrcmpiA);
  reg32_custom("kernel32.dll", "lstrlenW",                      1, w32_lstrlenW);
  reg32_custom("kernel32.dll", "lstrcpyW",                      2, w32_lstrcpyW);
  reg32_custom("kernel32.dll", "lstrcpynW",                     3, w32_lstrcpynW);
  reg32_custom("kernel32.dll", "lstrcatW",                      2, w32_lstrcatW);
  reg32_custom("kernel32.dll", "CompareStringA",                6, w32_CompareStringA);
  reg32_custom("kernel32.dll", "lstrcmpW",                      2, w32_lstrcmpW);
  reg32_custom("kernel32.dll", "lstrcmpiW",                     2, w32_lstrcmpiW);
  reg32_custom("ntdll.dll",    "NtCreateFile",                 11, w32_NtCreateFile);
  reg32_custom("ntdll.dll",    "ZwCreateFile",                 11, w32_NtCreateFile);
  reg32_custom("ntdll.dll",    "NtOpenFile",                    6, w32_NtOpenFile);
  reg32_custom("ntdll.dll",    "ZwOpenFile",                    6, w32_NtOpenFile);
  reg32_custom("ntdll.dll",    "NtReadFile",                    9, w32_NtReadFile);
  reg32_custom("ntdll.dll",    "ZwReadFile",                    9, w32_NtReadFile);
  reg32_custom("ntdll.dll",    "NtClose",                       1, w32_NtClose);
  reg32_custom("ntdll.dll",    "ZwClose",                       1, w32_NtClose);
  reg32_custom("ntdll.dll",    "NtQueryInformationFile",        5, w32_NtQueryInformationFile);
  reg32_custom("ntdll.dll",    "ZwQueryInformationFile",        5, w32_NtQueryInformationFile);
  reg32_custom("ntdll.dll",    "NtSetInformationFile",          5, w32_NtSetInformationFile);
  reg32_custom("ntdll.dll",    "ZwSetInformationFile",          5, w32_NtSetInformationFile);
  reg32_custom("ntdll.dll",    "NtQuerySystemInformation",      4, w32_NtQuerySystemInformation);
  reg32_custom("ntdll.dll",    "ZwQuerySystemInformation",      4, w32_NtQuerySystemInformation);
  reg32_custom("ntdll.dll",    "NtAllocateVirtualMemory",       6, w32_NtAllocateVirtualMemory);
  reg32_custom("ntdll.dll",    "ZwAllocateVirtualMemory",       6, w32_NtAllocateVirtualMemory);
  reg32_custom("ntdll.dll",    "NtFreeVirtualMemory",           4, w32_NtFreeVirtualMemory);
  reg32_custom("ntdll.dll",    "ZwFreeVirtualMemory",           4, w32_NtFreeVirtualMemory);
  reg32_custom("ntdll.dll",    "NtMapViewOfSection",           10, w32_NtMapViewOfSection);
  reg32_custom("ntdll.dll",    "ZwMapViewOfSection",           10, w32_NtMapViewOfSection);
  reg32_custom("ntdll.dll",    "NtUnmapViewOfSection",          2, w32_NtUnmapViewOfSection);
  reg32_custom("ntdll.dll",    "ZwUnmapViewOfSection",          2, w32_NtUnmapViewOfSection);
  reg32_custom("ntdll.dll",    "NtOpenSection",                 3, w32_NtNotFound);
  reg32_custom("ntdll.dll",    "ZwOpenSection",                 3, w32_NtNotFound);
  reg32_custom("ntdll.dll",    "NtCreateSection",               7, w32_NtNotFound);
  reg32_custom("ntdll.dll",    "ZwCreateSection",               7, w32_NtNotFound);
  reg32_custom("ntdll.dll",    "NtContinue",                    2, w32_NtContinue);
  reg32_custom("ntdll.dll",    "NtRaiseException",              3, w32_NtNoop0);
  reg32_custom("ntdll.dll",    "RtlInitUnicodeString",          2, w32_RtlInitUnicodeString);
  reg32_custom("ntdll.dll",    "RtlInitString",                 2, w32_RtlInitString);
  reg32_custom("ntdll.dll",    "RtlFreeUnicodeString",          1, w32_RtlFreeUnicodeString);
  reg32_custom("ntdll.dll",    "RtlDosPathNameToNtPathName_U",  4, w32_RtlDosPathNameToNtPathName_U);
  reg32_custom("ntdll.dll",    "RtlFormatCurrentUserKeyPath",   1, w32_RtlFormatCurrentUserKeyPath);
  reg32_custom("ntdll.dll",    "LdrGetProcedureAddress",        4, w32_LdrGetProcedureAddress);
  reg32_custom("ntdll.dll",    "ZwProtectVirtualMemory",        5, w32_ZwProtectVirtualMemory);
  reg32_custom("ntdll.dll",    "NtProtectVirtualMemory",        5, w32_ZwProtectVirtualMemory);
  reg32_custom("kernel32.dll", "DebugBreak",                    0, w32_NtNoop0);
}

} // namespace urn::win32
