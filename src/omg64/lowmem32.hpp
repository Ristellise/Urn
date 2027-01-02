#pragma once

#include <cstddef>
#include <cstdint>

namespace urn::win32 {

// Allocates virtual memory pages strictly below 2 GB (< 0x7FFF0000) so all pointers
// fit safely in 32-bit guest address space (used for PE32 images, stacks, TEB32, VirtualAlloc).
void* alloc_low32_pages(size_t size, uintptr_t preferred_hint, int prot);

// Allocates virtual memory strictly below 2 GB aligned to Windows 64 KB (0x10000) allocation granularity.
void* alloc_low32_aligned_64k(size_t size, uintptr_t preferred_hint, int prot);

// Thread-safe low-4GB general-purpose heap allocator for 32-bit PE32 guests
// (HeapAlloc / LocalAlloc / GlobalAlloc / CoTaskMemAlloc / strings / COM proxies).
void*  low32_malloc(size_t size);
void*  low32_calloc(size_t count, size_t elem_size);
void*  low32_realloc(void* ptr, size_t new_size, bool keep_zero_nonnull = false, bool in_place_only = false);
void   low32_free(void* ptr);
size_t low32_msize(void* ptr);
bool   is_low32_ptr(const void* ptr);

// Contiguous <2 GB small-block slab arena (32, 64, 128, 256 bytes) backing lock-free
// per-TEB32 guest x86-32 HeapAlloc/HeapFree fast-path freelists.
bool   low32_fast_slab_range(uint32_t* out_base, uint32_t* out_size);
bool   low32_is_fast_slab_ptr(const void* ptr);
void*  low32_fast_slab_alloc(size_t bytes, uint32_t teb_heads[4], uint32_t teb_counts[4]);
void   low32_fast_slab_free(void* ptr, uint32_t teb_heads[4], uint32_t teb_counts[4]);
void   low32_fast_slab_drain_thread(uint32_t teb_heads[4], uint32_t teb_counts[4]);

} // namespace urn::win32
