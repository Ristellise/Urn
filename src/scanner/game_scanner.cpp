#include "scanner/game_scanner.hpp"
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
    case EngineKind::RpgMaker:    return "RPG Maker (RGSS)";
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
         lower_name.find("unins000") != std::string::npos ||
         lower_name.find("modlauncher") != std::string::npos ||
         lower_name.find("vc_redist") != std::string::npos ||
         lower_name.find("dxsetup") != std::string::npos;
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
  bool has_rgss = false;
  fs::path game_ini_path;

  for (const auto& entry : fs::directory_iterator(prof.root_dir, ec)) {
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
    } else if (lower == "game.ini") {
      game_ini_path = entry.path();
    } else if (lower.starts_with("rgss") &&
               (lower.ends_with(".dll") || lower.ends_with(".rgssad") ||
                lower.ends_with(".rgss2a") || lower.ends_with(".rgss3a"))) {
      has_rgss = true;
    } else if (lower.ends_with(".rxdata") || lower.ends_with(".rvdata") || lower.ends_with(".rvdata2")) {
      has_rgss = true;
    }
  }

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
  } else if (!game_ini_path.empty() || has_rgss) {
    std::ifstream ini(game_ini_path, std::ios::binary);
    if (ini) {
      std::string line;
      while (std::getline(ini, line)) {
        line = trim_cr(line);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = utf::ascii_lower(trim_cr(line.substr(0, eq)));
        while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) key.erase(key.begin());
        std::string val = trim_cr(line.substr(eq + 1));
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
        if (key == "rtp" && !val.empty()) {
          has_rgss = true;
          prof.engine_version = val;
        } else if (key == "library" && utf::ascii_lower(val).find("rgss") != std::string::npos) {
          has_rgss = true;
        } else if (key == "title" && !val.empty()) {
          prof.product_name = val;
        }
      }
    }
    prof.engine = has_rgss ? EngineKind::RpgMaker : EngineKind::GenericWinPE;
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
  collect_dlls_in(prof.root_dir / "System", true);
  collect_dlls_in(prof.root_dir / "system", true);
  collect_dlls_in(prof.root_dir / "plugin", true);
  collect_dlls_in(prof.root_dir / "plugins", true);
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

  return prof;
}

} // namespace urn::scanner
