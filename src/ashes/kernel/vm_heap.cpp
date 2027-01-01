#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "common/log.hpp"
#include "common/mem_debug.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>

namespace urn::win32 {

namespace {

constexpr DWORD kHeapZeroMemory = 0x00000008;
constexpr DWORD kMemCommit      = 0x00001000;
constexpr DWORD kMemReserve     = 0x00002000;
constexpr DWORD kMemDecommit    = 0x00004000;
constexpr DWORD kMemRelease     = 0x00008000;

constexpr DWORD kPageNoAccess         = 0x01;
constexpr DWORD kPageReadOnly         = 0x02;
constexpr DWORD kPageReadWrite        = 0x04;
constexpr DWORD kPageExecute          = 0x10;
constexpr DWORD kPageExecuteRead      = 0x20;
constexpr DWORD kPageExecuteReadWrite = 0x40;

int win_prot_to_posix(DWORD flProtect) {
  DWORD base = flProtect & 0xFF;
  switch (base) {
    case kPageNoAccess:         return PROT_NONE;
    case kPageReadOnly:         return PROT_READ;
    case kPageReadWrite:        return PROT_READ | PROT_WRITE;
    case kPageExecute:          return PROT_EXEC;
    case kPageExecuteRead:      return PROT_READ | PROT_EXEC;
    case kPageExecuteReadWrite: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default:                    return PROT_READ | PROT_WRITE;
  }
}

struct HeapAllocHeader {
  uint64_t magic;
  size_t   size;
};
constexpr uint64_t kHeapMagic = 0x55524E4845415021ULL;

struct VmRegion {
  uintptr_t base;
  size_t    size;
  DWORD     alloc_protect;
  DWORD     cur_protect;
  DWORD     state;
};

std::mutex g_vm_mtx;
std::unordered_map<uintptr_t, VmRegion> g_vm_regions;

URN_MS_ABI HANDLE k32_GetProcessHeap() {
  return reinterpret_cast<HANDLE>(cpu::get_process_peb()->ProcessHeap);
}

URN_MS_ABI HANDLE k32_HeapCreate(DWORD /*flOptions*/, SIZE_T /*dwInitialSize*/, SIZE_T /*dwMaximumSize*/) {
  return k32_GetProcessHeap();
}

URN_MS_ABI BOOL k32_HeapDestroy(HANDLE /*hHeap*/) {
  return 1;
}

URN_MS_ABI LPVOID k32_HeapAlloc(HANDLE /*hHeap*/, DWORD dwFlags, SIZE_T dwBytes) {
  if (dwBytes > (SIZE_MAX - sizeof(HeapAllocHeader))) {
    cpu::set_last_error(kErrorNotEnoughMemory);
    return nullptr;
  }
  size_t total = sizeof(HeapAllocHeader) + dwBytes;
  void* raw = (dwFlags & kHeapZeroMemory) ? std::calloc(1, total) : std::malloc(total);
  if (!raw) return nullptr;
  auto* hdr = static_cast<HeapAllocHeader*>(raw);
  hdr->magic = kHeapMagic;
  hdr->size = dwBytes;
  memdbg::record_heap_alloc(dwBytes);
  return hdr + 1;
}

URN_MS_ABI LPVOID k32_HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes) {
  if (!lpMem) return k32_HeapAlloc(hHeap, dwFlags, dwBytes);
  if (dwBytes > (SIZE_MAX - sizeof(HeapAllocHeader))) {
    cpu::set_last_error(kErrorNotEnoughMemory);
    return nullptr;
  }
  auto* old_hdr = static_cast<HeapAllocHeader*>(lpMem) - 1;
  size_t old_sz = (old_hdr->magic == kHeapMagic) ? old_hdr->size : 0;
  if (dwFlags & 0x10u /*HEAP_REALLOC_IN_PLACE_ONLY*/) {
    if (dwBytes <= old_sz) {
      if (old_hdr->magic == kHeapMagic) {
        memdbg::record_heap_free(old_sz);
        old_hdr->size = dwBytes;
        memdbg::record_heap_alloc(dwBytes);
      }
      return lpMem;
    }
    return nullptr;
  }
  void* raw = std::realloc(old_hdr, sizeof(HeapAllocHeader) + dwBytes);
  if (!raw) return nullptr;
  auto* hdr = static_cast<HeapAllocHeader*>(raw);
  hdr->magic = kHeapMagic;
  hdr->size = dwBytes;
  if (old_sz > 0) memdbg::record_heap_free(old_sz);
  memdbg::record_heap_alloc(dwBytes);
  if ((dwFlags & kHeapZeroMemory) && dwBytes > old_sz) {
    std::memset(reinterpret_cast<uint8_t*>(hdr + 1) + old_sz, 0, dwBytes - old_sz);
  }
  return hdr + 1;
}

URN_MS_ABI BOOL k32_HeapFree(HANDLE /*hHeap*/, DWORD /*dwFlags*/, LPVOID lpMem) {
  if (!lpMem) return 1;
  auto* hdr = static_cast<HeapAllocHeader*>(lpMem) - 1;
  if (hdr->magic == kHeapMagic) {
    memdbg::record_heap_free(hdr->size);
    hdr->magic = 0;
    std::free(hdr);
  }
  return 1;
}

URN_MS_ABI SIZE_T k32_HeapSize(HANDLE /*hHeap*/, DWORD /*dwFlags*/, LPCVOID lpMem) {
  if (!lpMem) return static_cast<SIZE_T>(-1);
  auto* hdr = static_cast<const HeapAllocHeader*>(lpMem) - 1;
  return (hdr->magic == kHeapMagic) ? hdr->size : 0;
}

URN_MS_ABI BOOL k32_HeapSetInformation(HANDLE, DWORD, LPVOID, SIZE_T) {
  return 1;
}

URN_MS_ABI LPVOID k32_VirtualAlloc(LPVOID lpAddress, SIZE_T dwSize, DWORD flAllocationType, DWORD flProtect) {
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  int prot = (flAllocationType & kMemCommit) ? win_prot_to_posix(flProtect) : PROT_NONE;

  // Committing inside an already-reserved region:
  // Windows commits [floor(lpAddress, 4K), ceil(lpAddress + dwSize, 4K))!
  if (lpAddress && (flAllocationType & kMemCommit) && !(flAllocationType & kMemReserve)) {
    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(lpAddress);
    uintptr_t req = raw_addr & ~(page_sz - 1);
    size_t span = (dwSize == 0) ? page_sz : static_cast<size_t>((raw_addr - req) + dwSize);
    size_t commit_sz = (span + page_sz - 1) & ~(page_sz - 1);
    std::lock_guard<std::mutex> lock(g_vm_mtx);
    for (auto& [base, reg] : g_vm_regions) {
      if (req >= base && req < base + reg.size) {
        mprotect(reinterpret_cast<void*>(req), commit_sz, prot);
        reg.state = kMemCommit;
        reg.cur_protect = flProtect;
        return reinterpret_cast<void*>(req);
      }
    }
    // Also commit pages inside MapViewOfFile / SEC_RESERVE views (e.g. CoreCLR dual-mapped JIT heaps)!
    if (mprotect(reinterpret_cast<void*>(req), commit_sz, prot) == 0) {
      if (prot & PROT_EXEC) cpu::backend().flush_code_range(req, commit_sz);
      return reinterpret_cast<void*>(req);
    }
  }

  size_t aligned_sz = (dwSize == 0) ? page_sz : ((dwSize + page_sz - 1) & ~(page_sz - 1));
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
  if (!(flAllocationType & kMemCommit)) flags |= MAP_NORESERVE;

  void* mem = MAP_FAILED;
  if (!lpAddress && (flAllocationType & kMemReserve)) {
    // Windows AllocationGranularity = 64 KB for all MEM_RESERVE allocations (required by CoreCLR GC!).
    constexpr size_t kAlign64K = 0x10000;
    void* raw = mmap(nullptr, aligned_sz + kAlign64K, prot, flags, -1, 0);
    if (raw != MAP_FAILED) {
      uintptr_t ra = reinterpret_cast<uintptr_t>(raw);
      uintptr_t al = (ra + kAlign64K - 1) & ~(kAlign64K - 1);
      if (al > ra) ::munmap(raw, al - ra);
      uintptr_t tail = al + aligned_sz;
      uintptr_t rend = ra + aligned_sz + kAlign64K;
      if (rend > tail) ::munmap(reinterpret_cast<void*>(tail), rend - tail);
      mem = reinterpret_cast<void*>(al);
    }
  } else if (lpAddress && (flAllocationType & kMemReserve)) {
    constexpr uintptr_t kAlign64K = 0x10000;
    uintptr_t lo = reinterpret_cast<uintptr_t>(lpAddress) & ~(kAlign64K - 1);
    size_t span = ((reinterpret_cast<uintptr_t>(lpAddress) + (dwSize ? dwSize : page_sz) - lo) + page_sz - 1) & ~(page_sz - 1);
    aligned_sz = span;
    mem = mmap(reinterpret_cast<void*>(lo), span, prot, flags | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem == MAP_FAILED) {
      cpu::set_last_error(487u /*ERROR_INVALID_ADDRESS*/);
      return nullptr;
    }
  } else {
    void* hint = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(lpAddress) & ~(page_sz - 1));
    mem = mmap(hint, aligned_sz, prot, flags, -1, 0);
  }
  if (mem == MAP_FAILED) {
    URN_WARN("mem", "VirtualAlloc(addr=%p, size=0x%zx, type=0x%x, prot=0x%x) mmap FAILED (errno=%d)",
             lpAddress, aligned_sz, flAllocationType, flProtect, errno);
    cpu::set_last_error(kErrorNotEnoughMemory);
    return nullptr;
  }

  std::lock_guard<std::mutex> lock(g_vm_mtx);
  g_vm_regions[reinterpret_cast<uintptr_t>(mem)] = VmRegion{
      reinterpret_cast<uintptr_t>(mem), aligned_sz, flProtect, flProtect,
      (flAllocationType & kMemCommit) ? kMemCommit : kMemReserve,
  };
  memdbg::record_vm_alloc(aligned_sz);
  return mem;
}

URN_MS_ABI BOOL k32_VirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType) {
  if (!lpAddress) return 0;
  uintptr_t flush_base = 0;
  size_t flush_sz = 0;
  {
    std::lock_guard<std::mutex> lock(g_vm_mtx);
    uintptr_t addr = reinterpret_cast<uintptr_t>(lpAddress);
    if (dwFreeType & kMemRelease) {
      if (auto it = g_vm_regions.find(addr); it != g_vm_regions.end()) {
        flush_base = it->second.base;
        flush_sz = it->second.size;
        munmap(reinterpret_cast<void*>(flush_base), flush_sz);
        memdbg::record_vm_free(flush_sz);
        g_vm_regions.erase(it);
      }
    } else if (dwFreeType & kMemDecommit) {
      const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
      size_t sz = (dwSize + page_sz - 1) & ~(page_sz - 1);
      if (sz == 0) {
        if (auto it = g_vm_regions.find(addr); it != g_vm_regions.end()) {
          sz = it->second.size;
        }
      }
      if (sz > 0) {
        flush_base = addr & ~(page_sz - 1);
        flush_sz = sz;
        madvise(reinterpret_cast<void*>(flush_base), sz, MADV_DONTNEED);
      }
    }
  }
  if (flush_sz > 0) cpu::backend().flush_code_range(flush_base, flush_sz);
  return 1;
}

struct ProcMapsHit {
  bool      found = false;
  uintptr_t lo = 0;
  uintptr_t hi = 0;
  DWORD     prot = kPageReadWrite;
  bool      file_backed = false;
  uintptr_t next_lo = 0;
};

ProcMapsHit query_proc_maps_region(uintptr_t addr, uintptr_t max_next_va) {
  ProcMapsHit hit{};
  hit.next_lo = max_next_va;
  std::ifstream f("/proc/self/maps");
  std::string line;
  while (std::getline(f, line)) {
    uintptr_t lo = 0, hi = 0;
    char perms[8] = {};
    if (std::sscanf(line.c_str(), "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
    if (addr >= lo && addr < hi) {
      bool r = perms[0] == 'r', w = perms[1] == 'w', x = perms[2] == 'x';
      hit.found = true;
      hit.lo = lo;
      hit.hi = hi;
      hit.prot = (x && w) ? kPageExecuteReadWrite : (x && r) ? kPageExecuteRead : x ? kPageExecute
               : w ? kPageReadWrite : r ? kPageReadOnly : kPageNoAccess;
      hit.file_backed = (line.find('/') != std::string::npos);
      return hit;
    }
    if (lo > addr && lo < hit.next_lo) {
      hit.next_lo = lo;
      break; // /proc/self/maps is sorted ascending by virtual address
    }
  }
  return hit;
}

DWORD query_page_win_protect(uintptr_t addr) {
  ProcMapsHit hit = query_proc_maps_region(addr, ~uintptr_t(0));
  return hit.found ? hit.prot : kPageReadWrite;
}

URN_MS_ABI BOOL k32_VirtualProtect(LPVOID lpAddress, SIZE_T dwSize, DWORD flNewProtect, DWORD* lpflOldProtect) {
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uintptr_t start = reinterpret_cast<uintptr_t>(lpAddress) & ~(page_sz - 1);
  size_t len = ((reinterpret_cast<uintptr_t>(lpAddress) - start) + dwSize + page_sz - 1) & ~(page_sz - 1);
  if (len == 0) len = page_sz;
  if (lpflOldProtect) *lpflOldProtect = query_page_win_protect(start);
  int rc = mprotect(reinterpret_cast<void*>(start), len, win_prot_to_posix(flNewProtect));
  if (rc == 0) cpu::backend().flush_code_range(start, len);
  return rc == 0 ? 1 : 0;
}

URN_MS_ABI SIZE_T k32_VirtualQuery(LPCVOID lpAddress, MEMORY_BASIC_INFORMATION* lpBuffer, SIZE_T dwLength) {
  if (!lpBuffer || dwLength < sizeof(MEMORY_BASIC_INFORMATION)) return 0;
  std::memset(lpBuffer, 0, sizeof(MEMORY_BASIC_INFORMATION));
  uintptr_t addr = reinterpret_cast<uintptr_t>(lpAddress);
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uintptr_t page = addr & ~(page_sz - 1);

  bool found_reg = false;
  {
    std::lock_guard<std::mutex> lock(g_vm_mtx);
    for (const auto& [base, reg] : g_vm_regions) {
      if (addr >= base && addr < base + reg.size) {
        lpBuffer->BaseAddress = reinterpret_cast<void*>(page);
        lpBuffer->AllocationBase = reinterpret_cast<void*>(base);
        lpBuffer->AllocationProtect = reg.alloc_protect;
        lpBuffer->RegionSize = (base + reg.size) - page;
        lpBuffer->State = reg.state;
        lpBuffer->Protect = reg.cur_protect;
        lpBuffer->Type = 0x20000; // MEM_PRIVATE
        found_reg = true;
        break;
      }
    }
  }
  if (found_reg) {
    lpBuffer->Protect = query_page_win_protect(page);
    return sizeof(MEMORY_BASIC_INFORMATION);
  }

  // Fallback for thread stack / PE image queries (BoehmGC calls VirtualQuery on stack addresses!)
  auto* teb = cpu::current_teb();
  if (addr >= teb->StackLimit && addr < teb->StackBase) {
    lpBuffer->BaseAddress = reinterpret_cast<void*>(page);
    lpBuffer->AllocationBase = reinterpret_cast<void*>(teb->StackLimit);
    lpBuffer->AllocationProtect = kPageReadWrite;
    lpBuffer->RegionSize = teb->StackBase - page;
    lpBuffer->State = kMemCommit;
    lpBuffer->Protect = kPageReadWrite;
    lpBuffer->Type = 0x20000;
    return sizeof(MEMORY_BASIC_INFORMATION);
  }
  if (auto* mod = Runtime::instance().find_module_containing_address(addr)) {
    uintptr_t mbase = reinterpret_cast<uintptr_t>(mod->base);
    lpBuffer->BaseAddress = reinterpret_cast<void*>(page);
    lpBuffer->AllocationBase = mod->base;
    lpBuffer->AllocationProtect = kPageExecuteReadWrite;
    lpBuffer->RegionSize = (mbase + mod->mapped_size) - page;
    lpBuffer->State = kMemCommit;
    lpBuffer->Protect = kPageReadWrite;
    lpBuffer->Type = 0x1000000; // MEM_IMAGE
    return sizeof(MEMORY_BASIC_INFORMATION);
  }
  // Fall back to /proc/self/maps for mappings outside our registries (JIT buffers, mmap views, stacks).
  constexpr uintptr_t kMaxUserVa = 0x00007FFFFFFE0000ULL;
  if (page >= kMaxUserVa) {
    cpu::set_last_error(kErrorInvalidParameter);
    return 0;
  }
  ProcMapsHit mhit = query_proc_maps_region(addr, kMaxUserVa);
  if (mhit.found) {
    lpBuffer->BaseAddress = reinterpret_cast<void*>(page);
    lpBuffer->AllocationBase = reinterpret_cast<void*>(mhit.lo);
    lpBuffer->AllocationProtect = mhit.prot;
    lpBuffer->RegionSize = mhit.hi - page;
    lpBuffer->State = kMemCommit;
    lpBuffer->Protect = mhit.prot;
    lpBuffer->Type = mhit.file_backed ? 0x40000u /*MEM_MAPPED*/ : 0x20000u /*MEM_PRIVATE*/;
    return sizeof(MEMORY_BASIC_INFORMATION);
  }
  // Compute real MEM_FREE gap size up to the next allocated region (or max user VA)
  // so 64-bit address-space walkers (addr += mbi.RegionSize) finish in O(regions) instead of O(4KB pages)!
  uintptr_t next_base = mhit.next_lo;
  {
    std::lock_guard<std::mutex> lock(g_vm_mtx);
    for (const auto& [base, reg] : g_vm_regions) {
      if (base > page && base < next_base) next_base = base;
    }
  }
  if (teb && teb->StackLimit > page && teb->StackLimit < next_base) {
    next_base = teb->StackLimit;
  }
  for (auto* mod : Runtime::instance().list_loaded_modules()) {
    uintptr_t mb = reinterpret_cast<uintptr_t>(mod->base);
    if (mb > page && mb < next_base) next_base = mb;
  }
  lpBuffer->BaseAddress = reinterpret_cast<void*>(page);
  lpBuffer->RegionSize = next_base - page;
  lpBuffer->State = 0x10000; // MEM_FREE
  lpBuffer->Protect = kPageNoAccess;
  return sizeof(MEMORY_BASIC_INFORMATION);
}

URN_MS_ABI SIZE_T k32_VirtualQueryEx(HANDLE /*hProcess*/, LPCVOID lpAddress,
                                     MEMORY_BASIC_INFORMATION* lpBuffer, SIZE_T dwLength) {
  return k32_VirtualQuery(lpAddress, lpBuffer, dwLength);
}

URN_MS_ABI BOOL k32_FlushInstructionCache(HANDLE /*hProcess*/, LPCVOID lpBaseAddress, SIZE_T dwSize) {
  if (lpBaseAddress) {
    cpu::backend().flush_code_range(reinterpret_cast<uintptr_t>(lpBaseAddress), dwSize ? dwSize : 4096u);
  }
  return 1;
}

URN_MS_ABI LPVOID k32_GlobalAlloc(DWORD uFlags, SIZE_T dwBytes) {
  return k32_HeapAlloc(k32_GetProcessHeap(), (uFlags & 0x0040) ? kHeapZeroMemory : 0, dwBytes);
}

URN_MS_ABI LPVOID k32_GlobalReAlloc(HANDLE hMem, SIZE_T dwBytes, DWORD uFlags) {
  if (!hMem) return k32_GlobalAlloc(uFlags, dwBytes);
  return k32_HeapReAlloc(k32_GetProcessHeap(), (uFlags & 0x0040) ? kHeapZeroMemory : 0, hMem, dwBytes);
}

URN_MS_ABI HANDLE k32_GlobalFree(HANDLE hMem) {
  k32_HeapFree(k32_GetProcessHeap(), 0, hMem);
  return nullptr;
}

URN_MS_ABI LPVOID k32_LocalAlloc(DWORD uFlags, SIZE_T dwBytes) {
  // Headered like GlobalAlloc so LocalFree can safely reject foreign/virtual pointers.
  return k32_HeapAlloc(k32_GetProcessHeap(), (uFlags & 0x0040) ? kHeapZeroMemory : 0, dwBytes);
}

URN_MS_ABI LPVOID k32_LocalReAlloc(HANDLE hMem, HANDLE dwBytes_h, DWORD uFlags) {
  SIZE_T dwBytes = reinterpret_cast<SIZE_T>(dwBytes_h);
  if (Runtime::instance().is_32bit_process()) {
    if (!hMem) return low32_calloc(1, dwBytes ? dwBytes : 1);
    return low32_realloc(hMem, dwBytes ? dwBytes : 1);
  }
  if (!hMem) return k32_LocalAlloc(uFlags, dwBytes);
  return k32_HeapReAlloc(k32_GetProcessHeap(), (uFlags & 0x0040) ? kHeapZeroMemory : 0, hMem, dwBytes);
}

URN_MS_ABI HANDLE k32_LocalFree(HANDLE hMem) {
  if (!hMem) return nullptr;
  uintptr_t addr = reinterpret_cast<uintptr_t>(hMem);
  if (addr < 0x10000ULL || (addr & (alignof(HeapAllocHeader) - 1)) != 0) return hMem;
  {
    std::lock_guard<std::mutex> lock(g_vm_mtx);
    for (const auto& [base, reg] : g_vm_regions) {
      if (addr >= base && addr < base + reg.size) return hMem;
    }
  }
  if (Runtime::instance().find_module_containing_address(static_cast<uint64_t>(addr))) {
    return hMem;
  }
  // Never dereference hMem - sizeof(HeapAllocHeader) across a page boundary without verifying
  // the preceding page is mapped & readable (e.g. page-aligned mmap/VirtualAlloc pointers!).
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  if ((addr & (page_sz - 1)) < sizeof(HeapAllocHeader)) {
    ProcMapsHit prev = query_proc_maps_region(addr - sizeof(HeapAllocHeader), ~uintptr_t(0));
    if (!prev.found || prev.prot == kPageNoAccess) return hMem;
  }
  auto* hdr = static_cast<HeapAllocHeader*>(hMem) - 1;
  if (hdr->magic == kHeapMagic) {
    k32_HeapFree(k32_GetProcessHeap(), 0, hMem);
    return nullptr;
  }
  URN_WARN("heap", "LocalFree(%p) not a tracked Urn allocation; skipping invalid free", hMem);
  return hMem;
}

URN_MS_ABI LPVOID k32_VirtualAllocEx(HANDLE, LPVOID addr, SIZE_T size, DWORD alloc_type, DWORD protect) {
  return k32_VirtualAlloc(addr, size, alloc_type, protect);
}

URN_MS_ABI BOOL k32_VirtualFreeEx(HANDLE, LPVOID addr, SIZE_T size, DWORD free_type) {
  return k32_VirtualFree(addr, size, free_type);
}

URN_MS_ABI BOOL k32_VirtualProtectEx(HANDLE, LPVOID addr, SIZE_T size, DWORD new_prot, DWORD* old_prot) {
  return k32_VirtualProtect(addr, size, new_prot, old_prot);
}

URN_MS_ABI LPVOID k32_VirtualAllocExNuma(HANDLE, LPVOID addr, HANDLE size_h, DWORD alloc_type,
                                         DWORD protect, DWORD /*nndPreferred*/) {
  SIZE_T size = reinterpret_cast<SIZE_T>(size_h);
  if (Runtime::instance().is_32bit_process()) {
    size_t sz = (size == 0) ? 4096u : ((size + 4095u) & ~4095u);
    int prot = (alloc_type & kMemCommit) ? win_prot_to_posix(protect) : PROT_NONE;
    return alloc_low32_aligned_64k(sz, reinterpret_cast<uintptr_t>(addr), prot);
  }
  return k32_VirtualAlloc(addr, size, alloc_type, protect);
}

URN_MS_ABI BOOL k32_VirtualUnlock(LPVOID, SIZE_T) { return 1; }
URN_MS_ABI BOOL k32_HeapLock(HANDLE)   { return 1; }
URN_MS_ABI BOOL k32_HeapUnlock(HANDLE) { return 1; }

URN_MS_ABI void rtl_ZeroMemory(void* dst, HANDLE len_h) {
  if (dst && len_h) std::memset(dst, 0, reinterpret_cast<size_t>(len_h));
}
URN_MS_ABI void rtl_MoveMemory(void* dst, const void* src, HANDLE len_h) {
  if (dst && src && len_h) std::memmove(dst, src, reinterpret_cast<size_t>(len_h));
}
URN_MS_ABI void rtl_FillMemory(void* dst, HANDLE len_h, BYTE fill) {
  if (dst && len_h) std::memset(dst, fill, reinterpret_cast<size_t>(len_h));
}

} // namespace

void register_k32_mem(Runtime& rt) {
  URN_REG_K32(rt, "GetProcessHeap",     k32_GetProcessHeap);
  URN_REG_K32(rt, "HeapCreate",         k32_HeapCreate);
  URN_REG_K32(rt, "HeapDestroy",        k32_HeapDestroy);
  URN_REG_K32(rt, "HeapAlloc",          k32_HeapAlloc);
  URN_REG_K32(rt, "HeapReAlloc",        k32_HeapReAlloc);
  URN_REG_K32(rt, "HeapFree",           k32_HeapFree);
  URN_REG_K32(rt, "HeapSize",           k32_HeapSize);
  URN_REG_K32(rt, "HeapSetInformation", k32_HeapSetInformation);
  URN_REG_K32_BOTH(rt, "HeapLock",      k32_HeapLock);
  URN_REG_K32_BOTH(rt, "HeapUnlock",    k32_HeapUnlock);
  URN_REG_K32(rt, "VirtualAlloc",       k32_VirtualAlloc);
  URN_REG_K32(rt, "VirtualAllocEx",     k32_VirtualAllocEx);
  URN_REG_K32_BOTH(rt, "VirtualAllocExNuma", k32_VirtualAllocExNuma);
  URN_REG_K32(rt, "VirtualFree",        k32_VirtualFree);
  URN_REG_K32(rt, "VirtualFreeEx",      k32_VirtualFreeEx);
  URN_REG_K32(rt, "VirtualUnlock",      k32_VirtualUnlock);
  URN_REG_K32(rt, "VirtualProtect",     k32_VirtualProtect);
  URN_REG_K32(rt, "VirtualProtectEx",   k32_VirtualProtectEx);
  URN_REG_K32(rt, "VirtualQuery",       k32_VirtualQuery);
  URN_REG_K32(rt, "VirtualQueryEx",     k32_VirtualQueryEx);
  URN_REG_K32(rt, "FlushInstructionCache", k32_FlushInstructionCache);
  URN_REG_K32(rt, "GlobalAlloc",        k32_GlobalAlloc);
  URN_REG_K32(rt, "GlobalReAlloc",      k32_GlobalReAlloc);
  URN_REG_K32(rt, "GlobalFree",         k32_GlobalFree);
  URN_REG_K32(rt, "LocalAlloc",         k32_LocalAlloc);
  URN_REG_K32_BOTH(rt, "LocalReAlloc",       k32_LocalReAlloc);
  URN_REG_K32(rt, "LocalFree",          k32_LocalFree);
  rt.register_api("ntdll.dll", "RtlAllocateHeap",   &k32_HeapAlloc);
  rt.register_api("ntdll.dll", "RtlReAllocateHeap", &k32_HeapReAlloc);
  rt.register_api("ntdll.dll", "RtlFreeHeap",       &k32_HeapFree);
  for (const char* dll : {"kernel32.dll", "ntdll.dll"}) {
    rt.register_api_both<&rtl_ZeroMemory>(dll, "RtlZeroMemory");
    rt.register_api_both<&rtl_MoveMemory>(dll, "RtlMoveMemory");
    rt.register_api_both<&rtl_MoveMemory>(dll, "RtlCopyMemory");
    rt.register_api_both<&rtl_FillMemory>(dll, "RtlFillMemory");
  }
}

} // namespace urn::win32
