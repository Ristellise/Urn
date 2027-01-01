#include "runtime/win32_types.hpp"
#include "runtime/wow32_bridge.hpp"
#include "ashes/kernel/object_table.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"
#include "redist/redist_manager.hpp"

#include <cstring>
#include <fstream>
#include <mutex>
#include <pwd.h>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

struct OSVERSIONINFOEXW {
  DWORD    dwOSVersionInfoSize;
  DWORD    dwMajorVersion;
  DWORD    dwMinorVersion;
  DWORD    dwBuildNumber;
  DWORD    dwPlatformId;
  char16_t szCSDVersion[128];
  WORD     wServicePackMajor;
  WORD     wServicePackMinor;
  WORD     wSuiteMask;
  BYTE     wProductType;
  BYTE     wReserved;
};

struct RegValue {
  std::string orig_name;
  DWORD type = 1; // REG_SZ
  std::vector<uint8_t> data;
};

struct RegKeyObj {
  std::string path;
  std::unordered_map<std::string, RegValue> values;
};

std::mutex g_reg_mtx;
std::unordered_map<std::string, RegKeyObj*> g_reg_keys;
std::unordered_map<HANDLE, RegKeyObj*> g_reg_handles;

std::string root_key_name(HANDLE hKey) {
  uintptr_t v = reinterpret_cast<uintptr_t>(hKey);
  uint32_t lo = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
  if ((v >> 32) == 0 || (v >> 32) == 0xFFFFFFFFULL) {
    switch (lo) {
      case 0x80000000u: return "HKCR";
      case 0x80000001u: return "HKCU";
      case 0x80000002u: return "HKLM";
      case 0x80000003u: return "HKU";
    }
  }
  auto it = g_reg_handles.find(hKey);
  if (it != g_reg_handles.end()) return it->second->path;
  return "HKCU";
}

RegKeyObj* get_or_create_key(const std::string& full_path) {
  std::string low = utf::ascii_lower(full_path);
  auto it = g_reg_keys.find(low);
  if (it != g_reg_keys.end()) return it->second;
  auto* k = new RegKeyObj{full_path, {}};
  g_reg_keys[low] = k;
  g_reg_handles[k] = k;
  return k;
}

void set_reg_sz(RegKeyObj* k, const std::string& name, const std::string& val_u8) {
  std::u16string w = utf::utf8_to_utf16(val_u8);
  RegValue rv;
  rv.orig_name = name;
  rv.type = 1; // REG_SZ
  rv.data.resize((w.size() + 1) * sizeof(char16_t));
  std::memcpy(rv.data.data(), w.data(), w.size() * sizeof(char16_t));
  rv.data[w.size() * 2] = 0;
  rv.data[w.size() * 2 + 1] = 0;
  k->values[utf::ascii_lower(name)] = std::move(rv);
}

void save_hkcu_registry() {
  const auto& save_root = Runtime::instance().vfs.save_root;
  if (save_root.empty()) return;
  std::ofstream out(save_root / "registry.bin", std::ios::binary | std::ios::trunc);
  if (!out) return;
  const uint32_t magic = 0x55524E52u; // 'URNR'
  out.write(reinterpret_cast<const char*>(&magic), 4);
  for (const auto& [klow, kobj] : g_reg_keys) {
    if (!klow.starts_with("hkcu\\") &&
        !(klow.starts_with("hklm\\software\\") && !klow.starts_with("hklm\\software\\microsoft\\"))) {
      continue;
    }
    for (const auto& [vlow, rv] : kobj->values) {
      uint32_t klen = static_cast<uint32_t>(kobj->path.size());
      const std::string& vn = rv.orig_name.empty() ? vlow : rv.orig_name;
      uint32_t vlen = static_cast<uint32_t>(vn.size());
      uint32_t dlen = static_cast<uint32_t>(rv.data.size());
      out.write(reinterpret_cast<const char*>(&klen), 4);
      out.write(kobj->path.data(), klen);
      out.write(reinterpret_cast<const char*>(&vlen), 4);
      out.write(vn.data(), vlen);
      out.write(reinterpret_cast<const char*>(&rv.type), 4);
      out.write(reinterpret_cast<const char*>(&dlen), 4);
      if (dlen > 0) out.write(reinterpret_cast<const char*>(rv.data.data()), dlen);
    }
  }
}

void load_hkcu_registry() {
  const auto& save_root = Runtime::instance().vfs.save_root;
  if (save_root.empty()) return;
  std::ifstream in(save_root / "registry.bin", std::ios::binary);
  if (!in) return;
  uint32_t magic = 0;
  if (!in.read(reinterpret_cast<char*>(&magic), 4) || magic != 0x55524E52u) return;
  while (in.peek() != EOF) {
    uint32_t klen = 0, vlen = 0, dtype = 0, dlen = 0;
    if (!in.read(reinterpret_cast<char*>(&klen), 4) || klen > 4096) break;
    std::string kpath(klen, '\0');
    if (!in.read(kpath.data(), klen)) break;
    if (!in.read(reinterpret_cast<char*>(&vlen), 4) || vlen > 4096) break;
    std::string vname(vlen, '\0');
    if (!in.read(vname.data(), vlen)) break;
    if (!in.read(reinterpret_cast<char*>(&dtype), 4)) break;
    if (!in.read(reinterpret_cast<char*>(&dlen), 4) || dlen > 1048576) break;
    std::vector<uint8_t> data(dlen);
    if (dlen > 0 && !in.read(reinterpret_cast<char*>(data.data()), dlen)) break;
    auto* k = get_or_create_key(kpath);
    k->values[utf::ascii_lower(vname)] = RegValue{vname, dtype, std::move(data)};
  }
}

void init_default_registry_keys() {
  static bool inited = false;
  if (inited) return;
  inited = true;
  auto* cur_ver = get_or_create_key("HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion");
  set_reg_sz(cur_ver, "ProductName", "Windows 10 Pro");
  set_reg_sz(cur_ver, "CurrentBuild", "19045");
  set_reg_sz(cur_ver, "CurrentVersion", "6.3");

  auto* fonts = get_or_create_key("HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts");
  set_reg_sz(fonts, "Arial (TrueType)",                "arial.ttf");
  set_reg_sz(fonts, "Segoe UI (TrueType)",             "segoeui.ttf");
  set_reg_sz(fonts, "Tahoma (TrueType)",               "tahoma.ttf");
  set_reg_sz(fonts, "Yu Gothic (TrueType)",            "yugothic.ttf");
  set_reg_sz(fonts, "Meiryo (TrueType)",               "meiryo.ttf");
  set_reg_sz(fonts, "MS Gothic (TrueType)",            "msgothic.ttf");
  set_reg_sz(fonts, "Microsoft YaHei (TrueType)",      "msyh.ttf");
  set_reg_sz(fonts, "Malgun Gothic (TrueType)",        "malgun.ttf");

  get_or_create_key("HKCU\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion");
  get_or_create_key("HKCU\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts");

  // Auto-seed Enterbrain RPG Maker VX (RGSS2) and VX Ace (RGSS3) RTP paths if installed via urn-bootstrap!
  if (urn::redist::is_rtp_installed(urn::redist::RtpKind::RpgVx)) {
    const char* vx_win = "C:\\Program Files\\Common Files\\Enterbrain\\RGSS2\\RPGVX\\";
    set_reg_sz(get_or_create_key("HKLM\\SOFTWARE\\Enterbrain\\RGSS2\\RTP"), "RPGVX", vx_win);
    set_reg_sz(get_or_create_key("HKLM\\SOFTWARE\\WOW6432Node\\Enterbrain\\RGSS2\\RTP"), "RPGVX", vx_win);
  }
  if (urn::redist::is_rtp_installed(urn::redist::RtpKind::RpgVxAce)) {
    const char* vxa_win = "C:\\Program Files\\Common Files\\Enterbrain\\RGSS3\\RPGVXAce\\";
    set_reg_sz(get_or_create_key("HKLM\\SOFTWARE\\Enterbrain\\RGSS3\\RTP"), "RPGVXAce", vxa_win);
    set_reg_sz(get_or_create_key("HKLM\\SOFTWARE\\WOW6432Node\\Enterbrain\\RGSS3\\RTP"), "RPGVXAce", vxa_win);
  }

  // Auto-seed portable registry entries from standard IHS `Install.ifo` manifests if present
  {
    std::error_code ec;
    auto ifo_path = Runtime::instance().vfs.to_host_path("C:\\Game\\Install.ifo");
    if (std::filesystem::is_regular_file(ifo_path, ec)) {
      std::ifstream ifo(ifo_path, std::ios::binary);
      std::string reg_root, reg_key, dir_val = "Install folder", type_val = "Type", line;
      auto trim = [](std::string s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
        return s;
      };
      while (std::getline(ifo, line)) {
        line = trim(line);
        if (!line.starts_with("$")) continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(1, eq - 1));
        std::string v = utf::ansi_to_utf8(trim(line.substr(eq + 1)));
        if (k == "RegistryRoot") reg_root = v;
        else if (k == "RegistryKey") reg_key = v;
        else if (k == "RegistryInstallDirValue" && !v.empty()) dir_val = v;
        else if (k == "RegistryInstallTypeValue" && !v.empty()) type_val = v;
      }
      if (!reg_root.empty() && !reg_key.empty()) {
        uint32_t inst_type = 1u;
        for (const char* hive : {"HKCU\\Software\\", "HKLM\\Software\\", "HKLM\\Software\\Wow6432Node\\", "HKU\\Software\\"}) {
          auto* ko = get_or_create_key(std::string(hive) + reg_root + "\\" + reg_key);
          set_reg_sz(ko, dir_val, "C:\\Game");
          RegValue tv{type_val, 4 /*REG_DWORD*/, {}};
          tv.data.resize(4);
          std::memcpy(tv.data.data(), &inst_type, 4);
          ko->values[utf::ascii_lower(type_val)] = std::move(tv);
        }
        URN_INFO("reg", "Seeded portable IHS registry Software\\%s\\%s -> C:\\Game", reg_root.c_str(), reg_key.c_str());
      }
    }
  }

  load_hkcu_registry();
}

struct WinOsVersion {
  DWORD major;
  DWORD minor;
  DWORD build;
};

// Scans the main PE module's embedded RT_MANIFEST (type 24) for Microsoft <supportedOS> GUIDs.
// Matches real Windows 10/11 behavior: unmanifested apps see Windows 8 (6.2.9200) from
// GetVersion/GetVersionEx* while RtlGetVersion always reports Windows 10 (10.0.19045).
static WinOsVersion query_reported_win_version(bool bypass_manifest_shim) {
  if (const char* env = std::getenv("URN_WINVER"); env && *env) {
    std::string v = utf::ascii_lower(env);
    if (v == "win7" || v == "7")     return {6, 1, 7601};
    if (v == "win8" || v == "8")     return {6, 2, 9200};
    if (v == "win81" || v == "8.1")  return {6, 3, 9600};
    if (v == "win11" || v == "11")   return {10, 0, 22631};
    if (v == "win10" || v == "10")   return {10, 0, 19045};
  }
  if (bypass_manifest_shim) return {10, 0, 19045};

  auto* mod = Runtime::instance().main_module();
  if (mod && mod->base && mod->mapped_size >= 0x100 && mod->base[0] == 'M' && mod->base[1] == 'Z') {
    const uint8_t* base = mod->base;
    uint32_t pe = 0;
    std::memcpy(&pe, base + 0x3C, 4);
    if (pe + 0x108 <= mod->mapped_size) {
      uint16_t magic = 0;
      std::memcpy(&magic, base + pe + 24, 2);
      uint32_t dd = pe + 24 + ((magic == 0x20Bu) ? 112u : 96u);
      uint32_t rsrc_rva = 0, rsrc_sz = 0;
      if (dd + 24 <= mod->mapped_size) {
        std::memcpy(&rsrc_rva, base + dd + 16, 4);
        std::memcpy(&rsrc_sz,  base + dd + 20, 4);
      }
      if (rsrc_rva && rsrc_rva + 16 <= mod->mapped_size) {
        uint16_t n_named = 0, n_id = 0;
        std::memcpy(&n_named, base + rsrc_rva + 12, 2);
        std::memcpy(&n_id,    base + rsrc_rva + 14, 2);
        for (uint32_t i = 0; i < static_cast<uint32_t>(n_named) + n_id; ++i) {
          uint32_t eo = rsrc_rva + 16 + i * 8;
          if (eo + 8 > mod->mapped_size) break;
          uint32_t eid = 0, eptr = 0;
          std::memcpy(&eid, base + eo, 4);
          std::memcpy(&eptr, base + eo + 4, 4);
          if (eid == 24u /*RT_MANIFEST*/ && (eptr & 0x80000000u)) {
            uint32_t l2 = rsrc_rva + (eptr & 0x7FFFFFFFu);
            if (l2 + 24 <= mod->mapped_size) {
              uint32_t p2 = 0; std::memcpy(&p2, base + l2 + 20, 4);
              if (p2 & 0x80000000u) {
                uint32_t l3 = rsrc_rva + (p2 & 0x7FFFFFFFu);
                if (l3 + 24 <= mod->mapped_size) {
                  uint32_t p3 = 0; std::memcpy(&p3, base + l3 + 20, 4);
                  uint32_t d_off = rsrc_rva + (p3 & 0x7FFFFFFFu);
                  if (!(p3 & 0x80000000u) && d_off + 16 <= mod->mapped_size) {
                    uint32_t mrva = 0, msz = 0;
                    std::memcpy(&mrva, base + d_off, 4);
                    std::memcpy(&msz,  base + d_off + 4, 4);
                    if (mrva && msz > 0 && mrva + msz <= mod->mapped_size) {
                      std::string xml = utf::ascii_lower(
                          std::string_view(reinterpret_cast<const char*>(base + mrva), msz));
                      if (xml.find("8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a") != std::string::npos) {
                        return {10, 0, 19045};
                      }
                      if (xml.find("1f676c76-80e1-4239-95bb-83d0f6d0da78") != std::string::npos) {
                        return {6, 3, 9600};
                      }
                    }
                  }
                }
              }
            }
            break;
          }
        }
      }
    }
  }
  return {6, 2, 9200}; // Windows 8 compatibility shim for unmanifested executables
}

URN_MS_ABI LONG ntdll_RtlGetVersion(OSVERSIONINFOEXW* info) {
  if (!info) return static_cast<LONG>(0xC000000Du);
  WinOsVersion ver = query_reported_win_version(/*bypass_manifest_shim=*/true);
  DWORD sz = info->dwOSVersionInfoSize;
  std::memset(info, 0, sz >= sizeof(OSVERSIONINFOEXW) ? sizeof(OSVERSIONINFOEXW) : 276);
  info->dwOSVersionInfoSize = sz;
  info->dwMajorVersion = ver.major;
  info->dwMinorVersion = ver.minor;
  info->dwBuildNumber  = ver.build;
  info->dwPlatformId   = 2; // VER_PLATFORM_WIN32_NT
  if (sz >= sizeof(OSVERSIONINFOEXW)) {
    info->wProductType = 1; // VER_NT_WORKSTATION
  }
  return 0; // STATUS_SUCCESS
}

URN_MS_ABI DWORD k32_GetVersion_unified() {
  WinOsVersion ver = query_reported_win_version(/*bypass_manifest_shim=*/false);
  return (ver.build << 16) | ((ver.minor & 0xFFu) << 8) | (ver.major & 0xFFu);
}

URN_MS_ABI BOOL k32_GetVersionExW_unified(OSVERSIONINFOEXW* info) {
  if (!info || info->dwOSVersionInfoSize < 276) return 0;
  WinOsVersion ver = query_reported_win_version(/*bypass_manifest_shim=*/false);
  DWORD sz = info->dwOSVersionInfoSize;
  std::memset(info, 0, sz >= sizeof(OSVERSIONINFOEXW) ? sizeof(OSVERSIONINFOEXW) : 276);
  info->dwOSVersionInfoSize = sz;
  info->dwMajorVersion = ver.major;
  info->dwMinorVersion = ver.minor;
  info->dwBuildNumber  = ver.build;
  info->dwPlatformId   = 2;
  if (sz >= sizeof(OSVERSIONINFOEXW)) info->wProductType = 1;
  return 1;
}

URN_MS_ABI BOOL k32_GetVersionExA_unified(void* vi) {
  if (!vi) return 0;
  auto* d = static_cast<DWORD*>(vi);
  DWORD sz = d[0];
  if (sz < 148) return 0;
  WinOsVersion ver = query_reported_win_version(/*bypass_manifest_shim=*/false);
  std::memset(d + 1, 0, (sz >= 156 ? 156u : 148u) - 4u);
  d[1] = ver.major; d[2] = ver.minor; d[3] = ver.build; d[4] = 2;
  if (sz >= 156) static_cast<uint8_t*>(vi)[154] = 1; // wProductType = VER_NT_WORKSTATION
  return 1;
}

URN_MS_ABI ULONGLONG k32_VerSetConditionMask(ULONGLONG mask, DWORD /*type_mask*/, BYTE /*cond*/) {
  return mask;
}

URN_MS_ABI BOOL k32_VerifyVersionInfoW(const OSVERSIONINFOEXW* info, DWORD /*type_mask*/, ULONGLONG /*cond*/) {
  if (!info) return 0;
  // Report Windows 10 (10.0.19045): satisfy checks for <= Windows 10
  return (info->dwMajorVersion <= 10) ? 1 : 0;
}

URN_MS_ABI LONG ntdll_RtlVerifyVersionInfo(const OSVERSIONINFOEXW* info, DWORD type_mask, ULONGLONG cond) {
  return k32_VerifyVersionInfoW(info, type_mask, cond) ? 0 : static_cast<LONG>(0xC0000059u);
}

URN_MS_ABI BOOL adv_OpenProcessToken(HANDLE, DWORD, HANDLE* out_tok) {
  if (out_tok) *out_tok = reinterpret_cast<HANDLE>(0x2001);
  return 1;
}

URN_MS_ABI BOOL adv_GetTokenInformation(HANDLE, DWORD info_class, void* buf, DWORD len, DWORD* ret_len) {
  auto write_sid = [](uint8_t* s, uint32_t rid) {
    std::memset(s, 0, 12);
    s[0] = 1; s[1] = 1; s[7] = 5; // S-1-5-<rid>
    std::memcpy(s + 8, &rid, 4);
  };
  if (info_class == 1 /*TokenUser*/ || info_class == 25 /*TokenIntegrityLevel*/) {
    constexpr DWORD kNeed = 16 + 12; // SID_AND_ATTRIBUTES (16B on x64) + 12B SID
    if (ret_len) *ret_len = kNeed;
    if (!buf || len < kNeed) { cpu::set_last_error(kErrorInsufficientBuffer); return 0; }
    auto* b = static_cast<uint8_t*>(buf);
    std::memset(b, 0, kNeed);
    void* sid_ptr = b + 16;
    std::memcpy(b, &sid_ptr, sizeof(void*));
    write_sid(b + 16, (info_class == 25) ? 0x2000u /*MEDIUM*/ : 1000u);
    return 1;
  }
  if (info_class == 4 /*TokenOwner*/ || info_class == 5 /*TokenPrimaryGroup*/) {
    constexpr DWORD kNeed = 8 + 12;
    if (ret_len) *ret_len = kNeed;
    if (!buf || len < kNeed) { cpu::set_last_error(kErrorInsufficientBuffer); return 0; }
    auto* b = static_cast<uint8_t*>(buf);
    std::memset(b, 0, kNeed);
    void* sid_ptr = b + 8;
    std::memcpy(b, &sid_ptr, sizeof(void*));
    write_sid(b + 8, 1000u);
    return 1;
  }
  if (info_class == 2 /*TokenGroups*/ || info_class == 3 /*TokenPrivileges*/) {
    constexpr DWORD kNeed = 24;
    if (ret_len) *ret_len = kNeed;
    if (!buf || len < kNeed) { cpu::set_last_error(kErrorInsufficientBuffer); return 0; }
    std::memset(buf, 0, kNeed); // GroupCount / PrivilegeCount = 0
    return 1;
  }
  if (info_class == 12 /*TokenSessionId*/ || info_class == 18 /*TokenElevationType*/ ||
      info_class == 20 /*TokenElevation*/ || info_class == 24 /*TokenVirtualizationEnabled*/) {
    if (ret_len) *ret_len = 4;
    if (!buf || len < 4) { cpu::set_last_error(kErrorInsufficientBuffer); return 0; }
    DWORD val = (info_class == 12 || info_class == 18) ? 1u : 0u;
    std::memcpy(buf, &val, 4);
    return 1;
  }
  if (ret_len) *ret_len = 0;
  cpu::set_last_error(kErrorInvalidParameter);
  return 0;
}

URN_MS_ABI LONG adv_RegOpenKeyExW(HANDLE hKey, LPCWSTR lpSubKey, DWORD, DWORD, HANDLE* phkResult) {
  if (!phkResult) return kErrorInvalidParameter;
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  init_default_registry_keys();
  std::string base = root_key_name(hKey);
  std::string sub = utf::wstr_to_utf8(lpSubKey);
  std::string full = sub.empty() ? base : (base + "\\" + sub);
  std::string low = utf::ascii_lower(full);
  auto it = g_reg_keys.find(low);
  if (it == g_reg_keys.end()) {
    *phkResult = nullptr;
    return kErrorFileNotFound;
  }
  *phkResult = it->second;
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegCreateKeyExW(HANDLE hKey, LPCWSTR lpSubKey, DWORD, LPWSTR, DWORD, DWORD,
                                    void*, HANDLE* phkResult, DWORD* lpdwDisp) {
  if (!phkResult) return kErrorInvalidParameter;
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  init_default_registry_keys();
  std::string base = root_key_name(hKey);
  std::string sub = utf::wstr_to_utf8(lpSubKey);
  std::string full = sub.empty() ? base : (base + "\\" + sub);
  bool existed = g_reg_keys.contains(utf::ascii_lower(full));
  *phkResult = get_or_create_key(full);
  if (lpdwDisp) *lpdwDisp = existed ? 2u : 1u;
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegCreateKeyW(HANDLE hKey, LPCWSTR lpSubKey, HANDLE* phkResult) {
  return adv_RegCreateKeyExW(hKey, lpSubKey, 0, nullptr, 0, 0, nullptr, phkResult, nullptr);
}

URN_MS_ABI LONG adv_RegOpenKeyW(HANDLE hKey, LPCWSTR lpSubKey, HANDLE* phkResult) {
  return adv_RegOpenKeyExW(hKey, lpSubKey, 0, 0, phkResult);
}

URN_MS_ABI LONG adv_RegCloseKey(HANDLE) { return kErrorSuccess; }

URN_MS_ABI LONG adv_RegQueryValueExW(HANDLE hKey, LPCWSTR lpValueName, DWORD*, DWORD* lpType,
                                     BYTE* lpData, DWORD* lpcbData) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return kErrorFileNotFound;
  std::string vname = utf::wstr_to_lower_utf8(lpValueName);
  auto vit = it->second->values.find(vname);
  if (vit == it->second->values.end()) return kErrorFileNotFound;
  const auto& rv = vit->second;
  if (lpType) *lpType = rv.type;
  DWORD sz = static_cast<DWORD>(rv.data.size());
  if (!lpcbData) return kErrorSuccess;
  if (!lpData) {
    *lpcbData = sz;
    return kErrorSuccess;
  }
  if (*lpcbData < sz) {
    *lpcbData = sz;
    return 234; // ERROR_MORE_DATA
  }
  if (sz > 0) std::memcpy(lpData, rv.data.data(), sz);
  *lpcbData = sz;
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegSetValueExW(HANDLE hKey, LPCWSTR lpValueName, DWORD, DWORD dwType,
                                   const BYTE* lpData, DWORD cbData) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return kErrorInvalidHandle;
  std::string raw_name = utf::wstr_to_utf8(lpValueName);
  std::string vname = utf::ascii_lower(raw_name);
  RegValue rv;
  rv.orig_name = raw_name;
  rv.type = dwType;
  if (lpData && cbData > 0) rv.data.assign(lpData, lpData + cbData);
  it->second->values[vname] = std::move(rv);
  save_hkcu_registry();
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegDeleteValueW(HANDLE hKey, LPCWSTR lpValueName) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return kErrorFileNotFound;
  std::string vname = utf::wstr_to_lower_utf8(lpValueName);
  it->second->values.erase(vname);
  save_hkcu_registry();
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegEnumValueW(HANDLE hKey, DWORD dwIndex, LPWSTR lpValueName, DWORD* lpcchValueName,
                                  DWORD*, DWORD* lpType, BYTE* lpData, DWORD* lpcbData) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end() || dwIndex >= it->second->values.size()) {
    return 259; // ERROR_NO_MORE_ITEMS
  }
  auto vit = it->second->values.begin();
  std::advance(vit, dwIndex);
  const auto& rv = vit->second;

  std::u16string wname = utf::utf8_to_utf16(rv.orig_name.empty() ? vit->first : rv.orig_name);
  if (lpcchValueName) {
    if (!lpValueName || *lpcchValueName <= wname.size()) {
      *lpcchValueName = static_cast<DWORD>(wname.size() + 1);
      return 234; // ERROR_MORE_DATA
    }
    std::memcpy(lpValueName, wname.data(), wname.size() * sizeof(char16_t));
    lpValueName[wname.size()] = 0;
    *lpcchValueName = static_cast<DWORD>(wname.size());
  }
  if (lpType) *lpType = rv.type;
  if (lpcbData) {
    DWORD sz = static_cast<DWORD>(rv.data.size());
    if (!lpData) {
      *lpcbData = sz;
    } else if (*lpcbData < sz) {
      *lpcbData = sz;
      return 234;
    } else {
      if (sz > 0) std::memcpy(lpData, rv.data.data(), sz);
      *lpcbData = sz;
    }
  }
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegQueryInfoKeyW(HANDLE hKey, LPWSTR, DWORD*, DWORD*, DWORD* subkeys, DWORD* max_subkey,
                                     DWORD*, DWORD* values, DWORD* max_val_name, DWORD* max_val_len,
                                     DWORD*, void*) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return kErrorInvalidHandle;
  if (subkeys) *subkeys = 0;
  if (max_subkey) *max_subkey = 0;
  if (values) *values = static_cast<DWORD>(it->second->values.size());
  DWORD mn = 0, mv = 0;
  for (const auto& [k, rv] : it->second->values) {
    mn = std::max<DWORD>(mn, static_cast<DWORD>(k.size() + 1));
    mv = std::max<DWORD>(mv, static_cast<DWORD>(rv.data.size()));
  }
  if (max_val_name) *max_val_name = mn;
  if (max_val_len)  *max_val_len  = mv;
  return kErrorSuccess;
}

URN_MS_ABI LONG adv_RegQueryValueExA(HANDLE hKey, LPCSTR lpValueName, DWORD* r, DWORD* lpType,
                                     BYTE* lpData, DWORD* lpcbData) {
  std::u16string w = lpValueName ? utf::utf8_to_utf16(lpValueName) : u"";
  DWORD t = 0, sz = 0;
  LONG rc = adv_RegQueryValueExW(hKey, lpValueName ? w.c_str() : nullptr, r, &t, nullptr, &sz);
  if (rc != kErrorSuccess) return rc;
  if (lpType) *lpType = t;
  if ((t == 1 || t == 2) && sz >= 2) {
    std::vector<BYTE> wbuf(sz, 0);
    DWORD wsz = sz;
    adv_RegQueryValueExW(hKey, lpValueName ? w.c_str() : nullptr, r, nullptr, wbuf.data(), &wsz);
    auto* u16 = reinterpret_cast<const char16_t*>(wbuf.data());
    size_t wlen = w16len(u16);
    std::string u8 = utf::utf16_to_utf8(std::u16string_view(u16, wlen));
    DWORD need = static_cast<DWORD>(u8.size() + 1);
    if (!lpcbData) return kErrorSuccess;
    if (!lpData) { *lpcbData = need; return kErrorSuccess; }
    if (*lpcbData < need) { *lpcbData = need; return 234; }
    std::memcpy(lpData, u8.c_str(), need);
    *lpcbData = need;
    return kErrorSuccess;
  }
  return adv_RegQueryValueExW(hKey, lpValueName ? w.c_str() : nullptr, r, lpType, lpData, lpcbData);
}

URN_MS_ABI LONG adv_RegSetValueExA(HANDLE hKey, LPCSTR lpValueName, DWORD r, DWORD dwType,
                                   const BYTE* lpData, DWORD cbData) {
  std::u16string w = lpValueName ? utf::utf8_to_utf16(lpValueName) : u"";
  if ((dwType == 1 || dwType == 2) && lpData) {
    size_t slen = cbData > 0 ? strnlen(reinterpret_cast<const char*>(lpData), cbData) : 0;
    std::u16string wd = utf::utf8_to_utf16(std::string_view(reinterpret_cast<const char*>(lpData), slen));
    return adv_RegSetValueExW(hKey, lpValueName ? w.c_str() : nullptr, r, dwType,
                              reinterpret_cast<const BYTE*>(wd.c_str()),
                              static_cast<DWORD>((wd.size() + 1) * sizeof(char16_t)));
  }
  return adv_RegSetValueExW(hKey, lpValueName ? w.c_str() : nullptr, r, dwType, lpData, cbData);
}

URN_MS_ABI LONG adv_RegSetValueA(HANDLE hKey, LPCSTR lpSubKey, DWORD dwType, LPCSTR lpData, DWORD cbData) {
  HANDLE sub = hKey;
  if (lpSubKey && *lpSubKey) {
    std::u16string ws = utf::utf8_to_utf16(lpSubKey);
    LONG rc = adv_RegCreateKeyExW(hKey, ws.c_str(), 0, nullptr, 0, 0, nullptr, &sub, nullptr);
    if (rc != kErrorSuccess) return rc;
  }
  DWORD len = lpData ? static_cast<DWORD>(std::strlen(lpData) + 1) : cbData;
  return adv_RegSetValueExA(sub, nullptr, 0, dwType, reinterpret_cast<const BYTE*>(lpData), len);
}

URN_MS_ABI LONG adv_RegEnumKeyExW(HANDLE, DWORD, LPWSTR, DWORD*, DWORD*, LPWSTR, DWORD*, void*) {
  return 259; // ERROR_NO_MORE_ITEMS
}
URN_MS_ABI LONG adv_RegEnumKeyExA(HANDLE, DWORD, LPSTR, DWORD*, DWORD*, LPSTR, DWORD*, void*) {
  return 259; // ERROR_NO_MORE_ITEMS
}

URN_MS_ABI LONG adv_RegOpenKeyExA(HANDLE hKey, LPCSTR lpSubKey, DWORD o, DWORD s, HANDLE* out) {
  std::u16string w = lpSubKey ? utf::utf8_to_utf16(lpSubKey) : u"";
  return adv_RegOpenKeyExW(hKey, lpSubKey ? w.c_str() : nullptr, o, s, out);
}

URN_MS_ABI LONG adv_RegCreateKeyExA(HANDLE hKey, LPCSTR lpSubKey, DWORD r, LPSTR, DWORD o, DWORD s,
                                    void* sa, HANDLE* out, DWORD* disp) {
  std::u16string w = lpSubKey ? utf::utf8_to_utf16(lpSubKey) : u"";
  return adv_RegCreateKeyExW(hKey, lpSubKey ? w.c_str() : nullptr, r, nullptr, o, s, sa, out, disp);
}

URN_MS_ABI LONG adv_RegDeleteValueA(HANDLE hKey, LPCSTR lpValueName) {
  std::u16string w = lpValueName ? utf::utf8_to_utf16(lpValueName) : u"";
  return adv_RegDeleteValueW(hKey, lpValueName ? w.c_str() : nullptr);
}

std::string host_username_utf8() {
  if (struct passwd* pw = getpwuid(getuid()); pw && pw->pw_name && *pw->pw_name) {
    return pw->pw_name;
  }
  if (const char* env = std::getenv("USER"); env && *env) {
    return env;
  }
  return "urn";
}

URN_MS_ABI BOOL adv_GetUserNameA(LPSTR buf, DWORD* pcb) {
  if (!pcb) return 0;
  std::string u = host_username_utf8();
  DWORD need = static_cast<DWORD>(u.size() + 1);
  if (!buf || *pcb < need) {
    *pcb = need;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  std::memcpy(buf, u.c_str(), need);
  *pcb = need;
  return 1;
}

URN_MS_ABI BOOL adv_GetUserNameW(LPWSTR buf, DWORD* pcch) {
  if (!pcch) return 0;
  std::u16string w = utf::utf8_to_utf16(host_username_utf8());
  DWORD need = static_cast<DWORD>(w.size() + 1);
  if (!buf || *pcch < need) {
    *pcch = need;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  std::memcpy(buf, w.data(), static_cast<size_t>(need) * sizeof(char16_t));
  *pcch = need;
  return 1;
}

URN_MS_ABI LONG adv_RegEnumValueA(HANDLE, DWORD, LPSTR, DWORD*, DWORD*, DWORD*, BYTE*, DWORD*) {
  return 259;
}

URN_MS_ABI BOOL adv_InitializeSecurityDescriptor(void* pSD, DWORD dwRevision) {
  if (!pSD || dwRevision != 1) {
    cpu::set_last_error(87); // ERROR_INVALID_PARAMETER
    return 0;
  }
  std::memset(pSD, 0, 40);
  *reinterpret_cast<uint8_t*>(pSD) = 1; // SECURITY_DESCRIPTOR_REVISION
  return 1;
}

URN_MS_ABI BOOL adv_SetSecurityDescriptorDacl(void* pSD, BOOL /*bDaclPresent*/, void* /*pDacl*/, BOOL /*bDaclDefaulted*/) {
  if (!pSD) {
    cpu::set_last_error(87);
    return 0;
  }
  return 1;
}

URN_MS_ABI DWORD* adv_GetSidSubAuthority(void* pSid, DWORD nSubAuthority) {
  if (!pSid) return nullptr;
  return reinterpret_cast<DWORD*>(static_cast<uint8_t*>(pSid) + 8 + nSubAuthority * 4);
}

URN_MS_ABI BOOL adv_AllocateAndInitializeSid(const uint8_t* auth, uint8_t sub_count,
                                             DWORD s0, DWORD s1, DWORD s2, DWORD s3,
                                             DWORD s4, DWORD s5, DWORD s6, DWORD s7,
                                             void** ppSid) {
  if (!ppSid || sub_count > 8) return 0;
  auto* sid = static_cast<uint8_t*>(std::calloc(1, 8 + sub_count * 4));
  sid[0] = 1; // SID_REVISION
  sid[1] = sub_count;
  if (auth) std::memcpy(sid + 2, auth, 6);
  DWORD subs[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
  for (uint8_t i = 0; i < sub_count; ++i) std::memcpy(sid + 8 + i * 4, &subs[i], 4);
  *ppSid = sid;
  return 1;
}

URN_MS_ABI void* adv_FreeSid(void* pSid) {
  std::free(pSid);
  return nullptr;
}

URN_MS_ABI BOOL adv_OpenThreadToken(HANDLE, DWORD, BOOL, HANDLE* tok) {
  if (tok) *tok = reinterpret_cast<HANDLE>(0x00005002ULL);
  return 1;
}

URN_MS_ABI HANDLE adv_RegisterEventSourceW(LPCWSTR, LPCWSTR) { return reinterpret_cast<HANDLE>(0x00005010ULL); }
URN_MS_ABI HANDLE adv_RegisterEventSourceA(LPCSTR, LPCSTR)   { return reinterpret_cast<HANDLE>(0x00005010ULL); }
URN_MS_ABI BOOL   adv_DeregisterEventSource(HANDLE)          { return 1; }
URN_MS_ABI BOOL   adv_ReportEventW(HANDLE, WORD, WORD, DWORD, void*, WORD, DWORD, const LPCWSTR*, void*) { return 1; }
URN_MS_ABI BOOL   adv_ReportEventA(HANDLE, WORD, WORD, DWORD, void*, WORD, DWORD, const void*, void*)  { return 1; }
URN_MS_ABI BOOL   adv_SystemFunction036(void* buf, DWORD len) {
  if (!buf || len == 0) return 1;
  std::ifstream ur("/dev/urandom", std::ios::binary);
  ur.read(static_cast<char*>(buf), len);
  return 1;
}

URN_MS_ABI LONG adv_RegGetValueW(HANDLE hKey, LPCWSTR subkey, LPCWSTR valname, DWORD /*flags*/,
                                 DWORD* pdwType, void* pvData, DWORD* pcbData) {
  HANDLE target = hKey;
  bool opened = false;
  if (subkey && subkey[0] != 0) {
    if (adv_RegOpenKeyExW(hKey, subkey, 0, 0x20019, &target) != 0) return 2;
    opened = true;
  }
  LONG rc = adv_RegQueryValueExW(target, valname, nullptr, pdwType, static_cast<BYTE*>(pvData), pcbData);
  if (opened) adv_RegCloseKey(target);
  return rc;
}

URN_MS_ABI LONG adv_RegOpenKeyA(HANDLE hKey, LPCSTR subkey, HANDLE* phkResult) {
  return adv_RegOpenKeyExA(hKey, subkey, 0, 0x20019, phkResult);
}
URN_MS_ABI LONG adv_RegCreateKeyA(HANDLE hKey, LPCSTR subkey, HANDLE* phkResult) {
  return adv_RegCreateKeyExA(hKey, subkey, 0, nullptr, 0, 0xF003F, nullptr, phkResult, nullptr);
}
URN_MS_ABI LONG adv_RegFlushKey(HANDLE) { return 0; }
void notify_reg_watchers_locked(const std::string& changed_low);
URN_MS_ABI LONG adv_RegDeleteKeyW(HANDLE hKey, LPCWSTR subkey) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  init_default_registry_keys();
  std::string base = root_key_name(hKey);
  if (base.empty() || !subkey) return 2;
  std::string sub = utf::wstr_to_utf8(subkey);
  std::string full = sub.empty() ? base : (base + "\\" + sub);
  std::string low = utf::ascii_lower(full);
  bool erased = false;
  for (auto it = g_reg_keys.begin(); it != g_reg_keys.end(); ) {
    if (it->first == low || (it->first.starts_with(low) && it->first.size() > low.size() && it->first[low.size()] == '\\')) {
      g_reg_handles.erase(it->second);
      delete it->second;
      it = g_reg_keys.erase(it);
      erased = true;
    } else {
      ++it;
    }
  }
  if (erased) {
    notify_reg_watchers_locked(low);
    save_hkcu_registry();
  }
  return erased ? 0 : 2;
}
URN_MS_ABI LONG adv_RegDeleteKeyA(HANDLE hKey, LPCSTR subkey) {
  if (!subkey) return 2;
  std::u16string w = utf::ansi_to_utf16(subkey);
  return adv_RegDeleteKeyW(hKey, w.c_str());
}
URN_MS_ABI LONG adv_RegDeleteKeyExW(HANDLE hKey, LPCWSTR subkey, DWORD /*samDesired*/, DWORD reserved) {
  if (reserved != 0) return kErrorInvalidParameter;
  return adv_RegDeleteKeyW(hKey, subkey);
}
URN_MS_ABI LONG adv_RegDeleteKeyExA(HANDLE hKey, LPCSTR subkey, DWORD /*samDesired*/, DWORD reserved) {
  if (reserved != 0) return kErrorInvalidParameter;
  return adv_RegDeleteKeyA(hKey, subkey);
}

struct RegWatcher {
  std::string key_low;
  bool watch_subtree = false;
  HANDLE event_handle = nullptr;
};
std::vector<RegWatcher> g_reg_watchers;

void notify_reg_watchers_locked(const std::string& changed_low) {
  for (auto it = g_reg_watchers.begin(); it != g_reg_watchers.end(); ) {
    bool match = (changed_low == it->key_low) ||
                 (it->watch_subtree && changed_low.size() > it->key_low.size() &&
                  changed_low.starts_with(it->key_low) && changed_low[it->key_low.size()] == '\\');
    if (match) {
      if (it->event_handle) kernel::set_event(it->event_handle);
      it = g_reg_watchers.erase(it);
    } else {
      ++it;
    }
  }
}

URN_MS_ABI LONG adv_RegNotifyChangeKeyValue(HANDLE hKey, BOOL bWatchSubtree, DWORD /*dwNotifyFilter*/,
                                            HANDLE hEvent, BOOL fAsynchronous) {
  if (fAsynchronous && !hEvent) return kErrorInvalidParameter;
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  init_default_registry_keys();
  std::string base = root_key_name(hKey);
  if (base.empty()) return 6; // ERROR_INVALID_HANDLE
  if (fAsynchronous) {
    g_reg_watchers.push_back(RegWatcher{utf::ascii_lower(base), bWatchSubtree != 0, hEvent});
    return kErrorSuccess;
  }
  return kErrorSuccess;
}
URN_MS_ABI LONG adv_RegQueryInfoKeyA(HANDLE hKey, LPSTR lpClass, DWORD* lpcchClass, DWORD* lpReserved,
                                     DWORD* lpcSubKeys, DWORD* lpcbMaxSubKeyLen, DWORD* lpcbMaxClassLen,
                                     DWORD* lpcValues, DWORD* lpcbMaxValueNameLen, DWORD* lpcbMaxValueLen,
                                     DWORD* lpcbSecurityDescriptor, FILETIME* lpftLastWriteTime) {
  if (lpClass && lpcchClass && *lpcchClass > 0) { lpClass[0] = 0; *lpcchClass = 0; }
  return adv_RegQueryInfoKeyW(hKey, nullptr, nullptr, lpReserved, lpcSubKeys, lpcbMaxSubKeyLen,
                              lpcbMaxClassLen, lpcValues, lpcbMaxValueNameLen, lpcbMaxValueLen,
                              lpcbSecurityDescriptor, lpftLastWriteTime);
}
URN_MS_ABI BOOL adv_LookupPrivilegeValueA(LPCSTR, LPCSTR, void*) { return 0; }
URN_MS_ABI BOOL adv_LookupPrivilegeValueW(LPCWSTR, LPCWSTR, void*) { return 0; }
URN_MS_ABI BOOL adv_AdjustTokenPrivileges(HANDLE, BOOL, void*, DWORD, void*, DWORD*) { return 1; }
URN_MS_ABI BOOL adv_RevertToSelf() { return 1; }
URN_MS_ABI BOOL adv_SetThreadToken(HANDLE*, HANDLE) { return 1; }
URN_MS_ABI BOOL adv_SetKernelObjectSecurity(HANDLE, DWORD, void*) { return 1; }
URN_MS_ABI BYTE* adv_GetSidSubAuthorityCount(void* pSid) {
  if (!pSid) return nullptr;
  return static_cast<BYTE*>(pSid) + 1;
}

// ---------------------------------------------------------------------------
// NT Native Registry APIs (NtCreateKey, NtOpenKey[Ex], NtQuery/Set/Delete/Enum*Key)
// Shared backing store with advapi32 Reg* (`g_reg_keys` / `g_reg_handles` / `registry.bin`).
// ---------------------------------------------------------------------------
std::string nt_reg_normalize_path(HANDLE root_h, std::string_view rel_u8) {
  std::string s(rel_u8);
  for (char& c : s) if (c == '/') c = '\\';
  while (!s.empty() && s.back() == '\\') s.pop_back();
  if (root_h) {
    std::string base = root_key_name(root_h);
    while (!s.empty() && s.front() == '\\') s.erase(0, 1);
    return s.empty() ? base : (base + "\\" + s);
  }
  std::string low = utf::ascii_lower(s);
  if (low.starts_with("\\registry\\machine\\")) {
    return "HKLM\\" + s.substr(18);
  }
  if (low == "\\registry\\machine") return "HKLM";
  if (low.starts_with("\\registry\\user\\")) {
    std::string rest = s.substr(15);
    auto slash = rest.find('\\');
    if (slash == std::string::npos) return "HKCU";
    std::string sub = rest.substr(slash + 1);
    if (utf::ascii_lower(sub).starts_with("_classes\\")) return "HKCR\\" + sub.substr(9);
    if (utf::ascii_lower(sub) == "_classes") return "HKCR";
    return "HKCU\\" + sub;
  }
  if (low == "\\registry\\user") return "HKCU";
  return s;
}

struct NtUnicodeString64 { uint16_t Length; uint16_t MaximumLength; uint32_t pad; const char16_t* Buffer; };
struct NtObjectAttributes64 { uint32_t Length; uint32_t pad0; HANDLE RootDirectory; const NtUnicodeString64* ObjectName; uint32_t Attributes; uint32_t pad1; void* SecurityDescriptor; void* SecurityQualityOfService; };

std::string read_nt_ustr64(const NtUnicodeString64* us) {
  if (!us || !us->Buffer || us->Length == 0) return {};
  return utf::utf16_to_utf8(std::u16string_view(us->Buffer, us->Length / 2));
}

std::string read_nt_ustr32(uint32_t us_va) {
  if (!us_va) return {};
  const auto* u = static_cast<const uint16_t*>(p32(us_va));
  uint16_t byte_len = u[0];
  uint32_t buf_va = *reinterpret_cast<const uint32_t*>(u + 2);
  if (!buf_va || byte_len == 0) return {};
  return utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(buf_va)), byte_len / 2));
}

bool parse_nt_obj_attr32(uint32_t oa_va, HANDLE* out_root, std::string* out_name) {
  if (!oa_va) return false;
  const auto* d = static_cast<const uint32_t*>(p32(oa_va));
  *out_root = d[1] ? unwrap_h32(d[1]) : nullptr;
  *out_name = read_nt_ustr32(d[2]);
  return true;
}

LONG nt_open_or_create_key_core(HANDLE root_h, const std::string& rel_name, bool create, HANDLE* out_h, ULONG* out_disp) {
  if (!out_h) return static_cast<LONG>(0xC0000005u);
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  init_default_registry_keys();
  std::string full = nt_reg_normalize_path(root_h, rel_name);
  std::string low = utf::ascii_lower(full);
  auto it = g_reg_keys.find(low);
  if (it != g_reg_keys.end()) {
    *out_h = it->second;
    if (out_disp) *out_disp = 2u; // REG_OPENED_EXISTING_KEY
    return 0;
  }
  if (!create) {
    // Also check if any subkey starts with `low + "\\"` (implicit parent key!)
    std::string prefix = low + "\\";
    for (const auto& [k, _] : g_reg_keys) {
      if (k.starts_with(prefix)) {
        *out_h = get_or_create_key(full);
        return 0;
      }
    }
    *out_h = nullptr;
    return static_cast<LONG>(0xC0000034u); // STATUS_OBJECT_NAME_NOT_FOUND
  }
  *out_h = get_or_create_key(full);
  if (out_disp) *out_disp = 1u; // REG_CREATED_NEW_KEY
  return 0;
}

LONG nt_query_value_key_core(HANDLE hKey, const std::string& vname_raw, uint32_t info_cls,
                             void* out_buf, DWORD len, DWORD* res_len) {
  if (!res_len) return static_cast<LONG>(0xC000000Du);
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return static_cast<LONG>(0xC0000008u); // STATUS_INVALID_HANDLE
  auto vit = it->second->values.find(utf::ascii_lower(vname_raw));
  if (vit == it->second->values.end()) return static_cast<LONG>(0xC0000034u);
  const auto& rv = vit->second;
  const uint32_t dlen = static_cast<uint32_t>(rv.data.size());
  std::u16string wname = utf::utf8_to_utf16(rv.orig_name.empty() ? vname_raw : rv.orig_name);
  const uint32_t nlen = static_cast<uint32_t>(wname.size() * 2);

  if (info_cls == 2u /*KeyValuePartialInformation*/) {
    uint32_t need = 12u + dlen;
    *res_len = need;
    if (!out_buf || len < 12u) return static_cast<LONG>(0xC0000023u); // STATUS_BUFFER_TOO_SMALL
    auto* d = static_cast<uint32_t*>(out_buf);
    d[0] = 0; d[1] = rv.type; d[2] = dlen;
    if (len < need) return static_cast<LONG>(0x80000005u); // STATUS_BUFFER_OVERFLOW
    if (dlen > 0) std::memcpy(static_cast<uint8_t*>(out_buf) + 12, rv.data.data(), dlen);
    return 0;
  }
  if (info_cls == 1u /*KeyValueFullInformation*/) {
    uint32_t doff = (20u + nlen + 3u) & ~3u;
    uint32_t need = doff + dlen;
    *res_len = need;
    if (!out_buf || len < 20u) return static_cast<LONG>(0xC0000023u);
    auto* d = static_cast<uint32_t*>(out_buf);
    d[0] = 0; d[1] = rv.type; d[2] = doff; d[3] = dlen; d[4] = nlen;
    if (len < need) return static_cast<LONG>(0x80000005u);
    if (nlen > 0) std::memcpy(static_cast<uint8_t*>(out_buf) + 20, wname.data(), nlen);
    if (dlen > 0) std::memcpy(static_cast<uint8_t*>(out_buf) + doff, rv.data.data(), dlen);
    return 0;
  }
  if (info_cls == 0u /*KeyValueBasicInformation*/) {
    uint32_t need = 12u + nlen;
    *res_len = need;
    if (!out_buf || len < 12u) return static_cast<LONG>(0xC0000023u);
    auto* d = static_cast<uint32_t*>(out_buf);
    d[0] = 0; d[1] = rv.type; d[2] = nlen;
    if (len < need) return static_cast<LONG>(0x80000005u);
    if (nlen > 0) std::memcpy(static_cast<uint8_t*>(out_buf) + 12, wname.data(), nlen);
    return 0;
  }
  return static_cast<LONG>(0xC0000003u); // STATUS_INVALID_INFO_CLASS
}

LONG nt_set_value_key_core(HANDLE hKey, const std::string& vname_raw, ULONG type, const void* data, ULONG sz) {
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return static_cast<LONG>(0xC0000008u);
  RegValue rv;
  rv.orig_name = vname_raw;
  rv.type = type;
  if (data && sz > 0) {
    const auto* b = static_cast<const uint8_t*>(data);
    rv.data.assign(b, b + sz);
  }
  it->second->values[utf::ascii_lower(vname_raw)] = std::move(rv);
  save_hkcu_registry();
  return 0;
}

LONG nt_query_key_core(HANDLE hKey, uint32_t info_cls, void* out_buf, DWORD len, DWORD* res_len) {
  if (!res_len) return static_cast<LONG>(0xC000000Du);
  std::lock_guard<std::mutex> lock(g_reg_mtx);
  auto it = g_reg_handles.find(hKey);
  if (it == g_reg_handles.end()) return static_cast<LONG>(0xC0000008u);
  if (info_cls == 2u /*KeyFullInformation*/) {
    *res_len = 44u;
    if (!out_buf || len < 44u) return static_cast<LONG>(0xC0000023u);
    std::memset(out_buf, 0, 44);
    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(out_buf) + 32) = static_cast<uint32_t>(it->second->values.size());
    return 0;
  }
  *res_len = 16u;
  if (!out_buf || len < 16u) return static_cast<LONG>(0xC0000023u);
  std::memset(out_buf, 0, 16);
  return 0;
}

URN_MS_ABI LONG ntdll_NtCreateKey(HANDLE* ph, DWORD, const NtObjectAttributes64* oa, ULONG, const NtUnicodeString64*, ULONG, ULONG* disp) {
  if (!oa) return static_cast<LONG>(0xC000000Du);
  return nt_open_or_create_key_core(oa->RootDirectory, read_nt_ustr64(oa->ObjectName), true, ph, disp);
}
URN_MS_ABI LONG ntdll_NtOpenKey(HANDLE* ph, DWORD, const NtObjectAttributes64* oa) {
  if (!oa) return static_cast<LONG>(0xC000000Du);
  return nt_open_or_create_key_core(oa->RootDirectory, read_nt_ustr64(oa->ObjectName), false, ph, nullptr);
}
URN_MS_ABI LONG ntdll_NtOpenKeyEx(HANDLE* ph, DWORD acc, const NtObjectAttributes64* oa, ULONG) {
  return ntdll_NtOpenKey(ph, acc, oa);
}
URN_MS_ABI LONG ntdll_NtDeleteKey(HANDLE) { return 0; }
URN_MS_ABI LONG ntdll_NtDeleteValueKey(HANDLE h, const NtUnicodeString64* vn) {
  std::u16string w = utf::utf8_to_utf16(read_nt_ustr64(vn));
  return adv_RegDeleteValueW(h, w.c_str()) == 0 ? 0 : static_cast<LONG>(0xC0000034u);
}
URN_MS_ABI LONG ntdll_NtQueryKey(HANDLE h, uint32_t cls, void* buf, DWORD len, DWORD* res) {
  return nt_query_key_core(h, cls, buf, len, res);
}
URN_MS_ABI LONG ntdll_NtEnumerateKey(HANDLE, ULONG, uint32_t, void*, DWORD, DWORD* res) {
  if (res) *res = 0;
  return static_cast<LONG>(0x8000001Au); // STATUS_NO_MORE_ENTRIES
}
URN_MS_ABI LONG ntdll_NtQueryValueKey(HANDLE h, const NtUnicodeString64* vn, uint32_t cls, void* buf, DWORD len, DWORD* res) {
  return nt_query_value_key_core(h, read_nt_ustr64(vn), cls, buf, len, res);
}
URN_MS_ABI LONG ntdll_NtSetValueKey(HANDLE h, const NtUnicodeString64* vn, ULONG, ULONG type, const void* data, ULONG sz) {
  return nt_set_value_key_core(h, read_nt_ustr64(vn), type, data, sz);
}

uint32_t w32_NtCreateKey(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE root = nullptr, out_h = nullptr;
  std::string name;
  if (!a[0] || !parse_nt_obj_attr32(a[2], &root, &name)) return 0xC000000Du;
  ULONG disp = 0;
  LONG st = nt_open_or_create_key_core(root, name, true, &out_h, a[6] ? &disp : nullptr);
  if (st == 0) {
    *static_cast<uint32_t*>(p32(a[0])) = wrap_h32(out_h);
    if (a[6]) *static_cast<uint32_t*>(p32(a[6])) = disp;
  }
  return static_cast<uint32_t>(st);
}
uint32_t w32_NtOpenKey(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE root = nullptr, out_h = nullptr;
  std::string name;
  if (!a[0] || !parse_nt_obj_attr32(a[2], &root, &name)) return 0xC000000Du;
  LONG st = nt_open_or_create_key_core(root, name, false, &out_h, nullptr);
  if (st == 0) *static_cast<uint32_t*>(p32(a[0])) = wrap_h32(out_h);
  return static_cast<uint32_t>(st);
}
uint32_t w32_NtDeleteKey(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_NtDeleteValueKey(const uint32_t* a, cpu::Guest32Regs*) {
  std::u16string w = utf::utf8_to_utf16(read_nt_ustr32(a[1]));
  return adv_RegDeleteValueW(unwrap_h32(a[0]), w.c_str()) == 0 ? 0u : 0xC0000034u;
}
uint32_t w32_NtQueryKey(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(nt_query_key_core(unwrap_h32(a[0]), a[1], p32(a[2]), a[3], static_cast<DWORD*>(p32(a[4]))));
}
uint32_t w32_NtEnumerateKey(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 0;
  return 0x8000001Au; // STATUS_NO_MORE_ENTRIES
}
uint32_t w32_NtQueryValueKey(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(nt_query_value_key_core(
      unwrap_h32(a[0]), read_nt_ustr32(a[1]), a[2], p32(a[3]), a[4], static_cast<DWORD*>(p32(a[5]))));
}
uint32_t w32_NtSetValueKey(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(nt_set_value_key_core(
      unwrap_h32(a[0]), read_nt_ustr32(a[1]), a[3], p32(a[4]), a[5]));
}

} // namespace

void register_advapi_ntdll_apis(Runtime& rt) {
  rt.register_api_both<&ntdll_RtlGetVersion>("ntdll.dll",        "RtlGetVersion");
  rt.register_api_both<&k32_GetVersion_unified>("kernel32.dll",  "GetVersion");
  rt.register_api_both<&k32_GetVersionExW_unified>("kernel32.dll","GetVersionExW");
  rt.register_api_both<&k32_GetVersionExA_unified>("kernel32.dll","GetVersionExA");
  rt.register_api_with_32("ntdll.dll", "RtlVerifyVersionInfo", &ntdll_RtlVerifyVersionInfo, 4,
      [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
        uint64_t cond = static_cast<uint64_t>(a[2]) | (static_cast<uint64_t>(a[3]) << 32);
        return static_cast<uint32_t>(ntdll_RtlVerifyVersionInfo(
            static_cast<const OSVERSIONINFOEXW*>(p32(a[0])), a[1], cond));
      });
  rt.register_api("ntdll.dll",    "VerSetConditionMask", &k32_VerSetConditionMask);
  for (const char* pfx : {"Nt", "Zw"}) {
    rt.register_api("ntdll.dll", std::string(pfx) + "CreateKey",      &ntdll_NtCreateKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "OpenKey",        &ntdll_NtOpenKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "OpenKeyEx",      &ntdll_NtOpenKeyEx);
    rt.register_api("ntdll.dll", std::string(pfx) + "DeleteKey",      &ntdll_NtDeleteKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "DeleteValueKey", &ntdll_NtDeleteValueKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "QueryKey",       &ntdll_NtQueryKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "EnumerateKey",   &ntdll_NtEnumerateKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "QueryValueKey",  &ntdll_NtQueryValueKey);
    rt.register_api("ntdll.dll", std::string(pfx) + "SetValueKey",    &ntdll_NtSetValueKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "CreateKey",      7, w32_NtCreateKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "OpenKey",        3, w32_NtOpenKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "OpenKeyEx",      4, w32_NtOpenKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "DeleteKey",      1, w32_NtDeleteKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "DeleteValueKey", 2, w32_NtDeleteValueKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "QueryKey",       5, w32_NtQueryKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "EnumerateKey",   6, w32_NtEnumerateKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "QueryValueKey",  6, w32_NtQueryValueKey);
    reg32_custom("ntdll.dll", std::string(pfx) + "SetValueKey",    6, w32_NtSetValueKey);
  }
  URN_REG_K32(rt, "VerSetConditionMask", k32_VerSetConditionMask);
  URN_REG_K32(rt, "VerifyVersionInfoW",  k32_VerifyVersionInfoW);
  rt.register_api("advapi32.dll", "OpenProcessToken",    &adv_OpenProcessToken);
  rt.register_api("advapi32.dll", "GetTokenInformation", &adv_GetTokenInformation);
  rt.register_api("advapi32.dll", "RegOpenKeyExW",       &adv_RegOpenKeyExW);
  rt.register_api("advapi32.dll", "RegOpenKeyW",         &adv_RegOpenKeyW);
  rt.register_api("advapi32.dll", "RegCreateKeyExW",     &adv_RegCreateKeyExW);
  rt.register_api("advapi32.dll", "RegCreateKeyW",       &adv_RegCreateKeyW);
  rt.register_api("advapi32.dll", "RegCloseKey",         &adv_RegCloseKey);
  rt.register_api("advapi32.dll", "RegQueryValueExW",    &adv_RegQueryValueExW);
  rt.register_api("advapi32.dll", "RegQueryValueExA",    &adv_RegQueryValueExA);
  rt.register_api("advapi32.dll", "RegGetValueW",        &adv_RegGetValueW);
  rt.register_api("advapi32.dll", "LookupPrivilegeValueW",   &adv_LookupPrivilegeValueW);
  rt.register_api("advapi32.dll", "AdjustTokenPrivileges",   &adv_AdjustTokenPrivileges);
  rt.register_api("advapi32.dll", "RevertToSelf",            &adv_RevertToSelf);
  rt.register_api("advapi32.dll", "SetThreadToken",          &adv_SetThreadToken);
  rt.register_api("advapi32.dll", "SetKernelObjectSecurity", &adv_SetKernelObjectSecurity);
  rt.register_api_both("advapi32.dll", "GetSidSubAuthorityCount", &adv_GetSidSubAuthorityCount);
  rt.register_soft_stub("advapi32.dll", "EventWrite",        StubBehavior::ReturnZero);
  rt.register_api("advapi32.dll", "RegSetValueExW",      &adv_RegSetValueExW);
  rt.register_api("advapi32.dll", "RegSetValueExA",      &adv_RegSetValueExA);
  rt.register_api("advapi32.dll", "RegSetValueA",        &adv_RegSetValueA);
  rt.register_api("advapi32.dll", "RegEnumKeyExW",       &adv_RegEnumKeyExW);
  rt.register_api("advapi32.dll", "RegEnumKeyExA",       &adv_RegEnumKeyExA);
  rt.register_api("advapi32.dll", "RegOpenKeyExA",       &adv_RegOpenKeyExA);
  rt.register_api("advapi32.dll", "RegOpenKeyA",         &adv_RegOpenKeyA);
  rt.register_api("advapi32.dll", "RegCreateKeyExA",     &adv_RegCreateKeyExA);
  rt.register_api("advapi32.dll", "RegCreateKeyA",       &adv_RegCreateKeyA);
  rt.register_api("advapi32.dll", "RegDeleteKeyW",       &adv_RegDeleteKeyW);
  rt.register_api("advapi32.dll", "RegDeleteKeyA",       &adv_RegDeleteKeyA);
  rt.register_api_both<&adv_RegDeleteKeyExW>("advapi32.dll", "RegDeleteKeyExW");
  rt.register_api_both<&adv_RegDeleteKeyExA>("advapi32.dll", "RegDeleteKeyExA");
  rt.register_api_both<&adv_RegNotifyChangeKeyValue>("advapi32.dll", "RegNotifyChangeKeyValue");
  rt.register_api("advapi32.dll", "RegFlushKey",         &adv_RegFlushKey);
  rt.register_api("advapi32.dll", "RegQueryInfoKeyA",    &adv_RegQueryInfoKeyA);
  rt.register_api("advapi32.dll", "LookupPrivilegeValueA", &adv_LookupPrivilegeValueA);
  rt.register_api("advapi32.dll", "RegDeleteValueW",     &adv_RegDeleteValueW);
  rt.register_api("advapi32.dll", "RegDeleteValueA",     &adv_RegDeleteValueA);
  rt.register_api("advapi32.dll", "GetUserNameA",        &adv_GetUserNameA);
  rt.register_api("advapi32.dll", "GetUserNameW",        &adv_GetUserNameW);
  rt.register_api("advapi32.dll", "RegEnumValueW",       &adv_RegEnumValueW);
  rt.register_api("advapi32.dll", "RegEnumValueA",       &adv_RegEnumValueA);
  rt.register_api("advapi32.dll", "RegQueryInfoKeyW",    &adv_RegQueryInfoKeyW);
  rt.register_api("advapi32.dll", "InitializeSecurityDescriptor", &adv_InitializeSecurityDescriptor);
  rt.register_api("advapi32.dll", "SetSecurityDescriptorDacl",    &adv_SetSecurityDescriptorDacl);
  rt.register_api("advapi32.dll", "GetSidSubAuthority",           &adv_GetSidSubAuthority);
  rt.register_api("advapi32.dll", "AllocateAndInitializeSid",     &adv_AllocateAndInitializeSid);
  rt.register_api("advapi32.dll", "FreeSid",                      &adv_FreeSid);
  rt.register_api("advapi32.dll", "OpenThreadToken",              &adv_OpenThreadToken);
  rt.register_api("advapi32.dll", "RegisterEventSourceW",         &adv_RegisterEventSourceW);
  rt.register_api_both("advapi32.dll", "RegisterEventSourceA",    &adv_RegisterEventSourceA);
  rt.register_api("advapi32.dll", "DeregisterEventSource",        &adv_DeregisterEventSource);
  rt.register_api("advapi32.dll", "ReportEventW",                 &adv_ReportEventW);
  rt.register_api_both("advapi32.dll", "ReportEventA",            &adv_ReportEventA);
  rt.register_api("advapi32.dll", "SystemFunction036",            &adv_SystemFunction036);
  rt.register_soft_stub("advapi32.dll", "EventRegister",          StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventUnregister",        StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventSetInformation",    StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventWriteTransfer",     StubBehavior::ReturnZero);
}

} // namespace urn::win32
