#include "common/log.hpp"
#include "pe/pe_image.hpp"
#include "scanner/game_scanner.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace fs = std::filesystem;

namespace {

const char* arch_str(urn::pe::Arch a) {
  switch (a) {
    case urn::pe::Arch::X86:    return "x86 (32-bit)";
    case urn::pe::Arch::X86_64: return "x86_64 (64-bit)";
    case urn::pe::Arch::ARM64:  return "ARM64";
    default:                    return "Unknown";
  }
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: %s <game_folder> [--extract-icon <out_path>] [--list-imports]\n", argv[0]);
    return 1;
  }

  fs::path game_dir = argv[1];
  fs::path icon_out;
  bool list_imports = false;

  for (int i = 2; i < argc; ++i) {
    std::string_view arg = argv[i];
    if (arg == "--extract-icon" && i + 1 < argc) {
      icon_out = argv[++i];
    } else if (arg == "--list-imports") {
      list_imports = true;
    }
  }

  std::string err;
  auto prof_opt = urn::scanner::scan_game_folder(game_dir, &err);
  if (!prof_opt) {
    URN_ERROR("inspect", "Failed to scan '%s': %s", game_dir.string().c_str(), err.c_str());
    return 1;
  }
  const auto& p = *prof_opt;

  std::printf("============================================================\n");
  std::printf("Urn Game Profile\n");
  std::printf("============================================================\n");
  std::printf("  Product      : %s\n", p.product_name.c_str());
  std::printf("  Company      : %s\n", p.company_name.empty() ? "(none)" : p.company_name.c_str());
  std::printf("  Engine       : %s\n", urn::scanner::engine_kind_name(p.engine));
  if (!p.engine_version.empty()) {
    std::printf("  Unity Ver    : %s\n", p.engine_version.c_str());
  }
  if (!p.build_guid.empty()) {
    std::printf("  Build GUID   : %s\n", p.build_guid.c_str());
  }
  std::printf("  Architecture : %s\n", arch_str(p.arch));
  std::printf("  Main Exe     : %s\n", fs::relative(p.main_exe, p.root_dir).string().c_str());
  if (!p.company_name.empty() && !p.product_name.empty()) {
    std::printf("  VFS Save Map : AppData\\LocalLow\\%s\\%s\\\n",
                p.company_name.c_str(), p.product_name.c_str());
  }

  if (auto icon = urn::pe::extract_best_icon(p.main_exe)) {
    std::printf("  Exe Icon     : %ux%u (%u bpp, %s, %zu bytes)\n",
                icon->width, icon->height, icon->bit_count,
                icon->is_png ? "PNG" : "ICO/DIB", icon->bytes.size());
    if (!icon_out.empty()) {
      std::ofstream out(icon_out, std::ios::binary);
      out.write(reinterpret_cast<const char*>(icon->bytes.data()),
                static_cast<std::streamsize>(icon->bytes.size()));
      std::printf("  Saved Icon   : %s\n", icon_out.string().c_str());
    }
  } else {
    std::printf("  Exe Icon     : (none found)\n");
  }

  std::printf("\nNative PE Modules (%zu):\n", p.native_modules.size());
  for (const auto& mod : p.native_modules) {
    auto pm = urn::pe::parse_metadata(mod);
    if (!pm) continue;
    std::printf("  - %-42s [base=0x%llx, size=%7.2f MB, exp=%4zu, tls=%d, seh=%d]\n",
                fs::relative(mod, p.root_dir).string().c_str(),
                static_cast<unsigned long long>(pm->image_base),
                static_cast<double>(pm->size_of_image) / (1024.0 * 1024.0),
                pm->exports.size(),
                pm->has_tls ? 1 : 0,
                pm->has_exceptions ? 1 : 0);
  }

  size_t total_unique_syms = 0;
  for (const auto& [dll, syms] : p.external_os_imports) {
    total_unique_syms += syms.size();
  }
  std::printf("\nExternal Win32 OS DLL Surface (%zu DLLs, %zu unique functions):\n",
              p.external_os_imports.size(), total_unique_syms);
  for (const auto& [dll, syms] : p.external_os_imports) {
    std::printf("  - %-24s : %3zu functions\n", dll.c_str(), syms.size());
    if (list_imports) {
      for (const auto& s : syms) {
        std::printf("      %s\n", s.c_str());
      }
    }
  }

  return 0;
}
