#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/win64_ctx.hpp"
#include "gpu/dxvk_capture.hpp"
#include "redist/redist_manager.hpp"
#include "scanner/game_scanner.hpp"
#include "tools/self_test.hpp"
#include "tools/tas_driver.hpp"
#include "runtime/runtime.hpp"
#include "dlls/steam/steam_condenser.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string_view>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: %s <game_folder> [--trace] [--record <out.mp4>] [--tas <script_or_inline>] [--bootstrap] [--no-bootstrap]\n", argv[0]);
    return 1;
  }

  fs::path game_dir;
  bool force_bootstrap = false;
  bool no_bootstrap = false;
  bool run_self_test = false;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--trace") {
      urn::log::set_level(urn::log::Level::Trace);
    } else if (arg == "--self-test") {
      run_self_test = true;
    } else if (arg == "--record" && i + 1 < argc) {
      urn::gpu::start_video_recording(argv[++i], 60);
    } else if (arg == "--tas" && i + 1 < argc) {
      urn::tas::load_script(argv[++i]);
    } else if (arg == "--bootstrap") {
      force_bootstrap = true;
    } else if (arg == "--no-bootstrap") {
      no_bootstrap = true;
    } else if (arg == "--no-steam-condenser") {
      urn::win32::set_steam_condenser_enabled(false);
    } else if (arg == "--steam-lang" && i + 1 < argc) {
      urn::win32::set_steam_condenser_language(argv[++i]);
    } else if (arg == "--steam-appid" && i + 1 < argc) {
      urn::win32::set_steam_condenser_appid(static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10)));
    } else if (game_dir.empty() && !arg.starts_with("--")) {
      game_dir = argv[i];
    }
  }

  if (run_self_test) {
    std::string report;
    bool ok = urn::tools::run_self_test_suite(&report);
    std::fputs(report.c_str(), stdout);
    return ok ? 0 : 1;
  }

  if (force_bootstrap && game_dir.empty()) {
    std::string berr;
    bool ok64 = urn::redist::ensure_bootstrapped(false, &berr);
    bool ok32 = urn::redist::ensure_bootstrapped(true, &berr);
    if (!ok64 || !ok32) {
      URN_ERROR("run", "Redist bootstrap failed: %s", berr.c_str());
      return 1;
    }
    URN_INFO("run", "Redistributables ready in %s", urn::redist::default_sys32_dir().string().c_str());
    return 0;
  }

  if (game_dir.empty()) {
    std::fprintf(stderr, "Usage: %s <game_folder> [--trace] [--record <out.mp4>] [--tas <script_or_inline>] [--bootstrap] [--no-bootstrap]\n", argv[0]);
    return 1;
  }

  std::string err;
  auto prof_opt = urn::scanner::scan_game_folder(game_dir, &err);
  if (!prof_opt) {
    URN_ERROR("run", "Failed to scan '%s': %s", game_dir.string().c_str(), err.c_str());
    return 1;
  }
  const auto& p = *prof_opt;

  if (p.arch != urn::pe::Arch::X86_64 && p.arch != urn::pe::Arch::X86) {
    URN_ERROR("run", "Only x86 (PE32) and x86_64 (PE32+) games are supported right now.");
    return 1;
  }
  const bool is_32bit = (p.arch == urn::pe::Arch::X86);

  if (!no_bootstrap && (force_bootstrap || urn::redist::needs_bootstrap(is_32bit))) {
    std::string berr;
    if (!urn::redist::ensure_bootstrapped(is_32bit, &berr)) {
      URN_WARN("run", "Auto-bootstrap of Windows redistributables failed (%s); continuing anyway.", berr.c_str());
    }
  }

  URN_INFO("run", "Launching %s [%s %s] (%s)",
           p.product_name.c_str(),
           urn::scanner::engine_kind_name(p.engine),
           p.engine_version.c_str(),
           p.main_exe.filename().string().c_str());

  // Route all saves/temp writes outside the game directory (keeping .tmp/ read-only)
  const char* env_save = std::getenv("URN_SAVE_DIR");
  fs::path save_dir = (env_save && env_save[0])
      ? (fs::path(env_save) / p.product_name)
      : (fs::temp_directory_path() / "urn_saves" / p.product_name);
  urn::log::open_log_file(save_dir / "urn_latest.log");
  URN_INFO("run", "Session log: %s (backend=%s)",
           (save_dir / "urn_latest.log").string().c_str(), urn::cpu::backend().name());

  urn::crash::configure(
      save_dir / "crashes",
      p.product_name,
      std::string(urn::scanner::engine_kind_name(p.engine)) + " " + p.engine_version,
      p.main_exe.filename().string());

  urn::cpu::install_exception_handlers();
  auto& be = urn::cpu::backend();
  be.init_process(is_32bit, 0);
  be.init_thread_teb64();
  if (is_32bit) {
    be.init_thread_teb32();
  }

  auto& rt = urn::win32::Runtime::instance();
  rt.set_host_argv(argc, argv);
  if (const char* chain_exe = std::getenv("URN_CHAIN_EXE"); chain_exe && chain_exe[0]) {
    const char* chain_name = std::getenv("URN_CHAIN_NAME");
    rt.set_main_exe_override(fs::path(chain_exe), (chain_name && chain_name[0]) ? chain_name : "");
    unsetenv("URN_CHAIN_EXE");
    unsetenv("URN_CHAIN_NAME");
  }
  rt.init(p.root_dir, save_dir, p.company_name, p.product_name, p.main_exe, is_32bit);

  std::string exe_win_path = rt.vfs.to_win_path(p.main_exe);
  auto* main_mod = rt.load_module(exe_win_path, /*run_dll_main=*/true);
  if (!main_mod) {
    URN_ERROR("run", "Failed to load main executable '%s'", exe_win_path.c_str());
    return 1;
  }

  if (main_mod->entry_rva == 0) {
    URN_ERROR("run", "Main module has no entry point RVA!");
    return 1;
  }

  if (is_32bit) {
    uint32_t entry32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(main_mod->base)) + main_mod->entry_rva;
    URN_INFO("run", "Entering 32-bit guest (%s) for %s @ 0x%08x (RVA 0x%x)...",
             be.name(), main_mod->name.c_str(), entry32, main_mod->entry_rva);
    uint32_t rc = be.call_guest32(entry32, nullptr, 0);
    URN_INFO("run", "%s 32-bit entry returned %u", main_mod->name.c_str(), rc);
    return static_cast<int32_t>(rc);
  }

  uint64_t entry64 = reinterpret_cast<uint64_t>(main_mod->base + main_mod->entry_rva);
  URN_INFO("run", "Jumping into %s entry point @ 0x%llx (RVA 0x%x, backend=%s)...",
           main_mod->name.c_str(), static_cast<unsigned long long>(entry64), main_mod->entry_rva, be.name());

  int32_t rc = static_cast<int32_t>(be.call_guest64(entry64));
  URN_INFO("run", "%s entry returned %d", main_mod->name.c_str(), rc);
  return rc;
}
