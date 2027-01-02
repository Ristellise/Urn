#include "ashes/steam/steam_condenser.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/x86_fast_stubs.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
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

constexpr size_t kSteamVtblSlots = 96;

struct SteamObj32 {
  uint32_t vtbl32;
};

struct CCallbackBase32 {
  uint32_t vtable;
  uint8_t  m_nCallbackFlags;
  uint8_t  pad[3];
  int32_t  m_iCallback;
};
static_assert(sizeof(CCallbackBase32) == 12);

struct ContextInitData32 {
  uint32_t pFn;
  uint32_t counter;
};

std::mutex g_s32_mtx;
std::unordered_map<std::string, uint32_t> g_low_strings;
std::vector<uint32_t> g_cb32_list;
std::atomic<uint32_t> g_ctx32_counter{1};
auto g_start_tp32 = std::chrono::steady_clock::now();

// Local INI-backed stats & achievements (mirrors steam_interfaces.cpp on same save_root file)
std::mutex g_stats32_mtx;
bool g_stats32_loaded = false;
std::unordered_map<std::string, bool> g_ach32;
std::unordered_map<std::string, int32_t> g_int32;
std::unordered_map<std::string, float> g_flt32;

void load_stats32_locked() {
  if (g_stats32_loaded) return;
  g_stats32_loaded = true;
  std::ifstream ifs(steam_detail::get_stats_file_host());
  std::string line;
  while (std::getline(ifs, line)) {
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq);
    std::string v = line.substr(eq + 1);
    if (k.starts_with("ach:")) g_ach32[k.substr(4)] = (v == "1");
    else if (k.starts_with("int:")) g_int32[k.substr(4)] = std::atoi(v.c_str());
    else if (k.starts_with("flt:")) g_flt32[k.substr(4)] = std::strtof(v.c_str(), nullptr);
  }
}

void save_stats32_locked() {
  fs::path p = steam_detail::get_stats_file_host();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream ofs(p, std::ios::trunc);
  if (!ofs) return;
  for (const auto& [k, v] : g_ach32) ofs << "ach:" << k << "=" << (v ? 1 : 0) << "\n";
  for (const auto& [k, v] : g_int32) ofs << "int:" << k << "=" << v << "\n";
  for (const auto& [k, v] : g_flt32) ofs << "flt:" << k << "=" << v << "\n";
}

uint32_t intern_low32_str(const std::string& s) {
  std::lock_guard<std::mutex> lk(g_s32_mtx);
  if (auto it = g_low_strings.find(s); it != g_low_strings.end()) return it->second;
  auto* p = static_cast<char*>(low32_malloc(s.size() + 1));
  if (!p) return 0;
  std::memcpy(p, s.c_str(), s.size() + 1);
  uint32_t va = to32(p);
  g_low_strings.emplace(s, va);
  return va;
}

uint32_t steam32_ret0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t steam32_ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t steam32_ret_empty_str(const uint32_t*, cpu::Guest32Regs*) { return intern_low32_str(""); }

struct SlotSpec {
  size_t slot;
  uint32_t nargs;
  Custom32Fn fn;
};

uint32_t alloc_steam_iface32(const char* tag, const std::vector<SlotSpec>& specs) {
  static uint32_t s_noop_stub = 0;
  if (!s_noop_stub) {
    reg32_custom("__steam32__", "noop", 0, steam32_ret0);
    s_noop_stub = to32(resolve_wow32_import("__steam32__", "noop", 0, false, false));
  }
  auto* vtbl = static_cast<uint32_t*>(low32_calloc(kSteamVtblSlots, sizeof(uint32_t)));
  for (size_t i = 0; i < kSteamVtblSlots; ++i) vtbl[i] = s_noop_stub;
  for (const auto& sp : specs) {
    if (sp.slot >= kSteamVtblSlots) continue;
    std::string sym = std::string(tag) + "_" + std::to_string(sp.slot);
    reg32_custom("__steam32__", sym, sp.nargs, sp.fn);
    vtbl[sp.slot] = to32(resolve_wow32_import("__steam32__", sym, 0, false, false));
  }
  auto* obj = static_cast<SteamObj32*>(low32_calloc(1, sizeof(SteamObj32)));
  obj->vtbl32 = to32(vtbl);
  return to32(obj);
}

uint32_t find_or_create_interface32(std::string_view ver);

// ============================================================================
// ISteamUser (32-bit __thiscall)
// ============================================================================
uint32_t su32_GetSteamID(const uint32_t* a, cpu::Guest32Regs*) {
  // MSVC x86 C++ struct return: hidden CSteamID* in args[0], returns args[0] in EAX.
  if (a[0]) {
    uint64_t sid = steam_detail::get_steam_id();
    std::memcpy(p32(a[0]), &sid, 8);
  }
  return a[0];
}
uint32_t su32_GetUserDataFolder(const uint32_t* a, cpu::Guest32Regs*) {
  auto* buf = static_cast<char*>(p32(a[0]));
  int32_t sz = static_cast<int32_t>(a[1]);
  if (!buf || sz <= 0) return 0;
  std::snprintf(buf, static_cast<size_t>(sz), "C:\\Users\\urn\\AppData\\Local\\UrnSteam");
  return 1;
}

// ============================================================================
// ISteamApps (32-bit __thiscall)
// ============================================================================
uint32_t sa32_GetCurrentGameLanguage(const uint32_t*, cpu::Guest32Regs*) {
  return intern_low32_str(steam_detail::get_language());
}
uint32_t sa32_GetAvailableGameLanguages(const uint32_t*, cpu::Guest32Regs*) {
  return intern_low32_str("japanese,english,schinese,tchinese");
}
uint32_t sa32_GetEarliestPurchaseUnixTime(const uint32_t*, cpu::Guest32Regs*) { return 1700000000u; }
uint32_t sa32_GetAppInstallDir(const uint32_t* a, cpu::Guest32Regs*) {
  auto* buf = static_cast<char*>(p32(a[1]));
  uint32_t sz = a[2];
  if (!buf || sz == 0) return 0;
  std::snprintf(buf, sz, "C:\\Game");
  return static_cast<uint32_t>(std::strlen(buf) + 1);
}

// ============================================================================
// ISteamUtils (32-bit __thiscall)
// ============================================================================
uint32_t sut32_GetSecondsSinceAppActive(const uint32_t*, cpu::Guest32Regs*) {
  auto d = std::chrono::steady_clock::now() - g_start_tp32;
  return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(d).count());
}
uint32_t sut32_GetSecondsSinceComputerActive(const uint32_t*, cpu::Guest32Regs*) { return 3600u; }
uint32_t sut32_GetServerRealTime(const uint32_t*, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
}
uint32_t sut32_GetIPCountry(const uint32_t*, cpu::Guest32Regs*) { return intern_low32_str("JP"); }
uint32_t sut32_GetImageSize(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return 0;
}
uint32_t sut32_GetCurrentBatteryPower(const uint32_t*, cpu::Guest32Regs*) { return 255u; }
uint32_t sut32_GetAppID(const uint32_t*, cpu::Guest32Regs*) { return steam_detail::get_app_id(); }
uint32_t sut32_IsAPICallCompleted(const uint32_t* a, cpu::Guest32Regs*) {
  // uint64 hSteamAPICall (2 dwords: a[0], a[1]), bool* pbFailed (a[2])
  if (a[2]) *static_cast<uint8_t*>(p32(a[2])) = 0;
  return 1;
}
uint32_t sut32_GetSteamUILanguage(const uint32_t*, cpu::Guest32Regs*) {
  return intern_low32_str(steam_detail::get_language());
}

// ============================================================================
// ISteamFriends (32-bit __thiscall) — Offline / quiet
// ============================================================================
uint32_t sf32_GetPersonaName(const uint32_t*, cpu::Guest32Regs*) { return intern_low32_str("UrnUser"); }

// ============================================================================
// ISteamUserStats (32-bit __thiscall)
// ============================================================================
#pragma pack(push, 4)
struct UserStatsReceived32_t {
  uint64_t m_nGameID;
  int32_t  m_eResult;
  uint64_t m_steamIDUser;
};
struct UserStatsStored32_t {
  uint64_t m_nGameID;
  int32_t  m_eResult;
};
#pragma pack(pop)

uint32_t sus32_RequestCurrentStats(const uint32_t*, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  UserStatsReceived32_t ev{steam_detail::get_app_id(), 1, steam_detail::get_steam_id()};
  steam_detail::queue_callback(1101, &ev, sizeof(ev));
  return 1;
}
uint32_t sus32_GetStatInt(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  auto* out = static_cast<int32_t*>(p32(a[1]));
  if (!name || !out) return 0;
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  auto it = g_int32.find(name);
  *out = (it != g_int32.end()) ? it->second : 0;
  return 1;
}
uint32_t sus32_GetStatFloat(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  auto* out = static_cast<float*>(p32(a[1]));
  if (!name || !out) return 0;
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  auto it = g_flt32.find(name);
  *out = (it != g_flt32.end()) ? it->second : 0.0f;
  return 1;
}
uint32_t sus32_SetStatInt(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  if (!name) return 0;
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  g_int32[name] = static_cast<int32_t>(a[1]);
  return 1;
}
uint32_t sus32_SetStatFloat(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  if (!name) return 0;
  float v = 0.0f;
  std::memcpy(&v, &a[1], 4);
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  g_flt32[name] = v;
  return 1;
}
uint32_t sus32_GetAchievement(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  auto* out = static_cast<uint8_t*>(p32(a[1]));
  if (!name || !out) return 0;
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  auto it = g_ach32.find(name);
  *out = (it != g_ach32.end() && it->second) ? 1 : 0;
  return 1;
}
uint32_t sus32_SetAchievement(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  if (!name) return 0;
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  if (!g_ach32[name]) URN_INFO("steam", "Achievement unlocked locally: %s", name);
  g_ach32[name] = true;
  return 1;
}
uint32_t sus32_ClearAchievement(const uint32_t* a, cpu::Guest32Regs*) {
  const char* name = static_cast<const char*>(p32(a[0]));
  if (!name) return 0;
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  g_ach32[name] = false;
  return 1;
}
uint32_t sus32_GetAchievementAndUnlockTime(const uint32_t* a, cpu::Guest32Regs* r) {
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  return sus32_GetAchievement(a, r);
}
uint32_t sus32_StoreStats(const uint32_t*, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lk(g_stats32_mtx);
  load_stats32_locked();
  save_stats32_locked();
  UserStatsStored32_t ev{steam_detail::get_app_id(), 1};
  steam_detail::queue_callback(1102, &ev, sizeof(ev));
  return 1;
}
uint32_t sus32_GetAchievementDisplayAttr(const uint32_t* a, cpu::Guest32Regs*) {
  const char* key = static_cast<const char*>(p32(a[1]));
  if (key && std::strcmp(key, "hidden") == 0) return intern_low32_str("0");
  return intern_low32_str("");
}

// ============================================================================
// ISteamRemoteStorage (32-bit __thiscall)
// ============================================================================
fs::path cloud32_path(const char* pchFile) {
  std::string rel = pchFile ? pchFile : "";
  std::replace(rel.begin(), rel.end(), '\\', '/');
  while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
  return fs::path(steam_detail::get_cloud_dir_host()) / rel;
}
uint32_t srs32_FileWrite(const uint32_t* a, cpu::Guest32Regs*) {
  const char* f = static_cast<const char*>(p32(a[0]));
  const void* d = p32(a[1]);
  int32_t n = static_cast<int32_t>(a[2]);
  if (!f || (!d && n > 0) || n < 0) return 0;
  fs::path p = cloud32_path(f);
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (!ofs) return 0;
  if (n > 0) ofs.write(static_cast<const char*>(d), n);
  return ofs.good() ? 1 : 0;
}
uint32_t srs32_FileRead(const uint32_t* a, cpu::Guest32Regs*) {
  const char* f = static_cast<const char*>(p32(a[0]));
  void* d = p32(a[1]);
  int32_t n = static_cast<int32_t>(a[2]);
  if (!f || !d || n <= 0) return 0;
  std::ifstream ifs(cloud32_path(f), std::ios::binary);
  if (!ifs) return 0;
  ifs.read(static_cast<char*>(d), n);
  return static_cast<uint32_t>(ifs.gcount());
}
uint32_t srs32_FileDelete(const uint32_t* a, cpu::Guest32Regs*) {
  const char* f = static_cast<const char*>(p32(a[0]));
  if (!f) return 0;
  std::error_code ec;
  return fs::remove(cloud32_path(f), ec) ? 1 : 0;
}
uint32_t srs32_FileExists(const uint32_t* a, cpu::Guest32Regs*) {
  const char* f = static_cast<const char*>(p32(a[0]));
  if (!f) return 0;
  std::error_code ec;
  return fs::is_regular_file(cloud32_path(f), ec) ? 1 : 0;
}
uint32_t srs32_GetFileSize(const uint32_t* a, cpu::Guest32Regs*) {
  const char* f = static_cast<const char*>(p32(a[0]));
  if (!f) return 0;
  std::error_code ec;
  auto sz = fs::file_size(cloud32_path(f), ec);
  return ec ? 0 : static_cast<uint32_t>(sz);
}
uint32_t srs32_GetFileTimestamp(const uint32_t*, cpu::Guest32Regs* r) {
  if (r) r->edx = 0;
  return 1700000000u;
}
uint32_t srs32_GetFileCount(const uint32_t*, cpu::Guest32Regs*) {
  std::error_code ec;
  fs::path root = steam_detail::get_cloud_dir_host();
  if (!fs::is_directory(root, ec)) return 0;
  uint32_t n = 0;
  for (auto& ent : fs::recursive_directory_iterator(root, ec)) {
    if (ent.is_regular_file(ec)) ++n;
  }
  return n;
}
uint32_t srs32_GetFileNameAndSize(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t target = static_cast<int32_t>(a[0]);
  auto* out_sz = static_cast<int32_t*>(p32(a[1]));
  std::error_code ec;
  fs::path root = steam_detail::get_cloud_dir_host();
  if (!fs::is_directory(root, ec)) return intern_low32_str("");
  int32_t idx = 0;
  for (auto& ent : fs::recursive_directory_iterator(root, ec)) {
    if (!ent.is_regular_file(ec)) continue;
    if (idx++ == target) {
      if (out_sz) *out_sz = static_cast<int32_t>(ent.file_size(ec));
      return intern_low32_str(fs::relative(ent.path(), root, ec).generic_string());
    }
  }
  return intern_low32_str("");
}
uint32_t srs32_GetQuota(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint64_t*>(p32(a[0])) = 100ULL * 1024 * 1024;
  if (a[1]) *static_cast<uint64_t*>(p32(a[1])) = 99ULL * 1024 * 1024;
  return 1;
}

// ============================================================================
// ISteamClient (32-bit __thiscall) — version-agnostic interface dispatch
// ============================================================================
uint32_t sc32_GetInterface3(const uint32_t* a, cpu::Guest32Regs*) {
  const char* ver = static_cast<const char*>(p32(a[2]));
  return find_or_create_interface32(ver ? ver : "");
}
uint32_t sc32_GetISteamUtils(const uint32_t* a, cpu::Guest32Regs*) {
  const char* ver = static_cast<const char*>(p32(a[1]));
  return find_or_create_interface32(ver ? ver : "SteamUtils");
}

uint32_t g_if32_client = 0;
uint32_t g_if32_user = 0;
uint32_t g_if32_apps = 0;
uint32_t g_if32_utils = 0;
uint32_t g_if32_friends = 0;
uint32_t g_if32_stats12 = 0;
uint32_t g_if32_stats13 = 0;
uint32_t g_if32_storage = 0;
uint32_t g_if32_screenshots = 0;
uint32_t g_if32_input = 0;
uint32_t g_if32_noop = 0;

void init_steam_ifaces32_once() {
  if (g_if32_client) return;

  g_if32_noop = alloc_steam_iface32("noop", {});

  g_if32_user = alloc_steam_iface32("user", {
      {0,  0, steam32_ret1},             // GetHSteamUser
      {1,  0, steam32_ret1},             // BLoggedOn
      {2,  1, su32_GetSteamID},          // GetSteamID(CSteamID* out)
      {6,  2, su32_GetUserDataFolder},   // GetUserDataFolder(char*, int)
      {15, 0, steam32_ret0},             // BIsBehindNAT
      {19, 0, steam32_ret1},             // GetPlayerSteamLevel
  });

  g_if32_apps = alloc_steam_iface32("apps", {
      {0,  0, steam32_ret1},                    // BIsSubscribed
      {1,  0, steam32_ret0},                    // BIsLowViolence
      {2,  0, steam32_ret0},                    // BIsCybercafe
      {3,  0, steam32_ret0},                    // BIsVACBanned
      {4,  0, sa32_GetCurrentGameLanguage},     // GetCurrentGameLanguage
      {5,  0, sa32_GetAvailableGameLanguages},  // GetAvailableGameLanguages
      {6,  1, steam32_ret1},                    // BIsSubscribedApp(AppId_t)
      {7,  1, steam32_ret1},                    // BIsDlcInstalled(AppId_t)
      {8,  1, sa32_GetEarliestPurchaseUnixTime},// GetEarliestPurchaseUnixTime
      {9,  0, steam32_ret0},                    // BIsSubscribedFromFreeWeekend
      {10, 0, steam32_ret0},                    // GetDLCCount
      {16, 3, sa32_GetAppInstallDir},           // GetAppInstallDir(AppId_t, char*, uint32)
      {17, 1, steam32_ret1},                    // BIsAppInstalled(AppId_t)
      {18, 1, su32_GetSteamID},                 // GetAppOwner(CSteamID* out)
      {22, 0, steam32_ret1},                    // GetAppBuildId
      {24, 0, steam32_ret0},                    // BIsSubscribedFromFamilySharing
  });

  g_if32_utils = alloc_steam_iface32("utils", {
      {0,  0, sut32_GetSecondsSinceAppActive},
      {1,  0, sut32_GetSecondsSinceComputerActive},
      {2,  0, steam32_ret1},                 // GetConnectedUniverse
      {3,  0, sut32_GetServerRealTime},
      {4,  0, sut32_GetIPCountry},
      {5,  3, sut32_GetImageSize},
      {6,  3, steam32_ret0},                 // GetImageRGBA
      {8,  0, sut32_GetCurrentBatteryPower},
      {9,  0, sut32_GetAppID},
      {10, 1, steam32_ret0},                 // SetOverlayNotificationPosition
      {11, 3, sut32_IsAPICallCompleted},     // (uint64, bool*)
      {16, 0, steam32_ret0},                 // IsOverlayEnabled
      {17, 0, steam32_ret0},                 // BOverlayNeedsPresent
      {25, 0, sut32_GetSteamUILanguage},
      {26, 0, steam32_ret0},                 // IsSteamRunningInVR
      {28, 0, steam32_ret0},                 // IsSteamInBigPictureMode
      {36, 0, steam32_ret0},                 // IsSteamRunningOnSteamDeck
  });

  g_if32_friends = alloc_steam_iface32("friends", {
      {0,  0, sf32_GetPersonaName},
      {2,  0, steam32_ret0},                 // GetPersonaState (Offline)
      {3,  1, steam32_ret0},                 // GetFriendCount(int)
      {43, 2, steam32_ret1},                 // SetRichPresence(k, v) -> suppressed
      {44, 0, steam32_ret0},                 // ClearRichPresence
  });

  g_if32_stats12 = alloc_steam_iface32("stats12", {
      {0,  0, sus32_RequestCurrentStats},
      {1,  2, sus32_GetStatInt},
      {2,  2, sus32_GetStatFloat},
      {3,  2, sus32_SetStatInt},
      {4,  2, sus32_SetStatFloat},
      {5,  4, steam32_ret1},                 // UpdateAvgRateStat(const char*, float, double)
      {6,  2, sus32_GetAchievement},
      {7,  1, sus32_SetAchievement},
      {8,  1, sus32_ClearAchievement},
      {9,  3, sus32_GetAchievementAndUnlockTime},
      {10, 0, sus32_StoreStats},
      {11, 1, steam32_ret0},                 // GetAchievementIcon
      {12, 2, sus32_GetAchievementDisplayAttr},
      {13, 3, steam32_ret1},                 // IndicateAchievementProgress
      {14, 0, steam32_ret0},                 // GetNumAchievements
      {15, 1, steam32_ret_empty_str},        // GetAchievementName
  });

  g_if32_stats13 = alloc_steam_iface32("stats13", {
      {0,  2, sus32_GetStatInt},
      {1,  2, sus32_GetStatFloat},
      {2,  2, sus32_SetStatInt},
      {3,  2, sus32_SetStatFloat},
      {4,  4, steam32_ret1},
      {5,  2, sus32_GetAchievement},
      {6,  1, sus32_SetAchievement},
      {7,  1, sus32_ClearAchievement},
      {8,  3, sus32_GetAchievementAndUnlockTime},
      {9,  0, sus32_StoreStats},
      {10, 1, steam32_ret0},
      {11, 2, sus32_GetAchievementDisplayAttr},
      {12, 3, steam32_ret1},
      {13, 0, steam32_ret0},
      {14, 1, steam32_ret_empty_str},
  });

  g_if32_storage = alloc_steam_iface32("storage", {
      {0,  3, srs32_FileWrite},
      {1,  3, srs32_FileRead},
      {4,  1, steam32_ret1},                 // FileForget
      {5,  1, srs32_FileDelete},
      {10, 1, srs32_FileExists},
      {11, 1, srs32_FileExists},             // FilePersisted
      {12, 1, srs32_GetFileSize},
      {13, 1, srs32_GetFileTimestamp},
      {15, 0, srs32_GetFileCount},
      {16, 2, srs32_GetFileNameAndSize},
      {17, 2, srs32_GetQuota},
      {18, 0, steam32_ret1},                 // IsCloudEnabledForAccount
      {19, 0, steam32_ret1},                 // IsCloudEnabledForApp
      {20, 1, steam32_ret0},                 // SetCloudEnabledForApp
  });

  g_if32_screenshots = alloc_steam_iface32("screenshots", {
      {0, 4, steam32_ret0},                  // WriteScreenshot(pubRGB, cubRGB, w, h)
      {1, 4, steam32_ret0},                  // AddScreenshotToLibrary(file, thumb, w, h)
      {2, 0, steam32_ret0},                  // TriggerScreenshot()
      {3, 1, steam32_ret0},                  // HookScreenshots(bool bHook)
      {4, 2, steam32_ret0},                  // SetLocation(handle, pchLocation)
      {5, 3, steam32_ret0},                  // TagUser(handle, CSteamID)
      {6, 3, steam32_ret0},                  // TagPublishedFile(handle, PublishedFileId_t)
      {7, 0, steam32_ret0},                  // IsScreenshotsHooked()
      {8, 3, steam32_ret0},                  // AddVRScreenshotToLibrary(type, file, vrfile)
  });

  g_if32_input = alloc_steam_iface32("input", {
      {0, 1, steam32_ret1},                  // Init
      {1, 0, steam32_ret1},                  // Shutdown
      {2, 1, steam32_ret1},                  // SetInputActionManifestFilePath
      {3, 1, steam32_ret0},                  // RunFrame
      {5, 1, steam32_ret0},                  // GetConnectedControllers -> 0
  });

  // ISteamClient: bind 3-arg generic interface getters across both Client017 and Client018..021 slots
  std::vector<SlotSpec> client_slots = {
      {0,  0, steam32_ret1},                 // CreateSteamPipe
      {1,  1, steam32_ret1},                 // BReleaseSteamPipe
      {2,  1, steam32_ret1},                 // ConnectToGlobalUser
      {3,  2, steam32_ret1},                 // CreateLocalUser
      {4,  2, steam32_ret0},                 // ReleaseUser
      {5,  3, sc32_GetInterface3},           // GetISteamUser
      {6,  3, sc32_GetInterface3},           // GetISteamGameServer
      {7,  2, steam32_ret0},                 // SetLocalIPBinding
      {8,  3, sc32_GetInterface3},           // GetISteamFriends
      {9,  2, sc32_GetISteamUtils},          // GetISteamUtils (2 args!)
      {10, 3, sc32_GetInterface3},           // GetISteamMatchmaking
      {11, 3, sc32_GetInterface3},           // GetISteamMatchmakingServers
      {12, 3, sc32_GetInterface3},           // GetISteamGenericInterface
      {13, 3, sc32_GetInterface3},           // GetISteamUserStats
      {14, 3, sc32_GetInterface3},           // GetISteamGameServerStats
      {15, 3, sc32_GetInterface3},           // GetISteamApps
      {16, 3, sc32_GetInterface3},           // GetISteamNetworking
      {17, 3, sc32_GetInterface3},           // GetISteamRemoteStorage
      {18, 3, sc32_GetInterface3},           // GetISteamScreenshots
      {19, 0, steam32_ret0},                 // RunFrame (Client017)
      {20, 0, steam32_ret0},                 // GetIPCCallCount
      {21, 1, steam32_ret0},                 // SetWarningMessageHook
      {22, 0, steam32_ret0},                 // BShutdownIfAllPipesClosed
  };
  for (size_t s = 23; s <= 42; ++s) {
    client_slots.push_back({s, 3, sc32_GetInterface3});
  }
  g_if32_client = alloc_steam_iface32("client", client_slots);
}

uint32_t find_or_create_interface32(std::string_view ver) {
  init_steam_ifaces32_once();
  if (ver.starts_with("SteamClient")) return g_if32_client;
  if (ver.starts_with("SteamUserStats") || ver.starts_with("STEAMUSERSTATS")) {
    return ver.ends_with("013") ? g_if32_stats13 : g_if32_stats12;
  }
  if (ver.starts_with("SteamUser")) return g_if32_user;
  if (ver.starts_with("STEAMAPPS") || ver.starts_with("SteamApps")) return g_if32_apps;
  if (ver.starts_with("SteamUtils")) return g_if32_utils;
  if (ver.starts_with("SteamFriends")) return g_if32_friends;
  if (ver.starts_with("STEAMREMOTESTORAGE") || ver.starts_with("SteamRemoteStorage")) return g_if32_storage;
  if (ver.starts_with("STEAMSCREENSHOTS") || ver.starts_with("SteamScreenshots")) return g_if32_screenshots;
  if (ver.starts_with("SteamInput") || ver.starts_with("SteamController")) return g_if32_input;
  return g_if32_noop;
}

// ============================================================================
// Flat __cdecl C exports for 32-bit steam_api.dll (registered with nargs = 0!)
// ============================================================================
uint32_t s32_SteamAPI_Init(const uint32_t*, cpu::Guest32Regs*) {
  steam_detail::init_condenser_core();
  return 1;
}
uint32_t s32_SteamAPI_InitFlat(const uint32_t* a, cpu::Guest32Regs*) {
  steam_detail::init_condenser_core();
  if (a[0]) *static_cast<char*>(p32(a[0])) = '\0';
  return 0; // k_ESteamAPIInitResult_OK
}
uint32_t s32_SteamInternal_SteamAPI_Init(const uint32_t* a, cpu::Guest32Regs*) {
  steam_detail::init_condenser_core();
  if (a[1]) *static_cast<char*>(p32(a[1])) = '\0';
  return 0;
}
uint32_t s32_SteamAPI_Shutdown(const uint32_t*, cpu::Guest32Regs*) {
  URN_INFO("steam", "SteamAPI_Shutdown() [PE32]");
  {
    std::lock_guard<std::mutex> lk(g_s32_mtx);
    g_cb32_list.clear();
  }
  steam_detail::clear_queued_callbacks();
  return 0;
}
uint32_t s32_SteamAPI_RestartAppIfNecessary(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] != 0) set_steam_condenser_appid(a[0]);
  URN_INFO("steam", "SteamAPI_RestartAppIfNecessary(%u) -> false (condenser PE32)", a[0]);
  return 0;
}
uint32_t s32_SteamInternal_CreateInterface(const uint32_t* a, cpu::Guest32Regs*) {
  const char* ver = static_cast<const char*>(p32(a[0]));
  return find_or_create_interface32(ver ? ver : "SteamClient");
}
uint32_t s32_SteamInternal_FindOrCreateUserInterface(const uint32_t* a, cpu::Guest32Regs*) {
  const char* ver = static_cast<const char*>(p32(a[1]));
  return find_or_create_interface32(ver ? ver : "");
}
uint32_t s32_SteamInternal_ContextInit(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* data = static_cast<ContextInitData32*>(p32(a[0]));
  uint32_t ctx32 = a[0] + static_cast<uint32_t>(sizeof(ContextInitData32));
  uint32_t cur = g_ctx32_counter.load(std::memory_order_acquire);
  if (data->counter != cur) {
    data->counter = cur;
    if (data->pFn) {
      uint32_t fn_args[1] = {ctx32};
      // ContextInit pFn is __cdecl void(*)(void*), call_guest32 pushes arg and restores ESP cleanly.
      cpu::call_guest32(data->pFn, fn_args, 1);
    }
  }
  return ctx32;
}
uint32_t s32_SteamAPI_RegisterCallback(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* cb = static_cast<CCallbackBase32*>(p32(a[0]));
  cb->m_iCallback = static_cast<int32_t>(a[1]);
  cb->m_nCallbackFlags |= 0x01;
  std::lock_guard<std::mutex> lk(g_s32_mtx);
  if (std::find(g_cb32_list.begin(), g_cb32_list.end(), a[0]) == g_cb32_list.end()) {
    g_cb32_list.push_back(a[0]);
  }
  return 0;
}
uint32_t s32_SteamAPI_UnregisterCallback(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* cb = static_cast<CCallbackBase32*>(p32(a[0]));
  cb->m_nCallbackFlags &= ~static_cast<uint8_t>(0x01);
  std::lock_guard<std::mutex> lk(g_s32_mtx);
  g_cb32_list.erase(std::remove(g_cb32_list.begin(), g_cb32_list.end(), a[0]), g_cb32_list.end());
  return 0;
}
uint32_t s32_SteamAPI_RunCallbacks(const uint32_t*, cpu::Guest32Regs*) {
  auto batch = steam_detail::drain_queued_callbacks();
  if (batch.empty()) return 0;
  std::vector<uint32_t> targets;
  {
    std::lock_guard<std::mutex> lk(g_s32_mtx);
    targets = g_cb32_list;
  }
  uint32_t tramp = cpu::emit_x86_32_thiscall1_trampoline();
  if (!tramp) return 0;
  for (auto& ev : batch) {
    void* buf = low32_malloc(std::max<size_t>(ev.payload.size(), 16));
    if (!buf) continue;
    if (!ev.payload.empty()) std::memcpy(buf, ev.payload.data(), ev.payload.size());
    uint32_t payload32 = to32(buf);
    for (uint32_t cb32 : targets) {
      auto* cb = static_cast<CCallbackBase32*>(p32(cb32));
      if (!cb || cb->m_iCallback != ev.callback_id || !cb->vtable) continue;
      auto* vt = static_cast<uint32_t*>(p32(cb->vtable));
      // MSVC reverses overloaded virtuals in CCallbackBase:
      //   vtable[0] = Run(void*, bool, SteamAPICall_t) [ret 16]
      //   vtable[1] = Run(void*)                       [ret 4]
      if (!vt || !vt[1]) continue;
      uint32_t call_args[3] = {vt[1], cb32, payload32};
      cpu::call_guest32(tramp, call_args, 3);
    }
    low32_free(buf);
  }
  return 0;
}

uint32_t s32_SteamClient(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamClient"); }
uint32_t s32_SteamUser(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamUser"); }
uint32_t s32_SteamFriends(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamFriends"); }
uint32_t s32_SteamUtils(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamUtils"); }
uint32_t s32_SteamApps(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamApps"); }
uint32_t s32_SteamUserStats(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamUserStats"); }
uint32_t s32_SteamRemoteStorage(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamRemoteStorage"); }
uint32_t s32_SteamInput(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamInput"); }
uint32_t s32_SteamScreenshots(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("SteamScreenshots"); }
uint32_t s32_SteamGeneric(const uint32_t*, cpu::Guest32Regs*) { return find_or_create_interface32("Generic"); }

// Flat C API (__cdecl) adapter: shifts past leading `ISteamFoo* self` (a[0]) into __thiscall method args (a + 1).
template <Custom32Fn MethodFn>
uint32_t s32_flat(const uint32_t* a, cpu::Guest32Regs* r) {
  return MethodFn(a + 1, r);
}
uint32_t s32_flat_GetSteamID(const uint32_t*, cpu::Guest32Regs* r) {
  uint64_t sid = steam_detail::get_steam_id();
  if (r) r->edx = static_cast<uint32_t>(sid >> 32);
  return static_cast<uint32_t>(sid & 0xFFFFFFFFu);
}
uint32_t s32_flat_ret24k(const uint32_t*, cpu::Guest32Regs*) { return 24000u; }

} // namespace

void register_wow32_steam() {
  if (!steam_condenser_enabled()) return;
  const char* dll = "steam_api.dll";
  // All steam_api.dll flat exports are __cdecl -> register with nargs = 0 (caller cleans stack).
  reg32_custom(dll, "SteamAPI_Init",                               0, s32_SteamAPI_Init);
  reg32_custom(dll, "SteamAPI_InitSafe",                           0, s32_SteamAPI_Init);
  reg32_custom(dll, "SteamAPI_InitFlat",                           0, s32_SteamAPI_InitFlat);
  reg32_custom(dll, "SteamInternal_SteamAPI_Init",                 0, s32_SteamInternal_SteamAPI_Init);
  reg32_custom(dll, "SteamAPI_Shutdown",                           0, s32_SteamAPI_Shutdown);
  reg32_custom(dll, "SteamAPI_RestartAppIfNecessary",              0, s32_SteamAPI_RestartAppIfNecessary);
  reg32_custom(dll, "SteamAPI_IsSteamRunning",                     0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_GetHSteamUser",                      0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_GetHSteamPipe",                      0, steam32_ret1);
  reg32_custom(dll, "SteamClient",                                 0, s32_SteamClient);
  reg32_custom(dll, "SteamInternal_CreateInterface",               0, s32_SteamInternal_CreateInterface);
  reg32_custom(dll, "SteamInternal_FindOrCreateUserInterface",     0, s32_SteamInternal_FindOrCreateUserInterface);
  reg32_custom(dll, "SteamInternal_FindOrCreateGameServerInterface", 0, s32_SteamInternal_FindOrCreateUserInterface);
  reg32_custom(dll, "SteamInternal_ContextInit",                   0, s32_SteamInternal_ContextInit);
  reg32_custom(dll, "SteamAPI_RegisterCallback",                   0, s32_SteamAPI_RegisterCallback);
  reg32_custom(dll, "SteamAPI_UnregisterCallback",                 0, s32_SteamAPI_UnregisterCallback);
  reg32_custom(dll, "SteamAPI_RegisterCallResult",                 0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_UnregisterCallResult",               0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_RunCallbacks",                       0, s32_SteamAPI_RunCallbacks);
  reg32_custom(dll, "SteamAPI_ManualDispatch_Init",                0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ManualDispatch_RunFrame",            0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ManualDispatch_GetNextCallback",     0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ManualDispatch_FreeLastCallback",    0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_SetMiniDumpComment",                 0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_WriteMiniDump",                      0, steam32_ret0);
  // Legacy direct interface getters
  reg32_custom(dll, "SteamUser",          0, s32_SteamUser);
  reg32_custom(dll, "SteamFriends",       0, s32_SteamFriends);
  reg32_custom(dll, "SteamUtils",         0, s32_SteamUtils);
  reg32_custom(dll, "SteamApps",          0, s32_SteamApps);
  reg32_custom(dll, "SteamUserStats",     0, s32_SteamUserStats);
  reg32_custom(dll, "SteamRemoteStorage", 0, s32_SteamRemoteStorage);
  reg32_custom(dll, "SteamInput",         0, s32_SteamInput);
  reg32_custom(dll, "SteamController",    0, s32_SteamInput);
  reg32_custom(dll, "SteamScreenshots",   0, s32_SteamScreenshots);
  reg32_custom(dll, "SteamNetworking",    0, s32_SteamGeneric);
  reg32_custom(dll, "SteamMatchmaking",   0, s32_SteamGeneric);
  reg32_custom(dll, "SteamUGC",           0, s32_SteamGeneric);
  reg32_custom(dll, "SteamHTTP",          0, s32_SteamGeneric);

  // Versioned Flat C API interface accessors (matching steam_api64.dll)
  for (const char* nm : {"SteamAPI_SteamUser_v019", "SteamAPI_SteamUser_v020", "SteamAPI_SteamUser_v021", "SteamAPI_SteamUser_v022", "SteamAPI_SteamUser_v023"})
    reg32_custom(dll, nm, 0, s32_SteamUser);
  for (const char* nm : {"SteamAPI_SteamApps_v008"})
    reg32_custom(dll, nm, 0, s32_SteamApps);
  for (const char* nm : {"SteamAPI_SteamUtils_v009", "SteamAPI_SteamUtils_v010"})
    reg32_custom(dll, nm, 0, s32_SteamUtils);
  for (const char* nm : {"SteamAPI_SteamFriends_v015", "SteamAPI_SteamFriends_v017", "SteamAPI_SteamFriends_v018"})
    reg32_custom(dll, nm, 0, s32_SteamFriends);
  for (const char* nm : {"SteamAPI_SteamUserStats_v011", "SteamAPI_SteamUserStats_v012", "SteamAPI_SteamUserStats_v013"})
    reg32_custom(dll, nm, 0, s32_SteamUserStats);
  for (const char* nm : {"SteamAPI_SteamRemoteStorage_v014", "SteamAPI_SteamRemoteStorage_v016"})
    reg32_custom(dll, nm, 0, s32_SteamRemoteStorage);
  for (const char* nm : {"SteamAPI_SteamInput_v001", "SteamAPI_SteamInput_v002", "SteamAPI_SteamInput_v005", "SteamAPI_SteamInput_v006", "SteamAPI_SteamController_v008"})
    reg32_custom(dll, nm, 0, s32_SteamInput);
  for (const char* nm : {"SteamAPI_SteamScreenshots_v003"})
    reg32_custom(dll, nm, 0, s32_SteamScreenshots);
  for (const char* nm : {"SteamAPI_SteamClient_v017", "SteamAPI_SteamClient_v018", "SteamAPI_SteamClient_v019", "SteamAPI_SteamClient_v020", "SteamAPI_SteamClient_v021"})
    reg32_custom(dll, nm, 0, s32_SteamClient);
  for (const char* nm : {"SteamAPI_SteamUGC_v014", "SteamAPI_SteamUGC_v015", "SteamAPI_SteamUGC_v016", "SteamAPI_SteamUGC_v017", "SteamAPI_SteamUGC_v018", "SteamAPI_SteamUGC_v020",
                         "SteamAPI_SteamNetworking_v006", "SteamAPI_SteamMatchmaking_v009", "SteamAPI_SteamHTTP_v003", "SteamAPI_SteamInventory_v003",
                         "SteamAPI_SteamMusic_v001", "SteamAPI_SteamVideo_v002", "SteamAPI_SteamRemotePlay_v001"})
    reg32_custom(dll, nm, 0, s32_SteamGeneric);

  // Flat C API: ISteamApps
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsSubscribed",                    0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsLowViolence",                   0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsCybercafe",                     0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsVACBanned",                     0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetCurrentGameLanguage",           0, sa32_GetCurrentGameLanguage);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetAvailableGameLanguages",        0, sa32_GetAvailableGameLanguages);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsSubscribedApp",                 0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsDlcInstalled",                  0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetEarliestPurchaseUnixTime",      0, sa32_GetEarliestPurchaseUnixTime);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsSubscribedFromFreeWeekend",     0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetDLCCount",                      0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_BGetDLCDataByIndex",               0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetAppInstallDir",                 0, s32_flat<sa32_GetAppInstallDir>);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsAppInstalled",                  0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetAppOwner",                      0, s32_flat_GetSteamID);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetAppBuildId",                    0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamApps_BIsSubscribedFromFamilySharing",   0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamApps_GetLaunchQueryParam",              0, steam32_ret_empty_str);

  // Flat C API: ISteamUser
  reg32_custom(dll, "SteamAPI_ISteamUser_BLoggedOn",                        0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamUser_GetSteamID",                       0, s32_flat_GetSteamID);
  reg32_custom(dll, "SteamAPI_ISteamUser_GetUserDataFolder",                0, s32_flat<su32_GetUserDataFolder>);
  reg32_custom(dll, "SteamAPI_ISteamUser_GetPlayerSteamLevel",              0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamUser_GetVoiceOptimalSampleRate",        0, s32_flat_ret24k);

  // Flat C API: ISteamUtils
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetSecondsSinceAppActive",        0, sut32_GetSecondsSinceAppActive);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetSecondsSinceComputerActive",   0, sut32_GetSecondsSinceComputerActive);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetConnectedUniverse",            0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetServerRealTime",               0, sut32_GetServerRealTime);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetIPCountry",                    0, sut32_GetIPCountry);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetImageSize",                    0, s32_flat<sut32_GetImageSize>);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetImageRGBA",                    0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetCurrentBatteryPower",          0, sut32_GetCurrentBatteryPower);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetAppID",                        0, sut32_GetAppID);
  reg32_custom(dll, "SteamAPI_ISteamUtils_SetOverlayNotificationPosition",  0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_IsAPICallCompleted",              0, s32_flat<sut32_IsAPICallCompleted>);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetAPICallResult",                0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_IsOverlayEnabled",                0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_BOverlayNeedsPresent",            0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_GetSteamUILanguage",              0, sut32_GetSteamUILanguage);
  reg32_custom(dll, "SteamAPI_ISteamUtils_IsSteamRunningInVR",              0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_IsSteamInBigPictureMode",         0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck",       0, steam32_ret0);

  // Flat C API: ISteamFriends
  reg32_custom(dll, "SteamAPI_ISteamFriends_GetPersonaName",                0, sf32_GetPersonaName);
  reg32_custom(dll, "SteamAPI_ISteamFriends_GetPersonaState",               0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamFriends_GetFriendCount",                0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamFriends_SetRichPresence",               0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamFriends_ClearRichPresence",             0, steam32_ret0);

  // Flat C API: ISteamUserStats (persistent local stats + achievements!)
  reg32_custom(dll, "SteamAPI_ISteamUserStats_RequestCurrentStats",         0, s32_flat<sus32_RequestCurrentStats>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetStatInt32",                0, s32_flat<sus32_GetStatInt>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetStatFloat",                0, s32_flat<sus32_GetStatFloat>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_SetStatInt32",                0, s32_flat<sus32_SetStatInt>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_SetStatFloat",                0, s32_flat<sus32_SetStatFloat>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_UpdateAvgRateStat",           0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetAchievement",              0, s32_flat<sus32_GetAchievement>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_SetAchievement",              0, s32_flat<sus32_SetAchievement>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_ClearAchievement",            0, s32_flat<sus32_ClearAchievement>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime", 0, s32_flat<sus32_GetAchievementAndUnlockTime>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_StoreStats",                  0, s32_flat<sus32_StoreStats>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetAchievementIcon",          0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute", 0, s32_flat<sus32_GetAchievementDisplayAttr>);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_IndicateAchievementProgress", 0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetNumAchievements",          0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUserStats_GetAchievementName",          0, steam32_ret_empty_str);

  // Flat C API: ISteamRemoteStorage
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_FileWrite",               0, s32_flat<srs32_FileWrite>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_FileRead",                0, s32_flat<srs32_FileRead>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_FileForget",              0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_FileDelete",              0, s32_flat<srs32_FileDelete>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_FileExists",              0, s32_flat<srs32_FileExists>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_FilePersisted",           0, s32_flat<srs32_FileExists>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_GetFileSize",             0, s32_flat<srs32_GetFileSize>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_GetFileTimestamp",        0, s32_flat<srs32_GetFileTimestamp>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_GetFileCount",            0, s32_flat<srs32_GetFileCount>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_GetFileNameAndSize",      0, s32_flat<srs32_GetFileNameAndSize>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_GetQuota",                0, s32_flat<srs32_GetQuota>);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount",0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp",    0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamRemoteStorage_SetCloudEnabledForApp",   0, steam32_ret0);

  // Flat C API: ISteamUGC
  reg32_custom(dll, "SteamAPI_ISteamUGC_GetNumSubscribedItems",             0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUGC_GetSubscribedItems",                0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUGC_GetItemState",                      0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUGC_GetItemInstallInfo",                0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest",      0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUGC_SendQueryUGCRequest",               0, steam32_ret0);
  reg32_custom(dll, "SteamAPI_ISteamUGC_ReleaseQueryUGCRequest",            0, steam32_ret1);
  reg32_custom(dll, "SteamAPI_ISteamUGC_Init",                              0, steam32_ret1);
}

} // namespace urn::win32
