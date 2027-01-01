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

#include <argparse/argparse.hpp>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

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

fs::path default_save_root() {
  if (const char* env = std::getenv("URN_SAVE_DIR"); env && env[0]) {
    return fs::path(env);
  }
  if (const char* home = std::getenv("HOME"); home && home[0]) {
    return fs::path(home) / ".urn" / "saves";
  }
  return fs::temp_directory_path() / "urn_saves";
}

int run_doctor() {
  std::printf("Urn 0.1.0 Environment Diagnostics\n");
  std::printf("  CPU Backend   : %s\n", urn::cpu::backend().name());

  const char* dxvk_dirs[] = {"out/dxvk-native/lib", "../out/dxvk-native/lib", "."};
  fs::path found_dxvk;
  for (const char* d : dxvk_dirs) {
    if (fs::exists(fs::path(d) / "libdxvk_d3d11.so")) {
      std::error_code ec;
      found_dxvk = fs::canonical(d, ec);
      if (ec) found_dxvk = d;
      break;
    }
  }
  std::printf("  DXVK-Native   : %s\n", found_dxvk.empty() ? "NOT FOUND (run ./scripts/build-dxvk.sh)" : found_dxvk.c_str());
  if (!found_dxvk.empty()) {
    const char* libs[] = {"libdxvk_dxgi.so", "libdxvk_d3d11.so", "libdxvk_d3d9.so", "libdxvk_d3d8.so"};
    std::printf("  DXVK Libs     :");
    for (const char* l : libs) {
      std::printf(" %s[%s]", l, fs::exists(found_dxvk / l) ? "ok" : "missing");
    }
    std::printf("\n");
  }

  std::printf("  Redist (x64)  : %s (%s)\n",
              urn::redist::needs_bootstrap(false) ? "not cached (will auto-bootstrap)" : "ready",
              (urn::redist::default_sys32_dir() / "x64").c_str());
  std::printf("  Redist (x86)  : %s (%s)\n",
              urn::redist::needs_bootstrap(true) ? "not cached (will auto-bootstrap)" : "ready",
              (urn::redist::default_sys32_dir() / "x86").c_str());
  std::printf("  Core Fonts    : %s (%s)\n",
              urn::redist::needs_fonts() ? "not cached (will auto-bootstrap)" : "ready",
              urn::redist::default_fonts_dir().c_str());
  std::printf("  Save Root     : %s\n", default_save_root().c_str());
  const char* sdl_v = std::getenv("SDL_VIDEODRIVER");
  const char* sdl_a = std::getenv("SDL_AUDIODRIVER");
  std::printf("  SDL Drivers   : video=%s audio=%s\n",
              (sdl_v && *sdl_v) ? sdl_v : "auto",
              (sdl_a && *sdl_a) ? sdl_a : "auto");
  return 0;
}

int run_bootstrap_only() {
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

int run_self_test_cmd() {
  std::string report;
  bool ok = urn::tools::run_self_test_suite(&report);
  std::fputs(report.c_str(), stdout);
  return ok ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
  // Split `--` so guest CLI arguments are forwarded verbatim into Windows GetCommandLineA/W
  // without being interpreted by argparse.
  std::vector<std::string> host_args;
  std::vector<std::string> guest_args;
  host_args.reserve(static_cast<size_t>(argc));
  bool after_dd = false;
  for (int i = 0; i < argc; ++i) {
    if (!after_dd && i > 0 && std::string_view(argv[i]) == "--") {
      after_dd = true;
      continue;
    }
    if (after_dd) guest_args.emplace_back(argv[i]);
    else          host_args.emplace_back(argv[i]);
  }

  argparse::ArgumentParser program("urn-run", "0.1.0");
  program.add_description(
      "Run Windows PE32 / PE64 games natively on Linux and Android.\n"
      "Utility commands: `urn-run self-test`, `urn-run doctor` (see also `urn-inspect`, `urn-bootstrap`).\n"
      "Pass arguments to the Windows executable after `--` (e.g. `urn-run game.exe -- -windowed`).");

  program.add_argument("target")
      .help("Game directory, .exe path, or command (self-test | bootstrap | doctor)")
      .nargs(argparse::nargs_pattern::optional)
      .default_value(std::string{});

  program.add_argument("-s", "--save-dir")
      .help("Writable save, overlay, and log root directory")
      .metavar("DIR")
      .default_value(std::string{});
  program.add_argument("-f", "--fps")
      .help("Target FPS / VSync cap (0 = uncapped, default: 60)")
      .metavar("N")
      .scan<'i', int>();
  program.add_argument("--d3d9")
      .help("D3D9 backend: auto, dxvk, or gles3")
      .metavar("BACKEND")
      .choices("auto", "dxvk", "gles3");
  program.add_argument("--d3d9-gles3")
      .help("Alias for --d3d9 gles3")
      .flag();
  program.add_argument("--d3d9-dxvk")
      .help("Alias for --d3d9 dxvk")
      .flag();
  program.add_argument("--dxvk-hud")
      .help("Enable DXVK Vulkan HUD (e.g. fps,devinfo or full)")
      .metavar("OPTS")
      .default_value(std::string{});
  program.add_argument("--mute")
      .help("Disable audio output (SDL_AUDIODRIVER=dummy)")
      .flag();
  program.add_argument("--skip-inspect")
      .help("Skip pre-launch urn-inspect scan")
      .flag();
  program.add_argument("--bootstrap")
      .help("Force download/verification of Windows redists and core fonts")
      .flag();
  program.add_argument("--no-bootstrap")
      .help("Skip automatic redistributable and font bootstrapping")
      .flag();
  program.add_argument("--no-steam", "--no-steam-condenser")
      .help("Disable built-in offline Steam Condenser")
      .flag();
  program.add_argument("--steam-appid")
      .help("Override Steam AppID for Steam Condenser")
      .metavar("ID")
      .scan<'u', uint32_t>();
  program.add_argument("--steam-lang")
      .help("Override Steam language (e.g. english, japanese)")
      .metavar("LANG")
      .default_value(std::string{});
  program.add_argument("-t", "--trace")
      .help("Enable verbose Win32/VFS API trace logging")
      .flag();
  program.add_argument("--trace-all")
      .help("Log every Win32 API call without deduplication")
      .flag();
  program.add_argument("-p", "--profile")
      .help("Enable deep CPU & Win32/COM API profiler (writes urn_profile.txt)")
      .flag();
  program.add_argument("-m", "--mem-debug")
      .help("Enable Memory Leak Diagnostics (writes urn_mem.txt)")
      .flag();
  program.add_argument("--record")
      .help("Record gameplay video to MP4")
      .metavar("OUT.MP4")
      .default_value(std::string{});
  program.add_argument("--tas")
      .help("Run TAS automation script file or inline commands")
      .metavar("SCRIPT")
      .default_value(std::string{});
  program.add_argument("--self-test")
      .help("Run all 15 PE64 & PE32 runtime self-test suites")
      .flag();

  try {
    program.parse_args(host_args);
  } catch (const std::exception& err) {
    std::cerr << "urn-run: " << err.what() << "\n\n" << program.usage() << "\n";
    return 1;
  }

  std::string target_str = program.get<std::string>("target");
  bool run_self_test     = program.get<bool>("--self-test") || (target_str == "self-test");
  bool force_bootstrap   = program.get<bool>("--bootstrap");
  bool no_bootstrap      = program.get<bool>("--no-bootstrap");
  bool skip_inspect      = program.get<bool>("--skip-inspect");

  if (run_self_test) return run_self_test_cmd();
  if (target_str == "doctor") return run_doctor();
  if (target_str == "bootstrap" || (force_bootstrap && target_str.empty())) {
    return run_bootstrap_only();
  }

  if (target_str.empty()) {
    std::cerr << program << "\n";
    return 1;
  }

  if (program.get<bool>("--trace"))     urn::log::set_level(urn::log::Level::Trace);
  if (program.get<bool>("--trace-all")) urn::log::set_trace_all(true);
  if (program.get<bool>("--mute"))      setenv("SDL_AUDIODRIVER", "dummy", 1);

  if (auto d3d9 = program.present<std::string>("--d3d9")) {
    setenv("URN_D3D9_BACKEND", d3d9->c_str(), 1);
  } else if (program.get<bool>("--d3d9-gles3")) {
    setenv("URN_D3D9_BACKEND", "gles3", 1);
  } else if (program.get<bool>("--d3d9-dxvk")) {
    setenv("URN_D3D9_BACKEND", "dxvk", 1);
  }

  if (auto fps = program.present<int>("--fps")) {
    std::string fps_s = std::to_string(*fps);
    setenv("URN_FPS", fps_s.c_str(), 1);
  }

  if (std::string hud = program.get<std::string>("--dxvk-hud"); !hud.empty()) {
    setenv("DXVK_HUD", hud.c_str(), 1);
  }

  if (program.get<bool>("--no-steam")) {
    urn::win32::set_steam_condenser_enabled(false);
  }
  if (auto appid = program.present<uint32_t>("--steam-appid")) {
    urn::win32::set_steam_condenser_appid(*appid);
  }
  if (std::string lang = program.get<std::string>("--steam-lang"); !lang.empty()) {
    urn::win32::set_steam_condenser_language(lang);
  }

  if (std::string rec = program.get<std::string>("--record"); !rec.empty()) {
    urn::gpu::start_video_recording(rec, 60);
  }
  bool has_tas = false;
  if (std::string tas_s = program.get<std::string>("--tas"); !tas_s.empty()) {
    urn::tas::load_script(tas_s);
    has_tas = true;
  }

  bool enable_profile = program.get<bool>("--profile") ||
                        (std::getenv("URN_PROFILE") && std::getenv("URN_PROFILE")[0] == '1');
  bool enable_mem_debug = program.get<bool>("--mem-debug") ||
                          (std::getenv("URN_MEM_DEBUG") && std::getenv("URN_MEM_DEBUG")[0] == '1');

  fs::path target_path(target_str);
  fs::path cli_save_root(program.get<std::string>("--save-dir"));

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

  fs::path save_dir = (!cli_save_root.empty() ? cli_save_root : default_save_root()) / t.save_id;
  urn::win32::write_save_metadata(save_dir, t);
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
  rt.append_guest_args(guest_args);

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
