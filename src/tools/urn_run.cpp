#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "common/mem_debug.hpp"
#include "common/perf_stats.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/win64_ctx.hpp"
#include "ashes/gpu/dxvk_capture.hpp"
#include "redist/redist_manager.hpp"
#include "tools/self_test.hpp"
#include "tools/tas_driver.hpp"
#include "runtime/runtime.hpp"
#include "ashes/steam/steam_condenser.hpp"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace fs = std::filesystem;

namespace {

void run_prelaunch_inspect(const char* argv0, const fs::path& root_dir) {
  std::error_code ec;
  fs::path self_exe = fs::read_symlink("/proc/self/exe", ec);
  if (ec || self_exe.empty()) self_exe = fs::path(argv0 ? argv0 : "");
  fs::path inspect_bin = self_exe.parent_path() / "urn-inspect";
  if (::access(inspect_bin.c_str(), X_OK) != 0) return;

  int pipefd[2] = {-1, -1};
  if (::pipe2(pipefd, O_CLOEXEC) != 0) return;

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

  std::string bin_s  = inspect_bin.string();
  std::string root_s = root_dir.string();
  char arg_chk[]     = "--check-missing";
  char* child_argv[] = {bin_s.data(), root_s.data(), arg_chk, nullptr};

  pid_t pid = 0;
  int rc = ::posix_spawn(&pid, bin_s.c_str(), &actions, nullptr, child_argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(pipefd[1]);
  if (rc != 0) {
    ::close(pipefd[0]);
    return;
  }

  std::string captured;
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
    if (n <= 0) break;
    captured.append(buf, static_cast<size_t>(n));
  }
  ::close(pipefd[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);

  size_t pos = 0;
  while (pos < captured.size()) {
    size_t nl = captured.find('\n', pos);
    std::string_view line = (nl == std::string::npos)
        ? std::string_view(captured).substr(pos)
        : std::string_view(captured).substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (!line.empty()) {
      URN_INFO("inspect", "%.*s", static_cast<int>(line.size()), line.data());
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
        "Usage: %s <game_folder_or_exe> [--save-dir <dir>] [--skip-inspect] [--trace] [--record <out.mp4>] [--tas <script_or_inline>] [--bootstrap] [--no-bootstrap]\n",
        argv[0]);
    return 1;
  }

  fs::path target_path;
  fs::path cli_save_root;
  bool skip_inspect = false;
  bool force_bootstrap = false;
  bool no_bootstrap = false;
  bool run_self_test = false;
  bool has_tas = false;
  bool enable_profile = (std::getenv("URN_PROFILE") && std::getenv("URN_PROFILE")[0] == '1');
  bool enable_mem_debug = (std::getenv("URN_MEM_DEBUG") && std::getenv("URN_MEM_DEBUG")[0] == '1');
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--trace") {
      urn::log::set_level(urn::log::Level::Trace);
    } else if (arg == "--trace-all") {
      urn::log::set_trace_all(true);
    } else if (arg == "--profile") {
      enable_profile = true;
    } else if (arg == "--mem-debug") {
      enable_mem_debug = true;
    } else if (arg == "--d3d9-gles3") {
      setenv("URN_D3D9_BACKEND", "gles3", 1);
    } else if (arg == "--d3d9-dxvk") {
      setenv("URN_D3D9_BACKEND", "dxvk", 1);
    } else if (arg == "--skip-inspect") {
      skip_inspect = true;
    } else if (arg == "--self-test") {
      run_self_test = true;
    } else if (arg == "--save-dir" && i + 1 < argc) {
      cli_save_root = argv[++i];
    } else if (arg == "--record" && i + 1 < argc) {
      urn::gpu::start_video_recording(argv[++i], 60);
    } else if (arg == "--tas" && i + 1 < argc) {
      urn::tas::load_script(argv[++i]);
      has_tas = true;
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
    } else if (target_path.empty() && !arg.starts_with("--")) {
      target_path = argv[i];
    }
  }

  if (run_self_test) {
    std::string report;
    bool ok = urn::tools::run_self_test_suite(&report);
    std::fputs(report.c_str(), stdout);
    return ok ? 0 : 1;
  }

  if (force_bootstrap && target_path.empty()) {
    std::string berr;
    bool ok64 = urn::redist::ensure_bootstrapped(false, &berr);
    bool ok32 = urn::redist::ensure_bootstrapped(true, &berr);
    if (!ok64 || !ok32) {
      URN_ERROR("run", "Redist bootstrap failed: %s", berr.c_str());
      return 1;
    }
    urn::redist::ensure_fonts(&berr);
    URN_INFO("run", "Redistributables ready in %s (fonts: %s)",
             urn::redist::default_sys32_dir().string().c_str(),
             urn::redist::default_fonts_dir().string().c_str());
    return 0;
  }

  if (target_path.empty()) {
    std::fprintf(stderr,
        "Usage: %s <game_folder_or_exe> [--save-dir <dir>] [--skip-inspect] [--trace] [--record <out.mp4>] [--tas <script_or_inline>] [--bootstrap] [--no-bootstrap]\n",
        argv[0]);
    return 1;
  }

  std::string err;
  auto tgt_opt = urn::win32::resolve_launch_target(target_path, &err);
  if (!tgt_opt) {
    URN_ERROR("run", "Failed to resolve '%s': %s", target_path.string().c_str(), err.c_str());
    return 1;
  }
  const auto& t = *tgt_opt;

  if (t.arch != urn::pe::Arch::X86_64 && t.arch != urn::pe::Arch::X86) {
    URN_ERROR("run", "Only x86 (PE32) and x86_64 (PE32+) executables are supported.");
    return 1;
  }
  const bool is_32bit = (t.arch == urn::pe::Arch::X86);
  const char* arch_tag = is_32bit ? "PE32 x86" : "PE32+ x86_64";

  if (!no_bootstrap && (force_bootstrap || urn::redist::needs_bootstrap(is_32bit))) {
    std::string berr;
    if (!urn::redist::ensure_bootstrapped(is_32bit, &berr)) {
      URN_WARN("run", "Auto-bootstrap of Windows redistributables failed (%s); continuing anyway.", berr.c_str());
    }
  }
  if (!no_bootstrap && (force_bootstrap || urn::redist::needs_fonts())) {
    std::string ferr;
    if (!urn::redist::ensure_fonts(&ferr)) {
      URN_WARN("run", "Auto-bootstrap of core replacement fonts incomplete (%s); falling back to system fonts.", ferr.c_str());
    }
  }

  const char* env_save = std::getenv("URN_SAVE_DIR");
  fs::path save_dir = !cli_save_root.empty()
      ? (cli_save_root / t.product_name)
      : ((env_save && env_save[0])
          ? (fs::path(env_save) / t.product_name)
          : (fs::temp_directory_path() / "urn_saves" / t.product_name));
  urn::log::open_log_file(save_dir / "urn_latest.log");
  urn::perf::set_profile_output_path((save_dir / "urn_profile.txt").string());
  urn::memdbg::set_output_path((save_dir / "urn_mem.txt").string());
  if (enable_profile) {
    urn::perf::set_deep_profile(true);
    urn::perf::start_cli_profile_reporter();
  }
  if (enable_mem_debug) {
    urn::memdbg::set_enabled(true);
  }
  URN_INFO("run", "Session log: %s (backend=%s)",
           (save_dir / "urn_latest.log").string().c_str(), urn::cpu::backend().name());

  if (!skip_inspect) {
    run_prelaunch_inspect(argv[0], t.root_dir);
  }

  if (!std::getenv("DXVK_CONFIG") && !has_tas) {
    const char* env_fps = std::getenv("URN_FPS");
    int fps_cap = (env_fps && env_fps[0]) ? std::atoi(env_fps) : -1;
    if (fps_cap != 0) {
      std::string cfg = "d3d9.presentInterval = 1; dxgi.syncInterval = 1";
      if (fps_cap > 0) cfg += "; dxvk.maxFrameRate = " + std::to_string(fps_cap);
      setenv("DXVK_CONFIG", cfg.c_str(), 0);
    }
  }

  URN_INFO("run", "Launching %s [%s] (%s)",
           t.product_name.c_str(),
           arch_tag,
           t.main_exe.filename().string().c_str());

  urn::crash::configure(
      save_dir / "crashes",
      t.product_name,
      arch_tag,
      t.main_exe.filename().string());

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
  rt.init(t.root_dir, save_dir, t.company_name, t.product_name, t.main_exe, is_32bit);

  std::string exe_win_path = rt.vfs.to_win_path(t.main_exe);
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
