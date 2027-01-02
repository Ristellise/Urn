#include "common/log.hpp"
#include "common/utf.hpp"
#include "pe/pe_image.hpp"
#include "redist/redist_manager.hpp"
#include "scanner/game_scanner.hpp"
#include "runtime/runtime.hpp"
#include "omg64/bridge.hpp"

#include <argparse/argparse.hpp>

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string_view>
#include <vector>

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

bool is_dll_name_char(unsigned char c) {
  return std::isalnum(c) || c == '_' || c == '-' || c == '.';
}

bool is_managed_csharp_dll(std::string_view s) {
  return s.starts_with("unityengine.") || s.starts_with("unity.") ||
         s.starts_with("system.") || s.starts_with("microsoft.") ||
         s.starts_with("mono.") || s.starts_with("assembly-csharp") ||
         s == "mscorlib.dll" || s == "netstandard.dll" || s == "system.dll";
}

// Scans a PE binary for NUL-terminated ASCII & UTF-16LE `*.dll` string literals
// (catching LoadLibrary / GetModuleHandle / P/Invoke targets not in the static IAT).
void scan_dynamic_dll_strings(const fs::path& pe_path, std::set<std::string>& out_dlls) {
  std::ifstream in(pe_path, std::ios::binary);
  if (!in) return;
  std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const size_t n = buf.size();

  // ASCII `*.dll\0`
  for (size_t i = 4; i + 1 < n; ++i) {
    if (buf[i] == 0 && (buf[i - 1] == 'l' || buf[i - 1] == 'L') &&
        (buf[i - 2] == 'l' || buf[i - 2] == 'L') &&
        (buf[i - 3] == 'd' || buf[i - 3] == 'D') && buf[i - 4] == '.') {
      size_t start = i - 4;
      while (start > 0 && is_dll_name_char(buf[start - 1]) && (i - start) < 48) --start;
      if (i - start >= 6 && (start == 0 || !is_dll_name_char(buf[start - 1]))) {
        std::string s(reinterpret_cast<const char*>(buf.data() + start), i - start);
        s = urn::utf::ascii_lower(s);
        if (!is_managed_csharp_dll(s) && std::isalpha(static_cast<unsigned char>(s[0]))) {
          out_dlls.insert(std::move(s));
        }
      }
    }
  }

  // UTF-16LE `*.dll\0`
  for (size_t i = 8; i + 2 <= n; i += 2) {
    if (buf[i] == 0 && buf[i + 1] == 0 &&
        buf[i - 1] == 0 && (buf[i - 2] == 'l' || buf[i - 2] == 'L') &&
        buf[i - 3] == 0 && (buf[i - 4] == 'l' || buf[i - 4] == 'L') &&
        buf[i - 5] == 0 && (buf[i - 6] == 'd' || buf[i - 6] == 'D') &&
        buf[i - 7] == 0 && buf[i - 8] == '.') {
      size_t start = i - 8;
      while (start >= 2 && buf[start - 1] == 0 && is_dll_name_char(buf[start - 2]) && (i - start) < 96) {
        start -= 2;
      }
      if (i - start >= 12) {
        std::string s;
        for (size_t k = start; k < i; k += 2) s.push_back(static_cast<char>(buf[k]));
        s = urn::utf::ascii_lower(s);
        if (!is_managed_csharp_dll(s) && std::isalpha(static_cast<unsigned char>(s[0]))) {
          out_dlls.insert(std::move(s));
        }
      }
    }
  }
}

} // namespace

int main(int argc, char** argv) {
  argparse::ArgumentParser program("urn-inspect", "0.1.0");
  program.add_description("Inspect Windows PE32/PE64 game folders: detect engine, extract icon, and audit Win32 API coverage.");

  program.add_argument("game_folder")
      .help("Path to Windows game folder (optional with --audit-parity)")
      .default_value(std::string{});
  program.add_argument("--audit-parity")
      .help("Audit live 64-bit vs 32-bit Win32 API registration parity across Urn")
      .flag();
  program.add_argument("-v", "--verbose")
      .help("With --audit-parity, list every single-arch function name per DLL")
      .flag();
  program.add_argument("--max-64-only")
      .help("Fail with exit code 1 if non-exempt 64-bit-only exports exceed N (-1 = disabled)")
      .scan<'i', int>()
      .default_value(-1);
  program.add_argument("--max-32-only")
      .help("Fail with exit code 1 if non-exempt 32-bit-only exports exceed N (-1 = disabled)")
      .scan<'i', int>()
      .default_value(-1);
  program.add_argument("-o", "--extract-icon")
      .help("Extract the best executable icon to file")
      .metavar("OUT_PATH")
      .default_value(std::string{});
  program.add_argument("-i", "--list-imports")
      .help("List imported functions grouped by DLL")
      .flag();
  program.add_argument("-c", "--check-missing")
      .help("Check external Win32 API coverage against Urn")
      .flag();
  program.add_argument("-s", "--show-soft")
      .help("Show soft-stubbed APIs in addition to missing ones (implies --check-missing)")
      .flag();
  program.add_argument("-d", "--scan-dynamic")
      .help("Scan PE binaries for dynamically loaded *.dll string references")
      .flag();

  try {
    program.parse_args(argc, argv);
  } catch (const std::exception& err) {
    std::cerr << "urn-inspect: " << err.what() << "\n\n" << program.usage() << "\n";
    return 1;
  }

  bool audit_parity = program.get<bool>("--audit-parity");
  int  max_64_only  = program.get<int>("--max-64-only");
  int  max_32_only  = program.get<int>("--max-32-only");
  if (audit_parity) {
    auto is_internal = [](const std::string& fn) {
      return fn.starts_with("__");
    };
    auto canon_dll = [](const std::string& d) -> std::string {
      if (d == "steam_api64.dll" || d == "steam_api.dll") return "steam_api[64].dll";
      if (d == "ucrtbase.dll" || d.starts_with("api-ms-win-crt-")) return "msvcrt.dll";
      return d;
    };

    auto& rt = urn::win32::Runtime::instance();
    rt.init_for_audit();
    // Snapshot 64-bit registrations BEFORE init_wow32_for_audit() so 64-bit APIs
    // accidentally placed inside register_all_wow32_apis() are caught immediately!
    std::set<std::pair<std::string, std::string>> s64, s32;
    for (const auto& [d, f] : rt.list_registered_apis()) {
      if (!is_internal(f)) s64.emplace(canon_dll(d), f);
    }

    urn::win32::init_wow32_for_audit();
    for (const auto& [d, f] : urn::win32::list_wow32_apis()) {
      if (!is_internal(f)) s32.emplace(canon_dll(d), f);
    }

    auto is_exempt_dll_64 = [](const std::string&) {
      // ZERO 64-bit DLL exemptions!
      return false;
    };
    auto is_exempt_dll_32 = [](const std::string& d) {
      // Direct3D 8 (d3d8.dll) was legacy 32-bit Windows XP only (never shipped for 64-bit Windows).
      return d == "d3d8.dll";
    };
    // Genuinely single-architecture Windows SEH/unwind/FPU/mangled-C++ exports.
    auto is_arch_inherent_64 = [](const std::string& d, const std::string& fn) {
      if (d == "msvcrt.dll") {
        // x64-mangled operator new/delete (`PE` 64-bit ptr) & x64 setjmp intrinsics
        return (fn.starts_with("??") && fn.find("PE") != std::string::npos) ||
               fn == "_setjmp" || fn == "__intrinsic_setjmpex";
      }
      if (d != "ntdll.dll" && d != "kernel32.dll") return false;
      return fn == "RtlAddFunctionTable" || fn == "RtlDeleteFunctionTable" ||
             fn == "RtlInstallFunctionTableCallback" || fn == "RtlLookupFunctionEntry" ||
             fn == "RtlVirtualUnwind" || fn == "RtlUnwindEx" || fn == "RtlRestoreContext" ||
             fn == "RtlAddGrowableFunctionTable" || fn == "RtlDeleteGrowableFunctionTable" ||
             fn == "RtlGrowFunctionTable";
    };
    auto is_arch_inherent_32 = [](const std::string& d, const std::string& fn) {
      if (d == "msvcrt.dll") {
        // x86-32 mangled operator new/delete (`PAX`), x87 `_CI*`/`_ftol`/`_adjust_fdiv`, and x86 FS:[0] SEH/setjmp3
        return (fn.starts_with("??") && fn.find("PAX") != std::string::npos) ||
               fn.starts_with("_CI") || fn == "_EH_prolog" || fn == "_ftol" ||
               fn == "_adjust_fdiv" || fn == "_except_handler3" || fn == "_setjmp3" ||
               fn == "_iob";
      }
      return d == "ntdll.dll" && fn == "KiUserExceptionDispatcher";
    };

    std::map<std::string, std::vector<std::string>> only64, only32;
    size_t n_both = 0, n_only64 = 0, n_only32 = 0;
    for (const auto& k : s64) {
      if (s32.contains(k)) { ++n_both; }
      else if (!is_exempt_dll_64(k.first) && !is_arch_inherent_64(k.first, k.second)) {
        only64[k.first].push_back(k.second); ++n_only64;
      }
    }
    for (const auto& k : s32) {
      if (!s64.contains(k) && !is_exempt_dll_32(k.first) && !is_arch_inherent_32(k.first, k.second)) {
        only32[k.first].push_back(k.second); ++n_only32;
      }
    }

    bool verbose = program.get<bool>("--verbose");
    std::printf("=== Urn Live 64-bit <-> 32-bit Win32 API Parity Audit ===\n");
    std::printf("  Dual-ABI (both 64 & 32) : %zu\n", n_both);
    std::printf("  64-bit ONLY (non-exempt): %zu\n", n_only64);
    for (const auto& [d, v] : only64) {
      std::printf("    - %-22s: %zu\n", d.c_str(), v.size());
      if (verbose) {
        std::printf("        ");
        for (size_t i = 0; i < v.size(); ++i) std::printf("%s%s", i ? ", " : "", v[i].c_str());
        std::printf("\n");
      }
    }
    std::printf("  32-bit ONLY (non-exempt): %zu\n", n_only32);
    for (const auto& [d, v] : only32) {
      std::printf("    - %-22s: %zu\n", d.c_str(), v.size());
      if (verbose) {
        std::printf("        ");
        for (size_t i = 0; i < v.size(); ++i) std::printf("%s%s", i ? ", " : "", v[i].c_str());
        std::printf("\n");
      }
    }

    bool ok = true;
    if (max_64_only >= 0 && static_cast<int>(n_only64) > max_64_only) {
      std::fprintf(stderr, "PARITY GATE FAILED: 64-bit-only exports (%zu) exceeded ceiling (%d)!\n",
                   n_only64, max_64_only);
      ok = false;
    }
    if (max_32_only >= 0 && static_cast<int>(n_only32) > max_32_only) {
      std::fprintf(stderr, "PARITY GATE FAILED: 32-bit-only exports (%zu) exceeded ceiling (%d)!\n",
                   n_only32, max_32_only);
      ok = false;
    }
    return ok ? 0 : 1;
  }

  std::string folder_arg = program.get<std::string>("game_folder");
  if (folder_arg.empty()) {
    std::cerr << "urn-inspect: game_folder is required unless --audit-parity is passed.\n\n" << program.usage() << "\n";
    return 1;
  }
  fs::path game_dir(folder_arg);
  fs::path icon_out(program.get<std::string>("--extract-icon"));
  bool list_imports  = program.get<bool>("--list-imports");
  bool show_soft     = program.get<bool>("--show-soft");
  bool check_missing = program.get<bool>("--check-missing") || show_soft;
  bool scan_dynamic  = program.get<bool>("--scan-dynamic");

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

  std::printf("  Save ID      : %s\n", p.save_id.c_str());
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
  if (!check_missing) {
    for (const auto& [dll, syms] : p.external_os_imports) {
      std::printf("  - %-24s : %3zu functions\n", dll.c_str(), syms.size());
      if (list_imports) {
        for (const auto& s : syms) {
          std::printf("      %s\n", s.c_str());
        }
      }
    }
  } else {
    auto& rt = urn::win32::Runtime::instance();
    rt.init_for_audit();
    bool is_pe32_game = false;
    if (auto main_pe = urn::pe::parse_metadata(p.main_exe); main_pe && !main_pe->is_64bit) {
      is_pe32_game = true;
      urn::win32::init_wow32_for_audit();
      std::printf("  (Auditing 32-bit WoW32 API registry for PE32 binary)\n");
    }

    // Also map each (dll, func) -> which game PE modules import it
    std::map<std::pair<std::string, std::string>, std::set<std::string>> importers;
    for (const auto& mod : p.native_modules) {
      auto pm = urn::pe::parse_metadata(mod);
      if (!pm) continue;
      std::string mod_name = mod.filename().string();
      for (const auto& imp : pm->imports) {
        for (const auto& fn : imp.symbols) {
          std::string sym = fn.by_ordinal ? ("ord_" + std::to_string(fn.ordinal)) : fn.name;
          importers[{imp.dll_name_lower, sym}].insert(mod_name);
        }
      }
    }

    size_t total_impl = 0, total_soft = 0, total_miss = 0;
    std::map<std::string, std::vector<std::string>> missing_by_dll;
    std::map<std::string, std::vector<std::string>> soft_by_dll;

    std::map<std::string, std::set<std::string>> sys32_export_cache;
    auto has_sys32_export = [&](const std::string& raw_dll, const std::string& sym) -> bool {
      std::string target = raw_dll.starts_with("api-ms-win-crt-") ? "ucrtbase.dll" : raw_dll;
      auto it = sys32_export_cache.find(target);
      if (it == sys32_export_cache.end()) {
        std::set<std::string> exps;
        if (fs::path sp = urn::redist::resolve_sys32_dll(target, is_pe32_game); !sp.empty()) {
          if (auto pm = urn::pe::parse_metadata(sp)) {
            for (const auto& e : pm->exports) {
              if (!e.name.empty()) exps.insert(e.name);
              if (e.ordinal != 0) exps.insert("ord_" + std::to_string(e.ordinal));
            }
          }
        }
        it = sys32_export_cache.emplace(target, std::move(exps)).first;
      }
      return it->second.contains(sym);
    };

    for (const auto& [dll, syms] : p.external_os_imports) {
      size_t n_impl = 0, n_soft = 0, n_miss = 0;
      for (const auto& s : syms) {
        if (has_sys32_export(dll, s)) {
          ++n_impl;
          continue;
        }
        if (is_pe32_game) {
          if (urn::win32::has_wow32_api(dll, s)) {
            ++n_impl;
          } else {
            ++n_miss;
            missing_by_dll[dll].push_back(s);
          }
          continue;
        }
        auto st = rt.query_api_status(dll, s);
        if (st == urn::win32::ApiStatus::Implemented) {
          ++n_impl;
        } else if (st == urn::win32::ApiStatus::SoftStub) {
          ++n_soft;
          soft_by_dll[dll].push_back(s);
        } else {
          ++n_miss;
          missing_by_dll[dll].push_back(s);
        }
      }
      total_impl += n_impl;
      total_soft += n_soft;
      total_miss += n_miss;
      std::printf("  - %-24s : %3zu total  (%3zu impl, %3zu soft, %3zu MISSING)\n",
                  dll.c_str(), syms.size(), n_impl, n_soft, n_miss);
    }

    double pct = total_unique_syms
        ? (100.0 * static_cast<double>(total_impl + total_soft) / static_cast<double>(total_unique_syms))
        : 100.0;
    std::printf("\nSummary: %zu/%zu covered (%.1f%%) — %zu implemented, %zu soft-stubbed, %zu MISSING\n",
                total_impl + total_soft, total_unique_syms, pct, total_impl, total_soft, total_miss);

    if (!missing_by_dll.empty()) {
      std::printf("\nMissing (AbortOnCall) Imports:\n");
      for (const auto& [dll, funcs] : missing_by_dll) {
        std::printf("  [%s] (%zu)\n", dll.c_str(), funcs.size());
        for (const auto& fn : funcs) {
          std::printf("    - %-42s", fn.c_str());
          if (auto it = importers.find({dll, fn}); it != importers.end()) {
            std::printf("  (");
            bool first = true;
            for (const auto& m : it->second) {
              if (!first) std::printf(", ");
              std::printf("%s", m.c_str());
              first = false;
            }
            std::printf(")");
          }
          std::printf("\n");
        }
      }
    }

    if (show_soft && !soft_by_dll.empty()) {
      std::printf("\nSoft-Stubbed Imports:\n");
      for (const auto& [dll, funcs] : soft_by_dll) {
        std::printf("  [%s] (%zu)\n", dll.c_str(), funcs.size());
        for (const auto& fn : funcs) {
          std::printf("    - %s\n", fn.c_str());
        }
      }
    }
  }

  if (scan_dynamic) {
    auto& rt = urn::win32::Runtime::instance();
    rt.init_for_audit();
    bool is_pe32_dyn = false;
    if (auto main_pe = urn::pe::parse_metadata(p.main_exe); main_pe && !main_pe->is_64bit) {
      is_pe32_dyn = true;
      urn::win32::init_wow32_for_audit();
    }

    std::set<std::string> bundled_dlls;
    std::map<std::string, std::set<std::string>> delay_by_dll;
    std::map<std::string, std::set<std::string>> dyn_refs; // dll_lower -> referencing modules
    for (const auto& mod : p.native_modules) {
      bundled_dlls.insert(urn::utf::ascii_lower(mod.filename().string()));
      auto pm = urn::pe::parse_metadata(mod);
      if (pm) {
        for (const auto& dimp : pm->delay_imports) {
          for (const auto& sym : dimp.symbols) {
            std::string nm = sym.by_ordinal ? ("ord_" + std::to_string(sym.ordinal)) : sym.name;
            delay_by_dll[dimp.dll_name_lower].insert(nm);
          }
        }
      }
      std::set<std::string> found;
      scan_dynamic_dll_strings(mod, found);
      std::string mname = mod.filename().string();
      for (const auto& d : found) {
        dyn_refs[d].insert(mname);
      }
    }

    if (!delay_by_dll.empty()) {
      std::printf("\nDelay-Load Imports:\n");
      for (const auto& [dll, syms] : delay_by_dll) {
        std::printf("  [%s] (%zu)\n", dll.c_str(), syms.size());
        for (const auto& s : syms) {
          if (is_pe32_dyn) {
            std::printf("    [%s] %s\n", urn::win32::has_wow32_api(dll, s) ? "IMPL" : "MISS", s.c_str());
            continue;
          }
          auto st = rt.query_api_status(dll, s);
          const char* tag = (st == urn::win32::ApiStatus::Implemented) ? "IMPL"
                          : (st == urn::win32::ApiStatus::SoftStub)    ? "SOFT" : "MISS";
          std::printf("    [%s] %s\n", tag, s.c_str());
        }
      }
    }

    std::printf("\nDynamic LoadLibrary / String DLL References (%zu unique):\n", dyn_refs.size());
    for (const auto& [dll, mods] : dyn_refs) {
      bool handled = is_pe32_dyn ? (urn::win32::has_wow32_dll(dll) || rt.has_dll_handler(dll))
                                 : rt.has_dll_handler(dll);
      const char* status = bundled_dlls.contains(dll) ? "BUNDLED  "
                         : handled                    ? "HANDLED  "
                                                      : "UNHANDLED";
      std::printf("  [%s] %-36s (", status, dll.c_str());
      bool first = true;
      for (const auto& m : mods) {
        if (!first) std::printf(", ");
        std::printf("%s", m.c_str());
        first = false;
      }
      std::printf(")\n");
    }
  }

  return 0;
}
