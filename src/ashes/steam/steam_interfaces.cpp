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
URN_MS_ABI void* sf_acc_Screenshots()   { return find_or_create_interface("SteamScreenshots"); }
URN_MS_ABI void* sf_acc_Client()        { return find_or_create_interface("SteamClient"); }
URN_MS_ABI void* sf_acc_Noop()          { return find_or_create_interface("Noop"); }
URN_MS_ABI uint64_t sf_flat_GetSteamID(void*) { return get_steam_id(); }
URN_MS_ABI uint32_t sf_ret24k(void*)    { return 24000u; }
URN_MS_ABI uint32_t sf_ret0(void*)      { return 0; }
URN_MS_ABI uint8_t  sf_ret_false(void*) { return 0; }
URN_MS_ABI uint8_t  sf_ret_true(void*)  { return 1; }
} // namespace

void register_steam_flat_apis(Runtime& rt, const char* dll) {
  // Versioned flat interface accessors
  for (const char* nm : {"SteamAPI_SteamUser_v019", "SteamAPI_SteamUser_v020", "SteamAPI_SteamUser_v021", "SteamAPI_SteamUser_v022", "SteamAPI_SteamUser_v023"})
    rt.register_api(dll, nm, &sf_acc_User);
  for (const char* nm : {"SteamAPI_SteamApps_v008"})
    rt.register_api(dll, nm, &sf_acc_Apps);
  for (const char* nm : {"SteamAPI_SteamUtils_v009", "SteamAPI_SteamUtils_v010"})
    rt.register_api(dll, nm, &sf_acc_Utils);
  for (const char* nm : {"SteamAPI_SteamFriends_v015", "SteamAPI_SteamFriends_v017", "SteamAPI_SteamFriends_v018"})
    rt.register_api(dll, nm, &sf_acc_Friends);
  for (const char* nm : {"SteamAPI_SteamUserStats_v011", "SteamAPI_SteamUserStats_v012", "SteamAPI_SteamUserStats_v013"})
    rt.register_api(dll, nm, &sf_acc_UserStats);
  for (const char* nm : {"SteamAPI_SteamRemoteStorage_v014", "SteamAPI_SteamRemoteStorage_v016"})
    rt.register_api(dll, nm, &sf_acc_RemoteStorage);
  for (const char* nm : {"SteamAPI_SteamInput_v001", "SteamAPI_SteamInput_v002", "SteamAPI_SteamInput_v005", "SteamAPI_SteamInput_v006", "SteamAPI_SteamController_v008"})
    rt.register_api(dll, nm, &sf_acc_Input);
  for (const char* nm : {"SteamAPI_SteamScreenshots_v003"})
    rt.register_api(dll, nm, &sf_acc_Screenshots);
  for (const char* nm : {"SteamAPI_SteamClient_v017", "SteamAPI_SteamClient_v018", "SteamAPI_SteamClient_v019", "SteamAPI_SteamClient_v020", "SteamAPI_SteamClient_v021"})
    rt.register_api(dll, nm, &sf_acc_Client);
  for (const char* nm : {
           "SteamAPI_SteamUGC_v014", "SteamAPI_SteamUGC_v015", "SteamAPI_SteamUGC_v016", "SteamAPI_SteamUGC_v017", "SteamAPI_SteamUGC_v018", "SteamAPI_SteamUGC_v020",
           "SteamAPI_SteamNetworking_v006", "SteamAPI_SteamNetworkingUtils_v004", "SteamAPI_SteamNetworkingUtils_SteamAPI_v004",
           "SteamAPI_SteamNetworkingSockets_v012", "SteamAPI_SteamNetworkingSockets_SteamAPI_v012",
           "SteamAPI_SteamNetworkingMessages_SteamAPI_v002", "SteamAPI_SteamMatchmaking_v009", "SteamAPI_SteamMatchmakingServers_v002",
           "SteamAPI_SteamHTTP_v003", "SteamAPI_SteamInventory_v003", "SteamAPI_SteamMusic_v001",
           "SteamAPI_SteamMusicRemote_v001", "SteamAPI_SteamHTMLSurface_v005", "SteamAPI_SteamVideo_v002", "SteamAPI_SteamParties_v002",
           "SteamAPI_SteamRemotePlay_v001", "SteamAPI_SteamParentalSettings_v001", "SteamAPI_SteamAppList_v001", "SteamAPI_SteamGameSearch_v001",
           "SteamAPI_SteamGameServer_v014", "SteamAPI_SteamGameServerHTTP_v003", "SteamAPI_SteamGameServerInventory_v003",
           "SteamAPI_SteamGameServerNetworking_v006", "SteamAPI_SteamGameServerNetworkingMessages_SteamAPI_v002",
           "SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v012", "SteamAPI_SteamGameServerStats_v001",
           "SteamAPI_SteamGameServerUGC_v016", "SteamAPI_SteamGameServerUtils_v010"})
    rt.register_api(dll, nm, &sf_acc_Noop);

  // Flat C Steamworks APIs: registered ONCE for BOTH steam_api64.dll (Win64) and steam_api.dll (Win32 __cdecl)!
  const char* dll32 = "steam_api.dll";
  auto reg_flat = [&]<auto Fn>(const char* name) {
    rt.register_api_both_cdecl<Fn>(dll, dll32, name);
  };

  // Flat ISteamApps_*
  reg_flat.template operator()<&sa_BIsSubscribed>("SteamAPI_ISteamApps_BIsSubscribed");
  reg_flat.template operator()<&sa_BIsLowViolence>("SteamAPI_ISteamApps_BIsLowViolence");
  reg_flat.template operator()<&sa_BIsCybercafe>("SteamAPI_ISteamApps_BIsCybercafe");
  reg_flat.template operator()<&sa_BIsVACBanned>("SteamAPI_ISteamApps_BIsVACBanned");
  reg_flat.template operator()<&sa_GetCurrentGameLanguage>("SteamAPI_ISteamApps_GetCurrentGameLanguage");
  reg_flat.template operator()<&sa_GetAvailableGameLanguages>("SteamAPI_ISteamApps_GetAvailableGameLanguages");
  reg_flat.template operator()<&sa_BIsSubscribedApp>("SteamAPI_ISteamApps_BIsSubscribedApp");
  reg_flat.template operator()<&sa_BIsDlcInstalled>("SteamAPI_ISteamApps_BIsDlcInstalled");
  reg_flat.template operator()<&sa_GetEarliestPurchaseUnixTime>("SteamAPI_ISteamApps_GetEarliestPurchaseUnixTime");
  reg_flat.template operator()<&sa_BIsSubscribedFromFreeWeekend>("SteamAPI_ISteamApps_BIsSubscribedFromFreeWeekend");
  reg_flat.template operator()<&sa_GetDLCCount>("SteamAPI_ISteamApps_GetDLCCount");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamApps_BGetDLCDataByIndex");
  reg_flat.template operator()<&sa_GetAppInstallDir>("SteamAPI_ISteamApps_GetAppInstallDir");
  reg_flat.template operator()<&sa_BIsAppInstalled>("SteamAPI_ISteamApps_BIsAppInstalled");
  reg_flat.template operator()<&sf_flat_GetSteamID>("SteamAPI_ISteamApps_GetAppOwner");
  reg_flat.template operator()<&sa_GetAppBuildId>("SteamAPI_ISteamApps_GetAppBuildId");
  reg_flat.template operator()<&sa_BIsSubscribedFromFamilySharing>("SteamAPI_ISteamApps_BIsSubscribedFromFamilySharing");
  reg_flat.template operator()<&sf_GetPersonaName>("SteamAPI_ISteamApps_GetLaunchQueryParam");

  // Flat ISteamUser_*
  reg_flat.template operator()<&su_BLoggedOn>("SteamAPI_ISteamUser_BLoggedOn");
  reg_flat.template operator()<&sf_flat_GetSteamID>("SteamAPI_ISteamUser_GetSteamID");
  reg_flat.template operator()<&su_GetUserDataFolder>("SteamAPI_ISteamUser_GetUserDataFolder");
  reg_flat.template operator()<&su_GetPlayerSteamLevel>("SteamAPI_ISteamUser_GetPlayerSteamLevel");
  reg_flat.template operator()<&sf_ret24k>("SteamAPI_ISteamUser_GetVoiceOptimalSampleRate");

  // Flat ISteamUtils_*
  reg_flat.template operator()<&sut_GetSecondsSinceAppActive>("SteamAPI_ISteamUtils_GetSecondsSinceAppActive");
  reg_flat.template operator()<&sut_GetSecondsSinceComputerActive>("SteamAPI_ISteamUtils_GetSecondsSinceComputerActive");
  reg_flat.template operator()<&sut_GetConnectedUniverse>("SteamAPI_ISteamUtils_GetConnectedUniverse");
  reg_flat.template operator()<&sut_GetServerRealTime>("SteamAPI_ISteamUtils_GetServerRealTime");
  reg_flat.template operator()<&sut_GetIPCountry>("SteamAPI_ISteamUtils_GetIPCountry");
  reg_flat.template operator()<&sut_GetImageSize>("SteamAPI_ISteamUtils_GetImageSize");
  reg_flat.template operator()<&sut_GetImageRGBA>("SteamAPI_ISteamUtils_GetImageRGBA");
  reg_flat.template operator()<&sut_GetCurrentBatteryPower>("SteamAPI_ISteamUtils_GetCurrentBatteryPower");
  reg_flat.template operator()<&sut_GetAppID>("SteamAPI_ISteamUtils_GetAppID");
  reg_flat.template operator()<&sut_SetOverlayNotificationPosition>("SteamAPI_ISteamUtils_SetOverlayNotificationPosition");
  reg_flat.template operator()<&sut_IsAPICallCompleted>("SteamAPI_ISteamUtils_IsAPICallCompleted");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUtils_GetAPICallResult");
  reg_flat.template operator()<&sut_IsOverlayEnabled>("SteamAPI_ISteamUtils_IsOverlayEnabled");
  reg_flat.template operator()<&sut_BOverlayNeedsPresent>("SteamAPI_ISteamUtils_BOverlayNeedsPresent");
  reg_flat.template operator()<&sut_GetSteamUILanguage>("SteamAPI_ISteamUtils_GetSteamUILanguage");
  reg_flat.template operator()<&sut_IsSteamRunningInVR>("SteamAPI_ISteamUtils_IsSteamRunningInVR");
  reg_flat.template operator()<&sut_IsSteamInBigPictureMode>("SteamAPI_ISteamUtils_IsSteamInBigPictureMode");
  reg_flat.template operator()<&sut_IsSteamRunningOnSteamDeck>("SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck");

  // Flat ISteamFriends_*
  reg_flat.template operator()<&sf_GetPersonaName>("SteamAPI_ISteamFriends_GetPersonaName");
  reg_flat.template operator()<&sf_GetPersonaState>("SteamAPI_ISteamFriends_GetPersonaState");
  reg_flat.template operator()<&sf_GetFriendCount>("SteamAPI_ISteamFriends_GetFriendCount");
  reg_flat.template operator()<&sf_SetRichPresence>("SteamAPI_ISteamFriends_SetRichPresence");
  reg_flat.template operator()<&sf_ClearRichPresence>("SteamAPI_ISteamFriends_ClearRichPresence");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamFriends_ActivateGameOverlay");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamFriends_ActivateGameOverlayToUser");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamFriends_ActivateGameOverlayToStore");

  // Flat ISteamUserStats_*
  reg_flat.template operator()<&sus_RequestCurrentStats>("SteamAPI_ISteamUserStats_RequestCurrentStats");
  reg_flat.template operator()<&sus_GetStatInt>("SteamAPI_ISteamUserStats_GetStatInt32");
  reg_flat.template operator()<&sus_GetStatFloat>("SteamAPI_ISteamUserStats_GetStatFloat");
  reg_flat.template operator()<&sus_SetStatInt>("SteamAPI_ISteamUserStats_SetStatInt32");
  reg_flat.template operator()<&sus_SetStatFloat>("SteamAPI_ISteamUserStats_SetStatFloat");
  reg_flat.template operator()<&sus_UpdateAvgRateStat>("SteamAPI_ISteamUserStats_UpdateAvgRateStat");
  reg_flat.template operator()<&sus_GetAchievement>("SteamAPI_ISteamUserStats_GetAchievement");
  reg_flat.template operator()<&sus_SetAchievement>("SteamAPI_ISteamUserStats_SetAchievement");
  reg_flat.template operator()<&sus_ClearAchievement>("SteamAPI_ISteamUserStats_ClearAchievement");
  reg_flat.template operator()<&sus_GetAchievementAndUnlockTime>("SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime");
  reg_flat.template operator()<&sus_StoreStats>("SteamAPI_ISteamUserStats_StoreStats");
  reg_flat.template operator()<&sus_ResetAllStats>("SteamAPI_ISteamUserStats_ResetAllStats");
  reg_flat.template operator()<&sus_GetAchievementIcon>("SteamAPI_ISteamUserStats_GetAchievementIcon");
  reg_flat.template operator()<&sus_GetAchievementDisplayAttribute>("SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute");
  reg_flat.template operator()<&sus_IndicateAchievementProgress>("SteamAPI_ISteamUserStats_IndicateAchievementProgress");
  reg_flat.template operator()<&sus_GetNumAchievements>("SteamAPI_ISteamUserStats_GetNumAchievements");
  reg_flat.template operator()<&sus_GetAchievementName>("SteamAPI_ISteamUserStats_GetAchievementName");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_RequestUserStats");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetUserStatInt32");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetUserStatFloat");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetUserAchievement");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_FindOrCreateLeaderboard");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_FindLeaderboard");
  reg_flat.template operator()<&sus_GetAchievementName>("SteamAPI_ISteamUserStats_GetLeaderboardName");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetLeaderboardEntryCount");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetLeaderboardSortMethod");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetLeaderboardDisplayType");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_DownloadLeaderboardEntries");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_DownloadLeaderboardEntriesForUsers");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetDownloadedLeaderboardEntry");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_UploadLeaderboardScore");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_AttachLeaderboardUGCHandle");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetNumberOfCurrentPlayers");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_RequestGlobalAchievementPercentages");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetMostAchievedAchievementInfo");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetNextMostAchievedAchievementInfo");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetAchievementAchievedPercent");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_RequestGlobalStats");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetGlobalStatInt64");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetGlobalStatDouble");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetGlobalStatHistoryInt64");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUserStats_GetGlobalStatHistoryDouble");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetAchievementProgressLimitsInt32");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUserStats_GetAchievementProgressLimitsFloat");

  // Flat ISteamRemoteStorage_*
  reg_flat.template operator()<&srs_FileWrite>("SteamAPI_ISteamRemoteStorage_FileWrite");
  reg_flat.template operator()<&srs_FileRead>("SteamAPI_ISteamRemoteStorage_FileRead");
  reg_flat.template operator()<&srs_FileForget>("SteamAPI_ISteamRemoteStorage_FileForget");
  reg_flat.template operator()<&srs_FileDelete>("SteamAPI_ISteamRemoteStorage_FileDelete");
  reg_flat.template operator()<&srs_FileExists>("SteamAPI_ISteamRemoteStorage_FileExists");
  reg_flat.template operator()<&srs_FilePersisted>("SteamAPI_ISteamRemoteStorage_FilePersisted");
  reg_flat.template operator()<&srs_GetFileSize>("SteamAPI_ISteamRemoteStorage_GetFileSize");
  reg_flat.template operator()<&srs_GetFileTimestamp>("SteamAPI_ISteamRemoteStorage_GetFileTimestamp");
  reg_flat.template operator()<&srs_GetFileCount>("SteamAPI_ISteamRemoteStorage_GetFileCount");
  reg_flat.template operator()<&srs_GetFileNameAndSize>("SteamAPI_ISteamRemoteStorage_GetFileNameAndSize");
  reg_flat.template operator()<&srs_GetQuota>("SteamAPI_ISteamRemoteStorage_GetQuota");
  reg_flat.template operator()<&srs_IsCloudEnabledForAccount>("SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount");
  reg_flat.template operator()<&srs_IsCloudEnabledForApp>("SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp");
  reg_flat.template operator()<&srs_SetCloudEnabledForApp>("SteamAPI_ISteamRemoteStorage_SetCloudEnabledForApp");

  // Flat ISteamUGC_* (safe offline workshop queries)
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUGC_GetNumSubscribedItems");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUGC_GetSubscribedItems");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUGC_GetItemState");
  reg_flat.template operator()<&sf_ret_false>("SteamAPI_ISteamUGC_GetItemInstallInfo");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUGC_SendQueryUGCRequest");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_ReleaseQueryUGCRequest");
  reg_flat.template operator()<&sf_ret0>("SteamAPI_ISteamUGC_SuspendDownloads");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_SetReturnKeyValueTags");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_SetReturnLongDescription");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_SetReturnMetadata");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_SetReturnChildren");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_SetReturnAdditionalPreviews");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_SetAllowCachedResponse");
  reg_flat.template operator()<&sf_ret_true>("SteamAPI_ISteamUGC_Init");
}

} // namespace urn::win32::steam_detail
