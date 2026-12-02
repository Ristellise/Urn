#pragma once

#include <filesystem>
#include <string_view>

namespace urn::vfs {

// Copies a host TrueType (.ttf) font to `dst_path` and patches its SFNT `name` table
// (NameID 1 = Font Family, NameID 4 = Full Name, NameID 6 = PostScript Name, NameID 16 = Typographic Family)
// so Unity/FreeType recognizes it as `alias_family` (e.g. "Arial", "Segoe UI", "Meiryo").
// Also updates the SFNT `name` table checksum so strict TrueType parsers accept it cleanly.
bool write_aliased_ttf(const std::filesystem::path& src_ttf,
                       const std::filesystem::path& dst_ttf,
                       std::string_view alias_family);

} // namespace urn::vfs
