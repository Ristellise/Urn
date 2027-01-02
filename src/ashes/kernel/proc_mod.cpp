#include "runtime/win32_types.hpp"
#include "ashes/kernel/object_table.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <sched.h>
#include <spawn.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

extern char** environ;

namespace urn::win32 {

namespace {

using urn::kWinEpochDiff100ns;

struct STARTUPINFOW {
  DWORD  cb;
  LPWSTR lpReserved;
  LPWSTR lpDesktop;
  LPWSTR lpTitle;
  DWORD  dwX, dwY, dwXSize, dwYSize;
  DWORD  dwXCountChars, dwYCountChars;
  DWORD  dwFillAttribute;
  DWORD  dwFlags;
  WORD   wShowWindow;
  WORD   cbReserved2;
  BYTE*  lpReserved2;
  HANDLE hStdInput;
  HANDLE hStdOutput;
  HANDLE hStdError;
};

struct SYSTEM_INFO {
  WORD  wProcessorArchitecture;
  WORD  wReserved;
  DWORD dwPageSize;
  void* lpMinimumApplicationAddress;
  void* lpMaximumApplicationAddress;
  ULONG_PTR dwActiveProcessorMask;
  DWORD dwNumberOfProcessors;
  DWORD dwProcessorType;
  DWORD dwAllocationGranularity;
  WORD  wProcessorLevel;
  WORD  wProcessorRevision;
};

URN_MS_ABI DWORD k32_GetLastError() { return cpu::get_last_error(); }
URN_MS_ABI void  k32_SetLastError(DWORD err) { cpu::set_last_error(err); }

URN_MS_ABI DWORD  k32_GetCurrentProcessId() { return static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueProcess); }
URN_MS_ABI DWORD  k32_GetCurrentThreadId()  { return static_cast<DWORD>(cpu::current_teb()->ClientIdUniqueThread); }
URN_MS_ABI HANDLE k32_GetCurrentProcess()   { return kCurrentProcessPseudo; }
URN_MS_ABI HANDLE k32_GetCurrentThread()    { return kCurrentThreadPseudo; }
URN_MS_ABI BOOL   k32_IsDebuggerPresent()   { return 0; }

URN_MS_ABI BOOL k32_DisableThreadLibraryCalls(HMODULE mod_handle) {
  if (auto* mod = Runtime::instance().find_module_by_handle(mod_handle)) {
    mod->disable_thread_calls = true;
    return 1;
  }
  return 1;
}

URN_MS_ABI BOOL k32_QueryPerformanceFrequency(int64_t* freq) {
  if (freq) *freq = 1000000000LL; // 1 GHz — matches DXVK-Native CLOCK_MONOTONIC SyncQPCTime!
  return 1;
}

URN_MS_ABI BOOL k32_QueryPerformanceCounter(int64_t* counter) {
  if (counter) {
    *counter = static_cast<int64_t>(urn::mono_ns());
  }
  return 1;
}

URN_MS_ABI ULONGLONG k32_GetTickCount64() {
  return urn::win_tick_ms64();
}

URN_MS_ABI DWORD k32_GetTickCount() {
  return static_cast<DWORD>(k32_GetTickCount64());
}

URN_MS_ABI void k32_GetSystemTimeAsFileTime(FILETIME* ft) {
  if (!ft) return;
  uint64_t t100 = urn::realtime_filetime_100ns();
  ft->dwLowDateTime  = static_cast<DWORD>(t100 & 0xFFFFFFFFULL);
  ft->dwHighDateTime = static_cast<DWORD>(t100 >> 32);
}

URN_MS_ABI void k32_GetSystemTime(SYSTEMTIME* st) {
  if (!st) return;
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  struct tm g{};
  gmtime_r(&ts.tv_sec, &g);
  st->wYear = static_cast<WORD>(g.tm_year + 1900);
  st->wMonth = static_cast<WORD>(g.tm_mon + 1);
  st->wDayOfWeek = static_cast<WORD>(g.tm_wday);
  st->wDay = static_cast<WORD>(g.tm_mday);
  st->wHour = static_cast<WORD>(g.tm_hour);
  st->wMinute = static_cast<WORD>(g.tm_min);
  st->wSecond = static_cast<WORD>(g.tm_sec);
  st->wMilliseconds = static_cast<WORD>(ts.tv_nsec / 1000000L);
}

URN_MS_ABI BOOL k32_SystemTimeToFileTime(const SYSTEMTIME* st, FILETIME* ft) {
  if (!st || !ft) return 0;
  struct tm t{};
  t.tm_year = st->wYear - 1900;
  t.tm_mon  = st->wMonth - 1;
  t.tm_mday = st->wDay;
  t.tm_hour = st->wHour;
  t.tm_min  = st->wMinute;
  t.tm_sec  = st->wSecond;
  time_t secs = timegm(&t);
  uint64_t t100 = (static_cast<uint64_t>(secs) * 10000000ULL) +
                  (static_cast<uint64_t>(st->wMilliseconds) * 10000ULL) + kWinEpochDiff100ns;
  ft->dwLowDateTime  = static_cast<DWORD>(t100 & 0xFFFFFFFFULL);
  ft->dwHighDateTime = static_cast<DWORD>(t100 >> 32);
  return 1;
}

URN_MS_ABI BOOL k32_FileTimeToSystemTime(const FILETIME* ft, SYSTEMTIME* st) {
  if (!ft || !st) return 0;
  uint64_t t100 = (static_cast<uint64_t>(ft->dwHighDateTime) << 32) | ft->dwLowDateTime;
  if (t100 < kWinEpochDiff100ns) t100 = kWinEpochDiff100ns;
  uint64_t unix100 = t100 - kWinEpochDiff100ns;
  time_t secs = static_cast<time_t>(unix100 / 10000000ULL);
  struct tm g{};
  gmtime_r(&secs, &g);
  st->wYear = static_cast<WORD>(g.tm_year + 1900);
  st->wMonth = static_cast<WORD>(g.tm_mon + 1);
  st->wDayOfWeek = static_cast<WORD>(g.tm_wday);
  st->wDay = static_cast<WORD>(g.tm_mday);
  st->wHour = static_cast<WORD>(g.tm_hour);
  st->wMinute = static_cast<WORD>(g.tm_min);
  st->wSecond = static_cast<WORD>(g.tm_sec);
  st->wMilliseconds = static_cast<WORD>((unix100 % 10000000ULL) / 10000ULL);
  return 1;
}

URN_MS_ABI BOOL k32_FileTimeToLocalFileTime(const FILETIME* in, FILETIME* out) {
  if (!in || !out) return 0;
  time_t now = std::time(nullptr);
  struct tm lt{};
  localtime_r(&now, &lt);
  int64_t offset_100ns = static_cast<int64_t>(lt.tm_gmtoff) * 10000000LL;
  uint64_t t = (static_cast<uint64_t>(in->dwHighDateTime) << 32) | in->dwLowDateTime;
  uint64_t loc = static_cast<uint64_t>(static_cast<int64_t>(t) + offset_100ns);
  out->dwLowDateTime  = static_cast<DWORD>(loc & 0xFFFFFFFFULL);
  out->dwHighDateTime = static_cast<DWORD>(loc >> 32);
  return 1;
}

URN_MS_ABI BOOL k32_LocalFileTimeToFileTime(const FILETIME* in, FILETIME* out) {
  if (!in || !out) return 0;
  time_t now = std::time(nullptr);
  struct tm lt{};
  localtime_r(&now, &lt);
  int64_t offset_100ns = static_cast<int64_t>(lt.tm_gmtoff) * 10000000LL;
  uint64_t t = (static_cast<uint64_t>(in->dwHighDateTime) << 32) | in->dwLowDateTime;
  uint64_t utc = static_cast<uint64_t>(static_cast<int64_t>(t) - offset_100ns);
  out->dwLowDateTime  = static_cast<DWORD>(utc & 0xFFFFFFFFULL);
  out->dwHighDateTime = static_cast<DWORD>(utc >> 32);
  return 1;
}

URN_MS_ABI void k32_GetLocalTime(SYSTEMTIME* st) {
  if (!st) return;
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  struct tm l{};
  localtime_r(&ts.tv_sec, &l);
  st->wYear = static_cast<WORD>(l.tm_year + 1900);
  st->wMonth = static_cast<WORD>(l.tm_mon + 1);
  st->wDayOfWeek = static_cast<WORD>(l.tm_wday);
  st->wDay = static_cast<WORD>(l.tm_mday);
  st->wHour = static_cast<WORD>(l.tm_hour);
  st->wMinute = static_cast<WORD>(l.tm_min);
  st->wSecond = static_cast<WORD>(l.tm_sec);
  st->wMilliseconds = static_cast<WORD>(ts.tv_nsec / 1000000L);
}

URN_MS_ABI BOOL k32_IsProcessorFeaturePresent(DWORD feature) {
  switch (feature) {
    case 6:  // PF_XMMI_INSTRUCTIONS_AVAILABLE (SSE)
    case 10: // PF_XMMI64_INSTRUCTIONS_AVAILABLE (SSE2)
    case 12: // PF_NX_ENABLED
    case 13: // PF_SSE3_INSTRUCTIONS_AVAILABLE
    case 14: // PF_COMPARE_EXCHANGE128
    case 23: // PF_FASTFAIL_AVAILABLE
      return 1;
    default:
      return 0;
  }
}

URN_MS_ABI void k32_GetSystemInfo(SYSTEM_INFO* si) {
  if (!si) return;
  std::memset(si, 0, sizeof(SYSTEM_INFO));
  si->wProcessorArchitecture = 9; // PROCESSOR_ARCHITECTURE_AMD64
  si->dwPageSize = static_cast<DWORD>(sysconf(_SC_PAGESIZE));
  si->lpMinimumApplicationAddress = reinterpret_cast<void*>(0x10000);
  si->lpMaximumApplicationAddress = reinterpret_cast<void*>(0x00007FFFFFFEFFFFULL);
  unsigned cores = effective_guest_cores(64u);
  si->dwNumberOfProcessors = cores;
  si->dwActiveProcessorMask = (cores >= 64) ? ~0ULL : ((1ULL << cores) - 1ULL);
  si->dwProcessorType = 8664;
  si->dwAllocationGranularity = 65536;
}

URN_MS_ABI HMODULE k32_GetModuleHandleW(LPCWSTR lpModuleName) {
  if (!lpModuleName) {
    auto* m = Runtime::instance().main_module();
    return m ? m->base : nullptr;
  }
  std::string name = utf::wstr_to_utf8(lpModuleName);
  auto* m = Runtime::instance().find_loaded_module(name);
  if (!m) {
    cpu::set_last_error(kErrorModNotFound);
    return nullptr;
  }
  return m->base;
}

URN_MS_ABI HMODULE k32_GetModuleHandleA(LPCSTR lpModuleName) {
  if (!lpModuleName) return k32_GetModuleHandleW(nullptr);
  auto* m = Runtime::instance().find_loaded_module(lpModuleName);
  if (!m) {
    cpu::set_last_error(kErrorModNotFound);
    return nullptr;
  }
  return m->base;
}

URN_MS_ABI BOOL k32_GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule) {
  if (!phModule) return 0;
  *phModule = nullptr;
  if (dwFlags & 0x00000004u) { // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
    uint64_t addr = reinterpret_cast<uint64_t>(lpModuleName);
    auto* m = Runtime::instance().find_module_containing_address(addr);
    if (!m) {
      cpu::set_last_error(kErrorModNotFound);
      return 0;
    }
    *phModule = m->base;
    return 1;
  }
  HMODULE h = k32_GetModuleHandleW(lpModuleName);
  if (!h) return 0;
  *phModule = h;
  return 1;
}

URN_MS_ABI BOOL k32_GetModuleHandleExA(DWORD dwFlags, LPCSTR lpModuleName, HMODULE* phModule) {
  if (!phModule) return 0;
  *phModule = nullptr;
  if (dwFlags & 0x00000004u) { // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
    uint64_t addr = reinterpret_cast<uint64_t>(lpModuleName);
    auto* m = Runtime::instance().find_module_containing_address(addr);
    if (!m) {
      cpu::set_last_error(kErrorModNotFound);
      return 0;
    }
    *phModule = m->base;
    return 1;
  }
  HMODULE h = k32_GetModuleHandleA(lpModuleName);
  if (!h) return 0;
  *phModule = h;
  return 1;
}

URN_MS_ABI HMODULE k32_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE /*hFile*/, DWORD dwFlags) {
  if (!lpLibFileName) return nullptr;
  std::string name = utf::wstr_to_utf8(lpLibFileName);
  bool run_init = (dwFlags & (0x00000001u /*DONT_RESOLVE*/ | 0x00000002u /*AS_DATAFILE*/ |
                              0x00000020u /*AS_IMAGE_RESOURCE*/ | 0x00000040u /*AS_DATAFILE_EXCLUSIVE*/)) == 0;
  auto* m = Runtime::instance().load_module(name, run_init);
  HMODULE ret = m ? m->base : nullptr;
  if (ret && (dwFlags & 0x00000020u /*LOAD_LIBRARY_AS_IMAGE_RESOURCE*/)) {
    ret = reinterpret_cast<HMODULE>(reinterpret_cast<uintptr_t>(ret) | 2u);
  } else if (ret && (dwFlags & (0x00000002u | 0x00000040u))) {
    ret = reinterpret_cast<HMODULE>(reinterpret_cast<uintptr_t>(ret) | 1u);
  }
  URN_TRACE("loader", "LoadLibraryExW('%s', flags=0x%x) -> %p", name.c_str(), dwFlags, ret);
  return ret;
}

URN_MS_ABI HMODULE k32_LoadLibraryW(LPCWSTR lpLibFileName) {
  return k32_LoadLibraryExW(lpLibFileName, nullptr, 0);
}

URN_MS_ABI HMODULE k32_LoadLibraryA(LPCSTR lpLibFileName) {
  if (!lpLibFileName) return nullptr;
  auto* m = Runtime::instance().load_module(lpLibFileName, true);
  URN_TRACE("loader", "LoadLibraryA('%s') -> %p", lpLibFileName, m ? m->base : nullptr);
  return m ? m->base : nullptr;
}

std::mutex g_dll_dir_mtx;
std::unordered_set<void*> g_dll_cookies;
uintptr_t g_next_dll_cookie = 0x10000;

std::mutex g_power_mtx;
std::unordered_set<HANDLE> g_power_requests;
uintptr_t g_next_power_handle = 0x50000;

URN_MS_ABI DWORD k32_SetHandleCount(DWORD /*count*/) {
  return 32;
}

URN_MS_ABI BOOL k32_SetDllDirectoryW(LPCWSTR path) {
  if (path && path[0] != 0) {
    std::string p = utf::wstr_to_utf8(path);
    URN_INFO("loader", "SetDllDirectoryW('%s')", p.c_str());
    Runtime::instance().set_dll_directory(Runtime::instance().vfs.to_host_path(p));
  } else {
    Runtime::instance().set_dll_directory({});
  }
  {
    std::lock_guard<std::mutex> lk(g_dll_dir_mtx);
    g_dll_cookies.clear();
  }
  return 1;
}

URN_MS_ABI void* k32_AddDllDirectory(LPCWSTR path) {
  if (path && path[0] != 0) {
    std::string p = utf::wstr_to_utf8(path);
    URN_INFO("loader", "AddDllDirectory('%s')", p.c_str());
    Runtime::instance().add_dll_directory(Runtime::instance().vfs.to_host_path(p));
  }
  std::lock_guard<std::mutex> lk(g_dll_dir_mtx);
  g_next_dll_cookie += 0x10;
  void* cookie = reinterpret_cast<void*>(g_next_dll_cookie);
  g_dll_cookies.insert(cookie);
  return cookie;
}

URN_MS_ABI BOOL k32_RemoveDllDirectory(void* cookie) {
  std::lock_guard<std::mutex> lk(g_dll_dir_mtx);
  if (g_dll_cookies.erase(cookie) > 0) return 1;
  cpu::set_last_error(87); // ERROR_INVALID_PARAMETER
  return 0;
}

URN_MS_ABI HANDLE k32_PowerCreateRequest(const void* reason_context) {
  if (!reason_context) {
    cpu::set_last_error(87); // ERROR_INVALID_PARAMETER
    return nullptr;
  }
  std::lock_guard<std::mutex> lk(g_power_mtx);
  g_next_power_handle += 0x10;
  HANDLE h = reinterpret_cast<HANDLE>(g_next_power_handle);
  g_power_requests.insert(h);
  return h;
}

URN_MS_ABI BOOL k32_PowerSetRequest(HANDLE handle, int32_t /*request_type*/) {
  std::lock_guard<std::mutex> lk(g_power_mtx);
  if (g_power_requests.contains(handle)) return 1;
  cpu::set_last_error(6); // ERROR_INVALID_HANDLE
  return 0;
}

URN_MS_ABI BOOL k32_PowerClearRequest(HANDLE handle, int32_t /*request_type*/) {
  std::lock_guard<std::mutex> lk(g_power_mtx);
  if (g_power_requests.contains(handle)) return 1;
  cpu::set_last_error(6); // ERROR_INVALID_HANDLE
  return 0;
}

URN_MS_ABI BOOL k32_FreeLibrary(HMODULE /*hLibModule*/) {
  return 1;
}

URN_MS_ABI void k32_ExitThread(DWORD code) {
  on_current_thread_exit(code);
  pthread_exit(nullptr);
}

URN_MS_ABI void k32_FreeLibraryAndExitThread(HMODULE /*hLibModule*/, DWORD exitCode) {
  on_current_thread_exit(exitCode);
  pthread_exit(nullptr);
}

URN_MS_ABI void* k32_GetProcAddress(HMODULE hModule, LPCSTR lpProcName) {
  if (!hModule || !lpProcName) {
    cpu::set_last_error(kErrorProcNotFound);
    return nullptr;
  }
  auto* m = Runtime::instance().find_module_by_handle(hModule);
  if (!m) {
    cpu::set_last_error(kErrorProcNotFound);
    return nullptr;
  }
  uintptr_t raw = reinterpret_cast<uintptr_t>(lpProcName);
  bool by_ord = (raw < 0x10000);
  uint16_t ord = by_ord ? static_cast<uint16_t>(raw) : 0;
  std::string_view name = by_ord ? std::string_view{} : std::string_view(lpProcName);
  void* fn = Runtime::instance().get_proc_address(m, name, ord, by_ord, /*allow_stub=*/false);
  if (!fn) {
    URN_INFO("proc", "GetProcAddress(%s, '%s') -> NULL",
             m->name.c_str(), by_ord ? "<ord>" : lpProcName);
    cpu::set_last_error(kErrorProcNotFound);
  }
  return fn;
}

URN_MS_ABI DWORD k32_GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize) {
  auto* m = Runtime::instance().find_module_by_handle(hModule);
  if (!m || !lpFilename || nSize == 0) return 0;
  std::u16string w = utf::utf8_to_utf16(m->win_path);
  DWORD copy = static_cast<DWORD>(std::min<size_t>(w.size(), nSize - 1));
  std::memcpy(lpFilename, w.data(), copy * sizeof(char16_t));
  lpFilename[copy] = 0;
  return copy;
}

URN_MS_ABI DWORD k32_GetModuleFileNameA(HMODULE hModule, LPSTR lpFilename, DWORD nSize) {
  auto* m = Runtime::instance().find_module_by_handle(hModule);
  if (!m || !lpFilename || nSize == 0) return 0;
  DWORD copy = static_cast<DWORD>(std::min<size_t>(m->win_path.size(), nSize - 1));
  std::memcpy(lpFilename, m->win_path.data(), copy);
  lpFilename[copy] = '\0';
  return copy;
}

URN_MS_ABI LPSTR k32_GetCommandLineA() {
  return const_cast<LPSTR>(Runtime::instance().cmdline_utf8().c_str());
}

URN_MS_ABI LPWSTR k32_GetCommandLineW() {
  return const_cast<LPWSTR>(Runtime::instance().cmdline_utf16().c_str());
}

URN_MS_ABI void k32_GetStartupInfoW(STARTUPINFOW* si) {
  if (!si) return;
  std::memset(si, 0, sizeof(STARTUPINFOW));
  si->cb = sizeof(STARTUPINFOW);
  si->wShowWindow = 1; // SW_SHOWNORMAL
}

URN_MS_ABI LPWSTR k32_GetEnvironmentStringsW() {
  static const char16_t kEnv[] =
      u"USERPROFILE=C:\\Users\\urn\0"
      u"APPDATA=C:\\Users\\urn\\AppData\\Roaming\0"
      u"LOCALAPPDATA=C:\\Users\\urn\\AppData\\Local\0"
      u"TEMP=C:\\Temp\0"
      u"TMP=C:\\Temp\0"
      u"SystemRoot=C:\\Windows\0"
      u"COMPUTERNAME=URN-DEVICE\0"
      u"USERNAME=urn\0\0";
  auto* buf = new char16_t[sizeof(kEnv) / sizeof(char16_t)];
  std::memcpy(buf, kEnv, sizeof(kEnv));
  return buf;
}

URN_MS_ABI BOOL k32_FreeEnvironmentStringsW(LPWSTR penv) {
  delete[] penv;
  return 1;
}

URN_MS_ABI LPSTR k32_GetEnvironmentStringsA() {
  static const char kEnv[] =
      "USERPROFILE=C:\\Users\\urn\0"
      "APPDATA=C:\\Users\\urn\\AppData\\Roaming\0"
      "LOCALAPPDATA=C:\\Users\\urn\\AppData\\Local\0"
      "TEMP=C:\\Temp\0"
      "TMP=C:\\Temp\0"
      "SystemRoot=C:\\Windows\0"
      "COMPUTERNAME=URN-DEVICE\0"
      "USERNAME=urn\0\0";
  auto* buf = new char[sizeof(kEnv)];
  std::memcpy(buf, kEnv, sizeof(kEnv));
  return buf;
}

URN_MS_ABI BOOL k32_FreeEnvironmentStringsA(LPSTR penv) {
  delete[] penv;
  return 1;
}

URN_MS_ABI HANDLE k32_OpenProcess(DWORD /*access*/, BOOL /*inherit*/, DWORD pid) {
  if (pid == static_cast<DWORD>(getpid())) {
    // Never return (HANDLE)-1 (INVALID_HANDLE_VALUE): .NET SafeProcessHandle treats -1 as invalid!
    return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x00007F01u));
  }
  cpu::set_last_error(5); // ERROR_ACCESS_DENIED
  return nullptr;
}

std::mutex g_env_mtx;
std::unordered_map<std::string, std::string> g_env_vars = {
  {"userprofile",  "C:\\Users\\urn"},
  {"appdata",      "C:\\Users\\urn\\AppData\\Roaming"},
  {"localappdata", "C:\\Users\\urn\\AppData\\Local"},
  {"temp",         "C:\\Temp"},
  {"tmp",          "C:\\Temp"},
  {"systemroot",   "C:\\Windows"},
  {"windir",       "C:\\Windows"},
  {"username",     "urn"},
  {"computername", "URN-DEVICE"},
};

URN_MS_ABI DWORD k32_GetEnvironmentVariableW(LPCWSTR name, LPWSTR buf, DWORD size) {
  if (!name) return 0;
  std::string raw_name = utf::wstr_to_utf8(name);
  std::string key = utf::ascii_lower(raw_name);
  std::string val;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(g_env_mtx);
    if (auto it = g_env_vars.find(key); it != g_env_vars.end()) {
      val = it->second;
      found = true;
    }
  }
  if (!found) {
    if (const char* env_v = std::getenv(raw_name.c_str())) {
      val = env_v;
      found = true;
    }
  }
  if (!found) {
    cpu::set_last_error(203); // ERROR_ENVVAR_NOT_FOUND
    return 0;
  }
  std::u16string w = utf::utf8_to_utf16(val);
  if (!buf || size <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(buf, w.data(), w.size() * sizeof(char16_t));
  buf[w.size()] = 0;
  return static_cast<DWORD>(w.size());
}

URN_MS_ABI BOOL k32_SetEnvironmentVariableW(LPCWSTR name, LPCWSTR value) {
  if (!name) return 0;
  std::string key = utf::wstr_to_lower_utf8(name);
  std::lock_guard<std::mutex> lock(g_env_mtx);
  if (!value) {
    g_env_vars.erase(key);
  } else {
    g_env_vars[key] = utf::wstr_to_utf8(value);
  }
  return 1;
}

URN_MS_ABI void* k32_RtlPcToFileHeader(void* pc, void** base_out) {
  auto* m = Runtime::instance().find_module_containing_address(reinterpret_cast<uint64_t>(pc));
  void* b = m ? m->base : nullptr;
  if (base_out) *base_out = b;
  return b;
}

std::atomic<void*> g_unhandled_exc_filter{nullptr};
std::atomic<DWORD> g_proc_error_mode{0};
thread_local DWORD t_thread_error_mode = 0;

URN_MS_ABI void* k32_SetUnhandledExceptionFilter(void* fn) {
  return g_unhandled_exc_filter.exchange(fn);
}
URN_MS_ABI LONG  k32_UnhandledExceptionFilter(void* /*info*/) {
  return 1; // EXCEPTION_EXECUTE_HANDLER (never 0, which SEH handlers confuse with ExceptionContinueExecution)
}

URN_MS_ABI void k32_ExitProcess(DWORD code) {
  URN_INFO("proc", "ExitProcess(%u)", code);
  Runtime::instance().exit_or_chain_launch(static_cast<int>(code));
}

URN_MS_ABI BOOL k32_GetThreadTimes(HANDLE /*hThread*/, FILETIME* creation, FILETIME* exit_t,
                                     FILETIME* kernel_t, FILETIME* user_t) {
  FILETIME zero{0, 0};
  if (creation) k32_GetSystemTimeAsFileTime(creation);
  if (exit_t)   *exit_t = zero;
  struct timespec ts{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  uint64_t t100 = static_cast<uint64_t>(ts.tv_sec) * 10000000ULL + static_cast<uint64_t>(ts.tv_nsec) / 100ULL;
  if (kernel_t) *kernel_t = zero;
  if (user_t) {
    user_t->dwLowDateTime  = static_cast<DWORD>(t100 & 0xFFFFFFFFULL);
    user_t->dwHighDateTime = static_cast<DWORD>(t100 >> 32);
  }
  return 1;
}

URN_MS_ABI BOOL k32_GetProcessTimes(HANDLE /*hProc*/, FILETIME* creation, FILETIME* exit_t,
                                      FILETIME* kernel_t, FILETIME* user_t) {
  return k32_GetThreadTimes(nullptr, creation, exit_t, kernel_t, user_t);
}

URN_MS_ABI BOOL k32_GetSystemTimes(FILETIME* idle, FILETIME* kernel, FILETIME* user) {
  FILETIME now{};
  k32_GetSystemTimeAsFileTime(&now);
  if (idle)   *idle   = now;
  if (kernel) *kernel = now;
  if (user)   *user   = now;
  return 1;
}

URN_MS_ABI DWORD k32_GetTimeZoneInformation(void* tzi) {
  if (!tzi) return 0xFFFFFFFFu;
  std::memset(tzi, 0, 172);
  time_t now = std::time(nullptr);
  struct tm lt{};
  localtime_r(&now, &lt);
  // Windows Bias is in minutes: UTC = local + Bias => Bias = -(tm_gmtoff / 60)
  int32_t bias = static_cast<int32_t>(-lt.tm_gmtoff / 60);
  std::memcpy(tzi, &bias, 4);
  const char16_t tzname[] = u"Local";
  std::memcpy(static_cast<uint8_t*>(tzi) + 4, tzname, sizeof(tzname));
  return lt.tm_isdst > 0 ? 2u : 1u; // TIME_ZONE_ID_DAYLIGHT / STANDARD
}

URN_MS_ABI DWORD k32_GetDynamicTimeZoneInformation(void* dtzi) {
  if (!dtzi) return 0xFFFFFFFFu;
  std::memset(dtzi, 0, 432);
  return k32_GetTimeZoneInformation(dtzi);
}

URN_MS_ABI BOOL k32_SystemTimeToTzSpecificLocalTime(const void* /*tz*/, const SYSTEMTIME* utc, SYSTEMTIME* local) {
  if (!utc || !local) return 0;
  FILETIME ft{};
  k32_SystemTimeToFileTime(utc, &ft);
  uint64_t t100 = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  time_t now = std::time(nullptr);
  struct tm lt{};
  localtime_r(&now, &lt);
  int64_t adj = static_cast<int64_t>(t100) + static_cast<int64_t>(lt.tm_gmtoff) * 10000000LL;
  if (adj < 0) adj = 0;
  FILETIME lft{static_cast<DWORD>(static_cast<uint64_t>(adj) & 0xFFFFFFFFULL),
               static_cast<DWORD>(static_cast<uint64_t>(adj) >> 32)};
  return k32_FileTimeToSystemTime(&lft, local);
}

URN_MS_ABI BOOL k32_TzSpecificLocalTimeToSystemTime(const void* /*tz*/, const SYSTEMTIME* local, SYSTEMTIME* utc) {
  if (!local || !utc) return 0;
  FILETIME ft{};
  k32_SystemTimeToFileTime(local, &ft);
  uint64_t t100 = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  time_t now = std::time(nullptr);
  struct tm lt{};
  localtime_r(&now, &lt);
  int64_t adj = static_cast<int64_t>(t100) - static_cast<int64_t>(lt.tm_gmtoff) * 10000000LL;
  if (adj < 0) adj = 0;
  FILETIME uft{static_cast<DWORD>(static_cast<uint64_t>(adj) & 0xFFFFFFFFULL),
               static_cast<DWORD>(static_cast<uint64_t>(adj) >> 32)};
  return k32_FileTimeToSystemTime(&uft, utc);
}

URN_MS_ABI BOOL k32_AreFileApisANSI() { return 1; }
URN_MS_ABI void k32_FlushProcessWriteBuffers() { __sync_synchronize(); }
URN_MS_ABI DWORD k32_GetCurrentProcessorNumber() {
  int cpu = sched_getcpu();
  return cpu >= 0 ? static_cast<DWORD>(cpu) : 0u;
}

URN_MS_ABI BOOL k32_InitializeProcThreadAttributeList(void* list, DWORD /*cnt*/, DWORD /*flags*/, SIZE_T* sz) {
  if (!list) {
    if (sz) *sz = 64;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  return 1;
}

URN_MS_ABI BOOL k32_UpdateProcThreadAttribute(void*, DWORD, ULONG_PTR, void*, SIZE_T, void*, SIZE_T*) { return 1; }
URN_MS_ABI void k32_DeleteProcThreadAttributeList(void*) {}

URN_MS_ABI DWORD k32_SetErrorMode(DWORD mode) {
  return g_proc_error_mode.exchange(mode);
}
URN_MS_ABI DWORD k32_GetErrorMode() {
  return g_proc_error_mode.load();
}
URN_MS_ABI BOOL  k32_SetThreadErrorMode(DWORD mode, DWORD* old_mode) {
  if (old_mode) *old_mode = t_thread_error_mode;
  t_thread_error_mode = mode;
  return 1;
}
struct PROCESS_INFORMATION64 {
  HANDLE hProcess;
  HANDLE hThread;
  DWORD  dwProcessId;
  DWORD  dwThreadId;
};
static_assert(sizeof(PROCESS_INFORMATION64) == 24);

URN_MS_ABI BOOL k32_CreateProcessW(LPCWSTR app, LPWSTR cmdline, void*, void*, BOOL,
                                   DWORD, void*, LPCWSTR, void*, void* pi_raw) {
  std::string a = app ? utf::wstr_to_utf8(app) : "";
  std::string c = cmdline ? utf::wstr_to_utf8(cmdline) : a;
  URN_INFO("proc", "CreateProcessW(app='%s', cmd='%s')", a.c_str(), c.c_str());

  auto url_pos = c.find("http://");
  if (url_pos == std::string::npos) url_pos = c.find("https://");
  if (url_pos != std::string::npos) {
    std::string url = c.substr(url_pos);
    while (!url.empty() && (url.back() == '"' || url.back() == ' ')) url.pop_back();
    SDL_OpenURL(url.c_str());
    if (pi_raw) {
      HANDLE sig_h = kernel::create_event(true, true);
      *static_cast<PROCESS_INFORMATION64*>(pi_raw) = PROCESS_INFORMATION64{sig_h, sig_h, 1000, 1001};
    }
    return 1;
  }

  std::string target = !a.empty() ? a : c;
  if (!target.empty() && target.front() == '"') {
    size_t q = target.find('"', 1);
    target = (q != std::string::npos) ? target.substr(1, q - 1) : target.substr(1);
  }
  std::filesystem::path hp = Runtime::instance().vfs.to_host_path(target, false);
  std::error_code ec;
  if (std::filesystem::is_regular_file(hp, ec) && ::access(hp.c_str(), X_OK) == 0) {
    pid_t pid = 0;
    std::string hp_s = hp.string();
    char* argv[] = {hp_s.data(), nullptr};
    if (::posix_spawn(&pid, hp_s.c_str(), nullptr, nullptr, argv, environ) == 0) {
      if (pi_raw) {
        HANDLE sig_h = kernel::create_event(true, true);
        *static_cast<PROCESS_INFORMATION64*>(pi_raw) =
            PROCESS_INFORMATION64{sig_h, sig_h, static_cast<DWORD>(pid), static_cast<DWORD>(pid)};
      }
      return 1;
    }
  }
  cpu::set_last_error(kErrorFileNotFound);
  return 0;
}

URN_MS_ABI BOOL k32_CreateProcessA(LPCSTR app, LPSTR cmdline, void* psa, void* tsa, BOOL inh,
                                   DWORD flags, void* env, LPCSTR cwd, void* si, void* pi) {
  std::u16string wa = app ? utf::ansi_to_utf16(app) : u"";
  std::u16string wc = cmdline ? utf::ansi_to_utf16(cmdline) : u"";
  std::u16string wd = cwd ? utf::ansi_to_utf16(cwd) : u"";
  return k32_CreateProcessW(app ? wa.c_str() : nullptr,
                            cmdline ? wc.data() : nullptr,
                            psa, tsa, inh, flags, env,
                            cwd ? wd.c_str() : nullptr, si, pi);
}

URN_MS_ABI BOOL k32_TerminateProcess(HANDLE /*hProc*/, DWORD code) {
  URN_INFO("proc", "TerminateProcess(%u)", code);
  std::_Exit(static_cast<int>(code));
}

URN_MS_ABI void k32_OutputDebugStringA(LPCSTR s) {
  if (!s || !*s) return;
  std::string msg = utf::ansi_to_utf8(s);
  while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
  if (!msg.empty()) URN_INFO("dbg", "%s", msg.c_str());
}

URN_MS_ABI void k32_OutputDebugStringW(LPCWSTR s) {
  if (!s || !*s) return;
  std::string msg = utf::wstr_to_utf8(s);
  while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
  if (!msg.empty()) URN_INFO("dbg", "%s", msg.c_str());
}

URN_MS_ABI HANDLE k32_LoadLibraryExA(LPCSTR name, HANDLE, DWORD) {
  if (!name) return nullptr;
  auto* mod = Runtime::instance().load_module(name, true);
  return mod ? reinterpret_cast<HANDLE>(mod->base) : nullptr;
}

URN_MS_ABI BOOL k32_SetEnvironmentVariableA(LPCSTR name, LPCSTR value) {
  if (!name) return 0;
  std::u16string wn = utf::ansi_to_utf16(name);
  std::u16string wv = value ? utf::ansi_to_utf16(value) : std::u16string{};
  return k32_SetEnvironmentVariableW(wn.c_str(), value ? wv.c_str() : nullptr);
}

struct IMAGE_DELAYLOAD_DESC {
  uint32_t AllAttributes, DllNameRVA, ModuleHandleRVA, ImportAddressTableRVA;
  uint32_t ImportNameTableRVA, BoundImportAddressTableRVA, UnloadInformationTableRVA, TimeDateStamp;
};

URN_MS_ABI void* k32_ResolveDelayLoadedAPI(void* parent_base, const IMAGE_DELAYLOAD_DESC* desc,
                                           void*, void*, void** thunk_addr, DWORD) {
  if (!parent_base || !desc || !thunk_addr) return nullptr;
  auto* base = static_cast<uint8_t*>(parent_base);
  const char* dll_name = reinterpret_cast<const char*>(base + desc->DllNameRVA);
  auto& rt = Runtime::instance();
  pe::LoadedModule* mod = rt.load_module(dll_name, true);
  if (!mod) {
    URN_WARN("loader", "ResolveDelayLoadedAPI: failed to load '%s'", dll_name ? dll_name : "");
    return nullptr;
  }
  if (desc->ModuleHandleRVA) {
    *reinterpret_cast<void**>(base + desc->ModuleHandleRVA) = mod->base;
  }
  auto iat_base = reinterpret_cast<uintptr_t>(base + desc->ImportAddressTableRVA);
  size_t idx = (reinterpret_cast<uintptr_t>(thunk_addr) - iat_base) / sizeof(uint64_t);
  uint64_t entry = reinterpret_cast<const uint64_t*>(base + desc->ImportNameTableRVA)[idx];
  bool by_ord = (entry & (1ULL << 63)) != 0;
  uint16_t ord = static_cast<uint16_t>(entry & 0xFFFFu);
  std::string fname = by_ord ? std::string() : std::string(reinterpret_cast<const char*>(base + entry + 2));
  void* fn = rt.get_proc_address(mod, fname, ord, by_ord, /*allow_stub=*/true);
  if (fn) *thunk_addr = fn;
  URN_INFO("loader", "ResolveDelayLoadedAPI('%s', '%s') -> %p", dll_name, fname.c_str(), fn);
  return fn;
}

struct WinModuleInfo {
  void* lpBaseOfDll;
  DWORD SizeOfImage;
  void* EntryPoint;
};

URN_MS_ABI BOOL k32_EnumProcessModules(HANDLE, HMODULE* lphModule, DWORD cb, DWORD* lpcbNeeded) {
  auto mods = Runtime::instance().list_loaded_modules();
  DWORD needed = static_cast<DWORD>(mods.size() * sizeof(HMODULE));
  if (lpcbNeeded) *lpcbNeeded = needed;
  if (lphModule && cb >= sizeof(HMODULE)) {
    size_t cap = cb / sizeof(HMODULE);
    size_t n = std::min(mods.size(), cap);
    for (size_t i = 0; i < n; ++i) lphModule[i] = mods[i]->base;
  }
  return 1;
}

URN_MS_ABI BOOL k32_EnumProcessModulesEx(HANDLE hProc, HMODULE* lphModule, DWORD cb, DWORD* lpcbNeeded, DWORD /*dwFilterFlag*/) {
  return k32_EnumProcessModules(hProc, lphModule, cb, lpcbNeeded);
}

URN_MS_ABI BOOL k32_EnumProcesses(DWORD* pids, DWORD cb, DWORD* lpcbNeeded) {
  if (lpcbNeeded) *lpcbNeeded = sizeof(DWORD);
  if (pids && cb >= sizeof(DWORD)) pids[0] = static_cast<DWORD>(getpid());
  return 1;
}

URN_MS_ABI DWORD k32_GetModuleBaseNameW(HANDLE, HMODULE hMod, LPWSTR buf, DWORD size) {
  auto* m = Runtime::instance().find_module_by_handle(hMod);
  if (!m || !buf || size == 0) return 0;
  std::u16string w = utf::utf8_to_utf16(m->name);
  size_t copy = std::min<size_t>(w.size(), size - 1);
  std::memcpy(buf, w.data(), copy * sizeof(char16_t));
  buf[copy] = 0;
  return static_cast<DWORD>(copy);
}

URN_MS_ABI DWORD k32_GetModuleBaseNameA(HANDLE, HMODULE hMod, LPSTR buf, DWORD size) {
  auto* m = Runtime::instance().find_module_by_handle(hMod);
  if (!m || !buf || size == 0) return 0;
  size_t len = std::min<size_t>(m->name.size(), size - 1);
  std::memcpy(buf, m->name.c_str(), len);
  buf[len] = 0;
  return static_cast<DWORD>(len);
}

URN_MS_ABI DWORD k32_GetModuleFileNameExW(HANDLE, HMODULE hMod, LPWSTR buf, DWORD size) {
  return k32_GetModuleFileNameW(hMod, buf, size);
}

URN_MS_ABI DWORD k32_GetModuleFileNameExA(HANDLE, HMODULE hMod, LPSTR buf, DWORD size) {
  return k32_GetModuleFileNameA(hMod, buf, size);
}

URN_MS_ABI BOOL k32_GetModuleInformation(HANDLE, HMODULE hMod, WinModuleInfo* info, DWORD cb) {
  if (!info || cb < sizeof(WinModuleInfo)) return 0;
  auto* m = Runtime::instance().find_module_by_handle(hMod);
  if (!m) {
    cpu::set_last_error(6); // ERROR_INVALID_HANDLE
    return 0;
  }
  info->lpBaseOfDll = m->base;
  info->SizeOfImage = static_cast<DWORD>(m->mapped_size);
  info->EntryPoint  = m->entry_rva ? (m->base + m->entry_rva) : nullptr;
  return 1;
}

URN_MS_ABI BOOL k32_SetThreadStackGuarantee(DWORD* stack_bytes) {
  if (!stack_bytes) return 0;
  static thread_local DWORD t_guard = 0x4000;
  DWORD prev = t_guard;
  if (*stack_bytes > t_guard) t_guard = *stack_bytes;
  *stack_bytes = prev;
  return 1;
}

std::atomic<DWORD> g_priority_class{0x20u}; // NORMAL_PRIORITY_CLASS
URN_MS_ABI DWORD k32_GetPriorityClass(HANDLE) { return g_priority_class.load(); }
URN_MS_ABI BOOL  k32_SetPriorityClass(HANDLE, DWORD cls) {
  if (cls) g_priority_class.store(cls);
  return 1;
}
URN_MS_ABI BOOL  k32_GetProcessWorkingSetSize(HANDLE, HANDLE* min_ws, HANDLE* max_ws) {
  if (min_ws) *min_ws = reinterpret_cast<HANDLE>(4u * 1024u * 1024u);
  if (max_ws) *max_ws = reinterpret_cast<HANDLE>(512u * 1024u * 1024u);
  return 1;
}
URN_MS_ABI BOOL k32_SetProcessWorkingSetSize(HANDLE, HANDLE, HANDLE) { return 1; }
URN_MS_ABI HANDLE k32_GetConsoleWindow() { return nullptr; }

} // namespace

void register_k32_proc(Runtime& rt) {
  URN_REG_K32(rt, "GetLastError",               k32_GetLastError);
  URN_REG_K32(rt, "SetLastError",               k32_SetLastError);
  URN_REG_K32(rt, "GetCurrentProcessId",        k32_GetCurrentProcessId);
  URN_REG_K32(rt, "GetCurrentThreadId",         k32_GetCurrentThreadId);
  URN_REG_K32(rt, "GetCurrentProcess",          k32_GetCurrentProcess);
  URN_REG_K32(rt, "GetCurrentThread",           k32_GetCurrentThread);
  URN_REG_K32(rt, "IsDebuggerPresent",          k32_IsDebuggerPresent);
  URN_REG_K32(rt, "QueryPerformanceFrequency",  k32_QueryPerformanceFrequency);
  URN_REG_K32(rt, "QueryPerformanceCounter",    k32_QueryPerformanceCounter);
  URN_REG_K32(rt, "GetTickCount",               k32_GetTickCount);
  URN_REG_K32(rt, "GetTickCount64",             k32_GetTickCount64);
  URN_REG_K32(rt, "GetSystemTimeAsFileTime",    k32_GetSystemTimeAsFileTime);
  URN_REG_K32(rt, "GetSystemTimePreciseAsFileTime", k32_GetSystemTimeAsFileTime);
  URN_REG_K32(rt, "GetSystemTime",              k32_GetSystemTime);
  URN_REG_K32(rt, "GetLocalTime",               k32_GetLocalTime);
  URN_REG_K32(rt, "SystemTimeToFileTime",       k32_SystemTimeToFileTime);
  URN_REG_K32(rt, "FileTimeToSystemTime",       k32_FileTimeToSystemTime);
  URN_REG_K32(rt, "FileTimeToLocalFileTime",    k32_FileTimeToLocalFileTime);
  URN_REG_K32(rt, "LocalFileTimeToFileTime",    k32_LocalFileTimeToFileTime);
  URN_REG_K32(rt, "GetThreadTimes",             k32_GetThreadTimes);
  URN_REG_K32(rt, "GetProcessTimes",            k32_GetProcessTimes);
  URN_REG_K32(rt, "GetSystemTimes",             k32_GetSystemTimes);
  URN_REG_K32(rt, "GetTimeZoneInformation",     k32_GetTimeZoneInformation);
  URN_REG_K32_BOTH(rt, "GetDynamicTimeZoneInformation", k32_GetDynamicTimeZoneInformation);
  URN_REG_K32_BOTH(rt, "SystemTimeToTzSpecificLocalTime", k32_SystemTimeToTzSpecificLocalTime);
  URN_REG_K32_BOTH(rt, "TzSpecificLocalTimeToSystemTime", k32_TzSpecificLocalTimeToSystemTime);
  URN_REG_K32(rt, "AreFileApisANSI",            k32_AreFileApisANSI);
  URN_REG_K32(rt, "FlushProcessWriteBuffers",   k32_FlushProcessWriteBuffers);
  URN_REG_K32(rt, "GetCurrentProcessorNumber",  k32_GetCurrentProcessorNumber);
  URN_REG_K32(rt, "IsProcessorFeaturePresent",  k32_IsProcessorFeaturePresent);
  URN_REG_K32(rt, "GetSystemInfo",              k32_GetSystemInfo);
  URN_REG_K32(rt, "GetNativeSystemInfo",        k32_GetSystemInfo);
  URN_REG_K32(rt, "GetModuleHandleW",           k32_GetModuleHandleW);
  URN_REG_K32(rt, "GetModuleHandleA",           k32_GetModuleHandleA);
  URN_REG_K32(rt, "GetModuleHandleExW",         k32_GetModuleHandleExW);
  URN_REG_K32(rt, "GetModuleHandleExA",         k32_GetModuleHandleExA);
  URN_REG_K32(rt, "LoadLibraryExW",             k32_LoadLibraryExW);
  URN_REG_K32(rt, "LoadLibraryW",               k32_LoadLibraryW);
  URN_REG_K32(rt, "LoadLibraryA",               k32_LoadLibraryA);
  URN_REG_K32_BOTH(rt, "SetHandleCount",        k32_SetHandleCount);
  URN_REG_K32(rt, "SetDllDirectoryW",           k32_SetDllDirectoryW);
  URN_REG_K32_BOTH(rt, "AddDllDirectory",              k32_AddDllDirectory);
  URN_REG_K32_BOTH(rt, "RemoveDllDirectory",    k32_RemoveDllDirectory);
  URN_REG_K32_BOTH(rt, "PowerCreateRequest",    k32_PowerCreateRequest);
  URN_REG_K32_BOTH(rt, "PowerSetRequest",       k32_PowerSetRequest);
  URN_REG_K32_BOTH(rt, "PowerClearRequest",     k32_PowerClearRequest);
  URN_REG_K32(rt, "FreeLibrary",                k32_FreeLibrary);
  URN_REG_K32(rt, "DisableThreadLibraryCalls",  k32_DisableThreadLibraryCalls);
  URN_REG_K32(rt, "ExitThread",                 k32_ExitThread);
  URN_REG_K32(rt, "FreeLibraryAndExitThread",   k32_FreeLibraryAndExitThread);
  URN_REG_K32(rt, "GetProcAddress",             k32_GetProcAddress);
  URN_REG_K32(rt, "GetModuleFileNameW",         k32_GetModuleFileNameW);
  URN_REG_K32(rt, "GetModuleFileNameA",         k32_GetModuleFileNameA);
  URN_REG_K32(rt, "GetCommandLineA",            k32_GetCommandLineA);
  URN_REG_K32(rt, "GetCommandLineW",            k32_GetCommandLineW);
  URN_REG_K32(rt, "GetStartupInfoW",            k32_GetStartupInfoW);
  URN_REG_K32(rt, "GetEnvironmentStringsW",     k32_GetEnvironmentStringsW);
  URN_REG_K32(rt, "FreeEnvironmentStringsW",    k32_FreeEnvironmentStringsW);
  URN_REG_K32(rt, "GetEnvironmentStrings",      k32_GetEnvironmentStringsA);
  URN_REG_K32(rt, "GetEnvironmentStringsA",     k32_GetEnvironmentStringsA);
  URN_REG_K32(rt, "FreeEnvironmentStringsA",    k32_FreeEnvironmentStringsA);
  URN_REG_K32(rt, "GetEnvironmentVariableW",    k32_GetEnvironmentVariableW);
  URN_REG_K32(rt, "SetEnvironmentVariableW",    k32_SetEnvironmentVariableW);
  URN_REG_K32(rt, "OpenProcess",                k32_OpenProcess);
  URN_REG_K32(rt, "RtlPcToFileHeader",          k32_RtlPcToFileHeader);
  URN_REG_K32(rt, "SetUnhandledExceptionFilter",k32_SetUnhandledExceptionFilter);
  URN_REG_K32(rt, "UnhandledExceptionFilter",   k32_UnhandledExceptionFilter);
  URN_REG_K32(rt, "SetErrorMode",               k32_SetErrorMode);
  URN_REG_K32(rt, "GetErrorMode",               k32_GetErrorMode);
  URN_REG_K32(rt, "SetThreadErrorMode",         k32_SetThreadErrorMode);
  URN_REG_K32(rt, "ExitProcess",                k32_ExitProcess);
  URN_REG_K32(rt, "TerminateProcess",           k32_TerminateProcess);
  URN_REG_K32(rt, "CreateProcessW",             k32_CreateProcessW);
  URN_REG_K32(rt, "CreateProcessA",             k32_CreateProcessA);
  URN_REG_K32(rt, "InitializeProcThreadAttributeList", k32_InitializeProcThreadAttributeList);
  URN_REG_K32(rt, "UpdateProcThreadAttribute",         k32_UpdateProcThreadAttribute);
  URN_REG_K32(rt, "DeleteProcThreadAttributeList",     k32_DeleteProcThreadAttributeList);
  URN_REG_K32(rt, "OutputDebugStringA",                k32_OutputDebugStringA);
  URN_REG_K32(rt, "OutputDebugStringW",                k32_OutputDebugStringW);
  URN_REG_K32(rt, "LoadLibraryExA",                    k32_LoadLibraryExA);
  URN_REG_K32_BOTH(rt, "SetEnvironmentVariableA",      k32_SetEnvironmentVariableA);
  URN_REG_K32_BOTH(rt, "ResolveDelayLoadedAPI",        k32_ResolveDelayLoadedAPI);
  URN_REG_K32(rt, "K32EnumProcessModules",             k32_EnumProcessModules);
  URN_REG_K32(rt, "K32EnumProcessModulesEx",           k32_EnumProcessModulesEx);
  URN_REG_K32_BOTH(rt, "K32EnumProcesses",             k32_EnumProcesses);
  URN_REG_K32_BOTH(rt, "K32GetModuleBaseNameW",        k32_GetModuleBaseNameW);
  URN_REG_K32_BOTH(rt, "K32GetModuleBaseNameA",        k32_GetModuleBaseNameA);
  URN_REG_K32(rt, "K32GetModuleFileNameExW",           k32_GetModuleFileNameExW);
  URN_REG_K32_BOTH(rt, "K32GetModuleFileNameExA",      k32_GetModuleFileNameExA);
  URN_REG_K32(rt, "K32GetModuleInformation",           k32_GetModuleInformation);
  URN_REG_K32_BOTH(rt, "SetThreadStackGuarantee",      k32_SetThreadStackGuarantee);
  URN_REG_K32(rt, "GetPriorityClass",                  k32_GetPriorityClass);
  URN_REG_K32(rt, "SetPriorityClass",                  k32_SetPriorityClass);
  URN_REG_K32_BOTH(rt, "GetProcessWorkingSetSize",     k32_GetProcessWorkingSetSize);
  URN_REG_K32_BOTH(rt, "SetProcessWorkingSetSize",     k32_SetProcessWorkingSetSize);
  URN_REG_K32(rt, "GetConsoleWindow",                  k32_GetConsoleWindow);
  rt.register_api("psapi.dll", "EnumProcessModules",        &k32_EnumProcessModules);
  rt.register_api("psapi.dll", "EnumProcessModulesEx",      &k32_EnumProcessModulesEx);
  rt.register_api_both("psapi.dll", "EnumProcesses",        &k32_EnumProcesses);
  rt.register_api_both("psapi.dll", "GetModuleBaseNameW",   &k32_GetModuleBaseNameW);
  rt.register_api_both("psapi.dll", "GetModuleBaseNameA",   &k32_GetModuleBaseNameA);
  rt.register_api("psapi.dll", "GetModuleFileNameExW",      &k32_GetModuleFileNameExW);
  rt.register_api_both("psapi.dll", "GetModuleFileNameExA", &k32_GetModuleFileNameExA);
  rt.register_api("psapi.dll", "GetModuleInformation",      &k32_GetModuleInformation);
  rt.register_api_both<&k32_ResolveDelayLoadedAPI>("ntdll.dll", "LdrResolveDelayLoadedAPI");
  rt.register_api_both<&k32_RtlPcToFileHeader>("ntdll.dll",     "RtlPcToFileHeader");
  rt.register_api_both<&k32_RtlPcToFileHeader>("kernel32.dll",  "RtlPcToFileHeader");
}

} // namespace urn::win32
