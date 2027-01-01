#include "scanner/game_scanner.hpp"
#include "runtime/runtime.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace urn::scanner {

namespace fs = std::filesystem;

const char* engine_kind_name(EngineKind kind) {
  switch (kind) {
    case EngineKind::UnityIL2CPP: return "Unity (IL2CPP)";
    case EngineKind::UnityMono:   return "Unity (Mono)";
    case EngineKind::Kirikiri:    return "Kirikiri / KAG (VN)";
    case EngineKind::Artemis:     return "Artemis Engine (VN)";
    case EngineKind::CatSystem2:  return "CatSystem2 (VN)";
    case EngineKind::GenericWinPE:return "Generic Windows PE";
    default:                      return "Unknown";
  }
}

namespace {

std::string trim_cr(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
    s.pop_back();
  }
  return s;
}

std::string parse_unity_version_from_ggm(const fs::path& ggm_path) {
  std::ifstream f(ggm_path, std::ios::binary);
  if (!f) return {};
  char buf[256]{};
  f.read(buf, sizeof(buf));
  std::streamsize n = f.gcount();
  // Unity serialized file header v22+ stores engine version string around offset 0x30 (or 0x14 in older formats).
  for (std::streamsize i = 0x10; i + 6 < n; ++i) {
    if ((buf[i] == '2' && buf[i + 1] == '0' && buf[i + 4] == '.') ||
        (buf[i] == '5' && buf[i + 1] == '.') ||
        (buf[i] == '6' && buf[i + 1] == '0' && buf[i + 2] == '0' && buf[i + 3] == '0' && buf[i + 4] == '.')) {
      std::string ver;
      for (std::streamsize j = i; j < n && buf[j] >= 0x20 && buf[j] <= 0x7E && ver.size() < 32; ++j) {
        ver.push_back(buf[j]);
      }
      if (ver.find('.') != std::string::npos) {
        return ver;
      }
    }
  }
  return {};
}

bool is_helper_exe(const std::string& lower_name) {
  return lower_name.find("unitycrashhandler") != std::string::npos ||
         lower_name.find("unins") != std::string::npos ||
         lower_name.find("modlauncher") != std::string::npos ||
         lower_name.find("vc_redist") != std::string::npos ||
         lower_name.find("vcredist") != std::string::npos ||
         lower_name.find("dxsetup") != std::string::npos ||
         lower_name.find("crashreport") != std::string::npos;
}

std::string normalize_alnum_lower(std::string_view s) {
  std::string out;
  for (unsigned char c : s) {
    if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c + 32));
    else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) out.push_back(static_cast<char>(c));
  }
  return out;
}

bool is_utility_stem(std::string_view low_stem) {
  return low_stem == "config" || low_stem == "syscfg" || low_stem == "settings" ||
         low_stem == "setting" || low_stem == "setup" || low_stem == "bhvc" ||
         low_stem == "ihs" || low_stem == "update" || low_stem == "updater" ||
         low_stem == "patch" || low_stem == "manual" || low_stem == "support" ||
         low_stem == "check" || low_stem.ends_with("_config") || low_stem.ends_with("config");
}

int score_candidate_exe(const fs::path& root_dir, const fs::path& exe) {
  std::error_code ec;
  std::string stem_low = utf::ascii_lower(exe.stem().string());
  int score = 0;
  if (fs::is_directory(root_dir / (exe.stem().string() + "_Data"), ec)) score += 50000;
  if (is_utility_stem(stem_low)) score -= 10000;
  if (stem_low == "tvpwin32") score -= 50;
  std::string norm_dir = normalize_alnum_lower(root_dir.filename().string());
  std::string norm_exe = normalize_alnum_lower(exe.stem().string());
  if (norm_dir.size() >= 3 && norm_exe.size() >= 3 &&
      (norm_dir.find(norm_exe) != std::string::npos || norm_exe.find(norm_dir) != std::string::npos)) {
    score += 500;
  }
  auto sz = fs::file_size(exe, ec);
  if (!ec) score += static_cast<int>(std::min<uintmax_t>(sz / 32768, 400));
  return score;
}

} // namespace

std::optional<GameProfile> scan_game_folder(const fs::path& folder, std::string* err_out) {
  std::error_code ec;
  if (!fs::exists(folder, ec) || !fs::is_directory(folder, ec)) {
    if (err_out) *err_out = "path is not an existing directory";
    return std::nullopt;
  }

  GameProfile prof;
  prof.root_dir = fs::canonical(folder, ec);
  if (ec) prof.root_dir = folder;

  // 1. Check for Unity <Name>.exe + <Name>_Data pair first
  std::vector<fs::path> root_exes;
  bool has_xp3 = false;
  bool has_pfs = false;
  bool has_int = false;

  auto scan_dir_files = [&](const fs::path& dir) {
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      std::string fname = entry.path().filename().string();
      std::string lower = utf::ascii_lower(fname);
      if (lower.ends_with(".exe") && !is_helper_exe(lower)) {
        root_exes.push_back(entry.path());
      } else if (lower.ends_with(".xp3")) {
        has_xp3 = true;
      } else if (lower.ends_with(".pfs")) {
        has_pfs = true;
      } else if (lower.ends_with(".int")) {
        has_int = true;
      }
    }
  };
  scan_dir_files(prof.root_dir);
  if (root_exes.empty()) {
    fs::path cur = prof.root_dir;
    for (int depth = 0; depth < 2 && root_exes.empty(); ++depth) {
      std::vector<fs::path> subdirs;
      for (const auto& entry : fs::directory_iterator(cur, ec)) {
        if (entry.is_directory(ec)) subdirs.push_back(entry.path());
      }
      std::sort(subdirs.begin(), subdirs.end());
      for (const auto& sub : subdirs) {
        scan_dir_files(sub);
        if (!root_exes.empty()) {
          prof.root_dir = sub;
          break;
        }
      }
      if (root_exes.empty() && subdirs.size() == 1) cur = subdirs[0];
      else break;
    }
  }

  std::sort(root_exes.begin(), root_exes.end(), [&](const fs::path& a, const fs::path& b) {
    int sa = score_candidate_exe(prof.root_dir, a);
    int sb = score_candidate_exe(prof.root_dir, b);
    if (sa != sb) return sa > sb;
    return a.filename().string() < b.filename().string();
  });

  for (const auto& exe : root_exes) {
    std::string stem = exe.stem().string();
    fs::path candidate_data = prof.root_dir / (stem + "_Data");
    if (fs::is_directory(candidate_data, ec)) {
      prof.main_exe = exe;
      prof.data_dir = candidate_data;
      break;
    }
  }

  if (prof.main_exe.empty() && !root_exes.empty()) {
    prof.main_exe = root_exes.front();
  }

  if (prof.main_exe.empty()) {
    if (err_out) *err_out = "no candidate game .exe found in root directory";
    return std::nullopt;
  }

  auto main_pe = pe::parse_metadata(prof.main_exe, err_out);
  if (!main_pe) {
    return std::nullopt;
  }
  prof.arch = main_pe->arch;
  prof.product_name = prof.main_exe.stem().string();

  // 2. Classify Engine
  if (!prof.data_dir.empty()) {
    if (fs::exists(prof.root_dir / "GameAssembly.dll", ec) ||
        fs::is_directory(prof.data_dir / "il2cpp_data", ec)) {
      prof.engine = EngineKind::UnityIL2CPP;
    } else {
      prof.engine = EngineKind::UnityMono;
    }

    // Parse app.info (CompanyName \n ProductName)
    std::ifstream app_info(prof.data_dir / "app.info");
    if (app_info) {
      std::string line1, line2;
      if (std::getline(app_info, line1)) prof.company_name = trim_cr(line1);
      if (std::getline(app_info, line2) && !trim_cr(line2).empty()) {
        prof.product_name = trim_cr(line2);
      }
    }

    // Parse boot.config for build-guid
    std::ifstream boot_cfg(prof.data_dir / "boot.config");
    if (boot_cfg) {
      std::string line;
      while (std::getline(boot_cfg, line)) {
        line = trim_cr(line);
        if (line.starts_with("build-guid=")) {
          prof.build_guid = line.substr(11);
        }
      }
    }

    // Parse Unity engine version from globalgamemanagers or data.unity3d
    prof.engine_version = parse_unity_version_from_ggm(prof.data_dir / "globalgamemanagers");
    if (prof.engine_version.empty()) {
      prof.engine_version = parse_unity_version_from_ggm(prof.data_dir / "mainData");
    }
  } else if (has_xp3) {
    prof.engine = EngineKind::Kirikiri;
  } else if (has_pfs) {
    prof.engine = EngineKind::Artemis;
  } else if (has_int) {
    prof.engine = EngineKind::CatSystem2;
  } else {
    prof.engine = EngineKind::GenericWinPE;
  }

  // 3. Collect all native PE modules belonging to the game (excluding Mods/ or crash handlers)
  std::unordered_set<std::string> local_module_names;
  prof.native_modules.push_back(prof.main_exe);
  local_module_names.insert(utf::ascii_lower(prof.main_exe.filename().string()));

  auto collect_dlls_in = [&](const fs::path& dir, bool recursive) {
    if (!fs::is_directory(dir, ec)) return;
    if (recursive) {
      for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::string low = utf::ascii_lower(e.path().filename().string());
        if (!low.ends_with(".dll")) continue;
        auto pm = pe::parse_metadata(e.path());
        if (pm && !pm->is_clr_managed) {
          prof.native_modules.push_back(e.path());
          local_module_names.insert(low);
        }
      }
    } else {
      for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::string low = utf::ascii_lower(e.path().filename().string());
        if (!low.ends_with(".dll")) continue;
        auto pm = pe::parse_metadata(e.path());
        if (pm && !pm->is_clr_managed) {
          prof.native_modules.push_back(e.path());
          local_module_names.insert(low);
        }
      }
    }
  };

  collect_dlls_in(prof.root_dir, false);
  collect_dlls_in(prof.root_dir / "plugin", true);
  collect_dlls_in(prof.root_dir / "plugins", true);
  collect_dlls_in(prof.root_dir / "DLL", true);
  collect_dlls_in(prof.root_dir / "dll", true);
  if (!prof.data_dir.empty()) {
    collect_dlls_in(prof.data_dir / "Plugins", true);
    collect_dlls_in(prof.root_dir / "MonoBleedingEdge" / "EmbedRuntime", false);
  }

  // 4. Aggregate external Win32 / OS DLL imports (filtering out game-local DLLs like UnityPlayer.dll / baselib.dll)
  for (const auto& mod_path : prof.native_modules) {
    auto pm = pe::parse_metadata(mod_path);
    if (!pm) continue;
    for (const auto& imp : pm->imports) {
      if (local_module_names.contains(imp.dll_name_lower)) {
        continue;
      }
      auto& sym_set = prof.external_os_imports[imp.dll_name_lower];
      for (const auto& sym : imp.symbols) {
        if (sym.by_ordinal) {
          sym_set.insert("ord_" + std::to_string(sym.ordinal));
        } else {
          sym_set.insert(sym.name);
        }
      }
    }
  }

  prof.save_id = urn::win32::compute_save_id(prof.root_dir, prof.main_exe, prof.product_name);
  return prof;
}

} // namespace urn::scanner
