#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace urn::pe {

enum class Arch : uint8_t {
  Unknown = 0,
  X86     = 1, // PE32  (0x014c)
  X86_64  = 2, // PE32+ (0x8664)
  ARM64   = 3, // PE32+ (0xaa64)
};

struct SectionInfo {
  std::string name;
  uint32_t virtual_address = 0;
  uint32_t virtual_size = 0;
  uint32_t raw_offset = 0;
  uint32_t raw_size = 0;
  uint32_t characteristics = 0;
};

struct ImportSymbol {
  std::string name;       // empty if imported by ordinal only
  uint16_t ordinal = 0;
  bool by_ordinal = false;
  uint32_t iat_rva = 0;
};

struct ImportModule {
  std::string dll_name;          // original case
  std::string dll_name_lower;    // normalized lowercase
  std::vector<ImportSymbol> symbols;
};

struct ExportSymbol {
  std::string name;
  uint16_t ordinal = 0;
  uint32_t rva = 0;
  std::string forwarder; // non-empty if forwarded export
};

struct IconPayload {
  uint32_t width = 0;
  uint32_t height = 0;
  uint16_t bit_count = 0;
  bool is_png = false;
  std::vector<uint8_t> bytes; // PNG file bytes or raw DIB bytes
};

struct PeMetadata {
  std::filesystem::path path;
  Arch arch = Arch::Unknown;
  bool is_dll = false;
  bool is_64bit = false;
  uint64_t image_base = 0;
  uint32_t size_of_image = 0;
  uint32_t entry_point_rva = 0;
  uint16_t subsystem = 0;
  bool has_tls = false;
  bool has_exceptions = false; // .pdata unwind table
  bool is_clr_managed = false; // .NET / Mono CIL assembly

  std::vector<SectionInfo> sections;
  std::vector<ImportModule> imports;
  std::vector<ImportModule> delay_imports;
  std::vector<ExportSymbol> exports;
};

// Parses a PE32 or PE32+ image from disk without mapping it for execution.
std::optional<PeMetadata> parse_metadata(const std::filesystem::path& file_path,
                                         std::string* err_out = nullptr);

// Extracts the best (highest resolution / bit-depth) icon from PE .rsrc RT_GROUP_ICON / RT_ICON.
// If the best RT_ICON entry is a DIB rather than embedded PNG, wraps it into a valid .ico file.
std::optional<IconPayload> extract_best_icon(const std::filesystem::path& file_path);

} // namespace urn::pe
