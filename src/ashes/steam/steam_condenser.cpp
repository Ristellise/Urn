#include "cpu/exec_backend.hpp"
#include "ashes/steam/steam_condenser.hpp"

#include "common/log.hpp"
#include "runtime/win32_types.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace fs = std::filesystem;

namespace {

bool g_condenser_enabled = true;
uint32_t g_appid = 0;
std::string g_language;
std::atomic<uintptr_t> g_context_counter{1};

// MSVC x64 CCallbackBase layout from Steamworks SDK (steam_api_common.h)
struct CCallbackBase {
  void** vtable;
  uint8_t m_nCallbackFlags;
  int32_t m_iCallback;
};

std::mutex g_cb_mtx;
std::vector<CCallbackBase*> g_callbacks;
std::vector<steam_detail::QueuedCallback> g_queued_callbacks;

uint32_t detect_appid_from_game_dir() {
  if (g_appid != 0) return g_appid;

  const fs::path& root = Runtime::instance().vfs.game_root;
  std::error_code ec;

  // 1. Check steam_appid.txt in game root
  fs::path appid_txt = root / "steam_appid.txt";
  if (fs::is_regular_file(appid_txt, ec)) {
    std::ifstream ifs(appid_txt);
    uint32_t id = 0;
    if (ifs >> id && id != 0) {
      g_appid = id;
      return g_appid;
    }
  }

  // 2. Check config_<appid>_controller_*.vdf in game root
  if (fs::is_directory(root, ec)) {
    for (const auto& ent : fs::directory_iterator(root, ec)) {
      std::string fname = ent.path().filename().string();
      if (fname.starts_with("config_") && fname.ends_with(".vdf")) {
        size_t pos = 7;
        uint32_t id = 0;
        while (pos < fname.size() && std::isdigit(static_cast<unsigned char>(fname[pos]))) {
          id = id * 10u + static_cast<uint32_t>(fname[pos] - '0');
          ++pos;
        }
        if (id != 0 && pos < fname.size() && fname[pos] == '_') {
          g_appid = id;
          return g_appid;
        }
      }
    }
  }

  g_appid = 480; // Spacewar fallback
  return g_appid;
}

void ensure_language_inited() {
  if (!g_language.empty()) return;
  if (const char* env = std::getenv("URN_STEAM_LANG"); env && env[0]) {
    g_language = env;
    return;
  }
  if (const char* lang = std::getenv("LANG"); lang && std::strncmp(lang, "ja", 2) == 0) {
    g_language = "japanese";
    return;
  }
  g_language = "english";
}

// --- Steamworks Flat C Exports (steam_api64.dll) ---

// Steamworks SDK 1.59+ returns ESteamAPIInitResult (0 = k_ESteamAPIInitResult_OK).
URN_MS_ABI int32_t sc_SteamInternal_SteamAPI_Init(const char* /*pszVersions*/, char* pOutErrMsg) {
  uint32_t appid = detect_appid_from_game_dir();
  ensure_language_inited();
  if (pOutErrMsg) pOutErrMsg[0] = '\0';
  URN_INFO("steam", "Steam Condenser active (offline, no broadcasts): AppID=%u, lang='%s'",
           appid, g_language.c_str());
  return 0; // k_ESteamAPIInitResult_OK
}

URN_MS_ABI uint8_t sc_SteamAPI_Init() {
  sc_SteamInternal_SteamAPI_Init(nullptr, nullptr);
  return 1; // true
}

URN_MS_ABI uint8_t sc_SteamAPI_InitSafe() {
  return sc_SteamAPI_Init();
}

URN_MS_ABI int32_t sc_SteamAPI_InitFlat(char* pOutErrMsg) {
  return sc_SteamInternal_SteamAPI_Init(nullptr, pOutErrMsg);
}

URN_MS_ABI void sc_SteamAPI_Shutdown() {
  URN_INFO("steam", "SteamAPI_Shutdown()");
  std::lock_guard<std::mutex> lk(g_cb_mtx);
  g_callbacks.clear();
  g_queued_callbacks.clear();
}

URN_MS_ABI uint8_t sc_SteamAPI_RestartAppIfNecessary(uint32_t unOwnAppID) {
  if (unOwnAppID != 0 && g_appid == 0) g_appid = unOwnAppID;
  URN_INFO("steam", "SteamAPI_RestartAppIfNecessary(%u) -> false (condenser)", unOwnAppID);
  return 0;
}

URN_MS_ABI uint8_t sc_SteamAPI_IsSteamRunning() {
  return 1;
}

URN_MS_ABI int32_t sc_SteamAPI_GetHSteamUser() {
  return 1;
}

URN_MS_ABI int32_t sc_SteamAPI_GetHSteamPipe() {
  return 1;
}

URN_MS_ABI void* sc_SteamClient() {
  return steam_detail::get_steam_client_interface();
}

URN_MS_ABI void* sc_SteamInternal_CreateInterface(const char* ver) {
  return steam_detail::find_or_create_interface(ver ? ver : "SteamClient");
}

URN_MS_ABI void* sc_SteamInternal_FindOrCreateUserInterface(int32_t /*hSteamUser*/, const char* pszVersion) {
  return steam_detail::find_or_create_interface(pszVersion ? pszVersion : "");
}

URN_MS_ABI void* sc_SteamInternal_FindOrCreateGameServerInterface(int32_t /*hSteamUser*/, const char* pszVersion) {
  return steam_detail::find_or_create_interface(pszVersion ? pszVersion : "");
}

struct ContextInitData {
  void (URN_MS_ABI* pFn)(void* pCtx);
  uintptr_t counter;
};

URN_MS_ABI void* sc_SteamInternal_ContextInit(void* pContextInitData) {
  if (!pContextInitData) return nullptr;
  auto* data = static_cast<ContextInitData*>(pContextInitData);
  void* ctx = reinterpret_cast<uint8_t*>(pContextInitData) + sizeof(ContextInitData);
  uintptr_t cur = g_context_counter.load(std::memory_order_acquire);
  if (data->counter != cur) {
    data->counter = cur;
    if (data->pFn) {
      cpu::backend().call_guest64(
          reinterpret_cast<uint64_t>(data->pFn),
          reinterpret_cast<uint64_t>(ctx));
    }
  }
  return ctx;
}

URN_MS_ABI void sc_SteamAPI_RegisterCallback(CCallbackBase* pCallback, int32_t iCallback) {
  if (!pCallback) return;
  pCallback->m_iCallback = iCallback;
  pCallback->m_nCallbackFlags |= 0x01; // k_ECallbackFlagsRegistered
  std::lock_guard<std::mutex> lk(g_cb_mtx);
  if (std::find(g_callbacks.begin(), g_callbacks.end(), pCallback) == g_callbacks.end()) {
    g_callbacks.push_back(pCallback);
  }
}

URN_MS_ABI void sc_SteamAPI_UnregisterCallback(CCallbackBase* pCallback) {
  if (!pCallback) return;
  pCallback->m_nCallbackFlags &= ~static_cast<uint8_t>(0x01);
  std::lock_guard<std::mutex> lk(g_cb_mtx);
  g_callbacks.erase(std::remove(g_callbacks.begin(), g_callbacks.end(), pCallback), g_callbacks.end());
}

URN_MS_ABI void sc_SteamAPI_RegisterCallResult(CCallbackBase*, uint64_t) {}
URN_MS_ABI void sc_SteamAPI_UnregisterCallResult(CCallbackBase*, uint64_t) {}

URN_MS_ABI void sc_SteamAPI_RunCallbacks() {
  std::vector<steam_detail::QueuedCallback> batch;
  std::vector<CCallbackBase*> targets;
  {
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    if (g_queued_callbacks.empty()) return;
    batch.swap(g_queued_callbacks);
    targets = g_callbacks;
  }

  for (auto& ev : batch) {
    for (auto* cb : targets) {
      // MSVC reverses overloaded virtuals in CCallbackBase: vtable[1] = Run(void*)
      if (!cb || cb->m_iCallback != ev.callback_id || !cb->vtable || !cb->vtable[1]) continue;
      cpu::backend().call_guest64(
          reinterpret_cast<uint64_t>(cb->vtable[1]),
          reinterpret_cast<uint64_t>(cb),
          reinterpret_cast<uint64_t>(ev.payload.data()));
    }
  }
}

URN_MS_ABI void sc_SteamAPI_ManualDispatch_Init() {}
URN_MS_ABI void sc_SteamAPI_ManualDispatch_RunFrame(int32_t) {}
URN_MS_ABI uint8_t sc_SteamAPI_ManualDispatch_GetNextCallback(int32_t, void*) { return 0; }
URN_MS_ABI void sc_SteamAPI_ManualDispatch_FreeLastCallback(int32_t) {}
URN_MS_ABI void sc_SteamAPI_SetMiniDumpComment(const char*) {}
URN_MS_ABI void sc_SteamAPI_WriteMiniDump(uint32_t, void*, uint32_t) {}

// Legacy direct accessor exports used by older Steamworks SDK games
URN_MS_ABI void* sc_SteamUser() { return steam_detail::find_or_create_interface("SteamUser"); }
URN_MS_ABI void* sc_SteamFriends() { return steam_detail::find_or_create_interface("SteamFriends"); }
URN_MS_ABI void* sc_SteamUtils() { return steam_detail::find_or_create_interface("SteamUtils"); }
URN_MS_ABI void* sc_SteamApps() { return steam_detail::find_or_create_interface("SteamApps"); }
URN_MS_ABI void* sc_SteamUserStats() { return steam_detail::find_or_create_interface("SteamUserStats"); }
URN_MS_ABI void* sc_SteamRemoteStorage() { return steam_detail::find_or_create_interface("SteamRemoteStorage"); }
URN_MS_ABI void* sc_SteamInput() { return steam_detail::find_or_create_interface("SteamInput"); }
URN_MS_ABI void* sc_SteamScreenshots() { return steam_detail::find_or_create_interface("SteamScreenshots"); }
URN_MS_ABI void* sc_SteamNetworking() { return steam_detail::find_or_create_interface("SteamNetworking"); }
URN_MS_ABI void* sc_SteamMatchmaking() { return steam_detail::find_or_create_interface("SteamMatchMaking"); }
URN_MS_ABI void* sc_SteamUGC() { return steam_detail::find_or_create_interface("SteamUGC"); }
URN_MS_ABI void* sc_SteamHTTP() { return steam_detail::find_or_create_interface("SteamHTTP"); }

} // namespace

void set_steam_condenser_enabled(bool enabled) { g_condenser_enabled = enabled; }
bool steam_condenser_enabled() { return g_condenser_enabled; }
void set_steam_condenser_language(std::string_view lang) { g_language = std::string(lang); }
void set_steam_condenser_appid(uint32_t appid) { g_appid = appid; }

namespace steam_detail {

void init_condenser_core() {
  sc_SteamInternal_SteamAPI_Init(nullptr, nullptr);
}
uint32_t get_app_id() { return detect_appid_from_game_dir(); }
uint64_t get_steam_id() { return 76561197960287930ULL; } // Deterministic local offline SteamID64
const std::string& get_language() {
  ensure_language_inited();
  return g_language;
}
std::string get_cloud_dir_host() {
  return (Runtime::instance().vfs.save_root / "steam_cloud").string();
}
std::string get_stats_file_host() {
  return (Runtime::instance().vfs.save_root / "steam_stats.ini").string();
}
void queue_callback(int32_t callback_id, const void* data, size_t size) {
  QueuedCallback q;
  q.callback_id = callback_id;
  q.payload.resize(size);
  if (size > 0 && data) std::memcpy(q.payload.data(), data, size);
  std::lock_guard<std::mutex> lk(g_cb_mtx);
  g_queued_callbacks.push_back(std::move(q));
}
std::vector<QueuedCallback> drain_queued_callbacks() {
  std::vector<QueuedCallback> out;
  std::lock_guard<std::mutex> lk(g_cb_mtx);
  out.swap(g_queued_callbacks);
  return out;
}
void clear_queued_callbacks() {
  std::lock_guard<std::mutex> lk(g_cb_mtx);
  g_queued_callbacks.clear();
}

namespace {

auto g_steam_start_tp = std::chrono::steady_clock::now();
std::mutex g_stats_core_mtx;
bool g_stats_core_loaded = false;
std::unordered_map<std::string, bool> g_ach_core;
std::unordered_map<std::string, int32_t> g_int_core;
std::unordered_map<std::string, float> g_flt_core;

void load_stats_core_locked() {
  if (g_stats_core_loaded) return;
  g_stats_core_loaded = true;
  std::ifstream ifs(get_stats_file_host());
  std::string line;
  while (std::getline(ifs, line)) {
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq);
    std::string v = line.substr(eq + 1);
    if (k.starts_with("ach:"))      g_ach_core[k.substr(4)] = (v == "1");
    else if (k.starts_with("int:")) g_int_core[k.substr(4)] = std::atoi(v.c_str());
    else if (k.starts_with("flt:")) g_flt_core[k.substr(4)] = std::strtof(v.c_str(), nullptr);
  }
}

void save_stats_core_locked() {
  fs::path p = get_stats_file_host();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream ofs(p, std::ios::trunc);
  if (!ofs) return;
  for (const auto& [k, v] : g_ach_core) ofs << "ach:" << k << "=" << (v ? 1 : 0) << "\n";
  for (const auto& [k, v] : g_int_core) ofs << "int:" << k << "=" << v << "\n";
  for (const auto& [k, v] : g_flt_core) ofs << "flt:" << k << "=" << v << "\n";
}

#pragma pack(push, 4)
struct UserStatsReceivedCore_t {
  uint64_t m_nGameID;
  int32_t  m_eResult;
  uint64_t m_steamIDUser;
};
struct UserStatsStoredCore_t {
  uint64_t m_nGameID;
  int32_t  m_eResult;
};
#pragma pack(pop)

fs::path cloud_file_host_path(const char* pchFile) {
  std::string rel = pchFile ? pchFile : "";
  std::replace(rel.begin(), rel.end(), '\\', '/');
  while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
  return fs::path(get_cloud_dir_host()) / rel;
}

} // namespace

uint32_t seconds_since_app_active() {
  auto d = std::chrono::steady_clock::now() - g_steam_start_tp;
  return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(d).count());
}
uint32_t server_real_time() {
  return static_cast<uint32_t>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
}

bool stats_request_current() {
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  UserStatsReceivedCore_t ev{get_app_id(), 1, get_steam_id()};
  queue_callback(1101, &ev, sizeof(ev));
  return true;
}
bool stats_get_int(const char* name, int32_t* out) {
  if (!name || !out) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  auto it = g_int_core.find(name);
  *out = (it != g_int_core.end()) ? it->second : 0;
  return true;
}
bool stats_get_float(const char* name, float* out) {
  if (!name || !out) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  auto it = g_flt_core.find(name);
  *out = (it != g_flt_core.end()) ? it->second : 0.0f;
  return true;
}
bool stats_set_int(const char* name, int32_t val) {
  if (!name) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  g_int_core[name] = val;
  return true;
}
bool stats_set_float(const char* name, float val) {
  if (!name) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  g_flt_core[name] = val;
  return true;
}
bool stats_get_achievement(const char* name, uint8_t* out) {
  if (!name || !out) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  auto it = g_ach_core.find(name);
  *out = (it != g_ach_core.end() && it->second) ? 1 : 0;
  return true;
}
bool stats_set_achievement(const char* name) {
  if (!name) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  if (!g_ach_core[name]) URN_INFO("steam", "Achievement unlocked locally: %s", name);
  g_ach_core[name] = true;
  return true;
}
bool stats_clear_achievement(const char* name) {
  if (!name) return false;
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  g_ach_core[name] = false;
  return true;
}
bool stats_store() {
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  save_stats_core_locked();
  UserStatsStoredCore_t ev{get_app_id(), 1};
  queue_callback(1102, &ev, sizeof(ev));
  return true;
}
bool stats_reset_all(bool achievements_too) {
  std::lock_guard<std::mutex> lk(g_stats_core_mtx);
  load_stats_core_locked();
  g_int_core.clear();
  g_flt_core.clear();
  if (achievements_too) g_ach_core.clear();
  save_stats_core_locked();
  return true;
}

bool cloud_write(const char* file, const void* data, int32_t len) {
  if (!file || (!data && len > 0) || len < 0) return false;
  fs::path p = cloud_file_host_path(file);
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (!ofs) return false;
  if (len > 0) ofs.write(static_cast<const char*>(data), len);
  return ofs.good();
}
int32_t cloud_read(const char* file, void* data, int32_t max_len) {
  if (!file || !data || max_len <= 0) return 0;
  std::ifstream ifs(cloud_file_host_path(file), std::ios::binary);
  if (!ifs) return 0;
  ifs.read(static_cast<char*>(data), max_len);
  return static_cast<int32_t>(ifs.gcount());
}
bool cloud_delete(const char* file) {
  if (!file) return false;
  std::error_code ec;
  return fs::remove(cloud_file_host_path(file), ec);
}
bool cloud_exists(const char* file) {
  if (!file) return false;
  std::error_code ec;
  return fs::is_regular_file(cloud_file_host_path(file), ec);
}
int32_t cloud_file_size(const char* file) {
  if (!file) return 0;
  std::error_code ec;
  auto sz = fs::file_size(cloud_file_host_path(file), ec);
  return ec ? 0 : static_cast<int32_t>(sz);
}
int32_t cloud_file_count() {
  std::error_code ec;
  fs::path root = get_cloud_dir_host();
  if (!fs::is_directory(root, ec)) return 0;
  int32_t n = 0;
  for (auto& ent : fs::recursive_directory_iterator(root, ec)) {
    if (ent.is_regular_file(ec)) ++n;
  }
  return n;
}
std::string cloud_file_name_and_size(int32_t index, int32_t* out_size) {
  std::error_code ec;
  fs::path root = get_cloud_dir_host();
  if (!fs::is_directory(root, ec)) return {};
  int32_t idx = 0;
  for (auto& ent : fs::recursive_directory_iterator(root, ec)) {
    if (!ent.is_regular_file(ec)) continue;
    if (idx++ == index) {
      if (out_size) *out_size = static_cast<int32_t>(ent.file_size(ec));
      return fs::relative(ent.path(), root, ec).generic_string();
    }
  }
  return {};
}

} // namespace steam_detail

void register_steam_condenser(Runtime& rt) {
  if (!g_condenser_enabled) return;

  rt.register_forced_builtin_dll("steam_api64.dll");
  rt.register_forced_builtin_dll("steam_api.dll");

  const char* dll = "steam_api64.dll";
  rt.register_api(dll, "SteamAPI_Init", &sc_SteamAPI_Init);
  rt.register_api(dll, "SteamAPI_InitSafe", &sc_SteamAPI_InitSafe);
  rt.register_api(dll, "SteamAPI_InitFlat", &sc_SteamAPI_InitFlat);
  rt.register_api(dll, "SteamInternal_SteamAPI_Init", &sc_SteamInternal_SteamAPI_Init);
  rt.register_api(dll, "SteamAPI_Shutdown", &sc_SteamAPI_Shutdown);
  rt.register_api(dll, "SteamAPI_RestartAppIfNecessary", &sc_SteamAPI_RestartAppIfNecessary);
  rt.register_api(dll, "SteamAPI_IsSteamRunning", &sc_SteamAPI_IsSteamRunning);
  rt.register_api(dll, "SteamAPI_GetHSteamUser", &sc_SteamAPI_GetHSteamUser);
  rt.register_api(dll, "SteamAPI_GetHSteamPipe", &sc_SteamAPI_GetHSteamPipe);
  rt.register_api(dll, "SteamClient", &sc_SteamClient);
  rt.register_api(dll, "SteamInternal_CreateInterface", &sc_SteamInternal_CreateInterface);
  rt.register_api(dll, "SteamInternal_FindOrCreateUserInterface", &sc_SteamInternal_FindOrCreateUserInterface);
  rt.register_api(dll, "SteamInternal_FindOrCreateGameServerInterface", &sc_SteamInternal_FindOrCreateGameServerInterface);
  rt.register_api(dll, "SteamInternal_ContextInit", &sc_SteamInternal_ContextInit);
  rt.register_api(dll, "SteamAPI_RegisterCallback", &sc_SteamAPI_RegisterCallback);
  rt.register_api(dll, "SteamAPI_UnregisterCallback", &sc_SteamAPI_UnregisterCallback);
  rt.register_api(dll, "SteamAPI_RegisterCallResult", &sc_SteamAPI_RegisterCallResult);
  rt.register_api(dll, "SteamAPI_UnregisterCallResult", &sc_SteamAPI_UnregisterCallResult);
  rt.register_api(dll, "SteamAPI_RunCallbacks", &sc_SteamAPI_RunCallbacks);
  rt.register_api(dll, "SteamAPI_ManualDispatch_Init", &sc_SteamAPI_ManualDispatch_Init);
  rt.register_api(dll, "SteamAPI_ManualDispatch_RunFrame", &sc_SteamAPI_ManualDispatch_RunFrame);
  rt.register_api(dll, "SteamAPI_ManualDispatch_GetNextCallback", &sc_SteamAPI_ManualDispatch_GetNextCallback);
  rt.register_api(dll, "SteamAPI_ManualDispatch_FreeLastCallback", &sc_SteamAPI_ManualDispatch_FreeLastCallback);
  rt.register_api(dll, "SteamAPI_SetMiniDumpComment", &sc_SteamAPI_SetMiniDumpComment);
  rt.register_api(dll, "SteamAPI_WriteMiniDump", &sc_SteamAPI_WriteMiniDump);

  // Legacy direct interface getters
  rt.register_api(dll, "SteamUser", &sc_SteamUser);
  rt.register_api(dll, "SteamFriends", &sc_SteamFriends);
  rt.register_api(dll, "SteamUtils", &sc_SteamUtils);
  rt.register_api(dll, "SteamApps", &sc_SteamApps);
  rt.register_api(dll, "SteamUserStats", &sc_SteamUserStats);
  rt.register_api(dll, "SteamRemoteStorage", &sc_SteamRemoteStorage);
  rt.register_api(dll, "SteamInput", &sc_SteamInput);
  rt.register_api(dll, "SteamController", &sc_SteamInput);
  rt.register_api(dll, "SteamScreenshots", &sc_SteamScreenshots);
  rt.register_api(dll, "SteamNetworking", &sc_SteamNetworking);
  rt.register_api(dll, "SteamMatchmaking", &sc_SteamMatchmaking);
  rt.register_api(dll, "SteamUGC", &sc_SteamUGC);
  rt.register_api(dll, "SteamHTTP", &sc_SteamHTTP);

  // Flat C Steamworks SDK / Facepunch.Steamworks / Steamworks.NET versioned accessors & method exports
  steam_detail::register_steam_flat_apis(rt, dll);
}

} // namespace urn::win32
