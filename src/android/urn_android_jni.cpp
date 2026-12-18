#ifdef __ANDROID__
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win64_ctx.hpp"
#include "pe/pe_image.hpp"
#include "scanner/game_scanner.hpp"
#include "tools/self_test.hpp"
#include "ashes/input/input_sdl.hpp"
#include "runtime/runtime.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <jni.h>
#include <sys/system_properties.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
std::string get_android_prop(const char* key) {
  char val[PROP_VALUE_MAX]{};
  int n = __system_property_get(key, val);
  return (n > 0) ? std::string(val, static_cast<size_t>(n)) : std::string();
}

void start_stderr_logcat_forwarder() {
  static std::once_flag s_once;
  std::call_once(s_once, [] {
    int fds[2]{-1, -1};
    if (pipe(fds) != 0) return;
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    std::thread([rfd = fds[0]] {
      char buf[1024];
      std::string line;
      int presenter_lines = 0;
      for (;;) {
        ssize_t n = read(rfd, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
          if (buf[i] == '\n') {
            if (!line.empty()) {
              bool is_pres = (line.find("Presenter:") != std::string::npos ||
                              line.find("  Format:") != std::string::npos ||
                              line.find("  Color space:") != std::string::npos ||
                              line.find("  Present mode:") != std::string::npos ||
                              line.find("  Buffer size:") != std::string::npos ||
                              line.find("  Image count:") != std::string::npos ||
                              line.find("  Timing:") != std::string::npos);
              if (line[0] != '[' && (!is_pres || ++presenter_lines <= 16)) {
                __android_log_print(ANDROID_LOG_INFO, "UrnDxvk", "%s", line.c_str());
              }
              line.clear();
            }
          } else if (buf[i] != '\r') {
            if (line.size() < 900) line.push_back(buf[i]);
          }
        }
      }
      close(rfd);
    }).detach();
  });
}
std::mutex g_launch_mtx;
struct LaunchSettings {
  int target_fps = 60;
  int render_height = 1080;
  bool trace_logs = false;
  bool dxvk_hud = false;
  bool mute_audio = false;
  bool deep_profile = false;
  bool spin_pace = true;
  std::string d3d9_backend = "auto";
};
LaunchSettings g_settings;
std::string g_pending_game_dir;
std::string g_pending_save_root;

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out.push_back(c);
  }
  return out;
}
} // namespace

extern "C" {

// Scans a game folder and returns compact JSON metadata (and optionally extracts .ico to iconOutPath).
JNIEXPORT jstring JNICALL
Java_moe_shinon71_urn_UrnNative_nativeScanGame(JNIEnv* env, jclass, jstring jGameDir, jstring jIconOut) {
  const char* c_dir = jGameDir ? env->GetStringUTFChars(jGameDir, nullptr) : nullptr;
  const char* c_ico = jIconOut ? env->GetStringUTFChars(jIconOut, nullptr) : nullptr;
  std::string dir_s = c_dir ? c_dir : "";
  std::string ico_s = c_ico ? c_ico : "";
  if (c_dir) env->ReleaseStringUTFChars(jGameDir, c_dir);
  if (c_ico) env->ReleaseStringUTFChars(jIconOut, c_ico);

  std::string err;
  auto prof = urn::scanner::scan_game_folder(dir_s, &err);
  if (!prof) {
    std::string res = "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}";
    return env->NewStringUTF(res.c_str());
  }

  bool has_icon = false;
  if (!ico_s.empty()) {
    if (auto ico = urn::pe::extract_best_icon(prof->main_exe); ico && !ico->bytes.empty()) {
      std::ofstream out(ico_s, std::ios::binary);
      if (out) {
        out.write(reinterpret_cast<const char*>(ico->bytes.data()), static_cast<std::streamsize>(ico->bytes.size()));
        has_icon = static_cast<bool>(out);
      }
    }
  }

  std::string arch = (prof->arch == urn::pe::Arch::X86_64) ? "x86_64"
                   : (prof->arch == urn::pe::Arch::X86)    ? "x86"
                                                           : "unknown";
  std::string res =
      "{\"ok\":true"
      ",\"product\":\"" + json_escape(prof->product_name) + "\""
      ",\"company\":\"" + json_escape(prof->company_name) + "\""
      ",\"engine\":\"" + json_escape(urn::scanner::engine_kind_name(prof->engine)) + "\""
      ",\"version\":\"" + json_escape(prof->engine_version) + "\""
      ",\"arch\":\"" + arch + "\""
      ",\"exe\":\"" + json_escape(prof->main_exe.filename().string()) + "\""
      ",\"hasIcon\":" + std::string(has_icon ? "true" : "false") +
      "}";
  return env->NewStringUTF(res.c_str());
}

// Configures the target game, writable save root, and runtime settings before SDL_main().
JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeSetLaunchConfig(JNIEnv* env, jclass,
                                                      jstring jGameDir, jstring jSaveRoot,
                                                      jint targetFps, jint renderHeight,
                                                      jboolean traceLogs,
                                                      jboolean dxvkHud, jboolean muteAudio,
                                                      jboolean deepProfile, jboolean spinPace,
                                                      jstring jD3d9Backend) {
  const char* c_dir  = jGameDir  ? env->GetStringUTFChars(jGameDir, nullptr)  : nullptr;
  const char* c_save = jSaveRoot ? env->GetStringUTFChars(jSaveRoot, nullptr) : nullptr;
  const char* c_d3d9 = jD3d9Backend ? env->GetStringUTFChars(jD3d9Backend, nullptr) : nullptr;
  {
    std::lock_guard<std::mutex> lk(g_launch_mtx);
    g_pending_game_dir  = c_dir  ? c_dir  : "";
    g_pending_save_root = c_save ? c_save : "";
    g_settings.target_fps    = targetFps;
    g_settings.render_height = renderHeight;
    g_settings.trace_logs    = (traceLogs == JNI_TRUE);
    g_settings.dxvk_hud      = (dxvkHud == JNI_TRUE);
    g_settings.mute_audio    = (muteAudio == JNI_TRUE);
    g_settings.deep_profile  = (deepProfile == JNI_TRUE);
    g_settings.spin_pace     = (spinPace == JNI_TRUE);
    g_settings.d3d9_backend  = (c_d3d9 && *c_d3d9) ? c_d3d9 : "auto";
  }
  if (c_dir)  env->ReleaseStringUTFChars(jGameDir, c_dir);
  if (c_save) env->ReleaseStringUTFChars(jSaveRoot, c_save);
  if (c_d3d9) env->ReleaseStringUTFChars(jD3d9Backend, c_d3d9);
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeSetLaunchTarget(JNIEnv* env, jclass cls, jstring jGameDir, jstring jSaveRoot) {
  Java_moe_shinon71_urn_UrnNative_nativeSetLaunchConfig(
      env, cls, jGameDir, jSaveRoot, 60, 1080, JNI_FALSE, JNI_FALSE, JNI_FALSE, JNI_FALSE, JNI_TRUE, nullptr);
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeSetDeepProfile(JNIEnv*, jclass, jboolean enabled) {
  urn::perf::set_deep_profile(enabled == JNI_TRUE);
  if (enabled == JNI_FALSE) urn::perf::dump_profile_report();
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeInjectKey(JNIEnv*, jclass, jint vk, jboolean pressed) {
  urn::win32::inject_virtual_key(static_cast<uint8_t>(vk & 0xFF), pressed == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeInjectMouseButton(JNIEnv*, jclass, jint button, jboolean pressed) {
  urn::win32::inject_virtual_mouse_button(button, pressed == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeInjectMouseDelta(JNIEnv*, jclass, jint dx, jint dy) {
  urn::win32::inject_virtual_mouse_delta(dx, dy);
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeInjectMouseWheel(JNIEnv*, jclass, jint delta) {
  urn::win32::inject_virtual_mouse_wheel(static_cast<int16_t>(delta));
}

JNIEXPORT void JNICALL
Java_moe_shinon71_urn_UrnNative_nativeSetVirtualGamepad(JNIEnv*, jclass,
                                                        jboolean active, jint buttons,
                                                        jint lt, jint rt,
                                                        jint lx, jint ly, jint rx, jint ry) {
  urn::win32::set_virtual_gamepad_state(
      active == JNI_TRUE,
      static_cast<uint16_t>(buttons & 0xFFFF),
      static_cast<uint8_t>(lt & 0xFF),
      static_cast<uint8_t>(rt & 0xFF),
      static_cast<int16_t>(lx), static_cast<int16_t>(ly),
      static_cast<int16_t>(rx), static_cast<int16_t>(ry));
}

JNIEXPORT jboolean JNICALL
Java_moe_shinon71_urn_UrnNative_nativeIsRelativeMouseMode(JNIEnv*, jclass) {
  return urn::win32::is_relative_mouse_mode() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_moe_shinon71_urn_UrnNative_nativeHasPhysicalGamepad(JNIEnv*, jclass) {
  return urn::win32::has_physical_gamepad() ? JNI_TRUE : JNI_FALSE;
}

// Entry point invoked by SDLActivity on the dedicated native SDL thread!
int SDL_main(int argc, char* argv[]) {
  std::string game_dir, save_root;
  LaunchSettings cfg;
  {
    std::lock_guard<std::mutex> lk(g_launch_mtx);
    game_dir = g_pending_game_dir;
    save_root = g_pending_save_root;
    cfg = g_settings;
  }
  if (game_dir.empty() && argc >= 2 && argv[1]) {
    game_dir = argv[1];
  }
  if (game_dir.empty()) {
    __android_log_print(ANDROID_LOG_ERROR, "Urn", "SDL_main called without a game directory!");
    return 1;
  }

  if (cfg.trace_logs) urn::log::set_level(urn::log::Level::Trace);
  SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
  SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");
  SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
  // Avoid 2ms (500 Hz) AAudio MMAP low-latency bursts on Android: use a smooth ~21ms buffer
  // so DirectSound/WASAPI callbacks don't thrash CPU/mutexes or trigger thermal throttling.
  SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, "0");
  SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
  std::string prop_prof      = get_android_prop("debug.urn.prof");
  std::string prop_fps       = get_android_prop("debug.urn.fps");
  std::string prop_spin      = get_android_prop("debug.urn.spin_pace");
  std::string prop_dxvk_log  = get_android_prop("debug.urn.dxvk_log");
  std::string prop_dxvk_cfg  = get_android_prop("debug.urn.dxvk_cfg");
  std::string prop_dxvk_cfg2 = get_android_prop("debug.urn.dxvk_cfg2");
  std::string prop_d3d_diag  = get_android_prop("debug.urn.d3d11_diag");
  std::string prop_stall_tr  = get_android_prop("debug.urn.trace_stall");

  std::string fps_str = !prop_fps.empty() ? prop_fps : std::to_string(cfg.target_fps);
  setenv("URN_FPS", fps_str.c_str(), 1);
  setenv("URN_SPIN_PACE", !prop_spin.empty() ? prop_spin.c_str() : (cfg.spin_pace ? "1" : "0"), 1);
  setenv("URN_D3D9_BACKEND", cfg.d3d9_backend.empty() ? "auto" : cfg.d3d9_backend.c_str(), 1);
  if (prop_d3d_diag == "1") setenv("URN_D3D11_DIAG", "1", 1);
  if (prop_stall_tr == "1") setenv("URN_TRACE_STALL", "1", 1);
  if (cfg.render_height > 0) {
    std::string vh_str = std::to_string(cfg.render_height);
    setenv("URN_VIRTUAL_HEIGHT", vh_str.c_str(), 1);
  } else {
    unsetenv("URN_VIRTUAL_HEIGHT");
  }
  if (cfg.dxvk_hud) setenv("DXVK_HUD", "fps,devinfo,api", 1);
  if (cfg.mute_audio) setenv("SDL_AUDIODRIVER", "dummy", 1);
  if (!save_root.empty()) setenv("URN_SAVE_DIR", save_root.c_str(), 1);

  std::string err;
  auto tgt_opt = urn::win32::resolve_launch_target(game_dir, &err);
  if (!tgt_opt) {
    __android_log_print(ANDROID_LOG_ERROR, "Urn", "resolve_launch_target failed: %s", err.c_str());
    return 1;
  }
  const auto& p = *tgt_opt;
  const bool is_32bit = (p.arch == urn::pe::Arch::X86);
  const char* arch_tag = is_32bit ? "PE32 x86" : "PE32+ x86_64";

  namespace fs = std::filesystem;
  fs::path save_dir = save_root.empty()
      ? (fs::path("/data/local/tmp/urn_saves") / p.product_name)
      : (fs::path(save_root) / p.product_name);
  // Keep DXVK pipeline/shader cache on fast internal app cache; purge any legacy duplicate f2fs_assets!
  fs::path app_cache = "/data/data/moe.shinon71.urn/cache";
  fs::path dxvk_cache = app_cache / "dxvk" / p.product_name;
  std::error_code ec;
  fs::remove_all(app_cache / "f2fs_assets", ec);
  fs::create_directories(dxvk_cache, ec);
  start_stderr_logcat_forwarder();
  setenv("DXVK_STATE_CACHE_PATH", dxvk_cache.c_str(), 1);
  setenv("DXVK_SHADER_CACHE_PATH", dxvk_cache.c_str(), 1);
  std::string dxvk_log = !prop_dxvk_log.empty() ? prop_dxvk_log : "warn";
  setenv("DXVK_LOG_LEVEL", dxvk_log.c_str(), 1);
  std::string dxvk_cfg = "dxvk.enablePresentTiming = False; d3d11.relaxedBarriers = True; d3d11.relaxedGraphicsBarriers = True";
  if (!prop_dxvk_cfg.empty()) {
    dxvk_cfg = prop_dxvk_cfg;
    if (!prop_dxvk_cfg2.empty()) {
      dxvk_cfg += "; ";
      dxvk_cfg += prop_dxvk_cfg2;
    }
  }
  setenv("DXVK_CONFIG", dxvk_cfg.c_str(), 1);
  bool deep_prof = cfg.deep_profile || (prop_prof == "1");
  __android_log_print(ANDROID_LOG_INFO, "Urn",
                      "Config: fps=%s spin=%s prof=%d d3d11_diag=%s dxvk_log=%s dxvk_cfg='%s'",
                      fps_str.c_str(), getenv("URN_SPIN_PACE"), deep_prof ? 1 : 0,
                      prop_d3d_diag.empty() ? "0" : prop_d3d_diag.c_str(),
                      dxvk_log.c_str(), dxvk_cfg.c_str());
  urn::log::open_log_file(save_dir / "urn_latest.log");
  urn::perf::set_profile_output_path((save_dir / "urn_profile.txt").string());
  urn::perf::set_deep_profile(deep_prof);
  urn::perf::start_auto_hitch_watchdog();
  __android_log_print(ANDROID_LOG_INFO, "Urn", "Launching %s (%s) backend=%s",
                      p.product_name.c_str(), p.main_exe.filename().c_str(), urn::cpu::backend().name());

  urn::crash::configure(
      save_dir / "crashes",
      p.product_name,
      arch_tag,
      p.main_exe.filename().string());

  urn::cpu::install_exception_handlers();
  auto& be = urn::cpu::backend();
  be.init_process(is_32bit, 0);
  be.init_thread_teb64();
  if (is_32bit) be.init_thread_teb32();

  auto& rt = urn::win32::Runtime::instance();
  rt.init(p.root_dir, save_dir, p.company_name, p.product_name, p.main_exe, is_32bit);

  auto* main_mod = rt.load_module(rt.vfs.to_win_path(p.main_exe), /*run_dll_main=*/true);
  if (!main_mod || main_mod->entry_rva == 0) {
    __android_log_print(ANDROID_LOG_ERROR, "Urn", "Failed to load main PE executable");
    return 1;
  }

  if (is_32bit) {
    uint32_t entry32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(main_mod->base)) + main_mod->entry_rva;
    return static_cast<int>(be.call_guest32(entry32, nullptr, 0));
  }
  uint64_t entry64 = reinterpret_cast<uint64_t>(main_mod->base + main_mod->entry_rva);
  return static_cast<int>(be.call_guest64(entry64));
}

JNIEXPORT jstring JNICALL
Java_moe_shinon71_urn_UrnNative_nativeRunSelfTest(JNIEnv* env, jclass /*clazz*/) {
  std::string report;
  urn::tools::run_self_test_suite(&report);
  return env->NewStringUTF(report.c_str());
}

JNIEXPORT jstring JNICALL
Java_moe_shinon71_urn_UrnNative_nativeGetPerfStats(JNIEnv* env, jclass /*clazz*/, jfloat battery_temp_c) {
  std::string hud = urn::perf::sample_hud_text(static_cast<float>(battery_temp_c));
  if (urn::perf::is_deep_profile_enabled()) {
    size_t pos = 0;
    while (pos < hud.size()) {
      size_t nl = hud.find('\n', pos);
      if (nl == std::string::npos) nl = hud.size();
      std::string line = hud.substr(pos, nl - pos);
      if (!line.empty()) __android_log_print(ANDROID_LOG_INFO, "UrnPerf", "%s", line.c_str());
      pos = nl + 1;
    }
  }
  return env->NewStringUTF(hud.c_str());
}

} // extern "C"
#endif // __ANDROID__
