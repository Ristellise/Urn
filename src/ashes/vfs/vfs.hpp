#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace urn::vfs {

struct VirtualFilesystem {
  std::filesystem::path game_root;
  std::filesystem::path save_root;
  std::filesystem::path temp_root;
  std::string company_name;
  std::string product_name;

  void init(const std::filesystem::path& game_dir,
            const std::filesystem::path& save_dir,
            std::string company,
            std::string product);

  // Translates a Windows guest path (UTF-8, e.g. "C:\Game\Data\app.info",
  // "Game_Data/boot.config", "\\?\C:\Users\urn\AppData\LocalLow\...")
  // into a host Linux/Android filesystem path, performing case-insensitive
  // component matching when `must_exist` is false or true.
  std::filesystem::path to_host_path(std::string_view win_path, bool create_parents = false) const;

  // Returns all host directories backing a virtual directory in priority order
  // (e.g. both COW `_game_overlay` and read-only `game_root` for `C:\Game\...`).
  std::vector<std::filesystem::path> to_host_dirs(std::string_view win_dir) const;

  // Translates a host path back into a canonical Windows path ("C:\Game\...").
  std::string to_win_path(const std::filesystem::path& host_path) const;

  // Fast RAM-cached GetFileAttributes lookup for C:\Game\... (avoids Android FUSE stat storms).
  // Returns: 1 = regular file, 2 = directory, 0 = definitely absent, -1 = not handled (use OS stat).
  int fast_stat_game_path(std::string_view win_path) const;
  void invalidate_overlay_cache() const;

  std::string current_win_dir() const { return current_dir_; }
  bool set_current_win_dir(std::string_view win_path);

private:
  std::string current_dir_ = "C:\\Game";

  static std::filesystem::path resolve_case_insensitive(const std::filesystem::path& base,
                                                        const std::vector<std::string>& parts);
};

} // namespace urn::vfs
