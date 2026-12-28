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
static_assert(offsetof(Low32Header, size) == 4);
static_assert(offsetof(Low32Header, bin_idx) == 16);

// Contiguous 32 MB <2 GB fast-slab arena for guest x86-32 per-TEB32 HeapAlloc/HeapFree (<=256B)
constexpr size_t   kFastSlabClasses = 4; // 32, 64, 128, 256 bytes
constexpr uint32_t kFastSlabArenaSize = 32u * 1024u * 1024u;
constexpr uint32_t kFastSlabRefillCount = 32u;
constexpr uint32_t kFastSlabMaxPerThread = 64u;
constexpr uint32_t kFastSlabDrainBatch = 32u;

std::mutex g_fast_slab_mtx;
uint8_t*   g_fast_slab_base = nullptr;
uint8_t*   g_fast_slab_bump = nullptr;
uint8_t*   g_fast_slab_end  = nullptr;
uint32_t   g_fast_slab_free[kFastSlabClasses]{}; // intrusive singly-linked list of 32-bit user ptrs

inline uint32_t fast_slab_class_for(size_t bytes) {
  if (bytes <= 32)  return 0;
  if (bytes <= 64)  return 1;
  if (bytes <= 128) return 2;
  return 3;
}

void ensure_fast_slab_locked() {
  if (g_fast_slab_base) return;
  auto* p = static_cast<uint8_t*>(
      alloc_low32_aligned_64k(kFastSlabArenaSize, 0x58000000ULL, PROT_READ | PROT_WRITE));
  if (!p) return;
  g_fast_slab_base = p;
  g_fast_slab_bump = p;
  g_fast_slab_end  = p + kFastSlabArenaSize;
}

inline bool is_fast_slab_addr(const void* ptr) {
  if (!g_fast_slab_base || !ptr) return false;
  uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
  uintptr_t b = reinterpret_cast<uintptr_t>(g_fast_slab_base);
  return a >= b && (a - b) < kFastSlabArenaSize;
}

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
  if (size > 0x70000000ULL) return nullptr;
  if (size == 0) size = 16;
  int bin = size_to_bin(size);
  if (bin < 0 || size > kMaxBinSize) {
    size_t total = sizeof(Low32Header) + size;
    const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    size_t map_sz = align_up(total, page_sz);
    auto* hdr = static_cast<Low32Header*>(alloc_low32_pages(map_sz, 0, PROT_READ | PROT_WRITE));
    if (!hdr) return nullptr;
    hdr->magic = kAllocMagic;
    hdr->size = static_cast<uint32_t>(size) | kLargeFlag;
    hdr->next_free = nullptr;
    hdr->bin_idx = 0xFFFFFFFFu;
    hdr->pad = static_cast<uint32_t>(map_sz);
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
  if (count != 0 && elem_size > (0x70000000ULL / count)) return nullptr;
  size_t total = count * elem_size;
  void* p = low32_malloc(total);
  if (p && total > 0) std::memset(p, 0, total);
  return p;
}

void low32_free(void* ptr) {
  if (!ptr || !is_low32_ptr(ptr)) return;
  if (is_fast_slab_addr(ptr)) {
    auto* hdr = static_cast<Low32Header*>(ptr) - 1;
    if (hdr->magic != kAllocMagic || hdr->bin_idx >= kFastSlabClasses) return;
    uint32_t cls = hdr->bin_idx;
    uint32_t va = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr));
    std::lock_guard<std::mutex> lk(g_fast_slab_mtx);
    *reinterpret_cast<uint32_t*>(ptr) = g_fast_slab_free[cls];
    g_fast_slab_free[cls] = va;
    return;
  }
  auto* hdr = static_cast<Low32Header*>(ptr) - 1;
  if (hdr->magic != kAllocMagic) return;
  if (hdr->size & kLargeFlag) {
    const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    size_t map_sz = hdr->pad
        ? static_cast<size_t>(hdr->pad)
        : align_up((hdr->size & ~kLargeFlag) + sizeof(Low32Header), page_sz);
    hdr->magic = 0;
    munmap(hdr, map_sz);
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

void* low32_realloc(void* ptr, size_t new_size, bool keep_zero_nonnull, bool in_place_only) {
  if (!ptr) return in_place_only ? nullptr : low32_malloc(new_size);
  if (new_size == 0 && !keep_zero_nonnull) { low32_free(ptr); return nullptr; }
  size_t old_sz = low32_msize(ptr);
  auto* hdr = static_cast<Low32Header*>(ptr) - 1;
  if (hdr->magic != kAllocMagic) return in_place_only ? nullptr : low32_malloc(new_size);
  if (is_fast_slab_addr(ptr)) {
    if (hdr->bin_idx < kFastSlabClasses) {
      size_t cap = 32ULL << hdr->bin_idx;
      if (new_size <= cap) {
        hdr->size = static_cast<uint32_t>(new_size);
        return ptr;
      }
    }
    if (in_place_only) return nullptr;
    void* np = low32_malloc(new_size);
    if (!np) return nullptr;
    if (old_sz > 0 && new_size > 0) std::memcpy(np, ptr, std::min(old_sz, new_size));
    low32_free(ptr);
    return np;
  }
  if (!(hdr->size & kLargeFlag) && hdr->bin_idx < kNumBins) {
    size_t cap = 1ULL << (kMinBinShift + hdr->bin_idx);
    if (new_size <= cap) {
      hdr->size = static_cast<uint32_t>(new_size);
      return ptr;
    }
  } else if (hdr->size & kLargeFlag) {
    size_t cap = (hdr->pad > sizeof(Low32Header)) ? (static_cast<size_t>(hdr->pad) - sizeof(Low32Header)) : old_sz;
    if (new_size <= cap) {
      hdr->size = static_cast<uint32_t>(new_size) | kLargeFlag;
      return ptr;
    }
  }
  if (in_place_only) return nullptr;
  void* np = low32_malloc(new_size);
  if (!np) return nullptr;
  if (new_size == 0) (static_cast<Low32Header*>(np) - 1)->size = 0;
  if (old_sz > 0 && new_size > 0) std::memcpy(np, ptr, std::min(old_sz, new_size));
  low32_free(ptr);
  return np;
}

bool is_low32_ptr(const void* ptr) {
  uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
  return a >= 0x10000ULL && a < 0xFFFF0000ULL;
}

bool low32_fast_slab_range(uint32_t* out_base, uint32_t* out_size) {
  std::lock_guard<std::mutex> lk(g_fast_slab_mtx);
  ensure_fast_slab_locked();
  if (!g_fast_slab_base) return false;
  if (out_base) *out_base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_fast_slab_base));
  if (out_size) *out_size = kFastSlabArenaSize;
  return true;
}

bool low32_is_fast_slab_ptr(const void* ptr) {
  return is_fast_slab_addr(ptr);
}

void* low32_fast_slab_alloc(size_t bytes, uint32_t teb_heads[4], uint32_t teb_counts[4]) {
  if (bytes > 256) return nullptr;
  const uint32_t cls = fast_slab_class_for(bytes);
  const uint32_t usable = 32u << cls;
  const size_t stride = sizeof(Low32Header) + usable;

  // Fast pop if thread-local list already has a block (e.g. HEAP_ZERO_MEMORY slow path!)
  if (teb_heads && teb_heads[cls]) {
    uint32_t va = teb_heads[cls];
    auto* p = reinterpret_cast<void*>(static_cast<uintptr_t>(va));
    teb_heads[cls] = *reinterpret_cast<uint32_t*>(p);
    if (teb_counts && teb_counts[cls] > 0) --teb_counts[cls];
    (static_cast<Low32Header*>(p) - 1)->size = static_cast<uint32_t>(bytes);
    return p;
  }

  std::lock_guard<std::mutex> lk(g_fast_slab_mtx);
  ensure_fast_slab_locked();
  if (!g_fast_slab_base) return nullptr;

  auto pop_or_carve = [&]() -> uint32_t {
    if (g_fast_slab_free[cls]) {
      uint32_t va = g_fast_slab_free[cls];
      g_fast_slab_free[cls] = *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(va));
      return va;
    }
    if (static_cast<size_t>(g_fast_slab_end - g_fast_slab_bump) < stride) return 0;
    auto* hdr = reinterpret_cast<Low32Header*>(g_fast_slab_bump);
    g_fast_slab_bump += stride;
    hdr->magic = kAllocMagic;
    hdr->size = usable;
    hdr->next_free = nullptr;
    hdr->bin_idx = cls;
    hdr->pad = 0;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hdr + 1));
  };

  uint32_t first = pop_or_carve();
  if (!first) return nullptr;
  auto* first_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(first));
  (static_cast<Low32Header*>(first_ptr) - 1)->size = static_cast<uint32_t>(bytes);

  if (teb_heads && teb_counts) {
    for (uint32_t i = 1; i < kFastSlabRefillCount && teb_counts[cls] < kFastSlabMaxPerThread; ++i) {
      uint32_t extra = pop_or_carve();
      if (!extra) break;
      *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(extra)) = teb_heads[cls];
      teb_heads[cls] = extra;
      ++teb_counts[cls];
    }
  }
  return first_ptr;
}

void low32_fast_slab_free(void* ptr, uint32_t teb_heads[4], uint32_t teb_counts[4]) {
  if (!ptr || !is_fast_slab_addr(ptr)) return;
  auto* hdr = static_cast<Low32Header*>(ptr) - 1;
  if (hdr->magic != kAllocMagic || hdr->bin_idx >= kFastSlabClasses) return;
  const uint32_t cls = hdr->bin_idx;
  const uint32_t va = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr));

  std::lock_guard<std::mutex> lk(g_fast_slab_mtx);
  *reinterpret_cast<uint32_t*>(ptr) = g_fast_slab_free[cls];
  g_fast_slab_free[cls] = va;
  // Drain half of the overflowing thread-local freelist in the same lock acquisition
  if (teb_heads && teb_counts && teb_counts[cls] >= kFastSlabMaxPerThread) {
    for (uint32_t i = 0; i < kFastSlabDrainBatch && teb_heads[cls]; ++i) {
      uint32_t cur = teb_heads[cls];
      auto* p = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(cur));
      teb_heads[cls] = *p;
      --teb_counts[cls];
      *p = g_fast_slab_free[cls];
      g_fast_slab_free[cls] = cur;
    }
  }
}

void low32_fast_slab_drain_thread(uint32_t teb_heads[4], uint32_t teb_counts[4]) {
  if (!teb_heads || !teb_counts) return;
  std::lock_guard<std::mutex> lk(g_fast_slab_mtx);
  for (uint32_t cls = 0; cls < kFastSlabClasses; ++cls) {
    while (teb_heads[cls]) {
      uint32_t cur = teb_heads[cls];
      auto* p = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(cur));
      teb_heads[cls] = *p;
      *p = g_fast_slab_free[cls];
      g_fast_slab_free[cls] = cur;
    }
    teb_counts[cls] = 0;
  }
}

} // namespace urn::win32
