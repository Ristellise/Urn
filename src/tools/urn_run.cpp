#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/win64_ctx.hpp"
#include "gpu/dxvk_capture.hpp"
#include "scanner/game_scanner.hpp"
#include "tools/tas_driver.hpp"
#include "win32/runtime.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string_view>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: %s <game_folder> [--trace] [--record <out.mp4>] [--tas <script_or_inline>]\n", argv[0]);
    return 1;
  }

  fs::path game_dir = argv[1];
  for (int i = 2; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--trace") {
      urn::log::set_level(urn::log::Level::Trace);
    } else if (arg == "--record" && i + 1 < argc) {
      urn::gpu::start_video_recording(argv[++i], 60);
    } else if (arg == "--tas" && i + 1 < argc) {
      urn::tas::load_script(argv[++i]);
    }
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
  auto& rt = urn::win32::Runtime::instance();
  rt.init(p.root_dir, save_dir, p.company_name, p.product_name, p.main_exe, is_32bit);

  // Initialize CPU execution backend & main thread TEB BEFORE running any entry points!
  auto& be = urn::cpu::backend();
  be.init_process(is_32bit, 0);
  be.init_thread_teb64();
  if (is_32bit) {
    be.init_thread_teb32();
  }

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
