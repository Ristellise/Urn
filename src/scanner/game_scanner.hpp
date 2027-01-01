#pragma once

#include "pe/pe_image.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace urn::scanner {

enum class EngineKind {
  Unknown = 0,
  UnityIL2CPP,
  UnityMono,
  Kirikiri,     // XP3 archive / TVP
  Artemis,      // .pfs archive
  CatSystem2,   // .int archive
  GenericWinPE, // Other Windows VN / indie exe
};

const char* engine_kind_name(EngineKind kind);

struct GameProfile {
  std::filesystem::path root_dir;
  std::filesystem::path main_exe;
  std::filesystem::path data_dir; // e.g., <Game>_Data for Unity

  EngineKind engine = EngineKind::Unknown;
  pe::Arch arch = pe::Arch::Unknown;

  std::string company_name;
  std::string product_name;
  std::string save_id;        // Collision-free save folder name (<slug>-<8hex>)
  std::string engine_version; // e.g. "2022.3.62f3"
  std::string build_guid;

  std::vector<std::filesystem::path> native_modules; // exe + engine dlls + native plugins

  // Aggregated external OS DLL -> unique symbol names across all native modules in the game
  std::map<std::string, std::set<std::string>> external_os_imports;
};

// Scans a game folder (JoiPlay-style) to identify the main executable, engine, title,
// save-path company/product metadata, and full transitive OS import surface.
std::optional<GameProfile> scan_game_folder(const std::filesystem::path& folder,
                                            std::string* err_out = nullptr);

} // namespace urn::scanner
