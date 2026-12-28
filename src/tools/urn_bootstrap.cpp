#include "common/log.hpp"
#include "redist/redist_manager.hpp"

#include <argparse/argparse.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct DirStats {
  size_t file_count = 0;
  uint64_t total_bytes = 0;
};

DirStats measure_dir(const fs::path& dir) {
  DirStats s{};
  std::error_code ec;
  if (!fs::exists(dir, ec)) return s;
  for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
    if (entry.is_regular_file(ec)) {
      ++s.file_count;
      s.total_bytes += entry.file_size(ec);
    }
  }
  return s;
}

std::string format_bytes(uint64_t b) {
  char buf[32];
  if (b >= 1024ULL * 1024ULL) {
    std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(b) / (1024.0 * 1024.0));
  } else if (b >= 1024ULL) {
    std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(b) / 1024.0);
  } else {
    std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
  }
  return buf;
}

struct BootstrapPackage {
  std::string id;
  std::string title;
  std::string description;
  std::string license_name;
  std::string license_url;
  std::string license_summary;
  bool        requires_eula = false;
  std::function<fs::path()> dir;
  std::function<bool()> is_installed;
  std::function<bool(std::string*)> install;
  std::function<bool(std::string*)> clean;
};

const std::vector<BootstrapPackage>& registry() {
  static const std::vector<BootstrapPackage> kPkgs = {
    {
      "vcrun-x64",
      "VC++ Redistributable (x64)",
      "Microsoft Visual C++ 2015-2022 64-bit runtime DLLs (msvcp140, vcruntime140, concrt140)",
      "Microsoft Software License Terms (Visual C++ Redistributable)",
      "https://visualstudio.microsoft.com/license-terms/",
      "Proprietary Microsoft C++ runtime DLLs fetched from official Microsoft NuGet packages.\n"
      "    Use is governed by Microsoft Software License Terms.",
      true,
      []() { return urn::redist::default_sys32_dir() / "x64"; },
      []() { return !urn::redist::needs_bootstrap(false); },
      [](std::string* err) { return urn::redist::ensure_bootstrapped(false, err); },
      [](std::string* err) {
        std::error_code ec;
        fs::remove_all(urn::redist::default_sys32_dir() / "x64", ec);
        if (ec && err) *err = ec.message();
        return !ec;
      },
    },
    {
      "vcrun-x86",
      "VC++ Redistributable (x86)",
      "Microsoft Visual C++ 2015-2022 32-bit runtime DLLs (msvcp140, vcruntime140, concrt140)",
      "Microsoft Software License Terms (Visual C++ Redistributable)",
      "https://visualstudio.microsoft.com/license-terms/",
      "Proprietary Microsoft C++ runtime DLLs fetched from official Microsoft NuGet packages.\n"
      "    Use is governed by Microsoft Software License Terms.",
      true,
      []() { return urn::redist::default_sys32_dir() / "x86"; },
      []() { return !urn::redist::needs_bootstrap(true); },
      [](std::string* err) { return urn::redist::ensure_bootstrapped(true, err); },
      [](std::string* err) {
        std::error_code ec;
        fs::remove_all(urn::redist::default_sys32_dir() / "x86", ec);
        if (ec && err) *err = ec.message();
        return !ec;
      },
    },
    {
      "fonts",
      "Core Replacement Fonts",
      "Metric-compatible open-source Windows fonts (DejaVu, Arimo, Tinos, Cousine, Carlito)",
      "Bitstream Vera / Apache-2.0 / SIL OFL-1.1",
      "https://dejavu-fonts.github.io/License.html",
      "Open-source metric-compatible replacement fonts fetched from upstream DejaVu & Google Fonts.\n"
      "    DejaVu (Bitstream Vera), Arimo/Tinos/Cousine (Apache-2.0), Carlito (SIL OFL-1.1).",
      false,
      []() { return urn::redist::default_fonts_dir(); },
      []() { return !urn::redist::needs_fonts(); },
      [](std::string* err) { return urn::redist::ensure_fonts(err); },
      [](std::string* err) {
        std::error_code ec;
        fs::remove_all(urn::redist::default_fonts_dir(), ec);
        if (ec && err) *err = ec.message();
        return !ec;
      },
    },
    {
      "rpgvx-rtp",
      "RPG Maker VX RTP (RGSS2)",
      "RPG Maker VX Runtime Package (36.8 MB: Graphics, Audio, Fonts, RGSS202E.dll)",
      "Enterbrain / Gotcha Gotcha Games RPG Maker VX RTP EULA",
      "https://www.rpgmakerweb.com/run-time-package",
      "Proprietary assets & runtime fetched from assets.rpgmakerweb.com/vx_rtp102e.zip.\n"
      "    Licensed free of charge solely for playing games created with RPG Maker VX; no redistribution.",
      true,
      []() { return urn::redist::rtp_dir_for(urn::redist::RtpKind::RpgVx); },
      []() { return urn::redist::is_rtp_installed(urn::redist::RtpKind::RpgVx); },
      [](std::string* err) { return urn::redist::ensure_rtp(urn::redist::RtpKind::RpgVx, err); },
      [](std::string* err) {
        std::error_code ec;
        fs::remove_all(urn::redist::rtp_dir_for(urn::redist::RtpKind::RpgVx), ec);
        if (ec && err) *err = ec.message();
        return !ec;
      },
    },
    {
      "rpgvxace-rtp",
      "RPG Maker VX Ace RTP (RGSS3)",
      "RPG Maker VX Ace Runtime Package (194.7 MB: Graphics, Audio, Fonts, RGSS300.dll)",
      "Enterbrain / Gotcha Gotcha Games RPG Maker VX Ace RTP EULA",
      "https://www.rpgmakerweb.com/run-time-package",
      "Proprietary assets & runtime fetched from assets.rpgmakerweb.com/RPGVXAce_RTP.zip.\n"
      "    Licensed free of charge solely for playing games created with RPG Maker VX Ace; no redistribution.",
      true,
      []() { return urn::redist::rtp_dir_for(urn::redist::RtpKind::RpgVxAce); },
      []() { return urn::redist::is_rtp_installed(urn::redist::RtpKind::RpgVxAce); },
      [](std::string* err) { return urn::redist::ensure_rtp(urn::redist::RtpKind::RpgVxAce, err); },
      [](std::string* err) {
        std::error_code ec;
        fs::remove_all(urn::redist::rtp_dir_for(urn::redist::RtpKind::RpgVxAce), ec);
        if (ec && err) *err = ec.message();
        return !ec;
      },
    },
  };
  return kPkgs;
}

std::vector<const BootstrapPackage*> resolve_selection(const std::vector<std::string>& names, std::string* err) {
  std::vector<const BootstrapPackage*> out;
  auto add_unique = [&](const BootstrapPackage* p) {
    for (const auto* existing : out) if (existing == p) return;
    out.push_back(p);
  };
  const auto& pkgs = registry();
  std::vector<std::string> req = names.empty() ? std::vector<std::string>{"core"} : names;

  for (const auto& name : req) {
    if (name == "all") {
      for (const auto& p : pkgs) add_unique(&p);
    } else if (name == "core") {
      for (const auto& p : pkgs) {
        if (p.id == "vcrun-x64" || p.id == "vcrun-x86" || p.id == "fonts") add_unique(&p);
      }
    } else if (name == "vcrun") {
      for (const auto& p : pkgs) {
        if (p.id == "vcrun-x64" || p.id == "vcrun-x86") add_unique(&p);
      }
    } else if (name == "rtp") {
      for (const auto& p : pkgs) {
        if (p.id == "rpgvx-rtp" || p.id == "rpgvxace-rtp") add_unique(&p);
      }
    } else {
      bool found = false;
      for (const auto& p : pkgs) {
        if (p.id == name) {
          add_unique(&p);
          found = true;
          break;
        }
      }
      if (!found) {
        if (err) *err = "unknown package '" + name + "' (run 'urn-bootstrap list' to see available packages)";
        return {};
      }
    }
  }
  return out;
}

int cmd_status() {
  std::printf("Urn Bootstrap Cache Status\n");
  std::printf("  %-12s  %-10s  %-7s  %-9s  %s\n", "PACKAGE", "STATUS", "FILES", "SIZE", "CACHE DIR");
  std::printf("  %-12s  %-10s  %-7s  %-9s  %s\n", "------------", "----------", "-------", "---------", "---------");
  for (const auto& p : registry()) {
    fs::path dir = p.dir();
    DirStats st = measure_dir(dir);
    std::printf("  %-12s  %-10s  %-7zu  %-9s  %s\n",
                p.id.c_str(),
                p.is_installed() ? "installed" : "missing",
                st.file_count,
                format_bytes(st.total_bytes).c_str(),
                dir.c_str());
  }
  return 0;
}

int cmd_list() {
  std::printf("Available Urn bootstrap packages:\n");
  for (const auto& p : registry()) {
    std::printf("  %-12s [%s]  %s\n",
                p.id.c_str(),
                p.is_installed() ? "installed" : "missing  ",
                p.description.c_str());
  }
  std::printf("\nGroups:\n");
  std::printf("  %-12s              Core runtime packs: vcrun-x64 + vcrun-x86 + fonts (default)\n", "core");
  std::printf("  %-12s              VC++ redistributables: vcrun-x64 + vcrun-x86\n", "vcrun");
  std::printf("  %-12s              RPG Maker RTPs: rpgvx-rtp + rpgvxace-rtp\n", "rtp");
  std::printf("  %-12s              All packages (core + rtp)\n", "all");
  return 0;
}

void print_license_notice(const BootstrapPackage& p) {
  std::printf("  %s (%s)\n", p.id.c_str(), p.title.c_str());
  std::printf("    License : %s%s\n", p.license_name.c_str(), p.requires_eula ? " [EULA required]" : "");
  std::printf("    Terms   : %s\n", p.license_url.c_str());
  std::printf("    Notes   : %s\n", p.license_summary.c_str());
}

int cmd_license(const std::vector<std::string>& names) {
  std::string err;
  auto selected = resolve_selection(names, &err);
  if (selected.empty()) {
    std::fprintf(stderr, "urn-bootstrap: %s\n", err.c_str());
    return 1;
  }
  std::printf("Third-Party Package Licenses & EULA Terms\n");
  std::printf("------------------------------------------------------------\n");
  for (size_t i = 0; i < selected.size(); ++i) {
    if (i > 0) std::printf("\n");
    print_license_notice(*selected[i]);
  }
  return 0;
}

int cmd_install(const std::vector<std::string>& names, bool force, bool accept_eula) {
  std::string err;
  auto selected = resolve_selection(names, &err);
  if (selected.empty()) {
    std::fprintf(stderr, "urn-bootstrap: %s\n", err.c_str());
    return 1;
  }

  std::vector<const BootstrapPackage*> pending;
  bool needs_eula = false;
  for (const auto* p : selected) {
    if (force || !p->is_installed()) {
      pending.push_back(p);
      if (p->requires_eula) needs_eula = true;
    }
  }

  if (!pending.empty()) {
    std::printf("License / EULA Notice for packages to be installed:\n");
    std::printf("------------------------------------------------------------\n");
    for (size_t i = 0; i < pending.size(); ++i) {
      if (i > 0) std::printf("\n");
      print_license_notice(*pending[i]);
    }
    std::printf("------------------------------------------------------------\n");

    if (needs_eula && !accept_eula) {
      if (!::isatty(STDIN_FILENO)) {
        std::fprintf(stderr,
            "urn-bootstrap: one or more packages require EULA acceptance.\n"
            "Review the terms above and re-run with `-y` / `--accept-eula`.\n");
        return 1;
      }
      std::printf("Accept the license / EULA terms above and proceed? [y/N]: ");
      std::fflush(stdout);
      std::string reply;
      if (!std::getline(std::cin, reply)) reply.clear();
      std::transform(reply.begin(), reply.end(), reply.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (reply != "y" && reply != "yes") {
        std::printf("Aborted (license terms not accepted).\n");
        return 1;
      }
    }
  }

  bool all_ok = true;
  for (const auto* p : selected) {
    if (force) {
      std::string cerr;
      p->clean(&cerr);
    }
    if (!force && p->is_installed()) {
      std::printf("[ok]      %-12s already installed (%s)\n", p->id.c_str(), p->dir().c_str());
      continue;
    }
    std::printf("[install] %-12s %s...\n", p->id.c_str(), p->title.c_str());
    std::string ierr;
    if (p->install(&ierr)) {
      DirStats st = measure_dir(p->dir());
      std::printf("[done]    %-12s ready (%zu files, %s -> %s)\n",
                  p->id.c_str(), st.file_count, format_bytes(st.total_bytes).c_str(), p->dir().c_str());
    } else {
      std::fprintf(stderr, "[error]   %-12s failed: %s\n", p->id.c_str(), ierr.c_str());
      all_ok = false;
    }
  }
  return all_ok ? 0 : 1;
}

int cmd_clean(const std::vector<std::string>& names) {
  std::string err;
  auto selected = resolve_selection(names, &err);
  if (selected.empty()) {
    std::fprintf(stderr, "urn-bootstrap: %s\n", err.c_str());
    return 1;
  }
  bool all_ok = true;
  for (const auto* p : selected) {
    std::string cerr;
    if (p->clean(&cerr)) {
      std::printf("[clean]   %-12s cleared (%s)\n", p->id.c_str(), p->dir().c_str());
    } else {
      std::fprintf(stderr, "[error]   %-12s failed to clean: %s\n", p->id.c_str(), cerr.c_str());
      all_ok = false;
    }
  }
  return all_ok ? 0 : 1;
}

int cmd_path(const std::string& target) {
  if (target.empty() || target == "sys32" || target == "vcrun") {
    std::printf("%s\n", urn::redist::default_sys32_dir().c_str());
    return 0;
  }
  if (target == "rtp") {
    std::printf("%s\n", urn::redist::default_rtp_dir().c_str());
    return 0;
  }
  for (const auto& p : registry()) {
    if (p.id == target) {
      std::printf("%s\n", p.dir().c_str());
      return 0;
    }
  }
  std::fprintf(stderr, "urn-bootstrap: unknown path target '%s' (expected sys32, vcrun, vcrun-x64, vcrun-x86, fonts, rtp, rpgvx-rtp, or rpgvxace-rtp)\n",
               target.c_str());
  return 1;
}

} // namespace

int main(int argc, char** argv) {
  argparse::ArgumentParser program("urn-bootstrap", "0.1.0");
  program.add_description(
      "Manage Urn's cached Windows runtime redistributables, core replacement fonts, and RTP packs.");

  argparse::ArgumentParser status_cmd("status");
  status_cmd.add_description("Show installation status, file counts, and cache paths");

  argparse::ArgumentParser list_cmd("list");
  list_cmd.add_description("List all available bootstrap packages and groups");

  argparse::ArgumentParser install_cmd("install");
  install_cmd.add_description("Download and verify bootstrap packages (default: all)");
  install_cmd.add_argument("packages")
      .help("Package names or groups (all, vcrun, vcrun-x64, vcrun-x86, fonts)")
      .remaining();
  install_cmd.add_argument("-f", "--force")
      .help("Re-download and reinstall even if already cached")
      .flag();
  install_cmd.add_argument("-y", "--yes", "--accept-eula")
      .help("Accept third-party package license / EULA terms non-interactively")
      .flag();

  argparse::ArgumentParser license_cmd("license");
  license_cmd.add_description("Display third-party license and EULA terms for packages");
  license_cmd.add_argument("packages")
      .help("Package names or groups to inspect (default: all)")
      .remaining();

  argparse::ArgumentParser clean_cmd("clean");
  clean_cmd.add_description("Remove cached bootstrap package files");
  clean_cmd.add_argument("packages")
      .help("Package names or groups to clear (default: all)")
      .remaining();

  argparse::ArgumentParser path_cmd("path");
  path_cmd.add_description("Print resolved cache directory for a package");
  path_cmd.add_argument("package")
      .help("Package or group (sys32, vcrun, vcrun-x64, vcrun-x86, fonts)")
      .nargs(argparse::nargs_pattern::optional)
      .default_value(std::string{"sys32"});

  program.add_subparser(status_cmd);
  program.add_subparser(list_cmd);
  program.add_subparser(license_cmd);
  program.add_subparser(install_cmd);
  program.add_subparser(clean_cmd);
  program.add_subparser(path_cmd);

  try {
    program.parse_args(argc, argv);
  } catch (const std::exception& err) {
    std::cerr << "urn-bootstrap: " << err.what() << "\n\n" << program.usage() << "\n";
    return 1;
  }

  if (program.is_subcommand_used(status_cmd))  return cmd_status();
  if (program.is_subcommand_used(list_cmd))    return cmd_list();
  if (program.is_subcommand_used(license_cmd)) {
    std::vector<std::string> pkgs;
    if (auto p = license_cmd.present<std::vector<std::string>>("packages")) pkgs = *p;
    return cmd_license(pkgs);
  }
  if (program.is_subcommand_used(install_cmd)) {
    std::vector<std::string> pkgs;
    if (auto p = install_cmd.present<std::vector<std::string>>("packages")) pkgs = *p;
    return cmd_install(pkgs, install_cmd.get<bool>("--force"), install_cmd.get<bool>("--yes"));
  }
  if (program.is_subcommand_used(clean_cmd)) {
    std::vector<std::string> pkgs;
    if (auto p = clean_cmd.present<std::vector<std::string>>("packages")) pkgs = *p;
    return cmd_clean(pkgs);
  }
  if (program.is_subcommand_used(path_cmd)) {
    return cmd_path(path_cmd.get<std::string>("package"));
  }

  // Default when invoked with no subcommand: show status + quick hint
  int rc = cmd_status();
  std::printf("\nRun 'urn-bootstrap --help' for install/list/clean/path commands.\n");
  return rc;
}
