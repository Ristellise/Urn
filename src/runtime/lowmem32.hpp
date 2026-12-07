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
void*  low32_realloc(void* ptr, size_t new_size);
void   low32_free(void* ptr);
size_t low32_msize(void* ptr);
bool   is_low32_ptr(const void* ptr);

} // namespace urn::win32
