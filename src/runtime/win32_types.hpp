#pragma once

#include "cpu/win64_ctx.hpp"
#include "runtime/runtime.hpp"

#include <cstdint>

namespace urn::win32 {

using BOOL      = int32_t;
using BYTE      = uint8_t;
using WORD      = uint16_t;
using DWORD     = uint32_t;
using LONG      = int32_t;
using ULONG     = uint32_t;
using LONGLONG  = int64_t;
using ULONGLONG = uint64_t;
using SIZE_T    = uint64_t;
using ULONG_PTR = uint64_t;
using LONG_PTR  = int64_t;
using HANDLE    = void*;
using HMODULE   = void*;
using LPVOID    = void*;
using LPCVOID   = const void*;
using WCHAR     = char16_t;
using LPWSTR    = char16_t*;
using LPCWSTR   = const char16_t*;
using LPSTR     = char*;
using LPCSTR    = const char*;

inline const HANDLE kInvalidHandle        = reinterpret_cast<HANDLE>(~static_cast<uintptr_t>(0));
inline const HANDLE kCurrentProcessPseudo = reinterpret_cast<HANDLE>(~static_cast<uintptr_t>(0));
inline const HANDLE kCurrentThreadPseudo  = reinterpret_cast<HANDLE>(~static_cast<uintptr_t>(1));

constexpr DWORD kErrorSuccess            = 0;
constexpr DWORD kErrorFileNotFound       = 2;
constexpr DWORD kErrorPathNotFound       = 3;
constexpr DWORD kErrorInvalidHandle      = 6;
constexpr DWORD kErrorNotEnoughMemory    = 8;
constexpr DWORD kErrorNoMoreFiles        = 18;
constexpr DWORD kErrorInvalidParameter   = 87;
constexpr DWORD kErrorInsufficientBuffer = 122;
constexpr DWORD kErrorModNotFound        = 126;
constexpr DWORD kErrorProcNotFound       = 127;
constexpr DWORD kErrorAlreadyExists      = 183;
constexpr DWORD kErrorTimeout            = 1460;

struct FILETIME {
  DWORD dwLowDateTime;
  DWORD dwHighDateTime;
};

struct SYSTEMTIME {
  WORD wYear;
  WORD wMonth;
  WORD wDayOfWeek;
  WORD wDay;
  WORD wHour;
  WORD wMinute;
  WORD wSecond;
  WORD wMilliseconds;
};

struct CRITICAL_SECTION {
  void*    DebugInfo;
  LONG     LockCount;
  LONG     RecursionCount;
  HANDLE   OwningThread;
  HANDLE   LockSemaphore;
  ULONG_PTR SpinCount;
};
static_assert(sizeof(CRITICAL_SECTION) == 40);

struct MEMORY_BASIC_INFORMATION {
  void*  BaseAddress;
  void*  AllocationBase;
  DWORD  AllocationProtect;
  WORD   PartitionId;
  WORD   Reserved0;
  SIZE_T RegionSize;
  DWORD  State;
  DWORD  Protect;
  DWORD  Type;
};

// Internal registration helpers split by domain
void register_k32_mem(Runtime& rt);
void register_k32_tls(Runtime& rt);
void register_k32_sync(Runtime& rt);
void register_k32_proc(Runtime& rt);
void register_k32_str(Runtime& rt);
void register_k32_file(Runtime& rt);
void register_k32_sys(Runtime& rt);
void register_shell_ole_apis(Runtime& rt);
void register_advapi_ntdll_apis(Runtime& rt);
void register_ws2_apis(Runtime& rt);

// Shared handle cleanup (implemented in k32_file.cpp / k32_sync.cpp)
bool close_sync_handle(HANDLE h);
bool close_file_handle(HANDLE h);
int  get_host_fd(HANDLE h);
HANDLE register_host_fd_handle(int fd, std::string_view tag);
HANDLE lookup_thread_handle_by_tid(DWORD os_tid);
bool sleep_cv_on_recursive_mutex(void* cv, std::recursive_mutex* m, DWORD ms);
void init_srw_or_cv_map_entry(void* ptr, bool is_cv);
bool close_mapping_handle(HANDLE h);
bool close_ntdir_handle(HANDLE h);
void run_thread_fls_destructors();
void on_current_thread_exit(DWORD exit_code);
void register_k32_fs_extra(Runtime& rt);
void register_ntdll_fs_apis(Runtime& rt);
void register_crypt32_apis(Runtime& rt);
void register_iphlpapi_apis(Runtime& rt);
void register_dxvk_d3d9_apis(Runtime& rt);
void register_k32_gc_ctx(Runtime& rt);
void register_k32_timer_toolhelp(Runtime& rt);
void register_k32_atom_ini_io(Runtime& rt);
void register_k32_threadpool(Runtime& rt);
void register_version_dbghelp_apis(Runtime& rt);
void register_vcomp_apis(Runtime& rt);
void register_msvcrt64_apis(Runtime& rt);
void register_dwrite64_apis(Runtime& rt);
void register_d3dcompiler_apis(Runtime& rt);
void register_user32_extra(Runtime& rt);
void register_oleaut_com(Runtime& rt);
void register_net_extra(Runtime& rt);
void register_winmm_sdl(Runtime& rt);
void register_msacm64_apis(Runtime& rt);
void register_wgl_opengl(Runtime& rt);
void register_gdi32_apis(Runtime& rt);
void register_gdiplus_apis(Runtime& rt);
void register_wic64_apis(Runtime& rt);
DWORD gc_suspend_thread_handle(HANDLE h);
bool  gc_resume_thread_handle(HANDLE h, DWORD* out_prev);

// Utility: measure null-terminated UTF-16 string
inline size_t w16len(LPCWSTR s) {
  if (!s) return 0;
  size_t n = 0;
  while (s[n] != 0) ++n;
  return n;
}

} // namespace urn::win32

#define URN_REG_K32(rt, name, fn) do { \
  (rt).register_api("kernel32.dll", name, &(fn)); \
} while (0)

#define URN_REG_K32_BOTH(rt, name, fn) do { \
  (rt).register_api_both("kernel32.dll", name, &(fn)); \
} while (0)
