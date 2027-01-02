#include "cpu/exec_backend.hpp"
#include "ashes/steam/steam_condenser.hpp"

#include "common/log.hpp"
#include "runtime/win32_types.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace urn::win32::steam_detail {

namespace fs = std::filesystem;

namespace {

constexpr size_t kVtableSlots = 96;

struct SteamObj {
  void** vtable;
  const char* name;
};

// Safe default method for unimplemented/optional Steam interface slots: returns 0 (false/nullptr/0).
URN_MS_ABI uint64_t steam_noop_method(void* /*self*/) {
  return 0;
}

void init_default_vtable(void* (&vt)[kVtableSlots]) {
  static void* s_noop = ::urn::cpu::wrap_com64_slot(&steam_noop_method);
  for (size_t i = 0; i < kVtableSlots; ++i) {
    vt[i] = s_noop;
  }
}

// ============================================================================
// ISteamUser (SteamUser023)
// ============================================================================
URN_MS_ABI int32_t su_GetHSteamUser(void*) { return 1; }
URN_MS_ABI uint8_t su_BLoggedOn(void*) { return 1; }
// Note: In MSVC x64 C++ ABI, member functions returning any C++ class/struct (like `CSteamID`)
// pass a hidden return-buffer pointer in RDX (`out`) and return `out` in RAX!
URN_MS_ABI uint64_t* su_GetSteamID(void*, uint64_t* out) {
  if (out) *out = get_steam_id();
  return out;
}
URN_MS_ABI uint8_t su_GetUserDataFolder(void*, char* pchBuffer, int32_t cubBuffer) {
  if (!pchBuffer || cubBuffer <= 0) return 0;
  std::string dir = "C:\\Users\\urn\\AppData\\Local\\UrnSteam";
  std::snprintf(pchBuffer, static_cast<size_t>(cubBuffer), "%s", dir.c_str());
  return 1;
}
URN_MS_ABI uint8_t su_BIsBehindNAT(void*) { return 0; }
URN_MS_ABI uint32_t su_GetPlayerSteamLevel(void*) { return 1; }

void* g_vt_user[kVtableSlots];
SteamObj g_obj_user{g_vt_user, "ISteamUser"};

// ============================================================================
// ISteamApps (STEAMAPPS_INTERFACE_VERSION008)
// ============================================================================
URN_MS_ABI uint8_t sa_BIsSubscribed(void*) { return 1; }
URN_MS_ABI uint8_t sa_BIsLowViolence(void*) { return 0; }
URN_MS_ABI uint8_t sa_BIsCybercafe(void*) { return 0; }
URN_MS_ABI uint8_t sa_BIsVACBanned(void*) { return 0; }
URN_MS_ABI const char* sa_GetCurrentGameLanguage(void*) { return get_language().c_str(); }
URN_MS_ABI const char* sa_GetAvailableGameLanguages(void*) { return "japanese,english,schinese,tchinese"; }
URN_MS_ABI uint8_t sa_BIsSubscribedApp(void*, uint32_t /*appID*/) { return 1; }
URN_MS_ABI uint8_t sa_BIsDlcInstalled(void*, uint32_t /*appID*/) { return 1; }
URN_MS_ABI uint32_t sa_GetEarliestPurchaseUnixTime(void*, uint32_t) { return 1700000000u; }
URN_MS_ABI uint8_t sa_BIsSubscribedFromFreeWeekend(void*) { return 0; }
URN_MS_ABI int32_t sa_GetDLCCount(void*) { return 0; }
URN_MS_ABI uint32_t sa_GetAppInstallDir(void*, uint32_t /*appID*/, char* pchFolder, uint32_t cchFolderBufferSize) {
  if (!pchFolder || cchFolderBufferSize == 0) return 0;
  const char* dir = "C:\\Game";
  std::snprintf(pchFolder, cchFolderBufferSize, "%s", dir);
  return static_cast<uint32_t>(std::strlen(pchFolder) + 1);
}
URN_MS_ABI uint8_t sa_BIsAppInstalled(void*, uint32_t /*appID*/) { return 1; }
URN_MS_ABI uint64_t* sa_GetAppOwner(void*, uint64_t* out) {
  if (out) *out = get_steam_id();
  return out;
}
URN_MS_ABI int32_t sa_GetAppBuildId(void*) { return 1; }
URN_MS_ABI uint8_t sa_BIsSubscribedFromFamilySharing(void*) { return 0; }

void* g_vt_apps[kVtableSlots];
SteamObj g_obj_apps{g_vt_apps, "ISteamApps"};

// ============================================================================
// ISteamUtils (SteamUtils010) — Shared steam_detail core
// ============================================================================
URN_MS_ABI uint32_t sut_GetSecondsSinceAppActive(void*) { return seconds_since_app_active(); }
URN_MS_ABI uint32_t sut_GetSecondsSinceComputerActive(void*) { return 3600u; }
URN_MS_ABI int32_t sut_GetConnectedUniverse(void*) { return 1; } // k_EUniversePublic
URN_MS_ABI uint32_t sut_GetServerRealTime(void*) { return server_real_time(); }
URN_MS_ABI const char* sut_GetIPCountry(void*) { return "JP"; }
URN_MS_ABI uint8_t sut_GetImageSize(void*, int32_t, uint32_t* w, uint32_t* h) {
  if (w) *w = 0;
  if (h) *h = 0;
  return 0;
}
URN_MS_ABI uint8_t sut_GetImageRGBA(void*, int32_t, uint8_t*, int32_t) { return 0; }
URN_MS_ABI uint8_t sut_GetCurrentBatteryPower(void*) { return 255; } // AC power
URN_MS_ABI uint32_t sut_GetAppID(void*) { return get_app_id(); }
URN_MS_ABI void sut_SetOverlayNotificationPosition(void*, int32_t) {}
URN_MS_ABI uint8_t sut_IsAPICallCompleted(void*, uint64_t, uint8_t* pbFailed) {
  if (pbFailed) *pbFailed = 0;
  return 1;
}
URN_MS_ABI uint8_t sut_IsOverlayEnabled(void*) { return 0; }
URN_MS_ABI uint8_t sut_BOverlayNeedsPresent(void*) { return 0; }
URN_MS_ABI const char* sut_GetSteamUILanguage(void*) { return get_language().c_str(); }
URN_MS_ABI uint8_t sut_IsSteamRunningInVR(void*) { return 0; }
URN_MS_ABI uint8_t sut_IsSteamInBigPictureMode(void*) { return 0; }
URN_MS_ABI uint8_t sut_IsSteamRunningOnSteamDeck(void*) { return 0; }

void* g_vt_utils[kVtableSlots];
SteamObj g_obj_utils{g_vt_utils, "ISteamUtils"};

// ============================================================================
// ISteamFriends (SteamFriends018) — Quiet/Offline: NEVER broadcasts presence!
// ============================================================================
URN_MS_ABI const char* sf_GetPersonaName(void*) { return "UrnUser"; }
URN_MS_ABI int32_t sf_GetPersonaState(void*) { return 0; } // k_EPersonaStateOffline
URN_MS_ABI int32_t sf_GetFriendCount(void*, int32_t) { return 0; }
URN_MS_ABI uint8_t sf_SetRichPresence(void*, const char* key, const char* value) {
  URN_TRACE("steam", "Suppressed SetRichPresence('%s', '%s') (offline condenser)",
            key ? key : "", value ? value : "");
  return 1; // Claim success without broadcasting anything!
}
URN_MS_ABI void sf_ClearRichPresence(void*) {}

void* g_vt_friends[kVtableSlots];
SteamObj g_obj_friends{g_vt_friends, "ISteamFriends"};

// ============================================================================
// ISteamUserStats (STEAMUSERSTATS_INTERFACE_VERSION013) — Shared steam_detail core
// ============================================================================
URN_MS_ABI uint8_t sus_RequestCurrentStats(void*) { return stats_request_current() ? 1 : 0; }
URN_MS_ABI uint8_t sus_GetStatInt(void*, const char* name, int32_t* pData) { return stats_get_int(name, pData) ? 1 : 0; }
URN_MS_ABI uint8_t sus_GetStatFloat(void*, const char* name, float* pData) { return stats_get_float(name, pData) ? 1 : 0; }
URN_MS_ABI uint8_t sus_SetStatInt(void*, const char* name, int32_t nData) { return stats_set_int(name, nData) ? 1 : 0; }
URN_MS_ABI uint8_t sus_SetStatFloat(void*, const char* name, float fData) { return stats_set_float(name, fData) ? 1 : 0; }
URN_MS_ABI uint8_t sus_UpdateAvgRateStat(void*, const char*, float, double) { return 1; }
URN_MS_ABI uint8_t sus_GetAchievement(void*, const char* name, uint8_t* pbAchieved) { return stats_get_achievement(name, pbAchieved) ? 1 : 0; }
URN_MS_ABI uint8_t sus_SetAchievement(void*, const char* name) { return stats_set_achievement(name) ? 1 : 0; }
URN_MS_ABI uint8_t sus_ClearAchievement(void*, const char* name) { return stats_clear_achievement(name) ? 1 : 0; }
URN_MS_ABI uint8_t sus_StoreStats(void*) { return stats_store() ? 1 : 0; }
URN_MS_ABI uint8_t sus_ResetAllStats(void*, uint8_t bAchievementsToo) { return stats_reset_all(bAchievementsToo != 0) ? 1 : 0; }
URN_MS_ABI uint8_t sus_GetAchievementAndUnlockTime(void*, const char* name, uint8_t* pbAchieved, uint32_t* punUnlockTime) {
  if (punUnlockTime) *punUnlockTime = 0;
  return stats_get_achievement(name, pbAchieved) ? 1 : 0;
}
URN_MS_ABI int32_t sus_GetAchievementIcon(void*, const char*) { return 0; }
URN_MS_ABI const char* sus_GetAchievementDisplayAttribute(void*, const char* /*pchName*/, const char* pchKey) {
  if (pchKey && std::strcmp(pchKey, "hidden") == 0) return "0";
  return "";
}
URN_MS_ABI uint8_t sus_IndicateAchievementProgress(void*, const char*, uint32_t, uint32_t) { return 1; }
URN_MS_ABI uint32_t sus_GetNumAchievements(void*) { return 0; }
URN_MS_ABI const char* sus_GetAchievementName(void*, uint32_t) { return ""; }

void* g_vt_userstats12[kVtableSlots];
SteamObj g_obj_userstats12{g_vt_userstats12, "ISteamUserStats012"};

void* g_vt_userstats13[kVtableSlots];
SteamObj g_obj_userstats13{g_vt_userstats13, "ISteamUserStats013"};

// ============================================================================
// ISteamRemoteStorage (STEAMREMOTESTORAGE_INTERFACE_VERSION016) — Shared steam_detail core
// ============================================================================
URN_MS_ABI uint8_t srs_FileWrite(void*, const char* pchFile, const void* pvData, int32_t cubData) {
  return cloud_write(pchFile, pvData, cubData) ? 1 : 0;
}
URN_MS_ABI int32_t srs_FileRead(void*, const char* pchFile, void* pvData, int32_t cubDataToRead) {
  return cloud_read(pchFile, pvData, cubDataToRead);
}
URN_MS_ABI uint8_t srs_FileForget(void*, const char*) { return 1; }
URN_MS_ABI uint8_t srs_FileDelete(void*, const char* pchFile) { return cloud_delete(pchFile) ? 1 : 0; }
URN_MS_ABI uint8_t srs_FileExists(void*, const char* pchFile) { return cloud_exists(pchFile) ? 1 : 0; }
URN_MS_ABI uint8_t srs_FilePersisted(void*, const char* pchFile) { return cloud_exists(pchFile) ? 1 : 0; }
URN_MS_ABI int32_t srs_GetFileSize(void*, const char* pchFile) { return cloud_file_size(pchFile); }
URN_MS_ABI int64_t srs_GetFileTimestamp(void*, const char*) { return 1700000000LL; }
URN_MS_ABI int32_t srs_GetFileCount(void*) { return cloud_file_count(); }
URN_MS_ABI const char* srs_GetFileNameAndSize(void*, int32_t iFile, int32_t* pnFileSizeInBytes) {
  static thread_local std::string s_name;
  s_name = cloud_file_name_and_size(iFile, pnFileSizeInBytes);
  return s_name.c_str();
}
URN_MS_ABI uint8_t srs_GetQuota(void*, uint64_t* pnTotalBytes, uint64_t* puAvailableBytes) {
  if (pnTotalBytes) *pnTotalBytes = 100ULL * 1024 * 1024;
  if (puAvailableBytes) *puAvailableBytes = 99ULL * 1024 * 1024;
  return 1;
}
URN_MS_ABI uint8_t srs_IsCloudEnabledForAccount(void*) { return 1; }
URN_MS_ABI uint8_t srs_IsCloudEnabledForApp(void*) { return 1; }
URN_MS_ABI void srs_SetCloudEnabledForApp(void*, uint8_t) {}

void* g_vt_remotestorage[kVtableSlots];
SteamObj g_obj_remotestorage{g_vt_remotestorage, "ISteamRemoteStorage"};

// ============================================================================
// ISteamInput (SteamInput006) & ISteamController — Init succeeds, 0 controllers
// ============================================================================
URN_MS_ABI uint8_t si_Init(void*, uint8_t /*bExplicitlyCallRunFrame*/) { return 1; }
URN_MS_ABI uint8_t si_Shutdown(void*) { return 1; }
URN_MS_ABI uint8_t si_SetInputActionManifestFilePath(void*, const char*) { return 1; }
URN_MS_ABI void si_RunFrame(void*, uint8_t) {}
URN_MS_ABI int32_t si_GetConnectedControllers(void*, uint64_t* /*handlesOut*/) { return 0; }

void* g_vt_input[kVtableSlots];
SteamObj g_obj_input{g_vt_input, "ISteamInput"};

// ============================================================================
// ISteamClient & Generic No-op Interface
// ============================================================================
URN_MS_ABI int32_t sc_CreateSteamPipe(void*) { return 1; }
URN_MS_ABI uint8_t sc_BReleaseSteamPipe(void*, int32_t) { return 1; }
URN_MS_ABI int32_t sc_ConnectToGlobalUser(void*, int32_t) { return 1; }
URN_MS_ABI void sc_ReleaseUser(void*, int32_t, int32_t) {}
URN_MS_ABI void* sc_GetISteamUser(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamUser"); }
URN_MS_ABI void* sc_GetISteamGameServer(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamGameServer"); }
URN_MS_ABI void* sc_GetISteamFriends(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamFriends"); }
URN_MS_ABI void* sc_GetISteamUtils(void*, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamUtils"); }
URN_MS_ABI void* sc_GetISteamMatchmaking(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamMatchMaking"); }
URN_MS_ABI void* sc_GetISteamMatchmakingServers(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamMatchMakingServers"); }
URN_MS_ABI void* sc_GetISteamGenericInterface(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "Generic"); }
URN_MS_ABI void* sc_GetISteamUserStats(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamUserStats"); }
URN_MS_ABI void* sc_GetISteamApps(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamApps"); }
URN_MS_ABI void* sc_GetISteamNetworking(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamNetworking"); }
URN_MS_ABI void* sc_GetISteamRemoteStorage(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamRemoteStorage"); }
URN_MS_ABI void* sc_GetISteamScreenshots(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamScreenshots"); }
URN_MS_ABI void* sc_GetISteamController(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamController"); }
URN_MS_ABI void* sc_GetISteamUGC(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamUGC"); }
URN_MS_ABI void* sc_GetISteamHTTP(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamHTTP"); }
URN_MS_ABI void* sc_GetISteamInput(void*, int32_t, int32_t, const char* v) { return find_or_create_interface(v ? v : "SteamInput"); }

void* g_vt_client[kVtableSlots];
SteamObj g_obj_client{g_vt_client, "ISteamClient"};

void* g_vt_noop[kVtableSlots];
SteamObj g_obj_noop{g_vt_noop, "ISteamGenericNoop"};

void init_vtables_once() {
  static bool s_inited = false;
  if (s_inited) return;
  s_inited = true;

  init_default_vtable(g_vt_noop);

  // ISteamUser (SteamUser023)
  init_default_vtable(g_vt_user);
  g_vt_user[0]  = ::urn::cpu::wrap_com64_slot(&su_GetHSteamUser);
  g_vt_user[1]  = ::urn::cpu::wrap_com64_slot(&su_BLoggedOn);
  g_vt_user[2]  = ::urn::cpu::wrap_com64_slot(&su_GetSteamID);
  g_vt_user[6]  = ::urn::cpu::wrap_com64_slot(&su_GetUserDataFolder);
  g_vt_user[15] = ::urn::cpu::wrap_com64_slot(&su_BIsBehindNAT);
  g_vt_user[19] = ::urn::cpu::wrap_com64_slot(&su_GetPlayerSteamLevel);

  // ISteamApps (STEAMAPPS_INTERFACE_VERSION008)
  init_default_vtable(g_vt_apps);
  g_vt_apps[0]  = ::urn::cpu::wrap_com64_slot(&sa_BIsSubscribed);
  g_vt_apps[1]  = ::urn::cpu::wrap_com64_slot(&sa_BIsLowViolence);
  g_vt_apps[2]  = ::urn::cpu::wrap_com64_slot(&sa_BIsCybercafe);
  g_vt_apps[3]  = ::urn::cpu::wrap_com64_slot(&sa_BIsVACBanned);
  g_vt_apps[4]  = ::urn::cpu::wrap_com64_slot(&sa_GetCurrentGameLanguage);
  g_vt_apps[5]  = ::urn::cpu::wrap_com64_slot(&sa_GetAvailableGameLanguages);
  g_vt_apps[6]  = ::urn::cpu::wrap_com64_slot(&sa_BIsSubscribedApp);
  g_vt_apps[7]  = ::urn::cpu::wrap_com64_slot(&sa_BIsDlcInstalled);
  g_vt_apps[8]  = ::urn::cpu::wrap_com64_slot(&sa_GetEarliestPurchaseUnixTime);
  g_vt_apps[9]  = ::urn::cpu::wrap_com64_slot(&sa_BIsSubscribedFromFreeWeekend);
  g_vt_apps[10] = ::urn::cpu::wrap_com64_slot(&sa_GetDLCCount);
  g_vt_apps[16] = ::urn::cpu::wrap_com64_slot(&sa_GetAppInstallDir);
  g_vt_apps[17] = ::urn::cpu::wrap_com64_slot(&sa_BIsAppInstalled);
  g_vt_apps[18] = ::urn::cpu::wrap_com64_slot(&sa_GetAppOwner);
  g_vt_apps[22] = ::urn::cpu::wrap_com64_slot(&sa_GetAppBuildId);
  g_vt_apps[24] = ::urn::cpu::wrap_com64_slot(&sa_BIsSubscribedFromFamilySharing);

  // ISteamUtils (SteamUtils010)
  init_default_vtable(g_vt_utils);
  g_vt_utils[0]  = ::urn::cpu::wrap_com64_slot(&sut_GetSecondsSinceAppActive);
  g_vt_utils[1]  = ::urn::cpu::wrap_com64_slot(&sut_GetSecondsSinceComputerActive);
  g_vt_utils[2]  = ::urn::cpu::wrap_com64_slot(&sut_GetConnectedUniverse);
  g_vt_utils[3]  = ::urn::cpu::wrap_com64_slot(&sut_GetServerRealTime);
  g_vt_utils[4]  = ::urn::cpu::wrap_com64_slot(&sut_GetIPCountry);
  g_vt_utils[5]  = ::urn::cpu::wrap_com64_slot(&sut_GetImageSize);
  g_vt_utils[6]  = ::urn::cpu::wrap_com64_slot(&sut_GetImageRGBA);
  g_vt_utils[8]  = ::urn::cpu::wrap_com64_slot(&sut_GetCurrentBatteryPower);
  g_vt_utils[9]  = ::urn::cpu::wrap_com64_slot(&sut_GetAppID);
  g_vt_utils[10] = ::urn::cpu::wrap_com64_slot(&sut_SetOverlayNotificationPosition);
  g_vt_utils[11] = ::urn::cpu::wrap_com64_slot(&sut_IsAPICallCompleted);
  g_vt_utils[16] = ::urn::cpu::wrap_com64_slot(&sut_IsOverlayEnabled);
  g_vt_utils[17] = ::urn::cpu::wrap_com64_slot(&sut_BOverlayNeedsPresent);
  g_vt_utils[25] = ::urn::cpu::wrap_com64_slot(&sut_GetSteamUILanguage);
  g_vt_utils[26] = ::urn::cpu::wrap_com64_slot(&sut_IsSteamRunningInVR);
  g_vt_utils[28] = ::urn::cpu::wrap_com64_slot(&sut_IsSteamInBigPictureMode);
  g_vt_utils[36] = ::urn::cpu::wrap_com64_slot(&sut_IsSteamRunningOnSteamDeck);

  // ISteamFriends (SteamFriends018)
  init_default_vtable(g_vt_friends);
  g_vt_friends[0]  = ::urn::cpu::wrap_com64_slot(&sf_GetPersonaName);
  g_vt_friends[2]  = ::urn::cpu::wrap_com64_slot(&sf_GetPersonaState);
  g_vt_friends[3]  = ::urn::cpu::wrap_com64_slot(&sf_GetFriendCount);
  g_vt_friends[43] = ::urn::cpu::wrap_com64_slot(&sf_SetRichPresence);
  g_vt_friends[44] = ::urn::cpu::wrap_com64_slot(&sf_ClearRichPresence);

  // ISteamUserStats012 (has RequestCurrentStats at slot 0)
  init_default_vtable(g_vt_userstats12);
  g_vt_userstats12[0]  = ::urn::cpu::wrap_com64_slot(&sus_RequestCurrentStats);
  g_vt_userstats12[1]  = ::urn::cpu::wrap_com64_slot(&sus_GetStatInt);
  g_vt_userstats12[2]  = ::urn::cpu::wrap_com64_slot(&sus_GetStatFloat);
  g_vt_userstats12[3]  = ::urn::cpu::wrap_com64_slot(&sus_SetStatInt);
  g_vt_userstats12[4]  = ::urn::cpu::wrap_com64_slot(&sus_SetStatFloat);
  g_vt_userstats12[5]  = ::urn::cpu::wrap_com64_slot(&sus_UpdateAvgRateStat);
  g_vt_userstats12[6]  = ::urn::cpu::wrap_com64_slot(&sus_GetAchievement);
  g_vt_userstats12[7]  = ::urn::cpu::wrap_com64_slot(&sus_SetAchievement);
  g_vt_userstats12[8]  = ::urn::cpu::wrap_com64_slot(&sus_ClearAchievement);
  g_vt_userstats12[9]  = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementAndUnlockTime);
  g_vt_userstats12[10] = ::urn::cpu::wrap_com64_slot(&sus_StoreStats);
  g_vt_userstats12[11] = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementIcon);
  g_vt_userstats12[12] = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementDisplayAttribute);
  g_vt_userstats12[13] = ::urn::cpu::wrap_com64_slot(&sus_IndicateAchievementProgress);
  g_vt_userstats12[14] = ::urn::cpu::wrap_com64_slot(&sus_GetNumAchievements);
  g_vt_userstats12[15] = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementName);

  // ISteamUserStats013 (SDK 1.61+: RequestCurrentStats removed, slots shifted -1)
  init_default_vtable(g_vt_userstats13);
  g_vt_userstats13[0]  = ::urn::cpu::wrap_com64_slot(&sus_GetStatInt);
  g_vt_userstats13[1]  = ::urn::cpu::wrap_com64_slot(&sus_GetStatFloat);
  g_vt_userstats13[2]  = ::urn::cpu::wrap_com64_slot(&sus_SetStatInt);
  g_vt_userstats13[3]  = ::urn::cpu::wrap_com64_slot(&sus_SetStatFloat);
  g_vt_userstats13[4]  = ::urn::cpu::wrap_com64_slot(&sus_UpdateAvgRateStat);
  g_vt_userstats13[5]  = ::urn::cpu::wrap_com64_slot(&sus_GetAchievement);
  g_vt_userstats13[6]  = ::urn::cpu::wrap_com64_slot(&sus_SetAchievement);
  g_vt_userstats13[7]  = ::urn::cpu::wrap_com64_slot(&sus_ClearAchievement);
  g_vt_userstats13[8]  = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementAndUnlockTime);
  g_vt_userstats13[9]  = ::urn::cpu::wrap_com64_slot(&sus_StoreStats);
  g_vt_userstats13[10] = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementIcon);
  g_vt_userstats13[11] = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementDisplayAttribute);
  g_vt_userstats13[12] = ::urn::cpu::wrap_com64_slot(&sus_IndicateAchievementProgress);
  g_vt_userstats13[13] = ::urn::cpu::wrap_com64_slot(&sus_GetNumAchievements);
  g_vt_userstats13[14] = ::urn::cpu::wrap_com64_slot(&sus_GetAchievementName);

  // ISteamRemoteStorage (STEAMREMOTESTORAGE_INTERFACE_VERSION016)
  init_default_vtable(g_vt_remotestorage);
  g_vt_remotestorage[0]  = ::urn::cpu::wrap_com64_slot(&srs_FileWrite);
  g_vt_remotestorage[1]  = ::urn::cpu::wrap_com64_slot(&srs_FileRead);
  g_vt_remotestorage[4]  = ::urn::cpu::wrap_com64_slot(&srs_FileForget);
  g_vt_remotestorage[5]  = ::urn::cpu::wrap_com64_slot(&srs_FileDelete);
  g_vt_remotestorage[10] = ::urn::cpu::wrap_com64_slot(&srs_FileExists);
  g_vt_remotestorage[11] = ::urn::cpu::wrap_com64_slot(&srs_FilePersisted);
  g_vt_remotestorage[12] = ::urn::cpu::wrap_com64_slot(&srs_GetFileSize);
  g_vt_remotestorage[13] = ::urn::cpu::wrap_com64_slot(&srs_GetFileTimestamp);
  g_vt_remotestorage[15] = ::urn::cpu::wrap_com64_slot(&srs_GetFileCount);
  g_vt_remotestorage[16] = ::urn::cpu::wrap_com64_slot(&srs_GetFileNameAndSize);
  g_vt_remotestorage[17] = ::urn::cpu::wrap_com64_slot(&srs_GetQuota);
  g_vt_remotestorage[18] = ::urn::cpu::wrap_com64_slot(&srs_IsCloudEnabledForAccount);
  g_vt_remotestorage[19] = ::urn::cpu::wrap_com64_slot(&srs_IsCloudEnabledForApp);
  g_vt_remotestorage[20] = ::urn::cpu::wrap_com64_slot(&srs_SetCloudEnabledForApp);

  // ISteamInput (SteamInput006)
  init_default_vtable(g_vt_input);
  g_vt_input[0] = ::urn::cpu::wrap_com64_slot(&si_Init);
  g_vt_input[1] = ::urn::cpu::wrap_com64_slot(&si_Shutdown);
  g_vt_input[2] = ::urn::cpu::wrap_com64_slot(&si_SetInputActionManifestFilePath);
  g_vt_input[3] = ::urn::cpu::wrap_com64_slot(&si_RunFrame);
  g_vt_input[5] = ::urn::cpu::wrap_com64_slot(&si_GetConnectedControllers);

  // ISteamClient
  init_default_vtable(g_vt_client);
  g_vt_client[0]  = ::urn::cpu::wrap_com64_slot(&sc_CreateSteamPipe);
  g_vt_client[1]  = ::urn::cpu::wrap_com64_slot(&sc_BReleaseSteamPipe);
  g_vt_client[2]  = ::urn::cpu::wrap_com64_slot(&sc_ConnectToGlobalUser);
  g_vt_client[4]  = ::urn::cpu::wrap_com64_slot(&sc_ReleaseUser);
  g_vt_client[5]  = ::urn::cpu::wrap_com64_slot(&sc_GetISteamUser);
  g_vt_client[6]  = ::urn::cpu::wrap_com64_slot(&sc_GetISteamGameServer);
  g_vt_client[8]  = ::urn::cpu::wrap_com64_slot(&sc_GetISteamFriends);
  g_vt_client[9]  = ::urn::cpu::wrap_com64_slot(&sc_GetISteamUtils);
  g_vt_client[10] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamMatchmaking);
  g_vt_client[11] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamMatchmakingServers);
  g_vt_client[12] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamGenericInterface);
  g_vt_client[13] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamUserStats);
  g_vt_client[15] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamApps);
  g_vt_client[16] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamNetworking);
  g_vt_client[17] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamRemoteStorage);
  g_vt_client[18] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamScreenshots);
  g_vt_client[23] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamController);
  g_vt_client[24] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamUGC);
  g_vt_client[28] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamHTTP);
  g_vt_client[34] = ::urn::cpu::wrap_com64_slot(&sc_GetISteamInput);
}

} // namespace

void* get_steam_client_interface() {
  init_vtables_once();
  return &g_obj_client;
}

void* find_or_create_interface(std::string_view version) {
  init_vtables_once();
  if (version.starts_with("SteamUserStats") || version.starts_with("STEAMUSERSTATS")) {
    if (version.ends_with("013")) return &g_obj_userstats13;
    return &g_obj_userstats12;
  }
  if (version.starts_with("SteamUser")) {
    return &g_obj_user;
  }
  if (version.starts_with("STEAMAPPS") || version.starts_with("SteamApps")) {
    return &g_obj_apps;
  }
  if (version.starts_with("SteamUtils")) {
    return &g_obj_utils;
  }
  if (version.starts_with("SteamFriends")) {
    return &g_obj_friends;
  }
  if (version.starts_with("STEAMREMOTESTORAGE") || version.starts_with("SteamRemoteStorage")) {
    return &g_obj_remotestorage;
  }
  if (version.starts_with("SteamInput") || version.starts_with("SteamController")) {
    return &g_obj_input;
  }
  if (version.starts_with("SteamClient")) {
    return &g_obj_client;
  }
  URN_TRACE("steam", "Returning quiet no-op interface for '%.*s'",
            static_cast<int>(version.size()), version.data());
  return &g_obj_noop;
}

// Flat C Steamworks SDK / Facepunch.Steamworks accessors & method exports
namespace {
URN_MS_ABI void* sf_acc_User()          { return find_or_create_interface("SteamUser"); }
URN_MS_ABI void* sf_acc_Apps()          { return find_or_create_interface("SteamApps"); }
URN_MS_ABI void* sf_acc_Utils()         { return find_or_create_interface("SteamUtils"); }
URN_MS_ABI void* sf_acc_Friends()       { return find_or_create_interface("SteamFriends"); }
URN_MS_ABI void* sf_acc_UserStats()     { return find_or_create_interface("SteamUserStats012"); }
URN_MS_ABI void* sf_acc_RemoteStorage() { return find_or_create_interface("SteamRemoteStorage"); }
URN_MS_ABI void* sf_acc_Input()         { return find_or_create_interface("SteamInput"); }
URN_MS_ABI void* sf_acc_Noop()          { return find_or_create_interface("Noop"); }
URN_MS_ABI uint64_t sf_flat_GetSteamID(void*) { return get_steam_id(); }
URN_MS_ABI uint32_t sf_ret24k(void*)    { return 24000u; }
URN_MS_ABI uint32_t sf_ret0(void*)      { return 0; }
URN_MS_ABI uint8_t  sf_ret_false(void*) { return 0; }
URN_MS_ABI uint8_t  sf_ret_true(void*)  { return 1; }
} // namespace

void register_steam_flat_apis(Runtime& rt, const char* dll) {
  // Versioned flat interface accessors
  for (const char* nm : {"SteamAPI_SteamUser_v020", "SteamAPI_SteamUser_v021", "SteamAPI_SteamUser_v022", "SteamAPI_SteamUser_v023"})
    rt.register_api(dll, nm, &sf_acc_User);
  for (const char* nm : {"SteamAPI_SteamApps_v008"})
    rt.register_api(dll, nm, &sf_acc_Apps);
  for (const char* nm : {"SteamAPI_SteamUtils_v009", "SteamAPI_SteamUtils_v010"})
    rt.register_api(dll, nm, &sf_acc_Utils);
  for (const char* nm : {"SteamAPI_SteamFriends_v017", "SteamAPI_SteamFriends_v018"})
    rt.register_api(dll, nm, &sf_acc_Friends);
  for (const char* nm : {"SteamAPI_SteamUserStats_v011", "SteamAPI_SteamUserStats_v012", "SteamAPI_SteamUserStats_v013"})
    rt.register_api(dll, nm, &sf_acc_UserStats);
  for (const char* nm : {"SteamAPI_SteamRemoteStorage_v014", "SteamAPI_SteamRemoteStorage_v016"})
    rt.register_api(dll, nm, &sf_acc_RemoteStorage);
  for (const char* nm : {"SteamAPI_SteamInput_v001", "SteamAPI_SteamInput_v002", "SteamAPI_SteamInput_v005", "SteamAPI_SteamInput_v006", "SteamAPI_SteamController_v008"})
    rt.register_api(dll, nm, &sf_acc_Input);
  for (const char* nm : {
           "SteamAPI_SteamUGC_v015", "SteamAPI_SteamUGC_v016", "SteamAPI_SteamUGC_v017", "SteamAPI_SteamUGC_v018", "SteamAPI_SteamUGC_v020",
           "SteamAPI_SteamNetworking_v006", "SteamAPI_SteamNetworkingUtils_v004", "SteamAPI_SteamNetworkingUtils_SteamAPI_v004",
           "SteamAPI_SteamNetworkingSockets_v012", "SteamAPI_SteamNetworkingSockets_SteamAPI_v012",
           "SteamAPI_SteamNetworkingMessages_SteamAPI_v002", "SteamAPI_SteamMatchmaking_v009", "SteamAPI_SteamMatchmakingServers_v002",
           "SteamAPI_SteamScreenshots_v003", "SteamAPI_SteamHTTP_v003", "SteamAPI_SteamInventory_v003", "SteamAPI_SteamMusic_v001",
           "SteamAPI_SteamMusicRemote_v001", "SteamAPI_SteamHTMLSurface_v005", "SteamAPI_SteamVideo_v002", "SteamAPI_SteamParties_v002",
           "SteamAPI_SteamRemotePlay_v001", "SteamAPI_SteamParentalSettings_v001", "SteamAPI_SteamAppList_v001", "SteamAPI_SteamGameSearch_v001",
           "SteamAPI_SteamGameServer_v014", "SteamAPI_SteamGameServerHTTP_v003", "SteamAPI_SteamGameServerInventory_v003",
           "SteamAPI_SteamGameServerNetworking_v006", "SteamAPI_SteamGameServerNetworkingMessages_SteamAPI_v002",
           "SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v012", "SteamAPI_SteamGameServerStats_v001",
           "SteamAPI_SteamGameServerUGC_v016", "SteamAPI_SteamGameServerUtils_v010"})
    rt.register_api(dll, nm, &sf_acc_Noop);

  // Flat ISteamApps_*
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsSubscribed", &sa_BIsSubscribed);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsLowViolence", &sa_BIsLowViolence);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsCybercafe", &sa_BIsCybercafe);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsVACBanned", &sa_BIsVACBanned);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetCurrentGameLanguage", &sa_GetCurrentGameLanguage);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetAvailableGameLanguages", &sa_GetAvailableGameLanguages);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsSubscribedApp", &sa_BIsSubscribedApp);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsDlcInstalled", &sa_BIsDlcInstalled);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetEarliestPurchaseUnixTime", &sa_GetEarliestPurchaseUnixTime);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsSubscribedFromFreeWeekend", &sa_BIsSubscribedFromFreeWeekend);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetDLCCount", &sa_GetDLCCount);
  rt.register_api(dll, "SteamAPI_ISteamApps_BGetDLCDataByIndex", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetAppInstallDir", &sa_GetAppInstallDir);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsAppInstalled", &sa_BIsAppInstalled);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetAppOwner", &sf_flat_GetSteamID);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetAppBuildId", &sa_GetAppBuildId);
  rt.register_api(dll, "SteamAPI_ISteamApps_BIsSubscribedFromFamilySharing", &sa_BIsSubscribedFromFamilySharing);
  rt.register_api(dll, "SteamAPI_ISteamApps_GetLaunchQueryParam", &sf_GetPersonaName); // non-null string

  // Flat ISteamUser_*
  rt.register_api(dll, "SteamAPI_ISteamUser_BLoggedOn", &su_BLoggedOn);
  rt.register_api(dll, "SteamAPI_ISteamUser_GetSteamID", &sf_flat_GetSteamID);
  rt.register_api(dll, "SteamAPI_ISteamUser_GetPlayerSteamLevel", &su_GetPlayerSteamLevel);
  rt.register_api(dll, "SteamAPI_ISteamUser_GetVoiceOptimalSampleRate", &sf_ret24k);

  // Flat ISteamUtils_*
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetSecondsSinceAppActive", &sut_GetSecondsSinceAppActive);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetSecondsSinceComputerActive", &sut_GetSecondsSinceComputerActive);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetConnectedUniverse", &sut_GetConnectedUniverse);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetServerRealTime", &sut_GetServerRealTime);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetIPCountry", &sut_GetIPCountry);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetImageSize", &sut_GetImageSize);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetImageRGBA", &sut_GetImageRGBA);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetCurrentBatteryPower", &sut_GetCurrentBatteryPower);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetAppID", &sut_GetAppID);
  rt.register_api(dll, "SteamAPI_ISteamUtils_SetOverlayNotificationPosition", &sut_SetOverlayNotificationPosition);
  rt.register_api(dll, "SteamAPI_ISteamUtils_IsAPICallCompleted", &sut_IsAPICallCompleted);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetAPICallResult", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUtils_IsOverlayEnabled", &sut_IsOverlayEnabled);
  rt.register_api(dll, "SteamAPI_ISteamUtils_BOverlayNeedsPresent", &sut_BOverlayNeedsPresent);
  rt.register_api(dll, "SteamAPI_ISteamUtils_GetSteamUILanguage", &sut_GetSteamUILanguage);
  rt.register_api(dll, "SteamAPI_ISteamUtils_IsSteamRunningInVR", &sut_IsSteamRunningInVR);
  rt.register_api(dll, "SteamAPI_ISteamUtils_IsSteamInBigPictureMode", &sut_IsSteamInBigPictureMode);
  rt.register_api(dll, "SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck", &sut_IsSteamRunningOnSteamDeck);

  // Flat ISteamFriends_*
  rt.register_api(dll, "SteamAPI_ISteamFriends_GetPersonaName", &sf_GetPersonaName);
  rt.register_api(dll, "SteamAPI_ISteamFriends_GetPersonaState", &sf_GetPersonaState);
  rt.register_api(dll, "SteamAPI_ISteamFriends_GetFriendCount", &sf_GetFriendCount);
  rt.register_api(dll, "SteamAPI_ISteamFriends_SetRichPresence", &sf_SetRichPresence);
  rt.register_api(dll, "SteamAPI_ISteamFriends_ClearRichPresence", &sf_ClearRichPresence);

  // Flat ISteamUserStats_*
  rt.register_api(dll, "SteamAPI_ISteamUserStats_RequestCurrentStats", &sus_RequestCurrentStats);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetStatInt32", &sus_GetStatInt);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetStatFloat", &sus_GetStatFloat);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_SetStatInt32", &sus_SetStatInt);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_SetStatFloat", &sus_SetStatFloat);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_UpdateAvgRateStat", &sus_UpdateAvgRateStat);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievement", &sus_GetAchievement);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_SetAchievement", &sus_SetAchievement);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_ClearAchievement", &sus_ClearAchievement);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime", &sus_GetAchievementAndUnlockTime);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_StoreStats", &sus_StoreStats);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_ResetAllStats", &sus_ResetAllStats);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementIcon", &sus_GetAchievementIcon);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute", &sus_GetAchievementDisplayAttribute);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_IndicateAchievementProgress", &sus_IndicateAchievementProgress);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetNumAchievements", &sus_GetNumAchievements);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementName", &sus_GetAchievementName);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_RequestUserStats", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetUserStatInt32", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetUserStatFloat", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetUserAchievement", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_FindOrCreateLeaderboard", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_FindLeaderboard", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetLeaderboardName", &sus_GetAchievementName);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetLeaderboardEntryCount", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetLeaderboardSortMethod", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetLeaderboardDisplayType", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_DownloadLeaderboardEntries", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_DownloadLeaderboardEntriesForUsers", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetDownloadedLeaderboardEntry", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_UploadLeaderboardScore", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_AttachLeaderboardUGCHandle", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetNumberOfCurrentPlayers", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_RequestGlobalAchievementPercentages", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetMostAchievedAchievementInfo", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetNextMostAchievedAchievementInfo", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementAchievedPercent", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_RequestGlobalStats", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetGlobalStatInt64", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetGlobalStatDouble", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetGlobalStatHistoryInt64", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetGlobalStatHistoryDouble", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementProgressLimitsInt32", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUserStats_GetAchievementProgressLimitsFloat", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamFriends_ActivateGameOverlay", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamFriends_ActivateGameOverlayToUser", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamFriends_ActivateGameOverlayToStore", &sf_ret0);

  // Flat ISteamRemoteStorage_*
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_FileWrite", &srs_FileWrite);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_FileRead", &srs_FileRead);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_FileForget", &srs_FileForget);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_FileDelete", &srs_FileDelete);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_FileExists", &srs_FileExists);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_FilePersisted", &srs_FilePersisted);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_GetFileSize", &srs_GetFileSize);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_GetFileTimestamp", &srs_GetFileTimestamp);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_GetFileCount", &srs_GetFileCount);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_GetFileNameAndSize", &srs_GetFileNameAndSize);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_GetQuota", &srs_GetQuota);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount", &srs_IsCloudEnabledForAccount);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp", &srs_IsCloudEnabledForApp);
  rt.register_api(dll, "SteamAPI_ISteamRemoteStorage_SetCloudEnabledForApp", &srs_SetCloudEnabledForApp);

  // Flat ISteamUGC_* (safe offline workshop queries)
  rt.register_api(dll, "SteamAPI_ISteamUGC_GetNumSubscribedItems", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUGC_GetSubscribedItems", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUGC_GetItemState", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUGC_GetItemInstallInfo", &sf_ret_false);
  rt.register_api(dll, "SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SendQueryUGCRequest", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUGC_ReleaseQueryUGCRequest", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SuspendDownloads", &sf_ret0);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SetReturnKeyValueTags", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SetReturnLongDescription", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SetReturnMetadata", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SetReturnChildren", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SetReturnAdditionalPreviews", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_SetAllowCachedResponse", &sf_ret_true);
  rt.register_api(dll, "SteamAPI_ISteamUGC_Init", &sf_ret_true);
}

} // namespace urn::win32::steam_detail
