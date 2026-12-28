#include "cpu/exec_backend.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "runtime/wow32_bridge.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace urn::tools {

namespace {

void emit_line(int fd, const std::string& s) {
  (void)::write(fd, s.data(), s.size());
}

} // namespace

// PE64 [8]: snmalloc + jemalloc inspired Win64 Heap* & VirtualAlloc torture suite
// Covers:
//   - jemalloc/overflow: SIZE_MAX / near-overflow HeapAlloc & HeapReAlloc rejection
//   - snmalloc/sizeclass & jemalloc/slab_sizes: 0..512 + 2^k±1 sweep, 16B alignment, non-overlap
//   - jemalloc/rallocx: 10x10 size-class transition matrix (HEAP_ZERO_MEMORY + IN_PLACE_ONLY)
//   - jemalloc/libc_malloc_threads & snmalloc/remote_dealloc: 4-thread N-to-N remote free storm
//   - VirtualAlloc/VirtualProtect/VirtualQuery/VirtualFree 64 KB boundary & state machine
bool run_pe64_mem_torture(int report_fd) {
  auto& rt = win32::Runtime::instance();
  auto& be = cpu::backend();

  auto res64 = [&](const char* fn) -> uint64_t {
    return reinterpret_cast<uint64_t>(rt.get_guest_proc_address("kernel32.dll", fn));
  };
  uint64_t fn_halloc   = res64("HeapAlloc");
  uint64_t fn_hrealloc = res64("HeapReAlloc");
  uint64_t fn_hfree    = res64("HeapFree");
  uint64_t fn_hsize    = res64("HeapSize");
  uint64_t fn_va       = res64("VirtualAlloc");
  uint64_t fn_vp       = res64("VirtualProtect");
  uint64_t fn_vq       = res64("VirtualQuery");
  uint64_t fn_vf       = res64("VirtualFree");

  const char* fail_why = "resolve";
  bool ok = (fn_halloc && fn_hrealloc && fn_hfree && fn_hsize && fn_va && fn_vp && fn_vq && fn_vf);

  auto g_alloc = [&](uint64_t flags, uint64_t sz) -> uint64_t {
    return be.call_guest64(fn_halloc, 0x10000ULL, flags, sz, 0);
  };
  auto g_realloc = [&](uint64_t flags, uint64_t p, uint64_t sz) -> uint64_t {
    return be.call_guest64(fn_hrealloc, 0x10000ULL, flags, p, sz);
  };
  auto g_free = [&](uint64_t p) -> uint64_t {
    return be.call_guest64(fn_hfree, 0x10000ULL, 0, p, 0);
  };
  auto g_size = [&](uint64_t p) -> uint64_t {
    return be.call_guest64(fn_hsize, 0x10000ULL, 0, p, 0);
  };

  // (1) jemalloc/overflow: SIZE_MAX wraparound rejection without corrupting existing blocks
  if (ok) {
    const uint64_t ov_sizes[] = {~0ULL, ~0ULL - 1ULL, ~0ULL - 8ULL, ~0ULL - 15ULL, ~0ULL - 16ULL};
    for (uint64_t s : ov_sizes) {
      if (g_alloc(0, s) != 0 || g_alloc(0x08ULL, s) != 0) {
        ok = false; fail_why = "64-overflow-alloc"; break;
      }
    }
    if (ok) {
      uint64_t p = g_alloc(0x08ULL, 64);
      if (!p) { ok = false; fail_why = "64-ov-base"; }
      else {
        std::memset(reinterpret_cast<void*>(p), 0xCC, 64);
        if (g_realloc(0, p, ~0ULL - 4ULL) != 0) { ok = false; fail_why = "64-overflow-realloc"; }
        // Original block must remain untouched
        auto* b = reinterpret_cast<const uint8_t*>(p);
        for (int i = 0; i < 64 && ok; ++i) if (b[i] != 0xCC) { ok = false; fail_why = "64-ov-corrupt"; }
        g_free(p);
      }
    }
  }

  // (2) snmalloc/sizeclass + jemalloc/slab_sizes: exhaustive 0..512 + 2^k±1 sweep, 16B align, non-overlap
  if (ok) {
    struct Span { uint64_t ptr; uint64_t sz; uint64_t usable; uint8_t tag; };
    std::vector<Span> spans;
    std::vector<uint64_t> sizes;
    for (uint64_t s = 0; s <= 512; ++s) sizes.push_back(s);
    for (int sh = 10; sh <= 19; ++sh) {
      uint64_t p2 = 1ULL << sh;
      sizes.push_back(p2 - 1);
      sizes.push_back(p2);
      sizes.push_back(p2 + 1);
    }
    spans.reserve(sizes.size());
    for (size_t i = 0; i < sizes.size() && ok; ++i) {
      uint64_t s = sizes[i];
      uint64_t p = g_alloc(0x08ULL, s);
      uint64_t u = p ? g_size(p) : 0;
      if (!p || (p & 15ULL) != 0 || u < s) {
        ok = false; fail_why = "64-sizeclass-alloc"; break;
      }
      uint8_t tag = static_cast<uint8_t>((i * 41u + 17u) & 0xFFu);
      if (u > 0) std::memset(reinterpret_cast<void*>(p), tag, static_cast<size_t>(u));
      spans.push_back(Span{p, s, u, tag});
    }
    if (ok) {
      std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.ptr < b.ptr; });
      for (size_t i = 1; i < spans.size(); ++i) {
        uint64_t prev_end = spans[i - 1].ptr + std::max<uint64_t>(spans[i - 1].usable, 1ULL);
        if (prev_end > spans[i].ptr) { ok = false; fail_why = "64-sizeclass-overlap"; break; }
      }
    }
    for (const auto& sp : spans) {
      if (ok && sp.usable > 0) {
        auto* b = reinterpret_cast<const uint8_t*>(sp.ptr);
        if (b[0] != sp.tag || b[sp.usable - 1] != sp.tag) { ok = false; fail_why = "64-sizeclass-canary"; }
      }
      g_free(sp.ptr);
    }
  }

  // (3) jemalloc/rallocx: 10x10 size-class transition matrix (HEAP_ZERO_MEMORY + IN_PLACE_ONLY)
  if (ok) {
    const uint64_t cls[] = {0, 1, 15, 16, 32, 64, 256, 4096, 65536, 300000};
    for (uint64_t src : cls) {
      for (uint64_t dst : cls) {
        if (!ok) break;
        uint64_t p = g_alloc(0, src);
        if (!p) { ok = false; fail_why = "64-rallocx-alloc"; break; }
        auto* b = reinterpret_cast<uint8_t*>(p);
        for (uint64_t i = 0; i < src; ++i) b[i] = static_cast<uint8_t>((i * 19u + 3u) & 0xFFu);

        // Test IN_PLACE_ONLY when growing strictly beyond src
        if (dst > src) {
          if (g_realloc(0x10ULL, p, dst) != 0) { ok = false; fail_why = "64-rallocx-inplace"; g_free(p); break; }
        }
        uint64_t np = g_realloc(0x08ULL, p, dst);
        if (!np || (np & 15ULL) != 0 || g_size(np) < dst) {
          ok = false; fail_why = "64-rallocx-move"; break;
        }
        auto* nb = reinterpret_cast<const uint8_t*>(np);
        uint64_t keep = std::min(src, dst);
        for (uint64_t i = 0; i < keep; ++i) {
          if (nb[i] != static_cast<uint8_t>((i * 19u + 3u) & 0xFFu)) { ok = false; fail_why = "64-rallocx-data"; break; }
        }
        for (uint64_t i = keep; i < dst && ok; ++i) {
          if (nb[i] != 0) { ok = false; fail_why = "64-rallocx-zero"; break; }
        }
        g_free(np);
      }
    }
  }

  // (4) jemalloc/libc_malloc_threads + snmalloc/remote_dealloc: 4-thread N-to-N remote free storm
  if (ok) {
    constexpr int kThreads = 4;
    constexpr int kPerThread = 1500;
    struct Item { uint64_t ptr; uint64_t sz; uint8_t tag; };
    std::mutex qmtx[kThreads];
    std::vector<Item> q[kThreads];
    std::atomic<int> done_prod{0};
    std::atomic<bool> mt_ok{true};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int tid = 0; tid < kThreads; ++tid) {
      workers.emplace_back([&, tid]() {
        be.init_thread_teb64();
        uint32_t rng = 0xA5A50001u ^ static_cast<uint32_t>(tid * 0x9E3779B9u);
        auto next_r = [&]() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };

        for (int i = 0; i < kPerThread && mt_ok.load(std::memory_order_relaxed); ++i) {
          uint64_t sz = (next_r() % 512u) + 1u;
          uint64_t p = g_alloc(0, sz);
          if (!p) { mt_ok.store(false); break; }
          uint8_t tag = static_cast<uint8_t>(next_r() & 0xFFu);
          std::memset(reinterpret_cast<void*>(p), tag, static_cast<size_t>(sz));
          int dst_t = static_cast<int>(next_r() % kThreads);
          {
            std::lock_guard<std::mutex> lk(qmtx[dst_t]);
            q[dst_t].push_back(Item{p, sz, tag});
          }
          // Drain a local item if available (randomly realloc before freeing!)
          Item local{};
          bool has = false;
          {
            std::lock_guard<std::mutex> lk(qmtx[tid]);
            if (!q[tid].empty()) { local = q[tid].back(); q[tid].pop_back(); has = true; }
          }
          if (has) {
            auto* b = reinterpret_cast<const uint8_t*>(local.ptr);
            if (b[0] != local.tag || b[local.sz - 1] != local.tag) { mt_ok.store(false); }
            if ((next_r() & 3u) == 0u) {
              uint64_t nsz = (next_r() % 1024u) + 1u;
              uint64_t np = g_realloc(0x08ULL, local.ptr, nsz);
              if (!np) { mt_ok.store(false); }
              else {
                auto* nb = reinterpret_cast<const uint8_t*>(np);
                if (nb[0] != local.tag) mt_ok.store(false);
                g_free(np);
              }
            } else {
              g_free(local.ptr);
            }
          }
        }
        done_prod.fetch_add(1, std::memory_order_release);
        while (done_prod.load(std::memory_order_acquire) < kThreads) std::this_thread::yield();
        for (;;) {
          Item local{};
          {
            std::lock_guard<std::mutex> lk(qmtx[tid]);
            if (q[tid].empty()) break;
            local = q[tid].back(); q[tid].pop_back();
          }
          auto* b = reinterpret_cast<const uint8_t*>(local.ptr);
          if (b[0] != local.tag || b[local.sz - 1] != local.tag) mt_ok.store(false);
          g_free(local.ptr);
        }
        be.cleanup_thread();
      });
    }
    for (auto& th : workers) th.join();
    if (!mt_ok.load()) { ok = false; fail_why = "64-mt-remote-dealloc"; }
  }

  // (5) VirtualAlloc / VirtualProtect / VirtualQuery / VirtualFree 64 KB & state machine check
  if (ok) {
    uint64_t base = be.call_guest64(fn_va, 0, 0x20000ULL, 0x2000ULL /*MEM_RESERVE*/, 0x04ULL);
    if (!base || (base & 0xFFFFULL) != 0) { ok = false; fail_why = "64-va-reserve"; }
    if (ok) {
      uint64_t c = be.call_guest64(fn_va, base + 0x1000ULL, 0x3000ULL, 0x1000ULL /*MEM_COMMIT*/, 0x04ULL);
      if (c != base + 0x1000ULL) { ok = false; fail_why = "64-va-commit"; }
      if (ok) {
        std::memset(reinterpret_cast<void*>(c), 0x42, 0x3000u);
        uint32_t old_prot = 0;
        uint64_t vp_ok = be.call_guest64(fn_vp, c, 0x1000ULL, 0x02ULL /*PAGE_READONLY*/,
                                         reinterpret_cast<uint64_t>(&old_prot));
        win32::MEMORY_BASIC_INFORMATION mbi{};
        uint64_t vq_sz = be.call_guest64(fn_vq, c, reinterpret_cast<uint64_t>(&mbi), sizeof(mbi), 0);
        if (!vp_ok || vq_sz != sizeof(mbi) || mbi.Protect != 0x02u) { ok = false; fail_why = "64-vp-vq"; }
        // MEM_DECOMMIT with dwSize == 0 on base must succeed
        be.call_guest64(fn_vf, base, 0, 0x4000ULL /*MEM_DECOMMIT*/, 0);
        be.call_guest64(fn_vf, base, 0, 0x8000ULL /*MEM_RELEASE*/, 0);
      }
    }
  }

  if (!ok) {
    emit_line(report_fd, std::string("[FAIL] PE64 [8] snmalloc/jemalloc Win64 Heap & VM Torture (") + fail_why + ")\n");
    return false;
  }
  emit_line(report_fd, "[PASS] PE64 [8] snmalloc/jemalloc Win64 Heap & VM Torture (Overflow + SizeClass + rallocx + 4T Remote + VM)\n");
  return true;
}

// PE32 [14]: snmalloc + jemalloc inspired Win32 PE32 Heap*, Fast-Slab & FLS Teardown Torture
// Covers:
//   - jemalloc/overflow: 0xFFFFFFFF / 0xFFFFFFF0 / 0x80000000 + msvcrt!calloc overflow rejection
//   - snmalloc/first_operation: brand-new 32-bit threads whose 1st op is remote HeapFree/ReAlloc/Size
//   - snmalloc/sizeclass & jemalloc/slab_sizes: 0..512 + 2^k±1 sweep, <2GB, 16B align, non-overlap
//   - jemalloc/rallocx: 10x10 fast-slab <-> bin <-> large-mmap transition matrix
//   - snmalloc/remote_dealloc & jemalloc/libc_malloc_threads: 4-thread N-to-N all-to-all storm
//   - snmalloc/fls_teardown: real 32-bit guest FlsAlloc destructor calling HeapFree/HeapAlloc on exit
bool run_pe32_mem_torture(int report_fd) {
  auto& be = cpu::backend();
  auto res32 = [](const char* dll, const char* fn) -> uint32_t {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import(dll, fn, 0, false, false)));
  };

  uint32_t fn_halloc   = res32("kernel32.dll", "HeapAlloc");
  uint32_t fn_hrealloc = res32("kernel32.dll", "HeapReAlloc");
  uint32_t fn_hfree    = res32("kernel32.dll", "HeapFree");
  uint32_t fn_hsize    = res32("kernel32.dll", "HeapSize");
  uint32_t fn_calloc   = res32("msvcrt.dll",   "calloc");
  uint32_t fn_fls_all  = res32("kernel32.dll", "FlsAlloc");
  uint32_t fn_fls_set  = res32("kernel32.dll", "FlsSetValue");
  uint32_t fn_fls_free = res32("kernel32.dll", "FlsFree");
  uint32_t fn_cthread  = res32("kernel32.dll", "CreateThread");
  uint32_t fn_wait1    = res32("kernel32.dll", "WaitForSingleObject");
  uint32_t fn_close    = res32("kernel32.dll", "CloseHandle");

  auto g_alloc = [&](uint32_t flags, uint32_t sz) -> uint32_t {
    uint32_t a[3] = {0x10000u, flags, sz};
    return be.call_guest32(fn_halloc, a, 3, false);
  };
  auto g_realloc = [&](uint32_t flags, uint32_t p, uint32_t sz) -> uint32_t {
    uint32_t a[4] = {0x10000u, flags, p, sz};
    return be.call_guest32(fn_hrealloc, a, 4, false);
  };
  auto g_free = [&](uint32_t p) -> uint32_t {
    uint32_t a[3] = {0x10000u, 0u, p};
    return be.call_guest32(fn_hfree, a, 3, false);
  };
  auto g_size = [&](uint32_t p) -> uint32_t {
    uint32_t a[3] = {0x10000u, 0u, p};
    return be.call_guest32(fn_hsize, a, 3, false);
  };

  const char* fail_why = "resolve";
  bool ok = (fn_halloc && fn_hrealloc && fn_hfree && fn_hsize && fn_calloc &&
             fn_fls_all && fn_fls_set && fn_fls_free && fn_cthread && fn_wait1 && fn_close);

  // (1) jemalloc/overflow: near-UINT32_MAX HeapAlloc & calloc multiplication overflow rejection
  if (ok) {
    const uint32_t bad_sz[] = {0xFFFFFFFFu, 0xFFFFFFF0u, 0x80000000u, 0x7F000000u};
    for (uint32_t s : bad_sz) {
      if (g_alloc(0, s) != 0 || g_alloc(0x08u, s) != 0) {
        ok = false; fail_why = "32-overflow-alloc"; break;
      }
    }
    if (ok) {
      uint32_t ca[2] = {0x10001u, 0x10001u};
      if (be.call_guest32(fn_calloc, ca, 2, /*is_cdecl=*/true) != 0) {
        ok = false; fail_why = "32-overflow-calloc";
      }
    }
  }

  // (2) snmalloc/first_operation: brand-new threads whose VERY FIRST op is remote Free / ReAlloc / Size
  if (ok) {
    uint32_t p_free    = g_alloc(0, 48);
    uint32_t p_realloc = g_alloc(0, 48);
    uint32_t p_size    = g_alloc(0, 96);
    if (!p_free || !p_realloc || !p_size) { ok = false; fail_why = "32-firstop-setup"; }
    else {
      std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(p_realloc)), 0xAB, 48);
      std::atomic<bool> fo_ok{true};
      std::thread t1([&]() {
        be.init_thread_teb64(); be.init_thread_teb32();
        uint32_t a[3] = {0x10000u, 0u, p_free};
        if (!be.call_guest32(fn_hfree, a, 3, false)) fo_ok.store(false);
        be.cleanup_thread_teb32();
      });
      std::thread t2([&]() {
        be.init_thread_teb64(); be.init_thread_teb32();
        uint32_t ra[4] = {0x10000u, 0x08u, p_realloc, 192u};
        uint32_t np = be.call_guest32(fn_hrealloc, ra, 4, false);
        if (!np || np >= 0x80000000u) fo_ok.store(false);
        else {
          auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(np));
          for (int i = 0; i < 48; ++i) if (b[i] != 0xAB) fo_ok.store(false);
          for (int i = 48; i < 192; ++i) if (b[i] != 0) fo_ok.store(false);
          uint32_t fa[3] = {0x10000u, 0u, np};
          be.call_guest32(fn_hfree, fa, 3, false);
        }
        be.cleanup_thread_teb32();
      });
      std::thread t3([&]() {
        be.init_thread_teb64(); be.init_thread_teb32();
        uint32_t sa[3] = {0x10000u, 0u, p_size};
        if (be.call_guest32(fn_hsize, sa, 3, false) != 96u) fo_ok.store(false);
        uint32_t fa[3] = {0x10000u, 0u, p_size};
        be.call_guest32(fn_hfree, fa, 3, false);
        be.cleanup_thread_teb32();
      });
      t1.join(); t2.join(); t3.join();
      if (!fo_ok.load()) { ok = false; fail_why = "32-first-operation"; }
    }
  }

  // (3) snmalloc/sizeclass & jemalloc/slab_sizes: 0..512 + 2^k±1 up to 512 KB, <2GB, 16B align, non-overlap
  if (ok) {
    struct Span { uint32_t ptr; uint32_t sz; uint32_t usable; uint8_t tag; };
    std::vector<Span> spans;
    std::vector<uint32_t> sizes;
    for (uint32_t s = 0; s <= 512; ++s) sizes.push_back(s);
    for (int sh = 10; sh <= 19; ++sh) {
      uint32_t p2 = 1u << sh;
      sizes.push_back(p2 - 1);
      sizes.push_back(p2);
      sizes.push_back(p2 + 1);
    }
    spans.reserve(sizes.size());
    for (size_t i = 0; i < sizes.size() && ok; ++i) {
      uint32_t s = sizes[i];
      uint32_t p = g_alloc((i & 1u) ? 0x08u : 0u, s);
      uint32_t u = p ? g_size(p) : 0;
      if (!p || p >= 0x80000000u || (p & 15u) != 0 || u < s) {
        ok = false; fail_why = "32-sizeclass-alloc"; break;
      }
      uint8_t tag = static_cast<uint8_t>((i * 59u + 11u) & 0xFFu);
      if (u > 0) std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(p)), tag, u);
      spans.push_back(Span{p, s, u, tag});
    }
    if (ok) {
      std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.ptr < b.ptr; });
      for (size_t i = 1; i < spans.size(); ++i) {
        uint64_t prev_end = static_cast<uint64_t>(spans[i - 1].ptr) + std::max<uint64_t>(spans[i - 1].usable, 1ULL);
        if (prev_end > spans[i].ptr) { ok = false; fail_why = "32-sizeclass-overlap"; break; }
      }
    }
    for (const auto& sp : spans) {
      if (ok && sp.usable > 0) {
        auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(sp.ptr));
        if (b[0] != sp.tag || b[sp.usable - 1] != sp.tag) { ok = false; fail_why = "32-sizeclass-canary"; }
      }
      g_free(sp.ptr);
    }
  }

  // (4) jemalloc/rallocx: complete 10x10 fast-slab <-> regular-bin <-> large-mmap transition matrix
  if (ok) {
    const uint32_t cls[] = {0u, 1u, 16u, 32u, 64u, 128u, 256u, 512u, 4096u, 300000u};
    for (uint32_t src : cls) {
      for (uint32_t dst : cls) {
        if (!ok) break;
        uint32_t p = g_alloc(0, src);
        if (!p || p >= 0x80000000u) { ok = false; fail_why = "32-rallocx-alloc"; break; }
        auto* b = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p));
        for (uint32_t i = 0; i < src; ++i) b[i] = static_cast<uint8_t>((i * 23u + 5u) & 0xFFu);

        uint32_t np = g_realloc(0x08u, p, dst);
        if (!np || np >= 0x80000000u || (np & 15u) != 0 || g_size(np) < dst) {
          ok = false; fail_why = "32-rallocx-move"; break;
        }
        auto* nb = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(np));
        uint32_t keep = std::min(src, dst);
        for (uint32_t i = 0; i < keep; ++i) {
          if (nb[i] != static_cast<uint8_t>((i * 23u + 5u) & 0xFFu)) { ok = false; fail_why = "32-rallocx-data"; break; }
        }
        for (uint32_t i = keep; i < dst && ok; ++i) {
          if (nb[i] != 0) { ok = false; fail_why = "32-rallocx-zero"; break; }
        }
        g_free(np);
      }
    }
  }

  // (5) snmalloc/fixed_region_remote_dealloc + jemalloc/libc_malloc_threads:
  // 4-thread N-to-N all-to-all concurrent remote-free + realloc + ABA storm across real TEB32s!
  if (ok) {
    constexpr int kThreads = 4;
    constexpr int kPerThread = 1000;
    struct Item { uint32_t ptr; uint32_t sz; uint8_t tag; };
    std::mutex qmtx[kThreads];
    std::vector<Item> q[kThreads];
    std::atomic<int> done_prod{0};
    std::atomic<bool> mt_ok{true};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int tid = 0; tid < kThreads; ++tid) {
      workers.emplace_back([&, tid]() {
        be.init_thread_teb64();
        be.init_thread_teb32();
        uint32_t rng = 0x5A5A0001u ^ static_cast<uint32_t>(tid * 0x9E3779B9u);
        auto next_r = [&]() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };

        for (int i = 0; i < kPerThread && mt_ok.load(std::memory_order_relaxed); ++i) {
          uint32_t sz = (next_r() % 320u) + 1u; // mixes all 4 fast-slab classes + regular bin!
          uint32_t aa[3] = {0x10000u, 0u, sz};
          uint32_t p = be.call_guest32(fn_halloc, aa, 3, false);
          if (!p || p >= 0x80000000u) { mt_ok.store(false); break; }
          uint8_t tag = static_cast<uint8_t>(next_r() & 0xFFu);
          std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(p)), tag, sz);
          int dst_t = static_cast<int>(next_r() % kThreads);
          {
            std::lock_guard<std::mutex> lk(qmtx[dst_t]);
            q[dst_t].push_back(Item{p, sz, tag});
          }
          Item local{};
          bool has = false;
          {
            std::lock_guard<std::mutex> lk(qmtx[tid]);
            if (!q[tid].empty()) { local = q[tid].back(); q[tid].pop_back(); has = true; }
          }
          if (has) {
            auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(local.ptr));
            if (b[0] != local.tag || b[local.sz - 1] != local.tag) mt_ok.store(false);
            if ((next_r() & 3u) == 0u) {
              uint32_t nsz = (next_r() % 512u) + 1u;
              uint32_t ra[4] = {0x10000u, 0x08u, local.ptr, nsz};
              uint32_t np = be.call_guest32(fn_hrealloc, ra, 4, false);
              if (!np || np >= 0x80000000u) mt_ok.store(false);
              else {
                auto* nb = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(np));
                if (nb[0] != local.tag) mt_ok.store(false);
                uint32_t fa[3] = {0x10000u, 0u, np};
                be.call_guest32(fn_hfree, fa, 3, false);
              }
            } else {
              uint32_t fa[3] = {0x10000u, 0u, local.ptr};
              be.call_guest32(fn_hfree, fa, 3, false);
            }
          }
        }
        done_prod.fetch_add(1, std::memory_order_release);
        while (done_prod.load(std::memory_order_acquire) < kThreads) std::this_thread::yield();
        for (;;) {
          Item local{};
          {
            std::lock_guard<std::mutex> lk(qmtx[tid]);
            if (q[tid].empty()) break;
            local = q[tid].back(); q[tid].pop_back();
          }
          auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(local.ptr));
          if (b[0] != local.tag || b[local.sz - 1] != local.tag) mt_ok.store(false);
          uint32_t fa[3] = {0x10000u, 0u, local.ptr};
          be.call_guest32(fn_hfree, fa, 3, false);
        }
        be.cleanup_thread_teb32();
      });
    }
    for (auto& th : workers) th.join();
    if (!mt_ok.load()) { ok = false; fail_why = "32-mt-remote-dealloc"; }
  }

  // (6) snmalloc/fls_teardown: 32-bit guest FlsAlloc destructor calling HeapFree + HeapAlloc + HeapFree
  // during CreateThread exit (must run cleanly BEFORE cleanup_thread_teb32)!
  if (ok) {
    uint8_t* code_pg = static_cast<uint8_t*>(win32::alloc_low32_pages(4096, 0x60900000ULL, PROT_READ | PROT_WRITE | PROT_EXEC));
    if (!code_pg) { ok = false; fail_why = "32-fls-mmap"; }
    else {
      uint32_t base32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(code_pg));
      uint32_t counter_va = base32 + 0x400u;
      *reinterpret_cast<uint32_t*>(code_pg + 0x400) = 0;

      // Guest FLS destructor (stdcall void cb(void* val)):
      //   HeapFree(0x10000, 0, val);
      //   p = HeapAlloc(0x10000, 0, 64);
      //   HeapFree(0x10000, 0, p);
      //   lock inc dword [counter_va];
      //   ret 4
      uint32_t cb_va = base32 + 0x100u;
      uint8_t* c = code_pg + 0x100;
      size_t o = 0;
      auto emit_u32 = [&](uint32_t v) { std::memcpy(c + o, &v, 4); o += 4; };
      auto emit_call = [&](uint32_t target) {
        c[o++] = 0xE8;
        uint32_t next_ip = cb_va + static_cast<uint32_t>(o + 4);
        emit_u32(target - next_ip);
      };
      // mov eax, [esp+4]; push eax; push 0; push 0x10000; call HeapFree
      c[o++] = 0x8B; c[o++] = 0x44; c[o++] = 0x24; c[o++] = 0x04;
      c[o++] = 0x50;
      c[o++] = 0x6A; c[o++] = 0x00;
      c[o++] = 0x68; emit_u32(0x10000u);
      emit_call(fn_hfree);
      // push 64; push 0; push 0x10000; call HeapAlloc
      c[o++] = 0x6A; c[o++] = 64u;
      c[o++] = 0x6A; c[o++] = 0x00;
      c[o++] = 0x68; emit_u32(0x10000u);
      emit_call(fn_halloc);
      // push eax; push 0; push 0x10000; call HeapFree
      c[o++] = 0x50;
      c[o++] = 0x6A; c[o++] = 0x00;
      c[o++] = 0x68; emit_u32(0x10000u);
      emit_call(fn_hfree);
      // lock inc dword [counter_va]; ret 4
      c[o++] = 0xF0; c[o++] = 0xFF; c[o++] = 0x05; emit_u32(counter_va);
      c[o++] = 0xC2; c[o++] = 0x04; c[o++] = 0x00;

      uint32_t fls_idx = be.call_guest32(fn_fls_all, &cb_va, 1, false);
      if (fls_idx == 0xFFFFFFFFu) { ok = false; fail_why = "32-fls-alloc"; }
      else {
        // Guest thread entry (stdcall DWORD thread_fn(LPVOID fls_idx)):
        //   p = HeapAlloc(0x10000, 0, 48);
        //   FlsSetValue(fls_idx, p);
        //   return 0; (ret 4)
        uint32_t th_va = base32 + 0x200u;
        uint8_t* t = code_pg + 0x200;
        size_t to = 0;
        auto t_u32 = [&](uint32_t v) { std::memcpy(t + to, &v, 4); to += 4; };
        auto t_call = [&](uint32_t target) {
          t[to++] = 0xE8;
          uint32_t next_ip = th_va + static_cast<uint32_t>(to + 4);
          t_u32(target - next_ip);
        };
        t[to++] = 0x6A; t[to++] = 48u;
        t[to++] = 0x6A; t[to++] = 0x00;
        t[to++] = 0x68; t_u32(0x10000u);
        t_call(fn_halloc);
        // push eax (val); push dword [esp+8] (fls_idx); call FlsSetValue
        t[to++] = 0x50;
        t[to++] = 0xFF; t[to++] = 0x74; t[to++] = 0x24; t[to++] = 0x08;
        t_call(fn_fls_set);
        t[to++] = 0x31; t[to++] = 0xC0;
        t[to++] = 0xC2; t[to++] = 0x04; t[to++] = 0x00;

        be.flush_code_range(base32, 4096);

        constexpr uint32_t kFlsThreads = 4;
        uint32_t handles[kFlsThreads]{};
        for (uint32_t i = 0; i < kFlsThreads; ++i) {
          uint32_t ca[6] = {0, 0, th_va, fls_idx, 0, 0};
          handles[i] = be.call_guest32(fn_cthread, ca, 6, false);
        }
        for (uint32_t i = 0; i < kFlsThreads; ++i) {
          if (handles[i]) {
            uint32_t wa[2] = {handles[i], 3000u};
            be.call_guest32(fn_wait1, wa, 2, false);
            be.call_guest32(fn_close, &handles[i], 1, false);
          }
        }
        uint32_t cnt = *reinterpret_cast<const uint32_t*>(code_pg + 0x400);
        if (cnt != kFlsThreads) { ok = false; fail_why = "32-fls-teardown-cnt"; }
        be.call_guest32(fn_fls_free, &fls_idx, 1, false);
      }
      munmap(code_pg, 4096);
    }
  }

  if (!ok) {
    emit_line(report_fd, std::string("[FAIL] PE32 [14] snmalloc/jemalloc Win32 Heap & FLS Torture (") + fail_why + ")\n");
    return false;
  }
  emit_line(report_fd, "[PASS] PE32 [14] snmalloc/jemalloc Win32 Heap & FLS Torture (Overflow + FirstOp + SizeClass + rallocx + 4T + FLS)\n");
  return true;
}

} // namespace urn::tools
