#include "runtime/lowmem32.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

namespace {

constexpr uintptr_t kLow32Limit = 0x7E000000ULL;
constexpr uint32_t  kAllocMagic = 0x324D454Du; // '2MEM'
constexpr uint32_t  kLargeFlag  = 0x80000000u;

struct alignas(16) Low32Header {
  uint32_t magic;
  uint32_t size; // payload size; bit 31 = direct mmap allocation
  Low32Header* next_free;
  uint32_t bin_idx;
  uint32_t pad;
};
static_assert(sizeof(Low32Header) == 32);

constexpr size_t kNumBins = 14; // 32, 64, 128, ..., 262144 bytes
constexpr size_t kMinBinShift = 5; // 1 << 5 = 32 bytes
constexpr size_t kMaxBinSize = 1ULL << (kMinBinShift + kNumBins - 1); // 262144 bytes
constexpr size_t kArenaChunkSize = 2 * 1024 * 1024; // 2 MB slab

std::mutex g_low32_mtx;
std::mutex g_scan_mtx;
Low32Header* g_free_bins[kNumBins]{};
uint8_t* g_bump_cur = nullptr;
uint8_t* g_bump_end = nullptr;
uintptr_t g_scan_cursor = 0x20000000ULL;

constexpr uint16_t kTlsBinMax = 64;
constexpr uint16_t kTlsBinFlush = 32;

struct ThreadLow32Cache {
  Low32Header* head[kNumBins]{};
  uint16_t     count[kNumBins]{};

  ~ThreadLow32Cache() {
    std::lock_guard<std::mutex> lock(g_low32_mtx);
    for (size_t i = 0; i < kNumBins; ++i) {
      Low32Header* cur = head[i];
      while (cur) {
        Low32Header* nxt = cur->next_free;
        cur->next_free = g_free_bins[i];
        g_free_bins[i] = cur;
        cur = nxt;
      }
      head[i] = nullptr;
      count[i] = 0;
    }
  }
};

thread_local ThreadLow32Cache t_low32_cache;

size_t align_up(size_t v, size_t a) {
  return (v + a - 1) & ~(a - 1);
}

inline int size_to_bin(size_t sz) {
  if (sz > kMaxBinSize) return -1;
  if (sz <= (1ULL << kMinBinShift)) return 0;
  int bits = 64 - __builtin_clzll(sz - 1);
  return bits - static_cast<int>(kMinBinShift);
}

} // namespace

void* alloc_low32_pages(size_t size, uintptr_t preferred_hint, int prot) {
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t map_sz = align_up(std::max<size_t>(size, page_sz), page_sz);

  // 1. Try exact preferred address if strictly inside < 2GB
  if (preferred_hint >= 0x10000 && preferred_hint + map_sz <= kLow32Limit) {
#ifdef MAP_FIXED_NOREPLACE
    void* p = mmap(reinterpret_cast<void*>(preferred_hint), map_sz, prot,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != MAP_FAILED) return p;
#endif
  }

  // 2. Keep small/medium allocations (<64MB) in the upper low-2GB band (0x60000000..0x7E000000)
  // so 0x04000000..0x60000000 (~1.44 GB) remains contiguous for large game buffers (e.g. >1 GB archives).
  {
    static uintptr_t g_hi_cursor = 0x60000000ULL;
    std::lock_guard<std::mutex> lock(g_scan_mtx);
    if (map_sz < (64ULL << 20)) {
      uintptr_t start = g_hi_cursor;
      for (int pass = 0; pass < 2; ++pass) {
        uintptr_t addr = (pass == 0) ? start : 0x60000000ULL;
        uintptr_t end  = (pass == 0) ? kLow32Limit : start;
        while (addr + map_sz <= end) {
#ifdef MAP_FIXED_NOREPLACE
          void* p = mmap(reinterpret_cast<void*>(addr), map_sz, prot,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
          if (p != MAP_FAILED) {
            g_hi_cursor = align_up(addr + map_sz, 65536);
            return p;
          }
#endif
          addr += 65536;
        }
      }
    }
  }

  // 3. Explicit low-2GB address scan (from 0x04000000 upward)
  {
    std::lock_guard<std::mutex> lock(g_scan_mtx);
    uintptr_t start_addr = (map_sz >= (64ULL << 20)) ? 0x04000000ULL : g_scan_cursor;
    for (int pass = 0; pass < 2; ++pass) {
      uintptr_t addr = (pass == 0) ? start_addr : 0x04000000ULL;
      uintptr_t end  = (pass == 0) ? kLow32Limit : start_addr;
      while (addr + map_sz <= end) {
#ifdef MAP_FIXED_NOREPLACE
        void* p = mmap(reinterpret_cast<void*>(addr), map_sz, prot,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != MAP_FAILED) {
          if (map_sz < (64ULL << 20)) {
            g_scan_cursor = align_up(addr + map_sz, 65536);
          }
          return p;
        }
#endif
        addr += 65536;
      }
    }
  }

  // 4. Last-resort MAP_32BIT
#ifdef MAP_32BIT
  {
    void* p = mmap(nullptr, map_sz, prot,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (p != MAP_FAILED && reinterpret_cast<uintptr_t>(p) + map_sz <= kLow32Limit) {
      return p;
    }
    if (p != MAP_FAILED) munmap(p, map_sz);
  }
#endif
  URN_ERROR("lowmem32", "Failed to allocate %zu bytes below 2GB (errno=%d)!", map_sz, errno);
  return nullptr;
}

void* alloc_low32_aligned_64k(size_t size, uintptr_t preferred_hint, int prot) {
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t want_sz = align_up(std::max<size_t>(size, page_sz), page_sz);
  uintptr_t aligned_hint = preferred_hint & ~uintptr_t(0xFFFF);
  if (aligned_hint >= 0x10000) {
    void* p = alloc_low32_pages(want_sz, aligned_hint, prot);
    if (p && (reinterpret_cast<uintptr_t>(p) & 0xFFFFu) == 0) return p;
    if (p) munmap(p, want_sz);
  }
  size_t over_sz = want_sz + 0x10000;
  auto* raw = static_cast<uint8_t*>(alloc_low32_pages(over_sz, 0, prot));
  if (!raw) return nullptr;
  uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
  uintptr_t aligned  = (raw_addr + 0xFFFFu) & ~uintptr_t(0xFFFF);
  size_t head = aligned - raw_addr;
  size_t tail = over_sz - head - want_sz;
  if (head > 0) munmap(raw, head);
  if (tail > 0) munmap(reinterpret_cast<void*>(aligned + want_sz), tail);
  return reinterpret_cast<void*>(aligned);
}

void* low32_malloc(size_t size) {
  if (size == 0) size = 16;
  int bin = size_to_bin(size);
  if (bin < 0 || size > kMaxBinSize) {
    size_t total = sizeof(Low32Header) + size;
    auto* hdr = static_cast<Low32Header*>(alloc_low32_pages(total, 0, PROT_READ | PROT_WRITE));
    if (!hdr) return nullptr;
    hdr->magic = kAllocMagic;
    hdr->size = static_cast<uint32_t>(size) | kLargeFlag;
    hdr->next_free = nullptr;
    hdr->bin_idx = 0xFFFFFFFFu;
    return hdr + 1;
  }

  // Lock-free per-thread slab cache hot path!
  if (Low32Header* tblk = t_low32_cache.head[bin]) [[likely]] {
    t_low32_cache.head[bin] = tblk->next_free;
    --t_low32_cache.count[bin];
    tblk->next_free = nullptr;
    tblk->size = static_cast<uint32_t>(size);
    return tblk + 1;
  }

  std::lock_guard<std::mutex> lock(g_low32_mtx);
  if (Low32Header* blk = g_free_bins[bin]) {
    g_free_bins[bin] = blk->next_free;
    blk->next_free = nullptr;
    blk->size = static_cast<uint32_t>(size);
    // Refill up to 15 additional blocks into thread-local cache in one lock acquisition
    uint16_t moved = 0;
    while (moved < 15 && g_free_bins[bin] && t_low32_cache.count[bin] < kTlsBinMax) {
      Low32Header* extra = g_free_bins[bin];
      g_free_bins[bin] = extra->next_free;
      extra->next_free = t_low32_cache.head[bin];
      t_low32_cache.head[bin] = extra;
      ++t_low32_cache.count[bin];
      ++moved;
    }
    return blk + 1;
  }

  size_t slot_sz = sizeof(Low32Header) + (1ULL << (kMinBinShift + bin));
  if (!g_bump_cur || static_cast<size_t>(g_bump_end - g_bump_cur) < slot_sz) {
    // Release lock around mmap
    size_t chunk_sz = std::max(kArenaChunkSize, align_up(slot_sz * 4, 65536));
    uint8_t* raw = static_cast<uint8_t*>(alloc_low32_pages(chunk_sz, 0, PROT_READ | PROT_WRITE));
    if (!raw) return nullptr;
    g_bump_cur = raw;
    g_bump_end = raw + chunk_sz;
  }

  auto* hdr = reinterpret_cast<Low32Header*>(g_bump_cur);
  g_bump_cur += slot_sz;
  hdr->magic = kAllocMagic;
  hdr->size = static_cast<uint32_t>(size);
  hdr->next_free = nullptr;
  hdr->bin_idx = static_cast<uint32_t>(bin);
  return hdr + 1;
}

void* low32_calloc(size_t count, size_t elem_size) {
  size_t total = count * elem_size;
  void* p = low32_malloc(total);
  if (p && total > 0) std::memset(p, 0, total);
  return p;
}

void low32_free(void* ptr) {
  if (!ptr || !is_low32_ptr(ptr)) return;
  auto* hdr = static_cast<Low32Header*>(ptr) - 1;
  if (hdr->magic != kAllocMagic) return;
  if (hdr->size & kLargeFlag) {
    size_t sz = (hdr->size & ~kLargeFlag) + sizeof(Low32Header);
    const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    hdr->magic = 0;
    munmap(hdr, align_up(sz, page_sz));
    return;
  }
  uint32_t bin = hdr->bin_idx;
  if (bin >= kNumBins) return;
  // Lock-free per-thread free cache hot path!
  if (t_low32_cache.count[bin] < kTlsBinMax) [[likely]] {
    hdr->next_free = t_low32_cache.head[bin];
    t_low32_cache.head[bin] = hdr;
    ++t_low32_cache.count[bin];
    return;
  }
  // Flush half of the thread-local bin back to global free list in one lock acquisition
  std::lock_guard<std::mutex> lock(g_low32_mtx);
  hdr->next_free = g_free_bins[bin];
  g_free_bins[bin] = hdr;
  for (uint16_t i = 0; i < kTlsBinFlush && t_low32_cache.head[bin]; ++i) {
    Low32Header* move = t_low32_cache.head[bin];
    t_low32_cache.head[bin] = move->next_free;
    --t_low32_cache.count[bin];
    move->next_free = g_free_bins[bin];
    g_free_bins[bin] = move;
  }
}

size_t low32_msize(void* ptr) {
  if (!ptr || !is_low32_ptr(ptr)) return 0;
  auto* hdr = static_cast<Low32Header*>(ptr) - 1;
  if (hdr->magic != kAllocMagic) return 0;
  return hdr->size & ~kLargeFlag;
}

void* low32_realloc(void* ptr, size_t new_size) {
  if (!ptr) return low32_malloc(new_size);
  if (new_size == 0) { low32_free(ptr); return nullptr; }
  size_t old_sz = low32_msize(ptr);
  if (old_sz == 0) return low32_malloc(new_size);
  auto* hdr = static_cast<Low32Header*>(ptr) - 1;
  if (!(hdr->size & kLargeFlag) && hdr->bin_idx < kNumBins) {
    size_t cap = 1ULL << (kMinBinShift + hdr->bin_idx);
    if (new_size <= cap) {
      hdr->size = static_cast<uint32_t>(new_size);
      return ptr;
    }
  }
  void* np = low32_malloc(new_size);
  if (!np) return nullptr;
  std::memcpy(np, ptr, std::min(old_sz, new_size));
  low32_free(ptr);
  return np;
}

bool is_low32_ptr(const void* ptr) {
  uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
  return a >= 0x10000ULL && a < 0xFFFF0000ULL;
}

} // namespace urn::win32
