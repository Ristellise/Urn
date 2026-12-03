#pragma once

#include "pe/pe_image.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::pe {

struct RuntimeFunction {
  uint32_t begin_rva = 0;
  uint32_t end_rva = 0;
  uint32_t unwind_info_rva = 0;
};

struct TlsDirectoryInfo {
  bool present = false;
  uint64_t raw_data_start_va = 0;
  uint64_t raw_data_end_va = 0;
  uint64_t index_va = 0;       // uint32_t* written by loader with module's TLS slot index
  uint64_t callbacks_va = 0;   // null-terminated PIMAGE_TLS_CALLBACK*
  uint32_t zero_fill_size = 0;
  uint32_t slot_index = 0;
};

struct LoadedModule {
  std::string name;        // e.g. "UnityPlayer.dll"
  std::string name_lower;  // e.g. "unityplayer.dll"
  std::string win_path;    // e.g. "C:\Game\UnityPlayer.dll"
  std::filesystem::path host_path;

  bool is_synthetic = false; // true for shimmed OS DLLs (kernel32.dll, user32.dll, etc.)
  bool is_dll = true;
  bool is_64bit = true;
  bool dll_main_called = false;
  bool disable_thread_calls = false;

  uint8_t* base = nullptr;   // Mapped virtual base (= HMODULE!)
  size_t   mapped_size = 0;
  uint64_t preferred_base = 0;
  uint32_t entry_rva = 0;

  TlsDirectoryInfo tls;
  std::vector<RuntimeFunction> pdata; // sorted by begin_rva

  std::unordered_map<std::string, void*> exports_by_name;
  std::unordered_map<uint16_t, void*>    exports_by_ordinal;

  PeMetadata meta;

  ~LoadedModule();
};

using ImportResolverFn = std::function<void*(const std::string& caller_mod,
                                             const std::string& dll_lower,
                                             const std::string& func_name,
                                             uint16_t ordinal,
                                             bool by_ordinal)>;

// Maps a 64-bit PE image into virtual memory (`mmap`), copies headers & sections,
// applies IMAGE_REL_BASED_DIR64 base relocations, parses .tls and .pdata,
// and populates export tables (without resolving imports yet, to allow cyclic/DAG loading).
std::unique_ptr<LoadedModule> map_pe64_image(const std::filesystem::path& host_path,
                                             const std::string& win_path,
                                             std::string* err_out = nullptr);

// Resolves IAT imports of an already-mapped PE64 image using `resolver`, then applies
// final section page permissions (RX for code, RO for rdata, RW for data).
bool bind_and_protect_pe64(LoadedModule& mod,
                           const ImportResolverFn& resolver,
                           std::string* err_out = nullptr);

} // namespace urn::pe
