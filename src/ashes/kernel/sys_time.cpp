#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "cpu/exec_backend.hpp"
#include "ashes/kernel/object_table.hpp"
#include "common/log.hpp"
#include "common/win_clock.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <thread>
#include <unistd.h>

namespace urn::win32 {

namespace {

// Under FEX-Core ARM64 emulation, advertising 8 mobile big.LITTLE/Oryon cores causes Unity
// to spawn 7 spinning Job Worker threads that contend on RCPC TSO barriers and heat up the SoC.
// Default emulated logical core count to min(host_cores, 4), overridable via `URN_CPU_CORES`.
unsigned effective_guest_cores() {
  if (const char* env = std::getenv("URN_CPU_CORES"); env && *env) {
    int n = std::atoi(env);
    if (n > 0) return std::clamp<unsigned>(static_cast<unsigned>(n), 1u, 64u);
  }
  unsigned host = std::clamp<unsigned>(std::thread::hardware_concurrency(), 1u, 64u);
  return cpu::backend().is_emulated() ? std::min<unsigned>(host, 4u) : host;
}

struct GROUP_AFFINITY {
  ULONG_PTR Mask;
  WORD      Group;
  WORD      Reserved[3];
};

struct PROCESSOR_GROUP_INFO {
  BYTE      MaximumProcessorCount;
  BYTE      ActiveProcessorCount;
  BYTE      Reserved[38];
  ULONG_PTR ActiveProcessorMask;
};

struct GROUP_RELATIONSHIP {
  WORD                 MaximumGroupCount;
  WORD                 ActiveGroupCount;
  BYTE                 Reserved[20];
  PROCESSOR_GROUP_INFO GroupInfo[1];
};

struct PROCESSOR_RELATIONSHIP {
  BYTE           Flags;
  BYTE           EfficiencyClass;
  BYTE           Reserved[20];
  WORD           GroupCount;
  GROUP_AFFINITY GroupMask[1];
};

struct SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX_HDR {
  DWORD Relationship;
  DWORD Size;
};

struct MEMORYSTATUSEX {
  DWORD     dwLength;
  DWORD     dwMemoryLoad;
  ULONGLONG ullTotalPhys;
  ULONGLONG ullAvailPhys;
  ULONGLONG ullTotalPageFile;
  ULONGLONG ullAvailPageFile;
  ULONGLONG ullTotalVirtual;
  ULONGLONG ullAvailVirtual;
  ULONGLONG ullAvailExtendedVirtual;
};

URN_MS_ABI BOOL k32_GetLogicalProcessorInformationEx(DWORD rel, void* buf, DWORD* len) {
  if (!len) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  unsigned cores = effective_guest_cores();
  ULONG_PTR all_mask = (cores >= 64u) ? ~0ULL : ((1ULL << cores) - 1ULL);

  // RelationGroup (4)
  if (rel == 4) {
    DWORD needed = sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX_HDR) + sizeof(GROUP_RELATIONSHIP);
    if (!buf || *len < needed) {
      *len = needed;
      cpu::set_last_error(kErrorInsufficientBuffer);
      return 0;
    }
    std::memset(buf, 0, needed);
    auto* hdr = static_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX_HDR*>(buf);
    hdr->Relationship = 4;
    hdr->Size = needed;
    auto* grp = reinterpret_cast<GROUP_RELATIONSHIP*>(hdr + 1);
    grp->MaximumGroupCount = 1;
    grp->ActiveGroupCount = 1;
    grp->GroupInfo[0].MaximumProcessorCount = static_cast<BYTE>(cores);
    grp->GroupInfo[0].ActiveProcessorCount  = static_cast<BYTE>(cores);
    grp->GroupInfo[0].ActiveProcessorMask   = all_mask;
    *len = needed;
    return 1;
  }

  // RelationProcessorCore (0) or RelationAll (0xFFFF)
  if (rel == 0 || rel == 0xFFFF) {
    DWORD entry_sz = sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX_HDR) + sizeof(PROCESSOR_RELATIONSHIP);
    DWORD needed = entry_sz * cores;
    if (!buf || *len < needed) {
      *len = needed;
      cpu::set_last_error(kErrorInsufficientBuffer);
      return 0;
    }
    auto* p = static_cast<uint8_t*>(buf);
    for (unsigned i = 0; i < cores; ++i) {
      std::memset(p, 0, entry_sz);
      auto* hdr = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX_HDR*>(p);
      hdr->Relationship = 0;
      hdr->Size = entry_sz;
      auto* pr = reinterpret_cast<PROCESSOR_RELATIONSHIP*>(hdr + 1);
      pr->GroupCount = 1;
      pr->GroupMask[0].Mask = 1ULL << i;
      pr->GroupMask[0].Group = 0;
      p += entry_sz;
    }
    *len = needed;
    return 1;
  }

  // RelationNumaNode / Cache / Package -> empty valid list
  *len = 0;
  return 1;
}

URN_MS_ABI BOOL k32_GlobalMemoryStatusEx(MEMORYSTATUSEX* st) {
  if (!st || st->dwLength < sizeof(MEMORYSTATUSEX)) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  struct sysinfo si{};
  sysinfo(&si);
  uint64_t unit = si.mem_unit ? si.mem_unit : 1;
  uint64_t total = static_cast<uint64_t>(si.totalram) * unit;
  uint64_t avail = static_cast<uint64_t>(si.freeram + si.bufferram) * unit;
  st->dwMemoryLoad = total ? static_cast<DWORD>(((total - avail) * 100ULL) / total) : 25;
  st->ullTotalPhys = total;
  st->ullAvailPhys = avail;
  st->ullTotalPageFile = total;
  st->ullAvailPageFile = avail;
  st->ullTotalVirtual = 0x00007FFFFFFE0000ULL;
  st->ullAvailVirtual = 0x00007FFFFFF00000ULL;
  st->ullAvailExtendedVirtual = 0;
  return 1;
}

URN_MS_ABI WORD k32_GetActiveProcessorGroupCount() { return 1; }
URN_MS_ABI DWORD k32_GetActiveProcessorCount(WORD) {
  return effective_guest_cores();
}
URN_MS_ABI BOOL k32_GetProcessAffinityMask(HANDLE, ULONG_PTR* proc_mask, ULONG_PTR* sys_mask) {
  unsigned cores = effective_guest_cores();
  ULONG_PTR m = (cores >= 64u) ? ~0ULL : ((1ULL << cores) - 1ULL);
  if (proc_mask) *proc_mask = m;
  if (sys_mask)  *sys_mask  = m;
  return 1;
}
URN_MS_ABI ULONG_PTR k32_SetThreadAffinityMask(HANDLE, ULONG_PTR mask) { return mask ? mask : 1; }
thread_local int32_t t_thread_priority = 0;

URN_MS_ABI BOOL k32_SetThreadPriority(HANDLE h, int32_t prio) {
  auto prio_to_nice = [](int32_t p) -> int {
    if (p >= 15)     return -10;
    if (p >= 2)      return -8;
    if (p <= -15)    return 15;
    if (p <= -2)     return 8;
    return 0; // Keep -1..+1 at nice 0 so high-frequency 0<->1 engine toggles avoid setpriority syscall storms
  };
  int32_t target_tid = 0;
  int prev_nice = 0;
  int new_nice = prio_to_nice(prio);
  if (!h || h == kCurrentThreadPseudo) {
    prev_nice = prio_to_nice(t_thread_priority);
    t_thread_priority = prio;
    if (new_nice == prev_nice) return 1;
    target_tid = static_cast<int32_t>(::syscall(SYS_gettid));
  } else if (auto* obj = kernel::get_sync_object(h)) {
    if (obj->kind == kernel::SyncKind::Thread) {
      std::lock_guard<std::mutex> lk(obj->mtx);
      prev_nice = prio_to_nice(obj->thread_prio);
      obj->thread_prio = prio;
      target_tid = obj->linux_tid;
    }
    kernel::put_sync_object(obj);
  }
  if (new_nice != prev_nice && target_tid > 0) {
    (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(target_tid), new_nice);
  }
  return 1;
}
URN_MS_ABI int32_t k32_GetThreadPriority(HANDLE h) {
  if (!h || h == kCurrentThreadPseudo) return t_thread_priority;
  int32_t p = 0;
  if (auto* obj = kernel::get_sync_object(h)) {
    if (obj->kind == kernel::SyncKind::Thread) {
      std::lock_guard<std::mutex> lk(obj->mtx);
      p = obj->thread_prio;
    }
    kernel::put_sync_object(obj);
  }
  return p;
}
URN_MS_ABI BOOL k32_GetThreadGroupAffinity(HANDLE, GROUP_AFFINITY* aff);
URN_MS_ABI BOOL k32_SetThreadGroupAffinity(HANDLE h, const GROUP_AFFINITY*, GROUP_AFFINITY* prev) {
  if (prev) k32_GetThreadGroupAffinity(h, prev);
  return 1;
}

URN_MS_ABI BOOL k32_GetThreadGroupAffinity(HANDLE, GROUP_AFFINITY* aff) {
  if (!aff) return 0;
  std::memset(aff, 0, sizeof(GROUP_AFFINITY));
  unsigned cores = effective_guest_cores();
  aff->Mask = (cores >= 64u) ? ~0ULL : ((1ULL << cores) - 1ULL);
  aff->Group = 0;
  return 1;
}

struct PROCESSOR_NUMBER {
  WORD Group;
  BYTE Number;
  BYTE Reserved;
};

URN_MS_ABI void k32_GetCurrentProcessorNumberEx(PROCESSOR_NUMBER* pn) {
  if (!pn) return;
  int cpu = sched_getcpu();
  pn->Group = 0;
  pn->Number = static_cast<BYTE>(cpu >= 0 ? (cpu & 0x3F) : 0);
  pn->Reserved = 0;
}

URN_MS_ABI BOOL k32_GetNumaHighestNodeNumber(ULONG* highest) {
  if (highest) *highest = 0;
  return 1;
}

URN_MS_ABI BOOL k32_GetNumaNodeProcessorMaskEx(WORD, GROUP_AFFINITY* aff) {
  return k32_GetThreadGroupAffinity(nullptr, aff);
}

constexpr uint64_t kEpoch1970Ticks = 116444736000000000ULL;
constexpr uint64_t kEpoch1980Ticks = 119600064000000000ULL;

URN_MS_ABI uint8_t nt_RtlTimeToSecondsSince1970(const uint64_t* time_ptr, uint32_t* sec_out) {
  if (!time_ptr || !sec_out || *time_ptr < kEpoch1970Ticks) return 0;
  uint64_t sec = (*time_ptr - kEpoch1970Ticks) / 10000000ULL;
  if (sec > 0xFFFFFFFFULL) return 0;
  *sec_out = static_cast<uint32_t>(sec);
  return 1;
}
URN_MS_ABI void nt_RtlSecondsSince1970ToTime(uint32_t sec, uint64_t* time_out) {
  if (time_out) *time_out = kEpoch1970Ticks + static_cast<uint64_t>(sec) * 10000000ULL;
}
URN_MS_ABI uint8_t nt_RtlTimeToSecondsSince1980(const uint64_t* time_ptr, uint32_t* sec_out) {
  if (!time_ptr || !sec_out || *time_ptr < kEpoch1980Ticks) return 0;
  uint64_t sec = (*time_ptr - kEpoch1980Ticks) / 10000000ULL;
  if (sec > 0xFFFFFFFFULL) return 0;
  *sec_out = static_cast<uint32_t>(sec);
  return 1;
}
URN_MS_ABI void nt_RtlSecondsSince1980ToTime(uint32_t sec, uint64_t* time_out) {
  if (time_out) *time_out = kEpoch1980Ticks + static_cast<uint64_t>(sec) * 10000000ULL;
}

struct WinProcessorPowerInfo {
  uint32_t Number;
  uint32_t MaxMhz;
  uint32_t CurrentMhz;
  uint32_t MhzLimit;
  uint32_t MaxIdleState;
  uint32_t CurrentIdleState;
};

URN_MS_ABI LONG powr_CallNtPowerInformation(int32_t level, void*, uint32_t, void* out_buf, uint32_t out_len) {
  if (level == 11 /*ProcessorInformation*/ && out_buf && out_len >= sizeof(WinProcessorPowerInfo)) {
    uint32_t n = out_len / static_cast<uint32_t>(sizeof(WinProcessorPowerInfo));
    auto* arr = static_cast<WinProcessorPowerInfo*>(out_buf);
    for (uint32_t i = 0; i < n; ++i) {
      arr[i] = WinProcessorPowerInfo{i, 4000u, 4000u, 4000u, 2u, 1u};
    }
    return 0; // STATUS_SUCCESS
  }
  if (out_buf && out_len > 0) std::memset(out_buf, 0, out_len);
  return 0;
}
URN_MS_ABI DWORD powr_PowerGetActiveScheme(HANDLE, void** ppGuid) {
  if (ppGuid) {
    auto* g = static_cast<uint8_t*>(low32_calloc(1, 16));
    *ppGuid = g;
  }
  return 0;
}
URN_MS_ABI DWORD powr_PowerSetActiveScheme(HANDLE, const void*) { return 0; }

URN_MS_ABI BOOL k32_SetLocalTime(const void*) { return 1; }
URN_MS_ABI DWORD k32_SetThreadIdealProcessor(HANDLE, DWORD) { return 0; }
URN_MS_ABI BOOL k32_SetProcessAffinityMask(HANDLE, ULONG_PTR) { return 1; }
URN_MS_ABI BOOL k32_SetProcessAffinityUpdateMode(HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL k32_SetThreadPriorityBoost(HANDLE, BOOL) { return 1; }
URN_MS_ABI BOOL k32_GetThreadPriorityBoost(HANDLE, BOOL* disable) {
  if (disable) *disable = 0;
  return 1;
}
URN_MS_ABI BOOL k32_IsWow64Process(HANDLE, BOOL* wow64) {
  if (wow64) *wow64 = 0;
  return 1;
}
URN_MS_ABI BOOL k32_IsProcessInJob(HANDLE, HANDLE, BOOL* in_job) {
  if (in_job) *in_job = 0;
  return 1;
}
URN_MS_ABI BOOL k32_QueryInformationJobObject(HANDLE, DWORD, void*, DWORD, DWORD*) {
  cpu::set_last_error(6); // ERROR_INVALID_HANDLE
  return 0;
}
URN_MS_ABI BOOL k32_GetProcessGroupAffinity(HANDLE, uint16_t* count, uint16_t* groups) {
  if (!count) return 0;
  if (*count < 1 || !groups) {
    *count = 1;
    cpu::set_last_error(122); // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  *count = 1;
  groups[0] = 0;
  return 1;
}
URN_MS_ABI BOOL k32_GetNumaProcessorNodeEx(const void*, uint16_t* node) {
  if (node) *node = 0;
  return 1;
}
URN_MS_ABI SIZE_T k32_GetLargePageMinimum() { return 2u * 1024u * 1024u; }
URN_MS_ABI BOOL k32_GetThreadIdealProcessorEx(HANDLE, uint32_t* pn) {
  if (pn) *pn = 0;
  return 1;
}
URN_MS_ABI BOOL k32_SetThreadIdealProcessorEx(HANDLE, const uint32_t*, uint32_t* prev) {
  if (prev) *prev = 0;
  return 1;
}
URN_MS_ABI BOOL k32_QueryUnbiasedInterruptTime(uint64_t* unbiased_time) {
  if (!unbiased_time) return 0;
  *unbiased_time = urn::mono_ns() / 100ULL;
  return 1;
}

URN_MS_ABI BOOL k32_QueryThreadCycleTime(HANDLE, uint64_t* cycles) {
  if (!cycles) return 0;
  struct timespec ts{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  *cycles = static_cast<uint64_t>(ts.tv_sec) * 3000000000ULL + static_cast<uint64_t>(ts.tv_nsec) * 3ULL;
  return 1;
}
URN_MS_ABI HANDLE k32_CreateMemoryResourceNotification(DWORD) {
  return kernel::create_event(true, false);
}
URN_MS_ABI BOOL k32_QueryMemoryResourceNotification(HANDLE, BOOL* state) {
  if (state) *state = 0;
  return 1;
}
URN_MS_ABI LONG k32_WerRegisterRuntimeExceptionModule(LPCWSTR, void*) { return 0; }
URN_MS_ABI void k32_RaiseFailFastException(const void*, const void*, DWORD) {
  URN_ERROR("proc", "RaiseFailFastException invoked by guest");
  std::_Exit(1);
}
URN_MS_ABI HANDLE k32_CreateActCtxW(const void*) {
  cpu::set_last_error(2);
  return kInvalidHandle;
}
URN_MS_ABI BOOL k32_ActivateActCtx(HANDLE, ULONG_PTR* cookie) {
  if (cookie) *cookie = 1;
  return 1;
}
URN_MS_ABI BOOL k32_DeactivateActCtx(DWORD, ULONG_PTR) { return 1; }
URN_MS_ABI void k32_ReleaseActCtx(HANDLE) {}

URN_MS_ABI LONG nt_QuerySystemInformation(uint32_t cls, void* buf, uint32_t len, uint32_t* ret_len) {
  if (buf && len > 0) std::memset(buf, 0, len);
  if (cls == 0 /*SystemBasicInformation*/ && buf && len >= 64) {
    auto* b = static_cast<uint32_t*>(buf);
    b[2] = 4096;
    b[6] = 65536;
    uint64_t min_va = 0x10000ULL, max_va = 0x00007FFFFFFEFFFFULL;
    std::memcpy(static_cast<uint8_t*>(buf) + 32, &min_va, 8);
    std::memcpy(static_cast<uint8_t*>(buf) + 40, &max_va, 8);
    uint64_t mask = (1ULL << std::min<uint32_t>(effective_guest_cores(), 63u)) - 1ULL;
    std::memcpy(static_cast<uint8_t*>(buf) + 48, &mask, 8);
    static_cast<uint8_t*>(buf)[56] = static_cast<uint8_t>(effective_guest_cores());
    if (ret_len) *ret_len = 64;
    return 0;
  }
  if (cls == 5 /*SystemProcessInformation*/) {
    // Minimal valid 64-bit SYSTEM_PROCESS_INFORMATION (NextEntryOffset=0, NumberOfThreads=0, ImageName populated)
    constexpr uint32_t kNeed = 384;
    if (ret_len) *ret_len = kNeed;
    if (!buf || len < kNeed) return static_cast<LONG>(0xC0000004u); // STATUS_INFO_LENGTH_MISMATCH
    auto* base = static_cast<uint8_t*>(buf);
    uint64_t pid = static_cast<uint64_t>(getpid());
    std::memcpy(base + 0x50, &pid, 8);
    // Write ImageName UNICODE_STRING at +0x38 pointing to main exe name at +0x100
    std::string nm = "urn.exe";
    if (auto* mm = Runtime::instance().main_module()) nm = mm->name;
    std::u16string wn = utf::utf8_to_utf16(nm);
    if (wn.size() > 60) wn.resize(60);
    char16_t* dst = reinterpret_cast<char16_t*>(base + 0x100);
    std::memcpy(dst, wn.data(), wn.size() * sizeof(char16_t));
    dst[wn.size()] = 0;
    uint16_t ulen = static_cast<uint16_t>(wn.size() * 2);
    uint16_t umax = static_cast<uint16_t>((wn.size() + 1) * 2);
    std::memcpy(base + 0x38, &ulen, 2);
    std::memcpy(base + 0x3A, &umax, 2);
    std::memcpy(base + 0x40, &dst, 8);
    return 0;
  }
  if (cls == 35 /*SystemKernelDebuggerInformation*/ && buf && len >= 2) {
    static_cast<uint8_t*>(buf)[0] = 0;
    static_cast<uint8_t*>(buf)[1] = 1;
    if (ret_len) *ret_len = 2;
    return 0;
  }
  if (ret_len) *ret_len = len;
  return 0;
}

} // namespace

void register_k32_sys(Runtime& rt) {
  URN_REG_K32(rt, "GetLogicalProcessorInformationEx", k32_GetLogicalProcessorInformationEx);
  URN_REG_K32(rt, "GlobalMemoryStatusEx",             k32_GlobalMemoryStatusEx);
  URN_REG_K32(rt, "GetActiveProcessorGroupCount",     k32_GetActiveProcessorGroupCount);
  URN_REG_K32(rt, "GetMaximumProcessorGroupCount",    k32_GetActiveProcessorGroupCount);
  URN_REG_K32(rt, "GetActiveProcessorCount",          k32_GetActiveProcessorCount);
  URN_REG_K32(rt, "GetMaximumProcessorCount",         k32_GetActiveProcessorCount);
  URN_REG_K32(rt, "GetProcessAffinityMask",           k32_GetProcessAffinityMask);
  URN_REG_K32(rt, "SetThreadAffinityMask",            k32_SetThreadAffinityMask);
  URN_REG_K32(rt, "SetThreadPriority",                k32_SetThreadPriority);
  URN_REG_K32(rt, "GetThreadPriority",                k32_GetThreadPriority);
  URN_REG_K32(rt, "SetThreadGroupAffinity",           k32_SetThreadGroupAffinity);
  URN_REG_K32(rt, "GetThreadGroupAffinity",           k32_GetThreadGroupAffinity);
  URN_REG_K32(rt, "GetCurrentProcessorNumberEx",      k32_GetCurrentProcessorNumberEx);
  URN_REG_K32(rt, "GetNumaHighestNodeNumber",         k32_GetNumaHighestNodeNumber);
  URN_REG_K32(rt, "GetNumaNodeProcessorMaskEx",       k32_GetNumaNodeProcessorMaskEx);
  rt.register_api_both("kernel32.dll", "SetThreadPriorityBoost",           &k32_SetThreadPriorityBoost);
  rt.register_api_both("kernel32.dll", "GetThreadPriorityBoost",           &k32_GetThreadPriorityBoost);
  rt.register_api_both("kernel32.dll", "SetProcessAffinityUpdateMode",     &k32_SetProcessAffinityUpdateMode);
  rt.register_api_both("kernel32.dll", "SetThreadIdealProcessor",          &k32_SetThreadIdealProcessor);
  URN_REG_K32(rt, "SetProcessAffinityMask",           k32_SetProcessAffinityMask);
  rt.register_api_both("powrprof.dll", "CallNtPowerInformation",           &powr_CallNtPowerInformation);
  URN_REG_K32_BOTH(rt, "SetLocalTime",                         k32_SetLocalTime);
  rt.register_api_both<&powr_PowerGetActiveScheme>("powrprof.dll", "PowerGetActiveScheme");
  rt.register_api_both("powrprof.dll", "PowerSetActiveScheme",             &powr_PowerSetActiveScheme);
  rt.register_api_both("kernel32.dll", "IsWow64Process",                   &k32_IsWow64Process);
  rt.register_api_both("kernel32.dll", "IsProcessInJob",                   &k32_IsProcessInJob);
  rt.register_api_both("kernel32.dll", "QueryInformationJobObject",        &k32_QueryInformationJobObject);
  rt.register_api_both("kernel32.dll", "GetProcessGroupAffinity",          &k32_GetProcessGroupAffinity);
  rt.register_api_both("kernel32.dll", "GetNumaProcessorNodeEx",           &k32_GetNumaProcessorNodeEx);
  rt.register_api_both("kernel32.dll", "GetLargePageMinimum",              &k32_GetLargePageMinimum);
  rt.register_api_both("kernel32.dll", "GetThreadIdealProcessorEx",        &k32_GetThreadIdealProcessorEx);
  rt.register_api_both("kernel32.dll", "SetThreadIdealProcessorEx",        &k32_SetThreadIdealProcessorEx);
  rt.register_api_both("kernel32.dll", "QueryThreadCycleTime",             &k32_QueryThreadCycleTime);
  rt.register_api_both("kernel32.dll", "QueryUnbiasedInterruptTime",       &k32_QueryUnbiasedInterruptTime);
  rt.register_api_both("kernel32.dll", "CreateMemoryResourceNotification", &k32_CreateMemoryResourceNotification);
  rt.register_api_both("kernel32.dll", "QueryMemoryResourceNotification",  &k32_QueryMemoryResourceNotification);
  rt.register_api_both("kernel32.dll", "WerRegisterRuntimeExceptionModule",&k32_WerRegisterRuntimeExceptionModule);
  rt.register_api_both("kernel32.dll", "RaiseFailFastException",           &k32_RaiseFailFastException);
  rt.register_api_both("kernel32.dll", "CreateActCtxW",                    &k32_CreateActCtxW);
  URN_REG_K32(rt, "ActivateActCtx",                   k32_ActivateActCtx);
  URN_REG_K32(rt, "DeactivateActCtx",                 k32_DeactivateActCtx);
  rt.register_api_both("kernel32.dll", "ReleaseActCtx",                    &k32_ReleaseActCtx);
  rt.register_api_both("ntdll.dll", "RtlTimeToSecondsSince1970",           &nt_RtlTimeToSecondsSince1970);
  rt.register_api_both("ntdll.dll", "RtlSecondsSince1970ToTime",           &nt_RtlSecondsSince1970ToTime);
  rt.register_api_both("ntdll.dll", "RtlTimeToSecondsSince1980",           &nt_RtlTimeToSecondsSince1980);
  rt.register_api_both("ntdll.dll", "RtlSecondsSince1980ToTime",           &nt_RtlSecondsSince1980ToTime);
  rt.register_api_both("ntdll.dll", "NtQuerySystemInformation",            &nt_QuerySystemInformation);
  rt.register_api_both("ntdll.dll", "ZwQuerySystemInformation",            &nt_QuerySystemInformation);
}

} // namespace urn::win32
