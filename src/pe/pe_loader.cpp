#include "pe/pe_loader.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <span>
#include <sys/mman.h>
#include <unistd.h>

namespace urn::pe {

namespace {

size_t page_align_up(size_t v, size_t page_sz) {
  return (v + page_sz - 1) & ~(page_sz - 1);
}

size_t page_align_down(size_t v, size_t page_sz) {
  return v & ~(page_sz - 1);
}

template <typename T>
bool read_mem(const uint8_t* base, size_t limit, size_t off, T& out) {
  if (off > limit || limit - off < sizeof(T)) return false;
  std::memcpy(&out, base + off, sizeof(T));
  return true;
}

} // namespace

LoadedModule::~LoadedModule() {
  if (base && mapped_size > 0 && !is_synthetic) {
    munmap(base, mapped_size);
    base = nullptr;
    mapped_size = 0;
  }
}

std::unique_ptr<LoadedModule> map_pe64_image(const std::filesystem::path& host_path,
                                             const std::string& win_path,
                                             std::string* err_out) {
  auto meta_opt = parse_metadata(host_path, err_out);
  if (!meta_opt) return nullptr;
  if (meta_opt->arch != Arch::X86_64 && meta_opt->arch != Arch::X86) {
    if (err_out) *err_out = "only x86_64 PE32+ and x86 PE32 images are supported";
    return nullptr;
  }
  const bool is_64 = meta_opt->is_64bit;

  std::ifstream f(host_path, std::ios::binary | std::ios::ate);
  if (!f) {
    if (err_out) *err_out = "failed to open PE file for mapping";
    return nullptr;
  }
  size_t file_sz = static_cast<size_t>(f.tellg());
  std::vector<uint8_t> raw(file_sz);
  f.seekg(0, std::ios::beg);
  if (!f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(file_sz))) {
    if (err_out) *err_out = "failed to read PE file bytes";
    return nullptr;
  }

  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t map_sz = page_align_up(meta_opt->size_of_image, page_sz);

  void* mem = nullptr;
  if (!is_64 && (!win32::Runtime::instance().main_module() || win32::Runtime::instance().is_32bit_process())) {
    // 32-bit PE32 native process MUST be mapped strictly below 2 GB (< 0x7E000000)
    mem = win32::alloc_low32_pages(map_sz, static_cast<uintptr_t>(meta_opt->image_base),
                                   PROT_READ | PROT_WRITE);
    if (!mem) {
      if (err_out) *err_out = "low32 mmap failed for PE32 image";
      return nullptr;
    }
  } else {
    void* hint = reinterpret_cast<void*>(meta_opt->image_base);
#ifdef MAP_FIXED_NOREPLACE
    mem = mmap(hint, map_sz, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem == MAP_FAILED) mem = nullptr;
#endif
    if (!mem) {
      // Windows guarantees every PE HMODULE image base is 64 KB (0x10000) aligned
      // (CoreCLR PEDecoder rejects non-64KB-aligned bases with COR_E_BADIMAGEFORMAT!).
      constexpr size_t kAlign64K = 0x10000;
      void* raw = mmap(nullptr, map_sz + kAlign64K, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (raw == MAP_FAILED) {
        if (err_out) *err_out = "mmap failed for PE image";
        return nullptr;
      }
      uintptr_t raw_a = reinterpret_cast<uintptr_t>(raw);
      uintptr_t aligned = (raw_a + kAlign64K - 1) & ~(kAlign64K - 1);
      if (aligned > raw_a) ::munmap(raw, aligned - raw_a);
      uintptr_t tail = aligned + map_sz;
      uintptr_t raw_end = raw_a + map_sz + kAlign64K;
      if (raw_end > tail) ::munmap(reinterpret_cast<void*>(tail), raw_end - tail);
      mem = reinterpret_cast<void*>(aligned);
    }
  }

  auto mod = std::make_unique<LoadedModule>();
  mod->meta = std::move(*meta_opt);
  mod->host_path = host_path;
  mod->win_path = win_path;
  mod->name = host_path.filename().string();
  mod->name_lower = utf::ascii_lower(mod->name);
  mod->is_dll = mod->meta.is_dll;
  mod->is_64bit = is_64;
  mod->base = static_cast<uint8_t*>(mem);
  mod->mapped_size = map_sz;
  mod->preferred_base = mod->meta.image_base;
  mod->entry_rva = mod->meta.entry_point_rva;

  // 1. Copy PE headers
  uint32_t pe_off = 0;
  std::memcpy(&pe_off, raw.data() + 0x3C, 4);
  uint32_t size_of_headers = 0;
  std::memcpy(&size_of_headers, raw.data() + pe_off + 24 + 60, 4);
  size_t hdr_copy = std::min({static_cast<size_t>(size_of_headers), file_sz, map_sz});
  std::memcpy(mod->base, raw.data(), hdr_copy);

  // 2. Copy all sections to their VirtualAddress
  for (const auto& sec : mod->meta.sections) {
    if (sec.raw_size == 0) continue;
    if (sec.virtual_address >= map_sz) continue;
    if (sec.raw_offset >= file_sz) continue;
    size_t copy_len = std::min({static_cast<size_t>(sec.raw_size),
                                file_sz - sec.raw_offset,
                                map_sz - sec.virtual_address});
    std::memcpy(mod->base + sec.virtual_address, raw.data() + sec.raw_offset, copy_len);
  }

  // Read Data Directories from mapped optional header (PE32+ offset 112, PE32 offset 96)
  size_t dd_off = pe_off + 24 + (is_64 ? 112u : 96u);
  uint32_t num_dd = 0;
  read_mem(mod->base, map_sz, dd_off - 4, num_dd);
  auto get_dd = [&](uint32_t idx) -> std::pair<uint32_t, uint32_t> {
    if (idx >= num_dd) return {0, 0};
    uint32_t rva = 0, sz = 0;
    read_mem(mod->base, map_sz, dd_off + idx * 8, rva);
    read_mem(mod->base, map_sz, dd_off + idx * 8 + 4, sz);
    return {rva, sz};
  };

  // 3. Apply Base Relocations (Directory 5) if mapped base != preferred ImageBase
  int64_t delta = reinterpret_cast<int64_t>(mod->base) - static_cast<int64_t>(mod->preferred_base);
  if (delta != 0) {
    auto [reloc_rva, reloc_sz] = get_dd(5);
    if (reloc_rva != 0 && reloc_sz != 0 && reloc_rva + reloc_sz <= map_sz) {
      size_t pos = reloc_rva;
      size_t end = reloc_rva + reloc_sz;
      while (pos + 8 <= end) {
        uint32_t page_rva = 0, block_sz = 0;
        read_mem(mod->base, map_sz, pos, page_rva);
        read_mem(mod->base, map_sz, pos + 4, block_sz);
        if (block_sz < 8 || pos + block_sz > end) break;
        uint32_t count = (block_sz - 8) / 2;
        for (uint32_t i = 0; i < count; ++i) {
          uint16_t entry = 0;
          read_mem(mod->base, map_sz, pos + 8 + i * 2, entry);
          uint16_t type = entry >> 12;
          uint16_t off  = entry & 0x0FFF;
          size_t target_rva = static_cast<size_t>(page_rva) + off;
          if (type == 0) {
            // IMAGE_REL_BASED_ABSOLUTE (padding)
          } else if (type == 10 && target_rva + 8 <= map_sz) {
            // IMAGE_REL_BASED_DIR64
            uint64_t val = 0;
            std::memcpy(&val, mod->base + target_rva, 8);
            val = static_cast<uint64_t>(static_cast<int64_t>(val) + delta);
            std::memcpy(mod->base + target_rva, &val, 8);
          } else if (type == 3 && target_rva + 4 <= map_sz) {
            // IMAGE_REL_BASED_HIGHLOW
            uint32_t val = 0;
            std::memcpy(&val, mod->base + target_rva, 4);
            val = static_cast<uint32_t>(static_cast<int32_t>(val) + static_cast<int32_t>(delta));
            std::memcpy(mod->base + target_rva, &val, 4);
          }
        }
        pos += block_sz;
      }
    } else {
      URN_WARN("pe", "Module %s relocated by 0x%llx without .reloc directory!",
               mod->name.c_str(), static_cast<long long>(delta));
    }
    // Update OptionalHeader.ImageBase in memory so guest code inspecting its own PE header sees real base
    if (is_64) {
      uint64_t actual_base = reinterpret_cast<uint64_t>(mod->base);
      std::memcpy(mod->base + pe_off + 24 + 24, &actual_base, 8);
    } else {
      uint32_t actual_base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mod->base));
      std::memcpy(mod->base + pe_off + 24 + 28, &actual_base, 4);
    }
  }

  // 4. Parse Static TLS Directory (Directory 9) — VAs inside IMAGE_TLS_DIRECTORY are already relocated
  auto [tls_rva, tls_sz] = get_dd(9);
  if (is_64 && tls_rva != 0 && tls_sz >= 40 && tls_rva + 40 <= map_sz) {
    mod->tls.present = true;
    read_mem(mod->base, map_sz, tls_rva + 0,  mod->tls.raw_data_start_va);
    read_mem(mod->base, map_sz, tls_rva + 8,  mod->tls.raw_data_end_va);
    read_mem(mod->base, map_sz, tls_rva + 16, mod->tls.index_va);
    read_mem(mod->base, map_sz, tls_rva + 24, mod->tls.callbacks_va);
    read_mem(mod->base, map_sz, tls_rva + 32, mod->tls.zero_fill_size);
  } else if (!is_64 && tls_rva != 0 && tls_sz >= 24 && tls_rva + 24 <= map_sz) {
    mod->tls.present = true;
    uint32_t s = 0, e = 0, idx = 0, cb = 0;
    read_mem(mod->base, map_sz, tls_rva + 0,  s);
    read_mem(mod->base, map_sz, tls_rva + 4,  e);
    read_mem(mod->base, map_sz, tls_rva + 8,  idx);
    read_mem(mod->base, map_sz, tls_rva + 12, cb);
    read_mem(mod->base, map_sz, tls_rva + 16, mod->tls.zero_fill_size);
    mod->tls.raw_data_start_va = s;
    mod->tls.raw_data_end_va   = e;
    mod->tls.index_va          = idx;
    mod->tls.callbacks_va      = cb;
  }

  // 5. Parse Exception / Unwind Table .pdata (Directory 3)
  auto [exc_rva, exc_sz] = get_dd(3);
  if (exc_rva != 0 && exc_sz >= 12 && exc_rva + exc_sz <= map_sz) {
    size_t count = exc_sz / 12;
    mod->pdata.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      RuntimeFunction rf;
      read_mem(mod->base, map_sz, exc_rva + i * 12 + 0, rf.begin_rva);
      read_mem(mod->base, map_sz, exc_rva + i * 12 + 4, rf.end_rva);
      read_mem(mod->base, map_sz, exc_rva + i * 12 + 8, rf.unwind_info_rva);
      if (rf.begin_rva != 0 || rf.end_rva != 0) {
        mod->pdata.push_back(rf);
      }
    }
  }

  // 6. Populate mapped Export pointers
  for (const auto& exp : mod->meta.exports) {
    if (!exp.forwarder.empty()) {
      // Handled dynamically by ModuleManager when queried
      continue;
    }
    void* addr = mod->base + exp.rva;
    mod->exports_by_ordinal[exp.ordinal] = addr;
    if (!exp.name.empty()) {
      mod->exports_by_name[exp.name] = addr;
    }
  }

  URN_INFO("pe", "Mapped %-28s @ %p .. %p (%.2f MB, reloc_delta=%+lld, tls=%d, pdata=%zu)",
           mod->name.c_str(),
           static_cast<void*>(mod->base),
           static_cast<void*>(mod->base + mod->mapped_size),
           static_cast<double>(mod->mapped_size) / (1024.0 * 1024.0),
           static_cast<long long>(delta),
           mod->tls.present ? 1 : 0,
           mod->pdata.size());

  return mod;
}

bool bind_and_protect_pe64(LoadedModule& mod,
                           const ImportResolverFn& resolver,
                           std::string* err_out) {
  // 1. Patch every IAT slot (8 bytes for PE32+, 4 bytes for PE32)
  const size_t ptr_sz = mod.is_64bit ? 8u : 4u;
  for (const auto& imp_mod : mod.meta.imports) {
    for (const auto& sym : imp_mod.symbols) {
      if (sym.iat_rva + ptr_sz > mod.mapped_size) {
        if (err_out) *err_out = "IAT RVA out of bounds in " + mod.name;
        return false;
      }
      void* target = resolver(mod.name, imp_mod.dll_name_lower, sym.name, sym.ordinal, sym.by_ordinal);
      if (!target) {
        if (err_out) *err_out = "unresolved import " + imp_mod.dll_name + "!" + sym.name;
        return false;
      }
      if (mod.is_64bit) {
        std::memcpy(mod.base + sym.iat_rva, &target, 8);
      } else {
        uint32_t t32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(target));
        std::memcpy(mod.base + sym.iat_rva, &t32, 4);
      }
    }
  }

  // 2. Apply section memory protections (PROT_READ / PROT_WRITE / PROT_EXEC)
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  // Because adjacent sections can theoretically share page boundaries on rare packers,
  // accumulate page flags across all sections first!
  size_t num_pages = mod.mapped_size / page_sz;
  std::vector<int> page_prot(num_pages, PROT_READ);

  for (const auto& sec : mod.meta.sections) {
    uint32_t span = std::max(sec.virtual_size, sec.raw_size);
    if (span == 0 || sec.virtual_address >= mod.mapped_size) continue;
    int prot = 0;
    if (sec.characteristics & 0x40000000u) prot |= PROT_READ;
    if (sec.characteristics & 0x80000000u) prot |= PROT_WRITE;
    if (sec.characteristics & (0x20000000u /*SCN_MEM_EXECUTE*/ | 0x00000020u /*SCN_CNT_CODE*/)) {
      prot |= PROT_EXEC | PROT_READ;
    }
    if (prot == 0) prot = PROT_READ;
    // On 32-bit Windows x86 (DEP OptIn), legacy/packed PE32 DLLs frequently execute code
    // from sections that omit IMAGE_SCN_MEM_EXECUTE (e.g. RW or R sections).
    if (!mod.is_64bit) prot |= PROT_EXEC | PROT_READ;

    size_t first_p = page_align_down(sec.virtual_address, page_sz) / page_sz;
    size_t end_va = std::min<size_t>(mod.mapped_size,
                                     page_align_up(static_cast<size_t>(sec.virtual_address) + span, page_sz));
    size_t last_p = end_va / page_sz;
    for (size_t p = first_p; p < last_p && p < num_pages; ++p) {
      page_prot[p] |= prot;
    }
  }

  size_t run_start = 0;
  while (run_start < num_pages) {
    int p = page_prot[run_start];
    size_t run_end = run_start + 1;
    while (run_end < num_pages && page_prot[run_end] == p) {
      ++run_end;
    }
    mprotect(mod.base + run_start * page_sz, (run_end - run_start) * page_sz, p);
    run_start = run_end;
  }

  return true;
}

} // namespace urn::pe
