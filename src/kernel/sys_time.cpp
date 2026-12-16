#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sched.h>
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

URN_MS_ABI BOOL k32_SetThreadPriority(HANDLE, int32_t prio) {
  t_thread_priority = prio;
  return 1;
}
URN_MS_ABI int32_t k32_GetThreadPriority(HANDLE) {
  return t_thread_priority;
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
  rt.register_api("ntdll.dll", "RtlTimeToSecondsSince1970", &nt_RtlTimeToSecondsSince1970);
  rt.register_api("ntdll.dll", "RtlSecondsSince1970ToTime", &nt_RtlSecondsSince1970ToTime);
  rt.register_api("ntdll.dll", "RtlTimeToSecondsSince1980", &nt_RtlTimeToSecondsSince1980);
  rt.register_api("ntdll.dll", "RtlSecondsSince1980ToTime", &nt_RtlSecondsSince1980ToTime);
}

} // namespace urn::win32
