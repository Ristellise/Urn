#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "ashes/kernel/object_table.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "cpu/x86_fast_stubs.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <linux/futex.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

struct Thunk32Entry {
  std::string dll_name;
  std::string func_name;
  uint32_t pop_bytes = 0; // __stdcall stack cleanup bytes (nargs * 4)
  bool returns_64 = false;
  bool quiet_trace = false;
  Custom32Fn custom_fn = nullptr;
  void* host64_fn = nullptr; // direct 64-bit URN_MS_ABI forwarder
  uint32_t nargs = 0;
  uint32_t stub_addr = 0;
};

bool is_noisy_crt_or_poll_api(std::string_view fn) {
  return fn == "TlsGetValue" || fn == "TlsSetValue" ||
         fn == "FlsGetValue" || fn == "FlsSetValue" ||
         fn == "GetLastError" || fn == "SetLastError" ||
         fn == "RtlGetLastWin32Error" || fn == "RtlSetLastWin32Error" ||
         fn == "EnterCriticalSection" || fn == "LeaveCriticalSection" ||
         fn == "TryEnterCriticalSection" ||
         fn == "RtlEnterCriticalSection" || fn == "RtlLeaveCriticalSection" ||
         fn == "EncodePointer" || fn == "DecodePointer" ||
         fn == "RtlEncodePointer" || fn == "RtlDecodePointer" ||
         fn.starts_with("Interlocked") ||
         fn == "QueryPerformanceCounter" || fn == "QueryPerformanceFrequency" ||
         fn == "GetTickCount" || fn == "GetTickCount64" || fn == "timeGetTime";
}

std::recursive_mutex g_w32_mtx;
std::vector<Thunk32Entry> g_thunks;
std::unordered_map<std::string, uint32_t> g_thunk_by_key;

// 32-bit handle table bridging 64-bit host HANDLEs (FileObj*, SyncObj*, etc.) <-> 32-bit guest HANDLEs
struct FastThunk32 {
  Custom32Fn custom_fn = nullptr;
  void*      host64_fn = nullptr;
  uint32_t   pop_bytes = 0;
  uint16_t   nargs = 0;
  bool       returns_64 = false;
  bool       quiet_trace = false;
};

constexpr size_t kMaxFastThunks = 16384;
FastThunk32           g_fast_thunks[kMaxFastThunks]{};
std::atomic<uint32_t> g_fast_thunk_count{0};

std::mutex g_h32_mtx;
std::vector<HANDLE> g_h32_table; // handle32 = 0x10000 + idx * 4

// 32-bit CRITICAL_SECTION (exact 24-byte x86 layout, 3-state futex lock):
//   LockCount: 0 = unlocked, 1 = locked (uncontended), 2 = locked (waiters present)
//   RecursionCount: recursive acquire depth by OwningThread
//   OwningThread:   TEB32->ClientIdUniqueThread (fs:[0x24], non-zero Linux TID)
struct CRITICAL_SECTION32 {
  uint32_t DebugInfo;
  uint32_t LockCount;
  uint32_t RecursionCount;
  uint32_t OwningThread;
  uint32_t LockSemaphore;
  uint32_t SpinCount;
};
static_assert(sizeof(CRITICAL_SECTION32) == 24);
static_assert(offsetof(CRITICAL_SECTION32, LockCount) == 4);
static_assert(offsetof(CRITICAL_SECTION32, RecursionCount) == 8);
static_assert(offsetof(CRITICAL_SECTION32, OwningThread) == 12);

inline uint32_t current_tid32() {
  if (auto* t = cpu::current_teb32(); t && t->ClientIdUniqueThread) return t->ClientIdUniqueThread;
  return static_cast<uint32_t>(syscall(SYS_gettid));
}

void cs32_enter_slow_impl(CRITICAL_SECTION32* cs) {
  if (!cs) return;
  const uint32_t tid = current_tid32();
  if (__atomic_load_n(&cs->OwningThread, __ATOMIC_RELAXED) == tid) {
    cs->RecursionCount += 1;
    return;
  }
  // Brief user-space spin before marking contended & sleeping in futex
  for (int spin = 0; spin < 64; ++spin) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&cs->LockCount, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      cs->OwningThread = tid;
      cs->RecursionCount = 1;
      return;
    }
    if (expected == 2u) break;
    std::this_thread::yield();
  }
  for (;;) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&cs->LockCount, &expected, 2u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      cs->OwningThread = tid;
      cs->RecursionCount = 1;
      return;
    }
    if (expected == 1u) {
      __atomic_compare_exchange_n(&cs->LockCount, &expected, 2u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    if (__atomic_load_n(&cs->LockCount, __ATOMIC_ACQUIRE) == 2u) {
      syscall(SYS_futex, &cs->LockCount, FUTEX_WAIT_PRIVATE, 2u, nullptr, nullptr, 0);
    }
  }
}

void cs32_leave_wake_impl(CRITICAL_SECTION32* cs) {
  if (!cs) return;
  __atomic_store_n(&cs->LockCount, 0u, __ATOMIC_RELEASE);
  syscall(SYS_futex, &cs->LockCount, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

struct Reg32Spec {
  uint32_t nargs = 0;
  bool returns_64 = false;
  Custom32Fn custom_fn = nullptr;
  uint32_t data_va32 = 0;
};
std::unordered_map<std::string, Reg32Spec> g_specs;

std::string make_key(std::string_view dll_lower, std::string_view func) {
  std::string k;
  k.reserve(dll_lower.size() + 1 + func.size());
  k.append(dll_lower);
  k.push_back('!');
  k.append(func);
  return k;
}

std::string normalize_w32_dll(std::string_view dll_lower) {
  if (dll_lower == "kernelbase.dll" || dll_lower.starts_with("api-ms-win-core-")) {
    if (dll_lower.starts_with("api-ms-win-core-winrt") || dll_lower.starts_with("api-ms-win-core-com")) {
      return "combase.dll";
    }
    return "kernel32.dll";
  }
  if (dll_lower.starts_with("api-ms-win-crt-") || dll_lower == "ucrtbase.dll") return "msvcrt.dll";
  if (dll_lower.starts_with("api-ms-win-shcore-")) return "shcore.dll";
  if (dll_lower.starts_with("api-ms-win-downlevel-shell32-")) return "shell32.dll";
  if (dll_lower.starts_with("api-ms-win-downlevel-shlwapi-")) return "shlwapi.dll";
  if (dll_lower.starts_with("api-ms-win-downlevel-advapi32-")) return "advapi32.dll";
  if (dll_lower.starts_with("api-ms-win-downlevel-user32-")) return "user32.dll";
  if (dll_lower.starts_with("api-ms-win-downlevel-ole32-")) return "ole32.dll";
  if (dll_lower.starts_with("api-ms-win-downlevel-version-")) return "version.dll";
  if (dll_lower == "wsock32.dll") return "ws2_32.dll";
  if (dll_lower == "shfolder.dll") return "shell32.dll";
  return std::string(dll_lower);
}

uint64_t call_host64_ms_abi(void* fn, const uint32_t* a, uint32_t n) {
  using F0  = uint64_t (URN_MS_ABI *)();
  using F1  = uint64_t (URN_MS_ABI *)(uint64_t);
  using F2  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t);
  using F3  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t);
  using F4  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t);
  using F5  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  using F6  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  using F7  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  using F8  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  using F9  = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  using F10 = uint64_t (URN_MS_ABI *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  switch (n) {
    case 0:  return reinterpret_cast<F0>(fn)();
    case 1:  return reinterpret_cast<F1>(fn)(a[0]);
    case 2:  return reinterpret_cast<F2>(fn)(a[0], a[1]);
    case 3:  return reinterpret_cast<F3>(fn)(a[0], a[1], a[2]);
    case 4:  return reinterpret_cast<F4>(fn)(a[0], a[1], a[2], a[3]);
    case 5:  return reinterpret_cast<F5>(fn)(a[0], a[1], a[2], a[3], a[4]);
    case 6:  return reinterpret_cast<F6>(fn)(a[0], a[1], a[2], a[3], a[4], a[5]);
    case 7:  return reinterpret_cast<F7>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
    case 8:  return reinterpret_cast<F8>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
    case 9:  return reinterpret_cast<F9>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
    case 10: return reinterpret_cast<F10>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]);
    default: return 0;
  }
}

// ---------------------------------------------------------------------------
// 32-bit custom Win32 implementations (low-4GB memory & 32-bit struct layouts)
// ---------------------------------------------------------------------------

uint32_t w32_GetProcessHeap(const uint32_t*, cpu::Guest32Regs*) {
  return cpu::get_process_peb32()->ProcessHeap;
}

uint32_t w32_HeapCreate(const uint32_t*, cpu::Guest32Regs*) {
  return 0x00010000u;
}

uint32_t w32_HeapDestroy(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t w32_HeapAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[1];
  uint32_t bytes = a[2];
  if (bytes <= 256) {
    if (auto* t32 = cpu::current_teb32()) {
      if (void* sp = low32_fast_slab_alloc(bytes, t32->UrnSlabHeads, t32->UrnSlabCounts)) {
        if ((flags & 0x08u) && bytes > 0) std::memset(sp, 0, bytes);
        return to32(sp);
      }
    }
  }
  void* p = (flags & 0x08u) ? low32_calloc(1, bytes) : low32_malloc(bytes);
  return to32(p);
}

uint32_t w32_HeapReAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[1];
  void* ptr = p32(a[2]);
  uint32_t bytes = a[3];
  if (!ptr) return w32_HeapAlloc(a, nullptr);
  size_t old_sz = low32_msize(ptr);
  // Win32 HeapReAlloc(h, flags, ptr, 0) returns a valid non-NULL 0-byte block (never frees!),
  // and HEAP_REALLOC_IN_PLACE_ONLY (0x10) returns NULL without moving/freeing if growth won't fit.
  bool in_place = (flags & 0x10u) != 0;
  void* np = low32_realloc(ptr, bytes, /*keep_zero_nonnull=*/true, in_place);
  if (np && (flags & 0x08u) && bytes > old_sz) {
    std::memset(static_cast<uint8_t*>(np) + old_sz, 0, bytes - old_sz);
  }
  return to32(np);
}

uint32_t w32_HeapFree(const uint32_t* a, cpu::Guest32Regs*) {
  void* ptr = p32(a[2]);
  if (low32_is_fast_slab_ptr(ptr)) {
    auto* t32 = cpu::current_teb32();
    low32_fast_slab_free(ptr, t32 ? t32->UrnSlabHeads : nullptr, t32 ? t32->UrnSlabCounts : nullptr);
    return 1;
  }
  low32_free(ptr);
  return 1;
}

uint32_t w32_HeapSize(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(low32_msize(p32(a[2])));
}

uint32_t w32_LocalAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[0], bytes = a[1];
  return to32((flags & 0x40u) ? low32_calloc(1, bytes) : low32_malloc(bytes));
}
uint32_t w32_LocalFree(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[0])); return 0; }
uint32_t w32_LocalLock(const uint32_t* a, cpu::Guest32Regs*) { return a[0]; }
uint32_t w32_LocalUnlock(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_LocalSize(const uint32_t* a, cpu::Guest32Regs*) { return static_cast<uint32_t>(low32_msize(p32(a[0]))); }

uint32_t w32_GlobalAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[0], bytes = a[1];
  return to32((flags & 0x40u) ? low32_calloc(1, bytes) : low32_malloc(bytes));
}
uint32_t w32_GlobalFree(const uint32_t* a, cpu::Guest32Regs*) { low32_free(p32(a[0])); return 0; }
uint32_t w32_GlobalLock(const uint32_t* a, cpu::Guest32Regs*) { return a[0]; }
uint32_t w32_GlobalUnlock(const uint32_t*, cpu::Guest32Regs*) { return 1; }

int win_prot_to_posix32(uint32_t p) {
  switch (p & 0xFFu) {
    case 0x01: return PROT_NONE;
    case 0x02: return PROT_READ;
    case 0x04: case 0x08: return PROT_READ | PROT_WRITE;
    case 0x10: return PROT_EXEC | PROT_READ;
    case 0x20: return PROT_EXEC | PROT_READ;
    case 0x40: case 0x80: return PROT_EXEC | PROT_READ | PROT_WRITE;
    default: return PROT_READ | PROT_WRITE;
  }
}

std::mutex g_vm32_mtx;
std::unordered_map<uint32_t, size_t> g_vm32_regions;

uint32_t w32_VirtualAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t addr = a[0], size = a[1], fl_type = a[2], fl_prot = a[3];
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  int prot = win_prot_to_posix32(fl_prot);
  if (addr != 0 && !(fl_type & 0x2000u /*MEM_RESERVE*/)) {
    uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
    size_t len = ((static_cast<uintptr_t>(addr) + size - lo) + ps - 1) & ~(ps - 1);
    if (len == 0) len = ps;
    if (mprotect(reinterpret_cast<void*>(lo), len, prot) != 0) {
      cpu::set_last_error(487u /*ERROR_INVALID_ADDRESS*/);
      return 0;
    }
    return static_cast<uint32_t>(lo);
  }
  size_t req_sz = size ? static_cast<size_t>(size) : ps;
  if (addr != 0) {
    // Win32 MEM_RESERVE with explicit lpAddress MUST reserve strictly at the 64 KB-aligned
    // address and fail with ERROR_INVALID_ADDRESS if any part of that range is already mapped
    // (required by Borland/Delphi/Kirikiri contiguous arena expanders).
    uintptr_t lo = static_cast<uintptr_t>(addr) & ~uintptr_t(0xFFFFu);
    size_t map_sz = ((static_cast<uintptr_t>(addr) + req_sz - lo) + ps - 1) & ~(ps - 1);
    if (lo < 0x10000ULL || lo + map_sz > 0x7FFF0000ULL || lo + map_sz < lo) {
      cpu::set_last_error(487u /*ERROR_INVALID_ADDRESS*/);
      return 0;
    }
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    if (!(fl_type & 0x1000u /*MEM_COMMIT*/)) flags |= MAP_NORESERVE;
    void* mem = mmap(reinterpret_cast<void*>(lo), map_sz, prot, flags, -1, 0);
    if (mem == MAP_FAILED) {
      cpu::set_last_error(487u /*ERROR_INVALID_ADDRESS*/);
      return 0;
    }
    uint32_t res = to32(mem);
    {
      std::lock_guard<std::mutex> lock(g_vm32_mtx);
      g_vm32_regions[res] = map_sz;
    }
    return res;
  }
  size_t map_sz = (req_sz + ps - 1) & ~(ps - 1);
  // Pad anonymous VirtualAlloc mappings by one trailing page so JIT x86 frontends (FEX-Core)
  // never fault when prefetching 16-byte instruction windows near page end (e.g. VCL MakeObjectInstance @ 0xFEF)!
  size_t alloc_sz = map_sz + ps;
  void* mem = alloc_low32_aligned_64k(alloc_sz, 0, prot);
  uint32_t res = to32(mem);
  if (res) {
    std::lock_guard<std::mutex> lock(g_vm32_mtx);
    g_vm32_regions[res] = alloc_sz;
  }
  return res;
}

uint32_t w32_VirtualFree(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t addr = a[0], size = a[1], free_type = a[2];
  if (!addr) return 0;
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  if (free_type & 0x8000u /*MEM_RELEASE*/) {
    size_t rel_sz = size;
    {
      std::lock_guard<std::mutex> lock(g_vm32_mtx);
      if (auto it = g_vm32_regions.find(addr); it != g_vm32_regions.end()) {
        rel_sz = it->second;
        g_vm32_regions.erase(it);
      }
    }
    if (rel_sz > 0) {
      munmap(p32(addr), rel_sz);
      cpu::backend().flush_code_range(addr, rel_sz);
    }
  } else if ((free_type & 0x4000u /*MEM_DECOMMIT*/) && size > 0) {
    uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
    size_t len = ((static_cast<uintptr_t>(addr) + size - lo) + ps - 1) & ~(ps - 1);
    madvise(reinterpret_cast<void*>(lo), len, MADV_DONTNEED);
    cpu::backend().flush_code_range(lo, len);
  }
  return 1;
}

uint32_t query_page_win_protect32(uintptr_t addr) {
  std::ifstream f("/proc/self/maps");
  std::string line;
  while (std::getline(f, line)) {
    uintptr_t lo = 0, hi = 0;
    char perms[8] = {};
    if (std::sscanf(line.c_str(), "%lx-%lx %7s", &lo, &hi, perms) == 3) {
      if (addr >= lo && addr < hi) {
        bool r = perms[0] == 'r', w = perms[1] == 'w', x = perms[2] == 'x';
        if (x && w) return 0x40; // PAGE_EXECUTE_READWRITE
        if (x && r) return 0x20; // PAGE_EXECUTE_READ
        if (x)      return 0x10; // PAGE_EXECUTE
        if (w)      return 0x04; // PAGE_READWRITE
        if (r)      return 0x02; // PAGE_READONLY
        return 0x01;             // PAGE_NOACCESS
      }
    }
  }
  return 0x40;
}

uint32_t w32_VirtualProtect(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t addr = a[0], size = a[1], new_prot = a[2];
  auto* old_out = static_cast<uint32_t*>(p32(a[3]));
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
  size_t len = ((static_cast<uintptr_t>(addr) + size - lo) + ps - 1) & ~(ps - 1);
  if (len == 0) len = ps;
  if (old_out) *old_out = query_page_win_protect32(lo);
  int p = win_prot_to_posix32(new_prot);
  // Honor 32-bit Windows x86 OptIn DEP: keep readable pages executable so code-patching
  // DLLs that round-trip PAGE_READWRITE / PAGE_READONLY never lose PROT_EXEC.
  if (p & PROT_READ) p |= PROT_EXEC;
  int rc = mprotect(reinterpret_cast<void*>(lo), len, p);
  if (rc == 0) cpu::backend().flush_code_range(lo, len);
  return rc == 0 ? 1u : 0u;
}

uint32_t w32_GetCommandLineA(const uint32_t*, cpu::Guest32Regs*) {
  static uint32_t s_cmda = 0;
  if (!s_cmda) {
    const auto& s = Runtime::instance().cmdline_utf8();
    char* p = static_cast<char*>(low32_malloc(s.size() + 1));
    std::memcpy(p, s.c_str(), s.size() + 1);
    s_cmda = to32(p);
  }
  return s_cmda;
}

uint32_t w32_GetCommandLineW(const uint32_t*, cpu::Guest32Regs*) {
  static uint32_t s_cmdw = 0;
  if (!s_cmdw) {
    const auto& s = Runtime::instance().cmdline_utf16();
    auto* p = static_cast<char16_t*>(low32_malloc((s.size() + 1) * sizeof(char16_t)));
    std::memcpy(p, s.data(), (s.size() + 1) * sizeof(char16_t));
    s_cmdw = to32(p);
  }
  return s_cmdw;
}

uint32_t w32_GetEnvironmentStringsW(const uint32_t*, cpu::Guest32Regs*) {
  static const char16_t kEnv[] = u"OS=Windows_NT\0USERPROFILE=C:\\Users\\urn\0TEMP=C:\\Temp\0TMP=C:\\Temp\0";
  auto* p = static_cast<char16_t*>(low32_calloc(sizeof(kEnv) / 2 + 2, sizeof(char16_t)));
  std::memcpy(p, kEnv, sizeof(kEnv));
  return to32(p);
}
uint32_t w32_FreeEnvironmentStringsW(const uint32_t* a, cpu::Guest32Regs*) {
  low32_free(p32(a[0]));
  return 1;
}

uint32_t w32_GetStartupInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::memset(p32(a[0]), 0, 68);
  *static_cast<uint32_t*>(p32(a[0])) = 68; // sizeof(STARTUPINFOW) on 32-bit x86
  return 0;
}

uint32_t w32_GetSystemInfo(const uint32_t* a, cpu::Guest32Regs*) {
  struct SYSTEM_INFO32 {
    uint16_t wProcessorArchitecture;
    uint16_t wReserved;
    uint32_t dwPageSize;
    uint32_t lpMinimumApplicationAddress;
    uint32_t lpMaximumApplicationAddress;
    uint32_t dwActiveProcessorMask;
    uint32_t dwNumberOfProcessors;
    uint32_t dwProcessorType;
    uint32_t dwAllocationGranularity;
    uint16_t wProcessorLevel;
    uint16_t wProcessorRevision;
  };
  static_assert(sizeof(SYSTEM_INFO32) == 36);
  auto* si = static_cast<SYSTEM_INFO32*>(p32(a[0]));
  if (!si) return 0;
  std::memset(si, 0, sizeof(*si));
  si->wProcessorArchitecture = 0; // PROCESSOR_ARCHITECTURE_INTEL
  si->dwPageSize = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
  si->lpMinimumApplicationAddress = 0x00010000u;
  si->lpMaximumApplicationAddress = 0x7FFEFFFFu;
  unsigned cores = effective_guest_cores(32u);
  si->dwNumberOfProcessors = cores;
  si->dwActiveProcessorMask = (cores >= 32) ? 0xFFFFFFFFu : ((1u << cores) - 1u);
  si->dwProcessorType = 586;
  si->dwAllocationGranularity = 65536;
  return 0;
}

uint32_t w32_GetProcAddress(const uint32_t* a, cpu::Guest32Regs*) {
  HMODULE hmod = p32(a[0]);
  uint32_t name_arg = a[1];
  auto* mod = Runtime::instance().find_module_by_handle(hmod);
  if (!mod) {
    cpu::set_last_error(kErrorProcNotFound);
    return 0;
  }
  bool by_ord = (name_arg < 0x10000u);
  std::string fn_name = by_ord ? "" : std::string(static_cast<const char*>(p32(name_arg)));
  uint16_t ord = by_ord ? static_cast<uint16_t>(name_arg) : 0;

  if (!mod->is_synthetic) {
    void* res = Runtime::instance().get_proc_address(mod, fn_name, ord, by_ord, false);
    return to32(res);
  }
  void* thk = resolve_wow32_import(mod->name_lower, fn_name, ord, by_ord, false);
  if (!thk) {
    URN_INFO("proc32", "GetProcAddress(%s, '%s') -> NULL",
             mod->name.c_str(), by_ord ? ("ord_" + std::to_string(ord)).c_str() : fn_name.c_str());
    cpu::set_last_error(kErrorProcNotFound);
  } else {
    URN_TRACE("proc32", "GetProcAddress(%s, '%s') -> 0x%08x",
              mod->name.c_str(), by_ord ? ("ord_" + std::to_string(ord)).c_str() : fn_name.c_str(), to32(thk));
  }
  return to32(thk);
}

uint32_t w32_InterlockedIncrement(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<volatile int32_t*>(p32(a[0]));
  return static_cast<uint32_t>(__sync_add_and_fetch(p, 1));
}
uint32_t w32_InterlockedDecrement(const uint32_t* a, cpu::Guest32Regs*) {
  auto* p = static_cast<volatile int32_t*>(p32(a[0]));
  return static_cast<uint32_t>(__sync_sub_and_fetch(p, 1));
}
uint32_t w32_InterlockedCompareExchange(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<volatile int32_t*>(p32(a[0]));
  return static_cast<uint32_t>(__sync_val_compare_and_swap(dst, static_cast<int32_t>(a[2]), static_cast<int32_t>(a[1])));
}
uint32_t w32_InterlockedExchange(const uint32_t* a, cpu::Guest32Regs*) {
  auto* dst = static_cast<volatile int32_t*>(p32(a[0]));
  return static_cast<uint32_t>(__sync_lock_test_and_set(dst, static_cast<int32_t>(a[1])));
}

uint32_t w32_IsBadReadPtr(const uint32_t* a, cpu::Guest32Regs*) {
  return (a[0] < 0x10000u && a[1] > 0) ? 1u : 0u;
}

uint32_t w32_GetCurrentProcess(const uint32_t*, cpu::Guest32Regs*) { return 0xFFFFFFFFu; }
uint32_t w32_GetCurrentThread(const uint32_t*, cpu::Guest32Regs*)  { return 0xFFFFFFFEu; }

uint32_t w32_TlsGetValue(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t idx = a[0];
  cpu::set_last_error(0);
  auto* t32 = cpu::current_teb32();
  if (t32 && idx < 64) return t32->TlsSlots[idx];
  return 0;
}

uint32_t w32_TlsSetValue(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t idx = a[0], val = a[1];
  auto* t32 = cpu::current_teb32();
  if (t32 && idx < 64) {
    t32->TlsSlots[idx] = val;
    return 1;
  }
  return 0;
}

uint32_t w32_InitCS(const uint32_t* a, cpu::Guest32Regs*) {
  auto* cs = static_cast<CRITICAL_SECTION32*>(p32(a[0]));
  if (cs) std::memset(cs, 0, sizeof(*cs));
  return 1;
}
uint32_t w32_EnterCS(const uint32_t* a, cpu::Guest32Regs*) {
  cs32_enter_slow_impl(static_cast<CRITICAL_SECTION32*>(p32(a[0])));
  return 0;
}
uint32_t w32_TryEnterCS(const uint32_t* a, cpu::Guest32Regs*) {
  auto* cs = static_cast<CRITICAL_SECTION32*>(p32(a[0]));
  if (!cs) return 0;
  const uint32_t tid = current_tid32();
  if (__atomic_load_n(&cs->OwningThread, __ATOMIC_RELAXED) == tid) {
    cs->RecursionCount += 1;
    return 1;
  }
  uint32_t expected = 0;
  if (__atomic_compare_exchange_n(&cs->LockCount, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    cs->OwningThread = tid;
    cs->RecursionCount = 1;
    return 1;
  }
  return 0;
}
uint32_t w32_LeaveCS(const uint32_t* a, cpu::Guest32Regs*) {
  // Invoked only by fast_leave_cs slow path after RecursionCount/OwningThread are cleared and waiters exist.
  cs32_leave_wake_impl(static_cast<CRITICAL_SECTION32*>(p32(a[0])));
  return 0;
}
uint32_t w32_DeleteCS(const uint32_t* a, cpu::Guest32Regs*) {
  auto* cs = static_cast<CRITICAL_SECTION32*>(p32(a[0]));
  if (cs) std::memset(cs, 0, sizeof(*cs));
  return 0;
}

void* k32_host64(const char* name) {
  return dll_host64("kernel32.dll", name);
}

uint32_t w32_CreateFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  auto fn = reinterpret_cast<Fn>(k32_host64("CreateFileW"));
  HANDLE h = fn ? fn(static_cast<LPCWSTR>(p32(a[0])), a[1], a[2], p32(a[3]), a[4], a[5], unwrap_h32(a[6])) : kInvalidHandle;
  return wrap_h32(h);
}
uint32_t w32_CreateFileA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(LPCSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  auto fn = reinterpret_cast<Fn>(k32_host64("CreateFileA"));
  HANDLE h = fn ? fn(static_cast<LPCSTR>(p32(a[0])), a[1], a[2], p32(a[3]), a[4], a[5], unwrap_h32(a[6])) : kInvalidHandle;
  return wrap_h32(h);
}
uint32_t w32_ReadFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*, DWORD, DWORD*, void*);
  auto fn = reinterpret_cast<Fn>(k32_host64("ReadFile"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), a[2], static_cast<DWORD*>(p32(a[3])), nullptr)) : 0;
}
uint32_t w32_WriteFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, const void*, DWORD, DWORD*, void*);
  auto fn = reinterpret_cast<Fn>(k32_host64("WriteFile"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), a[2], static_cast<DWORD*>(p32(a[3])), nullptr)) : 0;
}
uint32_t w32_CloseHandle(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(k32_host64("CloseHandle"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}
uint32_t w32_GetFileSize(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = DWORD (URN_MS_ABI *)(HANDLE, DWORD*);
  auto fn = reinterpret_cast<Fn>(k32_host64("GetFileSize"));
  return fn ? fn(unwrap_h32(a[0]), static_cast<DWORD*>(p32(a[1]))) : 0xFFFFFFFFu;
}
uint32_t w32_SetFilePointer(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = DWORD (URN_MS_ABI *)(HANDLE, LONG, LONG*, DWORD);
  auto fn = reinterpret_cast<Fn>(k32_host64("SetFilePointer"));
  return fn ? fn(unwrap_h32(a[0]), static_cast<LONG>(a[1]), static_cast<LONG*>(p32(a[2])), a[3]) : 0xFFFFFFFFu;
}
uint32_t w32_CreateEventW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, BOOL, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(k32_host64("CreateEventW"));
  return wrap_h32(fn ? fn(p32(a[0]), static_cast<BOOL>(a[1]), static_cast<BOOL>(a[2]), static_cast<LPCWSTR>(p32(a[3]))) : nullptr);
}
uint32_t w32_SetEvent(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(k32_host64("SetEvent"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 0;
}
uint32_t w32_ResetEvent(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(k32_host64("ResetEvent"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 0;
}
uint32_t w32_WaitForSingleObject(const uint32_t* a, cpu::Guest32Regs*) {
  return kernel::wait_single(unwrap_h32(a[0]), a[1]);
}
uint32_t w32_GetFileType(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = DWORD (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(k32_host64("GetFileType"));
  return fn ? fn(unwrap_h32(a[0])) : 0;
}
uint32_t w32_GetConsoleMode(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD*);
  auto fn = reinterpret_cast<Fn>(k32_host64("GetConsoleMode"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<DWORD*>(p32(a[1])))) : 0;
}

// ---------------------------------------------------------------------------
// Global 32-bit thunk dispatcher
// ---------------------------------------------------------------------------

void wow32_thunk_dispatch(uint32_t thunk_id, cpu::Guest32Regs* regs) {
  perf::record_syscall();
  const bool do_prof = perf::is_deep_profile_enabled();
  const uint64_t prof_t0 = do_prof ? perf::api_enter_ns() : 0;
  const uint32_t* args = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(regs->esp + 8));

  // Lock-free, zero-allocation fast dispatch path (critical when guests invoke 1M+ Win32 calls/sec!)
  if (thunk_id < g_fast_thunk_count.load(std::memory_order_acquire)) [[likely]] {
    const FastThunk32& f = g_fast_thunks[thunk_id];
    if (urn::log::is_trace_enabled() && (!f.quiet_trace || urn::log::is_trace_all())) [[unlikely]] {
      std::string dn, fn;
      {
        std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
        dn = g_thunks[thunk_id].dll_name;
        fn = g_thunks[thunk_id].func_name;
      }
      URN_TRACE("wow32", "%s!%s(0x%x, 0x%x, 0x%x) from %s",
                dn.c_str(), fn.c_str(), args[0], args[1], args[2],
                Runtime::instance().format_guest_address(regs->eip).c_str());
    }
    if (f.custom_fn) [[likely]] {
      regs->esp += 8 + f.pop_bytes;
      regs->eax = f.custom_fn(args, regs);
      if (do_prof) [[unlikely]] perf::api_leave(thunk_id, prof_t0);
      return;
    }
    if (f.host64_fn) {
      regs->esp += 8 + f.pop_bytes;
      uint64_t r = call_host64_ms_abi(f.host64_fn, args, f.nargs);
      regs->eax = static_cast<uint32_t>(r & 0xFFFFFFFFULL);
      if (f.returns_64) regs->edx = static_cast<uint32_t>(r >> 32);
      if (do_prof) [[unlikely]] perf::api_leave(thunk_id, prof_t0);
      return;
    }
  }

  Thunk32Entry entry;
  {
    std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
    if (thunk_id >= g_thunks.size()) {
      URN_ERROR("wow32", "Invalid 32-bit thunk_id=%u from EIP=0x%08x", thunk_id, regs->eip);
      std::_Exit(42);
    }
    entry = g_thunks[thunk_id];
  }

  if (entry.custom_fn) {
    regs->esp += 8 + entry.pop_bytes;
    regs->eax = entry.custom_fn(args, regs);
    return;
  }

  if (entry.host64_fn) {
    regs->esp += 8 + entry.pop_bytes;
    uint64_t r = call_host64_ms_abi(entry.host64_fn, args, entry.nargs);
    regs->eax = static_cast<uint32_t>(r & 0xFFFFFFFFULL);
    if (entry.returns_64) {
      regs->edx = static_cast<uint32_t>(r >> 32);
    }
    return;
  }

  // Unimplemented 32-bit Win32 API trap!
  std::string caller = Runtime::instance().format_guest_address(regs->eip);
  URN_ERROR("UNIMPL32", "%s!%s called from %s (EIP=0x%08x)\n"
                        "         Args: [0]=0x%08x  [1]=0x%08x  [2]=0x%08x  [3]=0x%08x",
            entry.dll_name.c_str(), entry.func_name.c_str(), caller.c_str(), regs->eip,
            args[0], args[1], args[2], args[3]);
  crash::CrashContext cctx;
  cctx.kind = "UNIMPLEMENTED_API_32";
  cctx.summary = entry.dll_name + "!" + entry.func_name + " called from " + caller;
  cctx.regs.valid = true;
  cctx.regs.rip = regs->eip;
  cctx.regs.rsp = regs->esp;
  cctx.regs.rbp = regs->ebp;
  cctx.regs.rax = regs->eax;
  cctx.regs.rbx = regs->ebx;
  cctx.regs.rcx = regs->ecx;
  cctx.regs.rdx = regs->edx;
  crash::write_crash_report(cctx);
  std::_Exit(42);
}

} // namespace

uint32_t wrap_h32(void* h64) {
  if (!h64) return 0;
  if (h64 == kInvalidHandle) return 0xFFFFFFFFu;
  if (h64 == kCurrentThreadPseudo) return 0xFFFFFFFEu;
  uintptr_t v = reinterpret_cast<uintptr_t>(h64);
  if (v < 0x10000ULL || kernel::is_kernel_id(v)) {
    return static_cast<uint32_t>(v);
  }
  std::lock_guard<std::mutex> lock(g_h32_mtx);
  uint32_t idx = static_cast<uint32_t>(g_h32_table.size());
  g_h32_table.push_back(h64);
  return 0x10000u + idx * 4u;
}

void* unwrap_h32(uint32_t h32) {
  if (h32 == 0) return nullptr;
  if (h32 == 0xFFFFFFFFu) return kInvalidHandle;
  if (h32 == 0xFFFFFFFEu) return kCurrentThreadPseudo;
  if (h32 < 0x10000u || kernel::is_kernel_id(h32)) {
    return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h32));
  }
  if (((h32 - 0x10000u) & 3u) == 0) {
    uint32_t idx = (h32 - 0x10000u) / 4u;
    std::lock_guard<std::mutex> lock(g_h32_mtx);
    if (idx < g_h32_table.size() && g_h32_table[idx]) return g_h32_table[idx];
  }
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h32));
}

void release_h32(uint32_t h32) {
  if (kernel::is_kernel_id(h32)) return;
  if (h32 >= 0x10000u && ((h32 - 0x10000u) & 3u) == 0) {
    uint32_t idx = (h32 - 0x10000u) / 4u;
    std::lock_guard<std::mutex> lock(g_h32_mtx);
    if (idx < g_h32_table.size()) g_h32_table[idx] = nullptr;
  }
}

void* dll_host64(std::string_view dll_lower, const char* name) {
  return Runtime::instance().get_host_proc_address(dll_lower, name);
}

void reg32_custom(std::string_view dll, std::string_view fn, uint32_t nargs, Custom32Fn impl) {
  g_specs[make_key(dll, fn)] = Reg32Spec{nargs, false, impl};
}

void reg32_fwd(std::string_view dll, std::string_view fn, uint32_t nargs, bool ret64) {
  g_specs[make_key(dll, fn)] = Reg32Spec{nargs, ret64, nullptr, 0};
}

void reg32_fwd_from_both(std::string_view dll, std::string_view fn, uint32_t nargs, bool ret64) {
  std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
  std::string key = make_key(utf::ascii_lower(dll), fn);
  auto it = g_specs.find(key);
  if (it != g_specs.end() && it->second.custom_fn != nullptr) return;
  g_specs[std::move(key)] = Reg32Spec{nargs, ret64, nullptr, 0};
}

void reg32_custom_from_both(std::string_view dll, std::string_view fn, uint32_t nargs, Custom32Fn impl) {
  std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
  g_specs[make_key(utf::ascii_lower(dll), fn)] = Reg32Spec{nargs, false, impl, 0};
}

void set_guest32_edx(cpu::Guest32Regs* regs, uint32_t hi) {
  if (regs) regs->edx = hi;
}

uint32_t intern_low32_cstr(const char* s) {
  if (!s) return 0u;
  static std::mutex s_mtx;
  static std::unordered_map<std::string, uint32_t> s_cache;
  std::string key(s);
  std::lock_guard<std::mutex> lk(s_mtx);
  if (auto it = s_cache.find(key); it != s_cache.end()) return it->second;
  auto* p = static_cast<char*>(low32_malloc(key.size() + 1));
  if (!p) return 0u;
  std::memcpy(p, key.c_str(), key.size() + 1);
  uint32_t va = to32(p);
  s_cache.emplace(std::move(key), va);
  return va;
}

void reg32_data(std::string_view dll, std::string_view fn, uint32_t data_va32) {
  g_specs[make_key(dll, fn)] = Reg32Spec{0, false, nullptr, data_va32};
}

void build_pe32_dll_export_image(Runtime& rt, std::string_view dll_lower,
                                 uint8_t* base, size_t arena_sz, uint32_t exp_rva) {
  std::string prefix(dll_lower);
  prefix.push_back('!');
  std::vector<std::string> syms;
  std::vector<uint16_t> ord_list;
  uint16_t max_ord = 0;
  {
    std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
    for (const auto& [k, _] : g_specs) {
      if (!k.starts_with(prefix)) continue;
      std::string s = k.substr(prefix.size());
      if (s.starts_with("__")) continue;
      if (s.starts_with("ord_")) {
        int ov = std::atoi(s.c_str() + 4);
        if (ov >= 1 && ov <= 2048) {
          ord_list.push_back(static_cast<uint16_t>(ov));
          max_ord = std::max<uint16_t>(max_ord, static_cast<uint16_t>(ov));
        }
      } else {
        syms.push_back(std::move(s));
      }
    }
  }
  std::sort(syms.begin(), syms.end());
  syms.erase(std::unique(syms.begin(), syms.end()), syms.end());

  const uint32_t base32 = to32(base);
  uint8_t* exp_ptr      = base + exp_rva;
  const uint32_t n_names = static_cast<uint32_t>(syms.size());
  const uint32_t n_funcs = static_cast<uint32_t>(max_ord) + n_names;

  uint32_t dll_name_rva = exp_rva + 0x30;
  uint32_t funcs_rva    = exp_rva + 0x50;
  uint32_t names_rva    = funcs_rva + n_funcs * 4;
  uint32_t ords_rva     = names_rva + n_names * 4;
  uint32_t strs_rva     = (ords_rva + n_names * 2 + 15u) & ~15u;

  std::memcpy(base + dll_name_rva, dll_lower.data(), std::min<size_t>(dll_lower.size(), 30));
  base[dll_name_rva + std::min<size_t>(dll_lower.size(), 30)] = '\0';
  auto* funcs = reinterpret_cast<uint32_t*>(base + funcs_rva);
  auto* names = reinterpret_cast<uint32_t*>(base + names_rva);
  auto* ords  = reinterpret_cast<uint16_t*>(base + ords_rva);
  uint32_t cur_str = strs_rva;

  // Harmless 3-byte `xor eax, eax; ret` fallback at exp_rva + 0x28 for sparse ordinal gaps
  uint32_t noop_rva = exp_rva + 0x28u;
  base[noop_rva + 0] = 0x31; base[noop_rva + 1] = 0xC0; base[noop_rva + 2] = 0xC3;
  for (uint32_t i = 0; i < n_funcs; ++i) funcs[i] = noop_rva;

  // For kernel32.dll (shared with the 32-bit thunk arena at 0x300..0x38000), place local
  // jump wrappers for out-of-arena fast stubs in the dedicated 0x38000..0x40000 zone so
  // they NEVER overwrite live host32 thunks!
  uint32_t next_local_rva = (base == cpu::backend().host32_arena_base()) ? 0x38000u : 0x300u;
  auto wrap_local_stub = [&](std::string_view sym_key, uint32_t stub_va) -> uint32_t {
    if (stub_va < base32 || stub_va >= base32 + arena_sz) {
      if (next_local_rva + 24u <= exp_rva) {
        uint8_t* slot = base + next_local_rva;
        std::memset(slot, 0x90, 8);
        uint8_t* s = slot + 8;
        s[0] = 0x8B; s[1] = 0xFF; // mov edi, edi
        s[2] = 0x55;              // push ebp
        s[3] = 0x8B; s[4] = 0xEC; // mov ebp, esp
        s[5] = 0x5D;              // pop ebp
        s[6] = 0xB8;              // mov eax, stub_va
        std::memcpy(s + 7, &stub_va, 4);
        s[11] = 0xFF; s[12] = 0xE0; // jmp eax
        s[13] = 0xC3;               // ret
        stub_va = base32 + next_local_rva + 8u;
        next_local_rva += 24u;
        std::string key = make_key(dll_lower, sym_key);
        std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
        if (auto it = g_thunk_by_key.find(key); it != g_thunk_by_key.end()) {
          g_thunks[it->second].stub_addr = stub_va;
        }
      }
    }
    return stub_va - base32;
  };

  for (uint16_t ov : ord_list) {
    uint32_t stub_va = to32(resolve_wow32_import(dll_lower, "", ov, true, true));
    funcs[ov - 1] = wrap_local_stub("ord_" + std::to_string(ov), stub_va);
  }
  for (uint32_t i = 0; i < n_names; ++i) {
    uint32_t stub_va = to32(resolve_wow32_import(dll_lower, syms[i], 0, false, true));
    uint32_t f_idx = static_cast<uint32_t>(max_ord) + i;
    funcs[f_idx] = wrap_local_stub(syms[i], stub_va);
    names[i] = cur_str;
    ords[i]  = static_cast<uint16_t>(f_idx);
    size_t slen = syms[i].size() + 1;
    if (cur_str + slen < arena_sz) {
      std::memcpy(base + cur_str, syms[i].c_str(), slen);
      cur_str += static_cast<uint32_t>(slen);
    }
  }

  uint32_t exp_size = cur_str - exp_rva;
  std::memset(exp_ptr, 0, 40);
  uint32_t ord_base = 1;
  std::memcpy(exp_ptr + 0x0C, &dll_name_rva, 4);
  std::memcpy(exp_ptr + 0x10, &ord_base,     4);
  std::memcpy(exp_ptr + 0x14, &n_funcs,      4);
  std::memcpy(exp_ptr + 0x18, &n_names,      4);
  std::memcpy(exp_ptr + 0x1C, &funcs_rva,    4);
  std::memcpy(exp_ptr + 0x20, &names_rva,    4);
  std::memcpy(exp_ptr + 0x24, &ords_rva,     4);

  std::memset(base, 0, 0x200);
  base[0] = 'M'; base[1] = 'Z';
  uint32_t lfanew = 0x40;
  std::memcpy(base + 0x3C, &lfanew, 4);

  uint8_t* nt = base + lfanew;
  nt[0] = 'P'; nt[1] = 'E'; nt[2] = 0; nt[3] = 0;
  uint16_t machine = 0x014C, nsec = 1, opt_sz = 0x00E0, chars = 0x2102, magic = 0x010B;
  std::memcpy(nt + 0x04, &machine, 2);
  std::memcpy(nt + 0x06, &nsec,    2);
  std::memcpy(nt + 0x14, &opt_sz,  2);
  std::memcpy(nt + 0x16, &chars,   2);
  std::memcpy(nt + 0x18, &magic,   2);
  uint32_t img_sz = static_cast<uint32_t>(arena_sz), hdr_sz = 0x200, sec_align = 0x1000, file_align = 0x200, ndirs = 16;
  std::memcpy(nt + 0x18 + 0x1C, &base32,     4);
  std::memcpy(nt + 0x18 + 0x20, &sec_align,  4);
  std::memcpy(nt + 0x18 + 0x24, &file_align, 4);
  std::memcpy(nt + 0x18 + 0x38, &img_sz,     4);
  std::memcpy(nt + 0x18 + 0x3C, &hdr_sz,     4);
  std::memcpy(nt + 0x18 + 0x5C, &ndirs,      4);
  std::memcpy(nt + 0x78,        &exp_rva,    4);
  std::memcpy(nt + 0x7C,        &exp_size,   4);

  uint8_t* sh = nt + 0xF8;
  std::memcpy(sh, ".text", 5);
  uint32_t vva = 0x1000, vsz = img_sz - 0x1000, schars = 0x60000020u;
  std::memcpy(sh + 0x08, &vsz,    4);
  std::memcpy(sh + 0x0C, &vva,    4);
  std::memcpy(sh + 0x10, &vsz,    4);
  std::memcpy(sh + 0x14, &vva,    4);
  std::memcpy(sh + 0x24, &schars, 4);

  rt.set_synthetic_dll_image(dll_lower, base, arena_sz);
}

void populate_kernel32_pe32_exports(Runtime& rt) {
  static bool s_built = false;
  if (s_built) return;
  uint8_t* k32_base = cpu::backend().host32_arena_base();
  size_t k32_sz = cpu::backend().host32_arena_size();
  if (!k32_base || k32_sz < 0x80000) return;
  s_built = true;

  rt.init_for_audit();
  build_pe32_dll_export_image(rt, "kernel32.dll", k32_base, k32_sz, static_cast<uint32_t>(k32_sz - 0x40000));

  std::vector<std::string> all_dlls;
  {
    std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
    for (const auto& [k, _] : g_specs) {
      auto bang = k.find('!');
      if (bang != std::string::npos) {
        std::string d = k.substr(0, bang);
        if (d != "kernel32.dll") all_dlls.push_back(std::move(d));
      }
    }
  }
  std::sort(all_dlls.begin(), all_dlls.end());
  all_dlls.erase(std::unique(all_dlls.begin(), all_dlls.end()), all_dlls.end());

  uintptr_t hint = 0x72000000ULL;
  for (const auto& dll : all_dlls) {
    auto* img = static_cast<uint8_t*>(
        alloc_low32_aligned_64k(0x20000, hint, PROT_READ | PROT_WRITE | PROT_EXEC));
    hint += 0x40000ULL;
    if (img) build_pe32_dll_export_image(rt, dll, img, 0x20000, 0x10000);
  }
}

void init_wow32_bridge(Runtime& rt) {
  cpu::init_win32_thunk_bridge(&wow32_thunk_dispatch);

  {
    std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
    static bool g_wow32_tables_initialized = false;
    if (g_wow32_tables_initialized) goto build_exports;
    g_wow32_tables_initialized = true;

  // Custom 32-bit handlers (low-4GB memory & 32-bit struct layouts)
  reg32_custom("kernel32.dll", "GetProcessHeap",         0, w32_GetProcessHeap);
  reg32_custom("kernel32.dll", "HeapCreate",             3, w32_HeapCreate);
  reg32_custom("kernel32.dll", "HeapDestroy",            1, w32_HeapDestroy);
  reg32_custom("kernel32.dll", "HeapAlloc",              3, w32_HeapAlloc);
  reg32_custom("kernel32.dll", "HeapReAlloc",            4, w32_HeapReAlloc);
  reg32_custom("kernel32.dll", "HeapFree",               3, w32_HeapFree);
  reg32_custom("ntdll.dll",    "RtlAllocateHeap",        3, w32_HeapAlloc);
  reg32_custom("ntdll.dll",    "RtlReAllocateHeap",      4, w32_HeapReAlloc);
  reg32_custom("ntdll.dll",    "RtlFreeHeap",            3, w32_HeapFree);
  reg32_custom("kernel32.dll", "HeapSize",               3, w32_HeapSize);
  reg32_custom("kernel32.dll", "LocalAlloc",             2, w32_LocalAlloc);
  reg32_custom("kernel32.dll", "LocalFree",              1, w32_LocalFree);
  reg32_custom("kernel32.dll", "LocalLock",              1, w32_LocalLock);
  reg32_custom("kernel32.dll", "LocalUnlock",            1, w32_LocalUnlock);
  reg32_custom("kernel32.dll", "LocalSize",              1, w32_LocalSize);
  reg32_custom("kernel32.dll", "GlobalAlloc",            2, w32_GlobalAlloc);
  reg32_custom("kernel32.dll", "GlobalFree",             1, w32_GlobalFree);
  reg32_custom("kernel32.dll", "GlobalLock",             1, w32_GlobalLock);
  reg32_custom("kernel32.dll", "GlobalUnlock",           1, w32_GlobalUnlock);
  reg32_custom("kernel32.dll", "VirtualAlloc",           4, w32_VirtualAlloc);
  reg32_custom("kernel32.dll", "VirtualFree",            3, w32_VirtualFree);
  reg32_custom("kernel32.dll", "VirtualProtect",         4, w32_VirtualProtect);
  reg32_custom("kernel32.dll", "GetCommandLineA",        0, w32_GetCommandLineA);
  reg32_custom("kernel32.dll", "GetCommandLineW",        0, w32_GetCommandLineW);
  reg32_custom("kernel32.dll", "GetEnvironmentStringsW", 0, w32_GetEnvironmentStringsW);
  reg32_custom("kernel32.dll", "FreeEnvironmentStringsW",1, w32_FreeEnvironmentStringsW);
  reg32_custom("kernel32.dll", "GetStartupInfoW",        1, w32_GetStartupInfoW);
  reg32_custom("kernel32.dll", "GetStartupInfoA",        1, w32_GetStartupInfoW);
  reg32_custom("kernel32.dll", "GetSystemInfo",          1, w32_GetSystemInfo);
  reg32_custom("kernel32.dll", "GetNativeSystemInfo",    1, w32_GetSystemInfo);
  reg32_custom("kernel32.dll", "GetProcAddress",         2, w32_GetProcAddress);
  reg32_custom("kernel32.dll", "GetCurrentProcess",      0, w32_GetCurrentProcess);
  reg32_custom("kernel32.dll", "GetCurrentThread",       0, w32_GetCurrentThread);
  reg32_custom("kernel32.dll", "TlsGetValue",            1, w32_TlsGetValue);
  reg32_custom("kernel32.dll", "TlsSetValue",            2, w32_TlsSetValue);
  reg32_custom("kernel32.dll", "InterlockedIncrement",   1, w32_InterlockedIncrement);
  reg32_custom("kernel32.dll", "InterlockedDecrement",   1, w32_InterlockedDecrement);
  reg32_custom("kernel32.dll", "InterlockedCompareExchange", 3, w32_InterlockedCompareExchange);
  reg32_custom("kernel32.dll", "InterlockedExchange",    2, w32_InterlockedExchange);
  reg32_custom("kernel32.dll", "IsBadReadPtr",           2, w32_IsBadReadPtr);
  reg32_custom("kernel32.dll", "InitializeCriticalSection", 1, w32_InitCS);
  reg32_custom("kernel32.dll", "InitializeCriticalSectionAndSpinCount", 2, w32_InitCS);
  reg32_custom("kernel32.dll", "InitializeCriticalSectionEx", 3, w32_InitCS);
  reg32_custom("kernel32.dll", "EnterCriticalSection",   1, w32_EnterCS);
  reg32_custom("kernel32.dll", "TryEnterCriticalSection",1, w32_TryEnterCS);
  reg32_custom("kernel32.dll", "LeaveCriticalSection",   1, w32_LeaveCS);
  reg32_custom("kernel32.dll", "DeleteCriticalSection",  1, w32_DeleteCS);
  reg32_custom("ntdll.dll",    "RtlInitializeCriticalSection", 1, w32_InitCS);
  reg32_custom("ntdll.dll",    "RtlEnterCriticalSection",      1, w32_EnterCS);
  reg32_custom("ntdll.dll",    "RtlTryEnterCriticalSection",   1, w32_TryEnterCS);
  reg32_custom("ntdll.dll",    "RtlLeaveCriticalSection",      1, w32_LeaveCS);
  reg32_custom("ntdll.dll",    "RtlDeleteCriticalSection",     1, w32_DeleteCS);
  reg32_custom("kernel32.dll", "CreateFileW",            7, w32_CreateFileW);
  reg32_custom("kernel32.dll", "CreateFileA",            7, w32_CreateFileA);
  reg32_custom("kernel32.dll", "ReadFile",               5, w32_ReadFile);
  reg32_custom("kernel32.dll", "WriteFile",              5, w32_WriteFile);
  reg32_custom("kernel32.dll", "CloseHandle",            1, w32_CloseHandle);
  reg32_custom("kernel32.dll", "GetFileSize",            2, w32_GetFileSize);
  reg32_custom("kernel32.dll", "SetFilePointer",         4, w32_SetFilePointer);
  reg32_custom("kernel32.dll", "CreateEventW",           4, w32_CreateEventW);
  reg32_custom("kernel32.dll", "SetEvent",               1, w32_SetEvent);
  reg32_custom("kernel32.dll", "ResetEvent",             1, w32_ResetEvent);
  reg32_custom("kernel32.dll", "WaitForSingleObject",    2, w32_WaitForSingleObject);
  reg32_custom("kernel32.dll", "GetFileType",            1, w32_GetFileType);
  reg32_custom("kernel32.dll", "GetConsoleMode",         2, w32_GetConsoleMode);

  // Direct zero-extended 32->64 forwarders (identical pointer-neutral Win32 signatures)
  reg32_fwd("kernel32.dll", "GetLastError",              0);
  reg32_fwd("kernel32.dll", "SetLastError",              1);
  reg32_fwd("kernel32.dll", "GetCurrentProcessId",       0);
  reg32_fwd("kernel32.dll", "GetCurrentThreadId",        0);
  reg32_fwd("kernel32.dll", "IsDebuggerPresent",         0);
  reg32_fwd("kernel32.dll", "IsProcessorFeaturePresent", 1);
  reg32_fwd("kernel32.dll", "QueryPerformanceCounter",   1);
  reg32_fwd("kernel32.dll", "QueryPerformanceFrequency", 1);
  reg32_fwd("kernel32.dll", "GetTickCount",              0);
  reg32_fwd("kernel32.dll", "GetTickCount64",            0, /*ret64=*/true);
  reg32_fwd("kernel32.dll", "GetSystemTimeAsFileTime",   1);
  reg32_fwd("kernel32.dll", "GetSystemTime",             1);
  reg32_fwd("kernel32.dll", "GetLocalTime",              1);
  reg32_fwd("kernel32.dll", "GetTimeZoneInformation",    1);
  reg32_fwd("kernel32.dll", "Sleep",                     1);
  reg32_fwd("kernel32.dll", "SleepEx",                   2);
  reg32_fwd("kernel32.dll", "TlsAlloc",                  0);
  reg32_fwd("kernel32.dll", "TlsFree",                   1);
  reg32_fwd("kernel32.dll", "FlsAlloc",                  1);
  reg32_fwd("kernel32.dll", "FlsGetValue",               1);
  reg32_fwd("kernel32.dll", "FlsSetValue",               2);
  reg32_fwd("kernel32.dll", "FlsFree",                   1);
  reg32_fwd("kernel32.dll", "EncodePointer",             1);
  reg32_fwd("kernel32.dll", "DecodePointer",             1);
  reg32_fwd("kernel32.dll", "GetACP",                    0);
  reg32_fwd("kernel32.dll", "GetOEMCP",                  0);
  reg32_fwd("kernel32.dll", "IsValidCodePage",           1);
  reg32_fwd("kernel32.dll", "GetCPInfo",                 2);
  reg32_fwd("kernel32.dll", "MultiByteToWideChar",       6);
  reg32_fwd("kernel32.dll", "WideCharToMultiByte",       8);
  reg32_fwd("kernel32.dll", "GetStringTypeW",            4);
  reg32_fwd("kernel32.dll", "LCMapStringW",              6);
  reg32_fwd("kernel32.dll", "CompareStringW",            6);
  reg32_fwd("kernel32.dll", "GetUserDefaultLCID",        0);
  reg32_fwd("kernel32.dll", "GetSystemDefaultLCID",      0);
  reg32_fwd("kernel32.dll", "GetLocaleInfoW",            4);
  reg32_fwd("kernel32.dll", "GetLocaleInfoA",            4);
  reg32_fwd("kernel32.dll", "GetModuleHandleW",          1);
  reg32_fwd("kernel32.dll", "GetModuleHandleA",          1);
  reg32_fwd("kernel32.dll", "GetModuleFileNameW",        3);
  reg32_fwd("kernel32.dll", "GetModuleFileNameA",        3);
  reg32_fwd("kernel32.dll", "LoadLibraryW",              1);
  reg32_fwd("kernel32.dll", "LoadLibraryA",              1);
  reg32_fwd("kernel32.dll", "LoadLibraryExW",            3);
  reg32_fwd("kernel32.dll", "FreeLibrary",               1);
  reg32_fwd("kernel32.dll", "ExitProcess",               1);
  reg32_fwd("kernel32.dll", "TerminateProcess",          2);
  reg32_fwd("kernel32.dll", "SetUnhandledExceptionFilter", 1);
  reg32_fwd("kernel32.dll", "UnhandledExceptionFilter",  1);
  reg32_fwd("kernel32.dll", "SetErrorMode",              1);
  reg32_fwd("kernel32.dll", "GetStdHandle",              1);
  reg32_fwd("kernel32.dll", "GetFileAttributesW",        1);
  reg32_fwd("kernel32.dll", "GetFileAttributesExW",      3);
  reg32_fwd("kernel32.dll", "DeleteFileW",               1);
  reg32_fwd("kernel32.dll", "CreateDirectoryW",          2);
  reg32_fwd("kernel32.dll", "GetCurrentDirectoryW",      2);
  reg32_fwd("kernel32.dll", "SetCurrentDirectoryW",      1);
  reg32_fwd("kernel32.dll", "OutputDebugStringA",        1);
  reg32_fwd("kernel32.dll", "OutputDebugStringW",        1);
  reg32_fwd("kernel32.dll", "HeapSetInformation",        4);
  reg32_fwd("winmm.dll",    "timeGetTime",               0);
  reg32_fwd("winmm.dll",    "timeBeginPeriod",           1);
  reg32_fwd("winmm.dll",    "timeEndPeriod",             1);
  reg32_fwd("ole32.dll",    "CoInitialize",              1);
  reg32_fwd("ole32.dll",    "CoInitializeEx",            2);
  reg32_fwd("ole32.dll",    "CoUninitialize",            0);
  register_all_wow32_apis();
  }

build_exports:
  populate_kernel32_pe32_exports(rt);
  bind_wow32_ki_dispatcher_thunk();
}

void* resolve_wow32_import(std::string_view dll_lower,
                           std::string_view func_name,
                           uint16_t ordinal,
                           bool by_ordinal,
                           bool allow_stub) {
  std::string ndll = normalize_w32_dll(dll_lower);
  std::string sym = by_ordinal ? ("ord_" + std::to_string(ordinal)) : std::string(func_name);
  std::string key = make_key(ndll, sym);

  Reg32Spec spec{};
  bool has_spec = false;
  {
    std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
    if (auto it = g_thunk_by_key.find(key); it != g_thunk_by_key.end()) {
      return reinterpret_cast<void*>(static_cast<uintptr_t>(g_thunks[it->second].stub_addr));
    }
    auto sit = g_specs.find(key);
    if (sit == g_specs.end() && ndll == "msvcrt.dll" && sym.starts_with("_o_")) {
      std::string alt_sym = sym.substr(3);
      std::string alt_key = make_key(ndll, alt_sym);
      sit = g_specs.find(alt_key);
      if (sit != g_specs.end()) {
        sym = std::move(alt_sym);
        key = std::move(alt_key);
        if (auto it2 = g_thunk_by_key.find(key); it2 != g_thunk_by_key.end()) {
          return reinterpret_cast<void*>(static_cast<uintptr_t>(g_thunks[it2->second].stub_addr));
        }
      }
    }
    if (sit != g_specs.end()) {
      spec = sit->second;
      has_spec = true;
    }
  }

  if (!has_spec && !allow_stub) {
    return nullptr;
  }
  if (has_spec && spec.data_va32 != 0) {
    return p32(spec.data_va32);
  }

  // Resolve host64 symbol OUTSIDE g_w32_mtx to preserve strict lock order (Runtime::mtx_ -> g_w32_mtx).
  void* host64 = nullptr;
  if (has_spec && !spec.custom_fn) {
    host64 = Runtime::instance().get_host_proc_address(ndll, sym);
  }

  std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
  if (auto it = g_thunk_by_key.find(key); it != g_thunk_by_key.end()) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(g_thunks[it->second].stub_addr));
  }

  uint32_t id = static_cast<uint32_t>(g_thunks.size());
  uint32_t stub32 = cpu::backend().alloc_host32_thunk(id);
  if (uint32_t fast_va = cpu::emit_x86_32_fast_api(key, stub32); fast_va != 0) {
    stub32 = fast_va;
  }

  Thunk32Entry ent;
  ent.dll_name    = ndll;
  ent.func_name   = sym;
  ent.pop_bytes   = spec.nargs * 4;
  ent.returns_64  = spec.returns_64;
  ent.quiet_trace = is_noisy_crt_or_poll_api(sym);
  ent.custom_fn   = spec.custom_fn;
  ent.host64_fn  = host64;
  ent.nargs      = spec.nargs;
  ent.stub_addr  = stub32;

  g_thunks.push_back(std::move(ent));
  if (id < kMaxFastThunks) {
    const auto& e = g_thunks[id];
    g_fast_thunks[id] = FastThunk32{
        e.custom_fn, e.host64_fn, e.pop_bytes,
        static_cast<uint16_t>(e.nargs), e.returns_64, e.quiet_trace};
    perf::register_api_slot(id, e.dll_name.c_str(), e.func_name.c_str());
    g_fast_thunk_count.store(id + 1, std::memory_order_release);
  }
  g_thunk_by_key[key] = id;
  if ((key == "kernel32.dll!RaiseException" || key == "ntdll.dll!RtlRaiseException" ||
       key == "ntdll.dll!KiUserExceptionDispatcher") && stub32) {
    cpu::backend().register_raise32_thunk_va(stub32);
  }
  return reinterpret_cast<void*>(static_cast<uintptr_t>(stub32));
}

uint32_t invoke_wow32_user32_w(std::string_view fn_name, const uint32_t* args, cpu::Guest32Regs* regs) {
  Reg32Spec spec{};
  bool found = false;
  {
    std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
    auto it = g_specs.find(make_key("user32.dll", fn_name));
    if (it != g_specs.end()) {
      spec = it->second;
      found = true;
    }
  }
  if (!found) {
    URN_WARN("wow32", "invoke_wow32_user32_w: unhandled user32.dll!%.*s",
             static_cast<int>(fn_name.size()), fn_name.data());
    return 0;
  }
  if (spec.custom_fn) return spec.custom_fn(args, regs);
  void* host_fn = Runtime::instance().get_host_proc_address("user32.dll", std::string(fn_name).c_str());
  if (!host_fn) return 0;
  return static_cast<uint32_t>(call_host64_ms_abi(host_fn, args, spec.nargs));
}

bool run_pe32_module_entry(uint8_t* base, bool is_dll, uint32_t entry_rva, uint32_t tls_callbacks_va) {
  uint32_t base32 = to32(base);
  if (tls_callbacks_va != 0) {
    auto* cbs = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(tls_callbacks_va));
    for (size_t i = 0; cbs[i] != 0 && i < 64; ++i) {
      uint32_t args[3] = {base32, 1 /*DLL_PROCESS_ATTACH*/, 0};
      cpu::call_guest32(cbs[i], args, 3);
    }
  }
  if (is_dll && entry_rva != 0) {
    uint32_t args[3] = {base32, 1 /*DLL_PROCESS_ATTACH*/, 0};
    return cpu::call_guest32(base32 + entry_rva, args, 3) != 0;
  }
  return true;
}

void init_wow32_for_audit() {
  init_wow32_bridge(Runtime::instance());
}

bool has_wow32_api(std::string_view dll, std::string_view fn) {
  std::string ndll = normalize_w32_dll(utf::ascii_lower(dll));
  std::string key = make_key(ndll, fn);
  std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
  if (g_specs.find(key) != g_specs.end()) return true;
  if (ndll == "msvcrt.dll" && fn.starts_with("_o_")) {
    return g_specs.find(make_key(ndll, fn.substr(3))) != g_specs.end();
  }
  return false;
}

bool has_wow32_dll(std::string_view dll) {
  std::string prefix = normalize_w32_dll(utf::ascii_lower(dll));
  prefix.push_back('!');
  std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
  for (const auto& [k, _] : g_specs) {
    if (k.starts_with(prefix)) return true;
  }
  return false;
}

std::vector<std::pair<std::string, std::string>> list_wow32_apis() {
  std::vector<std::pair<std::string, std::string>> out;
  std::lock_guard<std::recursive_mutex> lock(g_w32_mtx);
  out.reserve(g_specs.size());
  for (const auto& [k, _] : g_specs) {
    auto bang = k.find('!');
    if (bang == std::string::npos) continue;
    out.emplace_back(k.substr(0, bang), k.substr(bang + 1));
  }
  return out;
}

void wow32_cs_enter(void* cs32_raw) {
  auto* cs = static_cast<CRITICAL_SECTION32*>(cs32_raw);
  if (!cs) return;
  const uint32_t tid = current_tid32();
  if (__atomic_load_n(&cs->OwningThread, __ATOMIC_RELAXED) == tid) {
    cs->RecursionCount += 1;
    return;
  }
  uint32_t expected = 0;
  if (__atomic_compare_exchange_n(&cs->LockCount, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    cs->OwningThread = tid;
    cs->RecursionCount = 1;
    return;
  }
  cs32_enter_slow_impl(cs);
}

void wow32_cs_leave(void* cs32_raw) {
  auto* cs = static_cast<CRITICAL_SECTION32*>(cs32_raw);
  if (!cs || cs->RecursionCount == 0) return;
  if (cs->RecursionCount > 1) {
    cs->RecursionCount -= 1;
    return;
  }
  cs->RecursionCount = 0;
  cs->OwningThread = 0;
  uint32_t expected = 1;
  if (!__atomic_compare_exchange_n(&cs->LockCount, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    cs32_leave_wake_impl(cs);
  }
}

} // namespace urn::win32

namespace urn::omg64 {

namespace {
URN_MS_ABI uint32_t default_com64_ok()      { return 0u; }
URN_MS_ABI uint32_t default_com64_notimpl() { return 0x80004001u; }
} // namespace

ComVtblDual build_com_vtbl_dual(const char* dll, const char* iface, int num_slots,
                                const std::vector<std::pair<int, ComSlotDualSpec>>& methods,
                                uint32_t default_hr) {
  if (win32::Runtime::instance().is_32bit_process()) {
    auto* v32 = static_cast<uint32_t*>(win32::low32_calloc(static_cast<size_t>(num_slots), sizeof(uint32_t)));
    for (int i = 0; i < num_slots; ++i) {
      std::string nm = std::string("__") + iface + "_slot" + std::to_string(i);
      v32[i] = win32::to32(win32::resolve_wow32_import(dll, nm, 0, false, true));
    }
    for (const auto& [slot, spec] : methods) {
      if (slot < 0 || slot >= num_slots) continue;
      std::string nm = std::string("__") + iface + "_m" + std::to_string(slot);
      win32::reg32_custom(dll, nm, spec.nargs_dwords, spec.fn32);
      v32[slot] = win32::to32(win32::resolve_wow32_import(dll, nm, 0, false, true));
    }
    return ComVtblDual{nullptr, win32::to32(v32)};
  }

  auto** v64 = new const void*[static_cast<size_t>(num_slots)];
  void* def64 = (default_hr == 0u)
      ? ::urn::cpu::wrap_com64_slot(&default_com64_ok)
      : ::urn::cpu::wrap_com64_slot(&default_com64_notimpl);
  for (int i = 0; i < num_slots; ++i) {
    v64[i] = def64;
  }
  for (const auto& [slot, spec] : methods) {
    if (slot < 0 || slot >= num_slots) continue;
    v64[slot] = spec.slot64;
  }
  return ComVtblDual{v64, 0u};
}

bool read_com_istream(void* istream, std::vector<uint8_t>& out,
                      size_t max_bytes, bool seek_start) {
  out.clear();
  if (!istream) return false;
  auto& rt = win32::Runtime::instance();
  constexpr size_t kChunk = 65536;

  if (rt.is_32bit_process()) {
    uint32_t stm32 = win32::to32(istream);
    uint32_t vt32_va = *static_cast<const uint32_t*>(win32::p32(stm32));
    if (!vt32_va) return false;
    const auto* vt32 = static_cast<const uint32_t*>(win32::p32(vt32_va));
    if (seek_start && vt32[5]) {
      uint32_t sargs[5] = {stm32, 0u, 0u, 0u /*STREAM_SEEK_SET*/, 0u};
      cpu::call_guest32(vt32[5], sargs, 5);
    }
    if (!vt32[3]) return false;
    auto* scratch = static_cast<uint8_t*>(win32::low32_calloc(1, kChunk + 16));
    if (!scratch) return false;
    auto* pcb = reinterpret_cast<uint32_t*>(scratch + kChunk);
    uint32_t buf32 = win32::to32(scratch);
    uint32_t pcb32 = win32::to32(pcb);
    while (max_bytes == 0 || out.size() < max_bytes) {
      size_t want = kChunk;
      if (max_bytes != 0 && max_bytes - out.size() < want) want = max_bytes - out.size();
      *pcb = 0;
      uint32_t rargs[4] = {stm32, buf32, static_cast<uint32_t>(want), pcb32};
      int32_t hr = static_cast<int32_t>(cpu::call_guest32(vt32[3], rargs, 4));
      if (hr < 0 || *pcb == 0) break;
      uint32_t got = std::min<uint32_t>(*pcb, static_cast<uint32_t>(want));
      out.insert(out.end(), scratch, scratch + got);
      if (got < want) break;
    }
    win32::low32_free(scratch);
    return !out.empty();
  }

  const auto* vt64 = *static_cast<void* const* const*>(istream);
  if (!vt64) return false;
  auto& be = cpu::backend();
  if (seek_start && vt64[5]) {
    be.call_guest64(reinterpret_cast<uint64_t>(vt64[5]),
                    reinterpret_cast<uint64_t>(istream), 0, 0 /*STREAM_SEEK_SET*/, 0);
  }
  if (!vt64[3]) return false;
  std::vector<uint8_t> chunk(kChunk);
  while (max_bytes == 0 || out.size() < max_bytes) {
    size_t want = kChunk;
    if (max_bytes != 0 && max_bytes - out.size() < want) want = max_bytes - out.size();
    uint32_t got = 0;
    int32_t hr = static_cast<int32_t>(be.call_guest64(
        reinterpret_cast<uint64_t>(vt64[3]),
        reinterpret_cast<uint64_t>(istream),
        reinterpret_cast<uint64_t>(chunk.data()),
        static_cast<uint64_t>(want),
        reinterpret_cast<uint64_t>(&got)));
    if (hr < 0 || got == 0) break;
    got = std::min<uint32_t>(got, static_cast<uint32_t>(want));
    out.insert(out.end(), chunk.data(), chunk.data() + got);
    if (got < want) break;
  }
  return !out.empty();
}

} // namespace urn::omg64
