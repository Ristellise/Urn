#include "ashes/vfs/vfs.hpp"
#include "ashes/vfs/font_alias.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>

namespace urn::vfs {

namespace fs = std::filesystem;

namespace {

struct CachedEntry {
  std::string real_name;
  bool is_dir = false;
};

std::mutex g_vfs_cache_mtx;
std::string g_ro_game_root;
std::unordered_map<std::string, std::unordered_map<std::string, CachedEntry>> g_ro_dir_cache;
std::string g_overlay_root;
std::unordered_map<std::string, std::unordered_map<std::string, CachedEntry>> g_overlay_dir_cache;

const std::unordered_map<std::string, CachedEntry>& get_cached_dir_entries(
    const fs::path& dir,
    std::unordered_map<std::string, std::unordered_map<std::string, CachedEntry>>& cache) {
  std::string key = dir.string();
  std::lock_guard<std::mutex> lk(g_vfs_cache_mtx);
  if (auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  auto& entries = cache[key];
  std::error_code ec;
  if (fs::is_directory(dir, ec)) {
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      std::string fn = entry.path().filename().string();
      std::string fn_low = utf::ascii_lower(fn);
      bool is_d = entry.is_directory(ec);
      entries[std::move(fn_low)] = CachedEntry{std::move(fn), is_d};
    }
  }
  return entries;
}

bool resolve_in_cached_tree(const fs::path& base,
                            const std::vector<std::string>& parts,
                            std::unordered_map<std::string, std::unordered_map<std::string, CachedEntry>>& cache,
                            fs::path* out_path,
                            bool* out_is_dir) {
  if (parts.empty()) {
    std::error_code ec;
    bool ex = fs::exists(base, ec);
    if (out_path) *out_path = base;
    if (out_is_dir) *out_is_dir = ex && fs::is_directory(base, ec);
    return ex;
  }
  fs::path cur = base;
  bool cur_is_dir = true;
  bool exists = true;
  for (const auto& part : parts) {
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (cur != base) cur = cur.parent_path();
      continue;
    }
    if (!exists || !cur_is_dir) {
      cur /= part;
      exists = false;
      cur_is_dir = false;
      continue;
    }
    const auto& entries = get_cached_dir_entries(cur, cache);
    auto it = entries.find(utf::ascii_lower(part));
    if (it != entries.end()) {
      cur /= it->second.real_name;
      cur_is_dir = it->second.is_dir;
    } else {
      cur /= part;
      exists = false;
      cur_is_dir = false;
    }
  }
  if (out_path) *out_path = std::move(cur);
  if (out_is_dir) *out_is_dir = cur_is_dir;
  return exists;
}

} // namespace

void VirtualFilesystem::init(const fs::path& game_dir,
                             const fs::path& save_dir,
                             std::string company,
                             std::string product) {
  std::error_code ec;
  game_root = fs::canonical(game_dir, ec);
  if (ec) game_root = fs::absolute(game_dir, ec);
  save_root = fs::absolute(save_dir, ec);
  {
    std::lock_guard<std::mutex> lk(g_vfs_cache_mtx);
    g_ro_game_root = game_root.string();
    g_ro_dir_cache.clear();
    g_overlay_root = (save_root / "_game_overlay").string();
    g_overlay_dir_cache.clear();
  }
  temp_root = save_root / "_temp";
  fs::remove_all(temp_root, ec);
  fs::create_directories(temp_root, ec);
  company_name = std::move(company);
  product_name = std::move(product);

  fs::create_directories(save_root / "AppData" / "LocalLow", ec);
  fs::create_directories(save_root / "AppData" / "Local", ec);
  fs::create_directories(save_root / "AppData" / "Roaming", ec);
  fs::create_directories(save_root / "Documents", ec);
  fs::create_directories(temp_root, ec);

  // Populate C:\Windows\Fonts with real SFNT-aliased TTFs (TrueType `name` table patched to
  // "Arial", "Segoe UI", "Meiryo", "MS Gothic", etc.) so Unity/FreeType finds them by family name!
  fs::path win_fonts = save_root / "_windows" / "Fonts";
  fs::create_directories(win_fonts, ec);
  fs::path cjk_ttf, latin_ttf;
  for (const char* c : {"/usr/share/fonts/OTF/ipagp.ttf",
                        "/usr/share/fonts/TTF/BIZUDMincho-Regular.ttf",
                        "/usr/share/fonts/koruri/Koruri-Regular.ttf",
                        "/usr/share/fonts/koruri/Koruri-Light.ttf",
                        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
                        "/usr/share/fonts/TTF/DejaVuSans.ttf",
                        "/system/fonts/NotoSansCJK-Regular.ttc",
                        "/system/fonts/Roboto-Regular.ttf"}) {
    if (fs::is_regular_file(c, ec)) { cjk_ttf = c; break; }
  }
  for (const char* c : {"/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
                        "/usr/share/fonts/TTF/DejaVuSans.ttf",
                        "/system/fonts/Roboto-Regular.ttf",
                        "/usr/share/fonts/OTF/ipagp.ttf"}) {
    if (fs::is_regular_file(c, ec)) { latin_ttf = c; break; }
  }
  if (latin_ttf.empty()) latin_ttf = cjk_ttf;
  if (cjk_ttf.empty()) cjk_ttf = latin_ttf;

  auto install_font = [&](const char* filename, const char* family, const fs::path& src) {
    if (src.empty()) return;
    fs::path dst = win_fonts / filename;
    if (fs::is_symlink(dst, ec)) fs::remove(dst, ec);
    if (!fs::is_regular_file(dst, ec)) {
      write_aliased_ttf(src, dst, family);
    }
  };
  install_font("arial.ttf",    "Arial",          latin_ttf);
  install_font("segoeui.ttf",  "Segoe UI",       latin_ttf);
  install_font("tahoma.ttf",   "Tahoma",         latin_ttf);
  install_font("meiryo.ttf",   "Meiryo",         cjk_ttf);
  install_font("msgothic.ttf", "MS Gothic",      cjk_ttf);
  install_font("yugothic.ttf", "Yu Gothic",      cjk_ttf);
  install_font("msyh.ttf",     "Microsoft YaHei",cjk_ttf);
  install_font("malgun.ttf",   "Malgun Gothic",  cjk_ttf);

  if (!company_name.empty() && !product_name.empty()) {
    fs::create_directories(save_root / "AppData" / "LocalLow" / company_name / product_name, ec);
  }
  current_dir_ = "C:\\Game";
}

fs::path VirtualFilesystem::resolve_case_insensitive(const fs::path& base,
                                                     const std::vector<std::string>& parts) {
  std::error_code ec;
  fs::path cur = base;
  bool use_ro_cache = false;
  bool use_ov_cache = false;
  {
    std::lock_guard<std::mutex> lk(g_vfs_cache_mtx);
    std::string bs = base.string();
    use_ro_cache = !g_ro_game_root.empty() && bs.starts_with(g_ro_game_root);
    use_ov_cache = !use_ro_cache && !g_overlay_root.empty() && bs.starts_with(g_overlay_root);
  }
  if (use_ro_cache) {
    fs::path out;
    resolve_in_cached_tree(base, parts, g_ro_dir_cache, &out, nullptr);
    return out;
  }
  if (use_ov_cache) {
    fs::path out;
    resolve_in_cached_tree(base, parts, g_overlay_dir_cache, &out, nullptr);
    return out;
  }
  bool parent_exists = fs::is_directory(cur, ec);
  for (const auto& part : parts) {
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (cur != base) cur = cur.parent_path();
      parent_exists = fs::is_directory(cur, ec);
      continue;
    }
    if (!parent_exists) {
      cur /= part;
      continue;
    }
    fs::path exact = cur / part;
    if (fs::exists(exact, ec)) {
      cur = exact;
      parent_exists = fs::is_directory(cur, ec);
      continue;
    }
    bool matched = false;
    std::string want_low = utf::ascii_lower(part);
    for (const auto& entry : fs::directory_iterator(cur, ec)) {
      std::string cand_name = entry.path().filename().string();
      if (utf::ascii_lower(cand_name) == want_low) {
        cur = entry.path();
        parent_exists = entry.is_directory(ec);
        matched = true;
        break;
      }
    }
    if (!matched) {
      cur = exact;
      parent_exists = false;
    }
  }
  return cur;
}

void VirtualFilesystem::invalidate_overlay_cache() const {
  std::lock_guard<std::mutex> lk(g_vfs_cache_mtx);
  g_overlay_dir_cache.clear();
}

int VirtualFilesystem::fast_stat_game_path(std::string_view win_path) const {
  std::string s(win_path);
  for (char& c : s) { if (c == '\\') c = '/'; }
  if (s.starts_with("//?/") || s.starts_with("//./")) s.erase(0, 4);
  bool has_drive = (s.size() >= 2 &&
                    ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) &&
                    s[1] == ':');
  if (!has_drive && !s.starts_with("/")) {
    std::string cur = current_dir_;
    for (char& c : cur) { if (c == '\\') c = '/'; }
    if (!cur.ends_with('/')) cur.push_back('/');
    s = cur + s;
    has_drive = true;
  }
  std::string_view rest = s;
  if (has_drive) rest.remove_prefix(2);
  while (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);

  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos < rest.size()) {
    size_t slash = rest.find('/', pos);
    std::string_view seg = (slash == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, slash - pos);
    if (!seg.empty() && seg != ".") {
      if (seg == "..") {
        if (!parts.empty()) parts.pop_back();
      } else {
        parts.emplace_back(seg);
      }
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }
  if (parts.empty() || utf::ascii_lower(parts[0]) != "game") return -1;
  if (parts.size() == 1) return 2; // C:\Game is a directory
  std::vector<std::string> sub(parts.begin() + 1, parts.end());
  bool is_d = false;
  if (resolve_in_cached_tree(save_root / "_game_overlay", sub, g_overlay_dir_cache, nullptr, &is_d)) {
    return is_d ? 2 : 1;
  }
  if (resolve_in_cached_tree(game_root, sub, g_ro_dir_cache, nullptr, &is_d)) {
    return is_d ? 2 : 1;
  }
  return 0;
}

fs::path VirtualFilesystem::to_host_path(std::string_view win_path, bool create_parents) const {
  std::string s(win_path);
  for (char& c : s) {
    if (c == '\\') c = '/';
  }

  // Strip Win32 extended-length prefix "//?/" or "//./"
  if (s.starts_with("//?/") || s.starts_with("//./")) {
    s.erase(0, 4);
  }

  // If relative path, prepend current virtual Windows directory
  bool has_drive = (s.size() >= 2 &&
                    ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) &&
                    s[1] == ':');
  if (!has_drive && !s.starts_with("/")) {
    std::string cur = current_dir_;
    for (char& c : cur) {
      if (c == '\\') c = '/';
    }
    if (!cur.ends_with('/')) cur.push_back('/');
    s = cur + s;
    has_drive = true;
  }

  // Split path components after drive letter
  std::string_view rest = s;
  if (has_drive) {
    rest.remove_prefix(2);
  }
  while (!rest.empty() && rest.front() == '/') {
    rest.remove_prefix(1);
  }

  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos < rest.size()) {
    size_t slash = rest.find('/', pos);
    std::string_view seg = (slash == std::string_view::npos)
                               ? rest.substr(pos)
                               : rest.substr(pos, slash - pos);
    if (!seg.empty() && seg != ".") {
      if (seg == "..") {
        if (!parts.empty()) parts.pop_back();
      } else {
        parts.emplace_back(seg);
      }
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }

  fs::path resolved;
  std::string p0 = parts.empty() ? "" : utf::ascii_lower(parts[0]);
  if (!parts.empty()) {
    if (p0 == "game") {
      std::vector<std::string> sub(parts.begin() + 1, parts.end());
      if (create_parents) {
        invalidate_overlay_cache();
        resolved = resolve_case_insensitive(save_root / "_game_overlay", sub);
      } else {
        fs::path overlay;
        if (resolve_in_cached_tree(save_root / "_game_overlay", sub, g_overlay_dir_cache, &overlay, nullptr)) {
          resolved = std::move(overlay);
        } else {
          resolve_in_cached_tree(game_root, sub, g_ro_dir_cache, &resolved, nullptr);
        }
      }
    } else if (p0 == "users" && parts.size() >= 2) {
      // C:/Users/<user>/... -> save_root/...
      std::vector<std::string> sub(parts.begin() + 2, parts.end());
      resolved = resolve_case_insensitive(save_root, sub);
    } else if (p0 == "temp" || p0 == "tmp") {
      std::vector<std::string> sub(parts.begin() + 1, parts.end());
      resolved = resolve_case_insensitive(temp_root, sub);
    } else if (p0 == "windows") {
      std::vector<std::string> sub(parts.begin() + 1, parts.end());
      resolved = resolve_case_insensitive(save_root / "_windows", sub);
    }
  }

  if (resolved.empty()) {
    if (parts.empty()) {
      resolved = game_root;
    } else {
      resolved = resolve_case_insensitive(game_root, parts);
    }
  }

  if (create_parents && resolved.has_parent_path()) {
    std::error_code ec;
    fs::create_directories(resolved.parent_path(), ec);
  }
  return resolved;
}

std::vector<fs::path> VirtualFilesystem::to_host_dirs(std::string_view win_dir) const {
  std::vector<fs::path> dirs;
  fs::path primary = to_host_path(win_dir, false);
  std::error_code ec;
  if (fs::is_directory(primary, ec)) dirs.push_back(primary);

  // If primary resolved into `_game_overlay`, also include the underlying read-only `game_root` mirror!
  fs::path overlay_root = save_root / "_game_overlay";
  fs::path rel = primary.lexically_relative(overlay_root);
  if (!rel.empty() && !rel.native().starts_with("..")) {
    fs::path ro_dir = (rel == ".") ? game_root : (game_root / rel);
    if (fs::is_directory(ro_dir, ec) && ro_dir != primary) {
      dirs.push_back(ro_dir);
    }
  }
  return dirs;
}

std::string VirtualFilesystem::to_win_path(const fs::path& host_path) const {
  std::error_code ec;
  fs::path abs = fs::weakly_canonical(host_path, ec);
  if (ec) abs = host_path;

  auto rel_game = fs::relative(abs, game_root, ec);
  if (!ec && !rel_game.empty() && !rel_game.native().starts_with("..")) {
    if (rel_game == ".") return "C:\\Game";
    std::string out = "C:\\Game\\" + rel_game.string();
    for (char& c : out) {
      if (c == '/') c = '\\';
    }
    return out;
  }

  auto rel_overlay = fs::relative(abs, save_root / "_game_overlay", ec);
  if (!ec && !rel_overlay.empty() && !rel_overlay.native().starts_with("..")) {
    if (rel_overlay == ".") return "C:\\Game";
    std::string out = "C:\\Game\\" + rel_overlay.string();
    for (char& c : out) {
      if (c == '/') c = '\\';
    }
    return out;
  }

  auto rel_save = fs::relative(abs, save_root, ec);
  if (!ec && !rel_save.empty() && !rel_save.native().starts_with("..")) {
    std::string out = "C:\\Users\\urn\\" + rel_save.string();
    for (char& c : out) {
      if (c == '/') c = '\\';
    }
    return out;
  }

  std::string out = "Z:" + abs.string();
  for (char& c : out) {
    if (c == '/') c = '\\';
  }
  return out;
}

bool VirtualFilesystem::set_current_win_dir(std::string_view win_path) {
  std::error_code ec;
  fs::path host = to_host_path(win_path);
  if (!fs::is_directory(host, ec)) return false;
  current_dir_ = to_win_path(host);
  return true;
}

} // namespace urn::vfs
