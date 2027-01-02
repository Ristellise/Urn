#include "runtime/win32_types.hpp"
#include "omg64/lowmem32.hpp"
#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "ashes/wm/wm_core.hpp"
#include "cpu/exec_backend.hpp"
#include "ashes/kernel/object_table.hpp"
#include "ashes/audio/wasapi_sdl.hpp"
#include "ashes/audio/xaudio2_sdl.hpp"
#include "ashes/gpu/wow32_wic.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sys/random.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

bool try_read_guest_hooked_nt_file(std::string_view win_path, std::vector<uint8_t>* out_bytes);
bool try_create_dsound_instance64(const void* clsid_guid, void** ppv);
int32_t create_ddraw_instance(bool is_v7, void** ppv_out);

namespace {

struct GUID {
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t  Data4[8];
};

bool guid_eq(const GUID* a, uint32_t d1, uint16_t d2, uint16_t d3) {
  return a && a->Data1 == d1 && a->Data2 == d2 && a->Data3 == d3;
}

URN_MS_ABI LPVOID ole_CoTaskMemAlloc(SIZE_T cb) {
  return std::malloc(cb ? cb : 1);
}

URN_MS_ABI LPVOID ole_CoTaskMemRealloc(LPVOID pv, SIZE_T cb) {
  if (!pv) return std::malloc(cb ? cb : 1);
  if (cb == 0) { std::free(pv); return nullptr; }
  return std::realloc(pv, cb);
}
uint32_t w32_CoTaskMemRealloc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return to32(low32_calloc(1, a[1] ? a[1] : 1));
  if (a[1] == 0) { low32_free(p32(a[0])); return 0; }
  return to32(low32_realloc(p32(a[0]), a[1]));
}

URN_MS_ABI void ole_CoTaskMemFree(LPVOID pv) {
  std::free(pv);
}

URN_MS_ABI LONG propsys_PropVariantToStringAlloc(const void* propvar, LPWSTR* ppszOut) {
  if (!ppszOut) return static_cast<LONG>(0x80070057u);
  const char16_t* src = u"";
  if (propvar) {
    uint16_t vt = 0;
    std::memcpy(&vt, propvar, 2);
    if (vt == 31 /*VT_LPWSTR*/) {
      const char16_t* p = nullptr;
      std::memcpy(&p, static_cast<const uint8_t*>(propvar) + 8, sizeof(p));
      if (p) src = p;
    }
  }
  size_t n = w16len(src);
  auto* out = static_cast<LPWSTR>(low32_malloc((n + 1) * sizeof(char16_t)));
  if (!out) return static_cast<LONG>(0x8007000Eu);
  std::memcpy(out, src, (n + 1) * sizeof(char16_t));
  *ppszOut = out;
  return 0;
}
URN_MS_ABI LONG propsys_PropVariantToDouble(const void* pv, double* out) {
  if (!out) return static_cast<LONG>(0x80070057u);
  *out = 0.0;
  if (!pv) return 0;
  uint16_t vt = *static_cast<const uint16_t*>(pv);
  const auto* b = static_cast<const uint8_t*>(pv) + 8;
  if (vt == 5 /*VT_R8*/) std::memcpy(out, b, 8);
  else if (vt == 4 /*VT_R4*/) { float f = 0; std::memcpy(&f, b, 4); *out = f; }
  else if (vt == 3 /*VT_I4*/) { int32_t v = 0; std::memcpy(&v, b, 4); *out = v; }
  else if (vt == 20 /*VT_I8*/) { int64_t v = 0; std::memcpy(&v, b, 8); *out = static_cast<double>(v); }
  return 0;
}
URN_MS_ABI LONG propsys_PropVariantToInt64(const void* pv, int64_t* out) {
  if (!out) return static_cast<LONG>(0x80070057u);
  *out = 0;
  if (!pv) return 0;
  uint16_t vt = *static_cast<const uint16_t*>(pv);
  const auto* b = static_cast<const uint8_t*>(pv) + 8;
  if (vt == 20 /*VT_I8*/ || vt == 21 /*VT_UI8*/) std::memcpy(out, b, 8);
  else if (vt == 3 /*VT_I4*/) { int32_t v = 0; std::memcpy(&v, b, 4); *out = v; }
  else if (vt == 19 /*VT_UI4*/) { uint32_t v = 0; std::memcpy(&v, b, 4); *out = v; }
  return 0;
}

URN_MS_ABI LONG ole_CoInitializeEx(LPVOID, DWORD) { return 0; } // S_OK
URN_MS_ABI LONG ole_CoInitialize(LPVOID)          { return 0; }
URN_MS_ABI void ole_CoUninitialize()              {}

struct UrnObjContext {
  void** vtable;
};
void* g_vt_obj_ctx[8]{};
void* g_vt_com_thr_info[8]{};
UrnObjContext g_obj_ctx{g_vt_obj_ctx};
UrnObjContext g_com_thr_info{g_vt_com_thr_info};

URN_MS_ABI LONG objctx_QI(UrnObjContext* self, const GUID* riid, void** ppv) {
  if (!ppv) return static_cast<LONG>(0x80004003u);
  if (!riid || guid_eq(riid, 0x00000000u, 0x0000u, 0x0000u) /*IUnknown*/ ||
      guid_eq(riid, 0x000001DAu, 0x0000u, 0x0000u) /*IContextCallback*/) {
    *ppv = &g_obj_ctx;
    return 0;
  }
  if (guid_eq(riid, 0x000001CEu, 0x0000u, 0x0000u) /*IComThreadingInfo*/) {
    *ppv = &g_com_thr_info;
    return 0;
  }
  *ppv = nullptr;
  return static_cast<LONG>(0x80004002u); // E_NOINTERFACE
}
URN_MS_ABI uint32_t objctx_AddRef(UrnObjContext*)  { return 1; }
URN_MS_ABI uint32_t objctx_Release(UrnObjContext*) { return 1; }
URN_MS_ABI LONG objctx_ContextCallback(UrnObjContext*, void* pfn, void* pParam, const void*, int, void*) {
  if (!pfn) return static_cast<LONG>(0x80070057u);
  return static_cast<LONG>(cpu::backend().call_guest64(
      reinterpret_cast<uint64_t>(pfn), reinterpret_cast<uint64_t>(pParam)));
}
URN_MS_ABI LONG comthr_GetCurrentApartmentType(UrnObjContext*, int32_t* pApt) {
  if (pApt) *pApt = 1; // APTTYPE_MTA
  return 0;
}
URN_MS_ABI LONG comthr_GetCurrentThreadType(UrnObjContext*, int32_t* pThd) {
  if (pThd) *pThd = 1; // THDTYPE_PROCESSMESSAGES
  return 0;
}
URN_MS_ABI LONG comthr_GetCurrentLogicalThreadId(UrnObjContext*, GUID* pGuid) {
  if (pGuid) { std::memset(pGuid, 0, sizeof(*pGuid)); pGuid->Data1 = 1; }
  return 0;
}

static UrnObjContext* get_obj_ctx() {
  if (!g_vt_obj_ctx[0]) {
    g_vt_obj_ctx[0] = ::urn::cpu::wrap_com64_slot(&objctx_QI);
    g_vt_obj_ctx[1] = ::urn::cpu::wrap_com64_slot(&objctx_AddRef);
    g_vt_obj_ctx[2] = ::urn::cpu::wrap_com64_slot(&objctx_Release);
    g_vt_obj_ctx[3] = ::urn::cpu::wrap_com64_slot(&objctx_ContextCallback);
    g_vt_com_thr_info[0] = ::urn::cpu::wrap_com64_slot(&objctx_QI);
    g_vt_com_thr_info[1] = ::urn::cpu::wrap_com64_slot(&objctx_AddRef);
    g_vt_com_thr_info[2] = ::urn::cpu::wrap_com64_slot(&objctx_Release);
    g_vt_com_thr_info[3] = ::urn::cpu::wrap_com64_slot(&comthr_GetCurrentApartmentType);
    g_vt_com_thr_info[4] = ::urn::cpu::wrap_com64_slot(&comthr_GetCurrentThreadType);
    g_vt_com_thr_info[5] = ::urn::cpu::wrap_com64_slot(&comthr_GetCurrentLogicalThreadId);
  }
  return &g_obj_ctx;
}

URN_MS_ABI LONG ole_CoGetContextToken(ULONG_PTR* pToken) {
  if (pToken) *pToken = reinterpret_cast<ULONG_PTR>(get_obj_ctx());
  return 0; // S_OK
}

URN_MS_ABI LONG ole_CoGetObjectContext(const GUID* riid, void** ppv) {
  return objctx_QI(get_obj_ctx(), riid, ppv);
}
uint32_t w32_CoGetObjectContext(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0x80004002u; // E_NOINTERFACE
}

URN_MS_ABI LONG ole_CoWaitForMultipleHandles(DWORD dwFlags, DWORD dwTimeout, ULONG cHandles,
                                             const HANDLE* pHandles, DWORD* lpdwIndex) {
  if (!pHandles || cHandles == 0) return static_cast<LONG>(0x80070057u);
  bool wait_all = (dwFlags & 0x0001u /*COWAIT_WAITALL*/) != 0;
  uint32_t res = kernel::wait_multiple(cHandles, reinterpret_cast<void* const*>(pHandles), wait_all, dwTimeout);
  if (res == 0x102u /*WAIT_TIMEOUT*/) {
    if (lpdwIndex) *lpdwIndex = 0;
    return static_cast<LONG>(0x80010115u); // RPC_S_CALLPENDING
  }
  if (res == 0xFFFFFFFFu) return static_cast<LONG>(0x80070057u);
  if (lpdwIndex) *lpdwIndex = (res >= 0x80u) ? (res - 0x80u) : res;
  return 0; // S_OK
}
uint32_t w32_CoWaitForMultipleHandles(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t n = std::min<uint32_t>(a[2], 64u);
  if (!a[3] || n == 0) return 0x80070057u;
  const auto* h32s = static_cast<const uint32_t*>(p32(a[3]));
  HANDLE hs[64]{};
  for (uint32_t i = 0; i < n; ++i) hs[i] = unwrap_h32(h32s[i]);
  return static_cast<uint32_t>(ole_CoWaitForMultipleHandles(a[0], a[1], n, hs, static_cast<DWORD*>(p32(a[4]))));
}

URN_MS_ABI LONG ole_CoRegisterInitializeSpy(void*, uint64_t* cookie) {
  if (cookie) *cookie = 1;
  return 0;
}
URN_MS_ABI LONG ole_CoRevokeInitializeSpy(uint64_t) { return 0; }
uint32_t w32_CoRevokeInitializeSpy(const uint32_t*, cpu::Guest32Regs*) { return 0; }

URN_MS_ABI LONG ole_CoGetApartmentType(int32_t* pAptType, int32_t* pAptQual) {
  if (pAptType) *pAptType = 1; // APTTYPE_MTA
  if (pAptQual) *pAptQual = 0; // APTTYPEQUALIFIER_NONE
  return 0; // S_OK
}

URN_MS_ABI LONG ole_CoCreateInstance(const GUID* clsid, void* /*outer*/, DWORD /*clsctx*/,
                                     const GUID* riid, void** ppv) {
  if (ppv) *ppv = nullptr;
  if (audio::try_create_wasapi_instance(clsid, riid, ppv)) {
    return 0; // S_OK
  }
  if (urn::win32::try_create_dsound_instance64(clsid, ppv)) {
    return 0; // S_OK
  }
  if (audio::try_create_xaudio27_com64(clsid, ppv)) {
    return 0; // S_OK
  }
  if (clsid) {
    if (clsid->Data1 == 0xCACAF262u || clsid->Data1 == 0x317D06E8u) {
      return create_wic_factory(ppv);
    }
    if (clsid->Data1 == 0x3C305196u || clsid->Data1 == 0xD7B70EE0u) {
      return create_ddraw_instance(clsid->Data1 == 0x3C305196u, ppv);
    }
  }
  if (clsid && riid) {
    URN_INFO("com", "CoCreateInstance(CLSID={%08x-%04x-%04x-...}, IID={%08x-%04x-%04x-...}) -> REGDB_E_CLASSNOTREG",
             clsid->Data1, clsid->Data2, clsid->Data3, riid->Data1, riid->Data2, riid->Data3);
  }
  return static_cast<LONG>(0x80040154u); // REGDB_E_CLASSNOTREG
}

URN_MS_ABI LONG ole_PropVariantClear(void* pv) {
  if (pv) std::memset(pv, 0, 24);
  return 0;
}

URN_MS_ABI LONG ole_CoCreateGuid(GUID* out) {
  if (!out) return static_cast<LONG>(0x80070057u);
  if (getrandom(out, sizeof(GUID), 0) != sizeof(GUID)) {
    std::memset(out, 0x42, sizeof(GUID));
  }
  out->Data3 = (out->Data3 & 0x0FFFu) | 0x4000u;
  out->Data4[0] = (out->Data4[0] & 0x3Fu) | 0x80u;
  return 0;
}

// Parses a Windows command line into a single LocalAlloc-compatible contiguous block:
//   [LPWSTR argv[argc + 1]] [char16_t strings...]
URN_MS_ABI LPWSTR* shell_CommandLineToArgvW(LPCWSTR lpCmdLine, int32_t* pNumArgs) {
  std::u16string cmd = lpCmdLine ? std::u16string(lpCmdLine, w16len(lpCmdLine)) : u"C:\\Game\\Game.exe";
  std::vector<std::u16string> args;

  size_t i = 0;
  while (i < cmd.size()) {
    while (i < cmd.size() && (cmd[i] == u' ' || cmd[i] == u'\t')) ++i;
    if (i >= cmd.size()) break;
    std::u16string tok;
    bool in_quotes = false;
    while (i < cmd.size()) {
      char16_t c = cmd[i];
      if (c == u'"') {
        in_quotes = !in_quotes;
        ++i;
      } else if (!in_quotes && (c == u' ' || c == u'\t')) {
        break;
      } else {
        tok.push_back(c);
        ++i;
      }
    }
    args.push_back(std::move(tok));
  }
  if (args.empty()) args.push_back(u"C:\\Game\\Game.exe");

  size_t ptr_bytes = (args.size() + 1) * sizeof(LPWSTR);
  size_t str_chars = 0;
  for (const auto& a : args) str_chars += a.size() + 1;
  uint8_t* block = static_cast<uint8_t*>(std::calloc(1, ptr_bytes + str_chars * sizeof(char16_t)));
  auto** argv = reinterpret_cast<LPWSTR*>(block);
  auto* dst = reinterpret_cast<char16_t*>(block + ptr_bytes);

  for (size_t k = 0; k < args.size(); ++k) {
    argv[k] = dst;
    std::memcpy(dst, args[k].data(), args[k].size() * sizeof(char16_t));
    dst[args[k].size()] = 0;
    dst += args[k].size() + 1;
  }
  argv[args.size()] = nullptr;

  if (pNumArgs) *pNumArgs = static_cast<int32_t>(args.size());
  return argv;
}

URN_MS_ABI LONG shell_SHGetKnownFolderPath(const GUID* rfid, DWORD /*flags*/, HANDLE /*tok*/, LPWSTR* ppszPath) {
  if (!ppszPath) return static_cast<LONG>(0x80070057u);
  std::string win_path = "C:\\Users\\urn\\AppData\\LocalLow";
  // FOLDERID_LocalAppDataLow = {A520A1A4-1780-4FF6-BD18-167343C5AF16}
  // FOLDERID_LocalAppData    = {F1B32785-6FBA-4FCF-9D55-7B8E7F157091}
  // FOLDERID_RoamingAppData  = {3EB685DB-65F9-4CF6-A03A-E3EF65729F3D}
  // FOLDERID_Documents       = {FDD39AD0-238F-46AF-ADB4-6C85480369C7}
  if (guid_eq(rfid, 0xA520A1A4, 0x1780, 0x4FF6)) {
    win_path = "C:\\Users\\urn\\AppData\\LocalLow";
  } else if (guid_eq(rfid, 0xF1B32785, 0x6FBA, 0x4FCF)) {
    win_path = "C:\\Users\\urn\\AppData\\Local";
  } else if (guid_eq(rfid, 0x3EB685DB, 0x65F9, 0x4CF6)) {
    win_path = "C:\\Users\\urn\\AppData\\Roaming";
  } else if (guid_eq(rfid, 0xFDD39AD0, 0x238F, 0x46AF)) {
    win_path = "C:\\Users\\urn\\Documents";
  } else if (guid_eq(rfid, 0xFD228CB7, 0xAE11, 0x4AE3)) { // FOLDERID_Fonts
    win_path = "C:\\Windows\\Fonts";
  }
  std::u16string w = utf::utf8_to_utf16(win_path);
  auto* out = static_cast<LPWSTR>(ole_CoTaskMemAlloc((w.size() + 1) * sizeof(char16_t)));
  std::memcpy(out, w.data(), w.size() * sizeof(char16_t));
  out[w.size()] = 0;
  *ppszPath = out;
  return 0; // S_OK
}

URN_MS_ABI LONG shell_SHGetFolderPathW(HANDLE /*hwnd*/, int32_t csidl, HANDLE /*tok*/, DWORD /*flags*/, LPWSTR pszPath) {
  if (!pszPath) return static_cast<LONG>(0x80070057u);
  std::string win_path = "C:\\Users\\urn\\AppData\\Local";
  int32_t id = csidl & 0xFF;
  if (id == 0x00 || id == 0x10) win_path = "C:\\Users\\urn\\Desktop";
  else if (id == 0x05) win_path = "C:\\Users\\urn\\Documents";        // CSIDL_PERSONAL
  else if (id == 0x14) win_path = "C:\\Windows\\Fonts";               // CSIDL_FONTS
  else if (id == 0x1A) win_path = "C:\\Users\\urn\\AppData\\Roaming"; // CSIDL_APPDATA
  else if (id == 0x1C) win_path = "C:\\Users\\urn\\AppData\\Local";   // CSIDL_LOCAL_APPDATA
  else if (id == 0x23) win_path = "C:\\ProgramData";                  // CSIDL_COMMON_APPDATA
  else if (id == 0x24) win_path = "C:\\Windows";                      // CSIDL_WINDOWS
  else if (id == 0x25 || id == 0x29) win_path = "C:\\Windows\\System32"; // CSIDL_SYSTEM / X86
  else if (id == 0x26 || id == 0x2A) win_path = "C:\\Program Files";  // CSIDL_PROGRAM_FILES
  else if (id == 0x2B || id == 0x2C) win_path = "C:\\Program Files\\Common Files";
  else if (id == 0x2E) win_path = "C:\\Users\\Public\\Documents";
  std::u16string w = utf::utf8_to_utf16(win_path);
  std::memcpy(pszPath, w.data(), w.size() * sizeof(char16_t));
  pszPath[w.size()] = 0;
  return 0;
}

URN_MS_ABI LONG shell_SHGetFolderPathA(HANDLE hwnd, int32_t csidl, HANDLE tok, DWORD flags, LPSTR pszPath) {
  if (!pszPath) return static_cast<LONG>(0x80070057u);
  char16_t wbuf[260]{};
  LONG hr = shell_SHGetFolderPathW(hwnd, csidl, tok, flags, wbuf);
  if (hr != 0) return hr;
  std::string u8 = utf::wstr_to_utf8(wbuf);
  std::snprintf(pszPath, 260, "%s", u8.c_str());
  return 0;
}

struct UrnPidl {
  uint16_t cb;
  uint32_t magic;
  char path[260];
};

constexpr uint32_t kUrnPidlMagic = 0x5049444Cu; // 'PIDL'

URN_MS_ABI LONG shell_SHGetSpecialFolderLocation(HANDLE hwnd, int32_t csidl, void** ppidl) {
  if (!ppidl) return static_cast<LONG>(0x80070057u);
  char16_t wpath[260]{};
  shell_SHGetFolderPathW(hwnd, csidl, nullptr, 0, wpath);
  std::string u8 = utf::utf16_to_utf8(std::u16string_view(wpath));
  auto* pidl = static_cast<UrnPidl*>(ole_CoTaskMemAlloc(sizeof(UrnPidl) + 2));
  if (!pidl) return static_cast<LONG>(0x8007000Eu);
  std::memset(pidl, 0, sizeof(UrnPidl) + 2);
  pidl->cb = static_cast<uint16_t>(sizeof(UrnPidl));
  pidl->magic = kUrnPidlMagic;
  std::snprintf(pidl->path, sizeof(pidl->path), "%s", u8.c_str());
  *ppidl = pidl;
  return 0; // S_OK
}

URN_MS_ABI BOOL shell_SHGetPathFromIDListA(const void* raw_pidl, LPSTR pszPath) {
  if (!raw_pidl || !pszPath) return 0;
  auto* pidl = static_cast<const UrnPidl*>(raw_pidl);
  if (pidl->magic != kUrnPidlMagic) return 0;
  std::strcpy(pszPath, pidl->path);
  return 1;
}

URN_MS_ABI BOOL shell_SHGetPathFromIDListW(const void* raw_pidl, LPWSTR pszPath) {
  if (!raw_pidl || !pszPath) return 0;
  auto* pidl = static_cast<const UrnPidl*>(raw_pidl);
  if (pidl->magic != kUrnPidlMagic) return 0;
  std::u16string w = utf::utf8_to_utf16(pidl->path);
  std::memcpy(pszPath, w.data(), (w.size() + 1) * sizeof(char16_t));
  return 1;
}

URN_MS_ABI BOOL shell_SHGetSpecialFolderPathW(HANDLE hwnd, LPWSTR pszPath, int32_t csidl, BOOL /*fCreate*/) {
  return (shell_SHGetFolderPathW(hwnd, csidl, nullptr, 0, pszPath) == 0) ? 1 : 0;
}

URN_MS_ABI BOOL shell_SHGetSpecialFolderPathA(HANDLE hwnd, LPSTR pszPath, int32_t csidl, BOOL /*fCreate*/) {
  return (shell_SHGetFolderPathA(hwnd, csidl, nullptr, 0, pszPath) == 0) ? 1 : 0;
}

bool open_shell_target(const std::string& target, const std::string& params) {
  std::string raw = target;
  std::string low = utf::ascii_lower(raw);
  // Unity's Application.OpenURL on Windows invokes:
  //   rundll32.exe url.dll,FileProtocolHandler <url>
  if ((low == "rundll32" || low == "rundll32.exe") && !params.empty()) {
    std::string p = params;
    std::string plow = utf::ascii_lower(p);
    auto pos = plow.find("fileprotocolhandler");
    if (pos != std::string::npos) {
      p = p.substr(pos + std::strlen("fileprotocolhandler"));
      while (!p.empty() && (p.front() == ' ' || p.front() == '\t')) p.erase(p.begin());
    }
    raw = p;
    while (!raw.empty() && (raw.front() == '"' || raw.front() == ' ')) raw.erase(raw.begin());
    while (!raw.empty() && (raw.back() == '"' || raw.back() == ' ')) raw.pop_back();
    low = utf::ascii_lower(raw);
  }
  // Unity / games sometimes invoke `explorer.exe <path>` to open a save/mods folder
  if ((low == "explorer" || low == "explorer.exe") && !params.empty()) {
    raw = params;
    while (!raw.empty() && (raw.front() == '"' || raw.front() == ' ')) raw.erase(raw.begin());
    while (!raw.empty() && (raw.back() == '"' || raw.back() == ' ')) raw.pop_back();
    low = utf::ascii_lower(raw);
  }
  if (raw.empty()) return false;

  if (low.ends_with(".exe")) {
    namespace fs = std::filesystem;
    auto& rt = Runtime::instance();
    std::string full_win = (raw.find(':') != std::string::npos || raw.starts_with("\\"))
        ? raw : (rt.vfs.current_win_dir() + "\\" + raw);
    std::string base_name = fs::path(raw).filename().string();
    std::vector<uint8_t> vbytes;
    if (try_read_guest_hooked_nt_file(full_win, &vbytes) && vbytes.size() > 64) {
      std::error_code ec;
      fs::path vdir = rt.vfs.save_root / "_chain";
      fs::create_directories(vdir, ec);
      fs::path vtmp = vdir / base_name;
      if (std::ofstream ofs(vtmp, std::ios::binary | std::ios::trunc); ofs.is_open()) {
        ofs.write(reinterpret_cast<const char*>(vbytes.data()), static_cast<std::streamsize>(vbytes.size()));
        ofs.close();
        rt.queue_chain_launch(vtmp, base_name);
        return true;
      }
    }
    std::error_code ec;
    fs::path host_exe = rt.vfs.to_host_path(full_win, false);
    if (fs::is_regular_file(host_exe, ec) &&
        (!rt.main_module() || host_exe != rt.main_module()->host_path)) {
      rt.queue_chain_launch(host_exe, base_name);
      return true;
    }
    return true;
  }

  std::string url = raw;
  if (!low.starts_with("http://") && !low.starts_with("https://") &&
      !low.starts_with("mailto:") && !low.starts_with("file://")) {
    auto host_p = Runtime::instance().vfs.to_host_path(raw);
    if (!host_p.empty()) {
      url = "file://" + host_p.string();
    }
  }

  URN_INFO("shell32", "ShellExecute -> SDL_OpenURL('%s')", url.c_str());
  bool ok = SDL_OpenURL(url.c_str());
  if (!ok) {
    URN_WARN("shell32", "SDL_OpenURL('%s') failed: %s", url.c_str(), SDL_GetError());
  }
  return ok;
}

URN_MS_ABI HANDLE shell_ShellExecuteW(HANDLE /*hwnd*/, LPCWSTR lpOperation, LPCWSTR lpFile,
                                      LPCWSTR lpParameters, LPCWSTR /*lpDirectory*/, int32_t /*nShowCmd*/) {
  std::string op = lpOperation ? utf::wstr_to_utf8(lpOperation) : "open";
  std::string file = utf::wstr_to_utf8(lpFile);
  std::string params = utf::wstr_to_utf8(lpParameters);
  std::string op_low = utf::ascii_lower(op);
  if (!op_low.empty() && op_low != "open" && op_low != "explore") {
    URN_WARN("shell32", "ShellExecuteW unsupported verb '%s' on '%s'", op.c_str(), file.c_str());
    return reinterpret_cast<HANDLE>(31); // SE_ERR_NOASSOC
  }
  return open_shell_target(file, params)
      ? reinterpret_cast<HANDLE>(33) // > 32 = success per Win32 ShellExecute spec
      : reinterpret_cast<HANDLE>(2); // SE_ERR_FNF
}

URN_MS_ABI HANDLE shell_ShellExecuteA(HANDLE hwnd, LPCSTR lpOperation, LPCSTR lpFile,
                                      LPCSTR lpParameters, LPCSTR lpDirectory, int32_t nShowCmd) {
  std::u16string wop = lpOperation ? utf::ansi_to_utf16(lpOperation) : u"";
  std::u16string wf  = lpFile ? utf::ansi_to_utf16(lpFile) : u"";
  std::u16string wp  = lpParameters ? utf::ansi_to_utf16(lpParameters) : u"";
  std::u16string wd  = lpDirectory ? utf::ansi_to_utf16(lpDirectory) : u"";
  return shell_ShellExecuteW(hwnd, lpOperation ? wop.c_str() : nullptr,
                             lpFile ? wf.c_str() : nullptr,
                             lpParameters ? wp.c_str() : nullptr,
                             lpDirectory ? wd.c_str() : nullptr, nShowCmd);
}

struct SHELLEXECUTEINFOW_MIN {
  DWORD   cbSize;
  ULONG   fMask;
  HANDLE  hwnd;
  LPCWSTR lpVerb;
  LPCWSTR lpFile;
  LPCWSTR lpParameters;
  LPCWSTR lpDirectory;
  int32_t nShow;
  HANDLE  hInstApp;
};

URN_MS_ABI BOOL shell_ShellExecuteExW(SHELLEXECUTEINFOW_MIN* pExecInfo) {
  if (!pExecInfo) return 0;
  HANDLE h = shell_ShellExecuteW(pExecInfo->hwnd, pExecInfo->lpVerb, pExecInfo->lpFile,
                                 pExecInfo->lpParameters, pExecInfo->lpDirectory, pExecInfo->nShow);
  pExecInfo->hInstApp = h;
  return reinterpret_cast<uintptr_t>(h) > 32 ? 1 : 0;
}

URN_MS_ABI BOOL shlw_PathCanonicalizeW(LPWSTR dst, LPCWSTR src) {
  if (!dst || !src) return 0;
  std::string s = utf::wstr_to_utf8(src);
  std::string prefix;
  size_t i = 0;
  if (s.size() >= 2 && s[1] == ':') {
    prefix = s.substr(0, 2);
    i = 2;
    if (i < s.size() && (s[i] == '\\' || s[i] == '/')) { prefix.push_back('\\'); ++i; }
  } else if (!s.empty() && (s[0] == '\\' || s[0] == '/')) {
    prefix = "\\";
    i = 1;
  }
  std::vector<std::string> parts;
  while (i < s.size()) {
    size_t j = s.find_first_of("\\/", i);
    std::string seg = (j == std::string::npos) ? s.substr(i) : s.substr(i, j - i);
    if (seg == "..") {
      if (!parts.empty()) parts.pop_back();
    } else if (!seg.empty() && seg != ".") {
      parts.push_back(std::move(seg));
    }
    if (j == std::string::npos) break;
    i = j + 1;
  }
  std::string out = prefix;
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k > 0) out.push_back('\\');
    out += parts[k];
  }
  if (out.empty()) out = "\\";
  std::u16string w = utf::utf8_to_utf16(out);
  size_t copy = std::min<size_t>(w.size(), 259);
  std::memcpy(dst, w.data(), copy * sizeof(char16_t));
  dst[copy] = 0;
  return 1;
}

URN_MS_ABI LONG shlw_SHDeleteKeyW(HANDLE hkey, LPCWSTR subkey) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("advapi32.dll", "RegDeleteKeyW"));
  return fn ? fn(hkey, subkey) : 0;
}

} // namespace

URN_MS_ABI int32_t shell_SHCreateDirectoryExW(HANDLE, LPCWSTR path, void*) {
  if (!path) return 87;
  std::string p8 = utf::wstr_to_utf8(path);
  auto hp = Runtime::instance().vfs.to_host_path(p8, true);
  std::error_code ec;
  std::filesystem::create_directories(hp, ec);
  return ec ? 5 : 0;
}

URN_MS_ABI int32_t shell_SHCreateDirectoryExA(HANDLE hwnd, LPCSTR path, void* sa) {
  if (!path) return 87;
  std::u16string w = utf::ansi_to_utf16(path);
  return shell_SHCreateDirectoryExW(hwnd, w.c_str(), sa);
}

URN_MS_ABI DWORD shell_SHCreateDirectory(HANDLE hwnd, LPCWSTR path) {
  return static_cast<DWORD>(shell_SHCreateDirectoryExW(hwnd, path, nullptr));
}

URN_MS_ABI BOOL shell_ShellExecuteExA(void* pExecInfo) {
  if (!pExecInfo) return 0;
  // SHELLEXECUTEINFOA64: offset 0x38 is hInstApp (HINSTANCE)
  auto* b = static_cast<uint8_t*>(pExecInfo);
  uintptr_t ok_inst = 42;
  std::memcpy(b + 0x38, &ok_inst, sizeof(ok_inst));
  return 1;
}

URN_MS_ABI BOOL shlw_PathFileExistsW(LPCWSTR path) {
  if (!path || !*path) return 0;
  std::string p8 = utf::wstr_to_utf8(path);
  auto hp = Runtime::instance().vfs.to_host_path(p8, false);
  std::error_code ec;
  return std::filesystem::exists(hp, ec) ? 1 : 0;
}

URN_MS_ABI BOOL shlw_PathFileExistsA(LPCSTR path) {
  if (!path || !*path) return 0;
  auto hp = Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(path), false);
  std::error_code ec;
  return std::filesystem::exists(hp, ec) ? 1 : 0;
}

URN_MS_ABI BOOL shlw_PathIsDirectoryW(LPCWSTR path) {
  if (!path || !*path) return 0;
  std::string p8 = utf::wstr_to_utf8(path);
  auto hp = Runtime::instance().vfs.to_host_path(p8, false);
  std::error_code ec;
  return std::filesystem::is_directory(hp, ec) ? 16 : 0;
}

URN_MS_ABI BOOL shlw_PathIsDirectoryA(LPCSTR path) {
  if (!path || !*path) return 0;
  auto hp = Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(path), false);
  std::error_code ec;
  return std::filesystem::is_directory(hp, ec) ? 16 : 0;
}

URN_MS_ABI LPCWSTR shlw_PathFindFileNameW(LPCWSTR path) {
  if (!path) return nullptr;
  LPCWSTR last = path;
  for (LPCWSTR p = path; *p; ++p) {
    if (*p == u'\\' || *p == u'/') last = p + 1;
  }
  return last;
}

URN_MS_ABI LPCSTR shlw_PathFindFileNameA(LPCSTR path) {
  if (!path) return nullptr;
  LPCSTR last = path;
  for (LPCSTR p = path; *p; ++p) {
    if (*p == '\\' || *p == '/') last = p + 1;
  }
  return last;
}

URN_MS_ABI LPCWSTR shlw_PathFindExtensionW(LPCWSTR path) {
  if (!path) return nullptr;
  LPCWSTR dot = nullptr;
  LPCWSTR p = path;
  for (; *p; ++p) {
    if (*p == u'.') dot = p;
    else if (*p == u'\\' || *p == u'/' || *p == u' ') dot = nullptr;
  }
  return dot ? dot : p;
}

URN_MS_ABI LPCSTR shlw_PathFindExtensionA(LPCSTR path) {
  if (!path) return nullptr;
  LPCSTR dot = nullptr;
  LPCSTR p = path;
  for (; *p; ++p) {
    if (*p == '.') dot = p;
    else if (*p == '\\' || *p == '/' || *p == ' ') dot = nullptr;
  }
  return dot ? dot : p;
}

URN_MS_ABI void shlw_PathRemoveExtensionW(LPWSTR path) {
  if (!path) return;
  auto* ext = const_cast<LPWSTR>(shlw_PathFindExtensionW(path));
  if (ext && *ext) *ext = 0;
}

URN_MS_ABI void shlw_PathRemoveExtensionA(LPSTR path) {
  if (!path) return;
  auto* ext = const_cast<LPSTR>(shlw_PathFindExtensionA(path));
  if (ext && *ext) *ext = 0;
}

// shlwapi!IsOS (ord_437): faithful Windows 10 Workstation feature table
URN_MS_ABI BOOL shlw_IsOS(DWORD dwOS) {
  switch (dwOS) {
    case 0:  return 1; // OS_WINDOWS
    case 1:  return 1; // OS_NT
    case 2:  return 0; // OS_WIN95ORGREATER
    case 3:  return 0; // OS_NT4ORGREATER
    case 5:  return 1; // OS_WIN98ORGREATER
    case 7:  return 1; // OS_WIN2000ORGREATER
    case 8:  return 1; // OS_WIN2000PRO
    case 11: return 1; // OS_WIN2000TERMINAL
    case 12: return 1; // OS_WINXPORGREATER (Wait: OS_WINXP = 12)
    case 13: return 1; // OS_WINXPPRO
    case 15: return 1; // OS_WHISTLERORGREATER
    case 19: return 1; // OS_PERSONAL
    case 20: return 1; // OS_PROFESSIONAL
    case 21: return 0; // OS_DATACENTER
    case 22: return 0; // OS_ADVSERVER
    case 23: return 0; // OS_SERVER
    case 24: return 0; // OS_TERMINALSERVER
    case 25: return 0; // OS_PERSONALTERMINALSERVER
    case 26: return 0; // OS_FASTUSERSWITCHING
    case 27: return 0; // OS_WELCOMELOGONUI
    case 28: return 0; // OS_DOMAINMEMBER
    case 29: return 0; // OS_ANYSERVER
    case 30: return Runtime::instance().is_32bit_process() ? 1 : 0; // OS_WOW6432
    case 31: return 0; // OS_WEBSERVER
    case 32: return 0; // OS_SMALLBUSINESSSERVER
    case 33: return 0; // OS_TABLETPC
    case 34: return 0; // OS_SERVERADMINUI
    case 35: return 0; // OS_MEDIACENTER
    case 36: return 0; // OS_APPLIANCE
    case 37: return 1; // OS_VISTAORGREATER
    case 38: return 1; // OS_WIN7ORGREATER
    case 39: return 1; // OS_WIN8ORGREATER
    default: return 0;
  }
}

URN_MS_ABI int32_t shell_SetCurrentProcessExplicitAppUserModelID(LPCWSTR /*app_id*/) {
  return 0; // S_OK
}

URN_MS_ABI int32_t shell_SHGetPropertyStoreForWindow(void* /*hwnd*/, const void* /*iid*/, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u); // E_POINTER
  *ppv = nullptr;
  return static_cast<int32_t>(0x80004001u); // E_NOTIMPL
}

URN_MS_ABI void shell_DragAcceptFiles(HANDLE /*hwnd*/, BOOL /*accept*/) {}

URN_MS_ABI uint32_t shell_DragQueryFileW(HANDLE /*drop*/, uint32_t /*index*/, LPWSTR buf, uint32_t size) {
  if (buf && size > 0) buf[0] = 0;
  return 0;
}

std::mutex g_drag_drop_mtx;
std::unordered_map<HANDLE, void*> g_drag_drop_targets;

URN_MS_ABI int32_t ole_RegisterDragDrop(HANDLE hwnd, void* target) {
  if (!hwnd) return static_cast<int32_t>(0x80070057u); // E_INVALIDARG
  std::lock_guard<std::mutex> lk(g_drag_drop_mtx);
  if (g_drag_drop_targets.contains(hwnd)) return static_cast<int32_t>(0x80040100u); // DRAGDROP_E_ALREADYREGISTERED
  g_drag_drop_targets[hwnd] = target;
  return 0; // S_OK
}

URN_MS_ABI int32_t ole_RevokeDragDrop(HANDLE hwnd) {
  if (!hwnd) return static_cast<int32_t>(0x80070057u);
  std::lock_guard<std::mutex> lk(g_drag_drop_mtx);
  g_drag_drop_targets.erase(hwnd);
  return 0; // S_OK
}

URN_MS_ABI int32_t shell_Shell_NotifyIconGetRect(const void* /*identifier*/, void* rect) {
  if (rect) std::memset(rect, 0, 16);
  return 0; // S_OK
}

URN_MS_ABI LONG shcore_GetDpiForMonitor(HANDLE, int32_t, uint32_t* dpi_x, uint32_t* dpi_y) {
  if (dpi_x) *dpi_x = 96;
  if (dpi_y) *dpi_y = 96;
  return 0;
}
std::atomic<int32_t> g_dpi_awareness{2}; // PROCESS_PER_MONITOR_DPI_AWARE
URN_MS_ABI LONG shcore_SetProcessDpiAwareness(int32_t val) {
  if (val < 0 || val > 2) return static_cast<LONG>(0x80070057u); // E_INVALIDARG
  g_dpi_awareness.store(val);
  return 0;
}
URN_MS_ABI LONG shcore_GetProcessDpiAwareness(HANDLE, int32_t* val) {
  if (val) *val = g_dpi_awareness.load();
  return 0;
}
URN_MS_ABI LONG shcore_GetScaleFactorForMonitor(HANDLE, int32_t* scale) {
  if (scale) *scale = 100;
  return 0;
}
URN_MS_ABI BOOL   cc_InitCommonControlsEx(const void*) { return 1; }
URN_MS_ABI void   cc_InitCommonControls() {}
std::atomic<uint32_t> g_cc_next_il{0xC0C10001u};
URN_MS_ABI HANDLE cc_ImageList_Create(int32_t, int32_t, uint32_t, int32_t, int32_t) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(g_cc_next_il.fetch_add(1)));
}
URN_MS_ABI BOOL   cc_ImageList_Destroy(HANDLE) { return 1; }
URN_MS_ABI int32_t cc_ImageList_GetImageCount(HANDLE) { return 0; }
URN_MS_ABI int32_t cc_ImageList_Add(HANDLE, HANDLE, HANDLE) { return 0; }
URN_MS_ABI int32_t cc_ImageList_ReplaceIcon(HANDLE, int32_t, HANDLE) { return 0; }
URN_MS_ABI DWORD  cc_ImageList_SetBkColor(HANDLE, DWORD) { return 0; }
URN_MS_ABI DWORD  cc_ImageList_GetBkColor(HANDLE) { return 0; }
URN_MS_ABI BOOL   cc_ImageList_Draw(HANDLE, int32_t, HANDLE, int32_t, int32_t, uint32_t) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_Replace(HANDLE, int32_t, HANDLE, HANDLE) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_DrawEx(HANDLE, int32_t, HANDLE, int32_t, int32_t, int32_t, int32_t, DWORD, DWORD, uint32_t) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_Remove(HANDLE, int32_t) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_BeginDrag(HANDLE, int32_t, int32_t, int32_t) { return 1; }
URN_MS_ABI void   cc_ImageList_EndDrag() {}
URN_MS_ABI BOOL   cc_ImageList_DragEnter(HANDLE, int32_t, int32_t) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_DragLeave(HANDLE) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_DragMove(int32_t, int32_t) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_SetDragCursorImage(HANDLE, int32_t, int32_t, int32_t) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_DragShowNolock(BOOL) { return 1; }
URN_MS_ABI HANDLE cc_ImageList_GetDragImage(void*, void*) { return nullptr; }
URN_MS_ABI HANDLE cc_ImageList_Read(void*) { return nullptr; }
URN_MS_ABI BOOL   cc_ImageList_Write(HANDLE, void*) { return 1; }
URN_MS_ABI BOOL   cc_ImageList_GetIconSize(HANDLE, int32_t* cx, int32_t* cy) {
  if (cx) *cx = 16;
  if (cy) *cy = 16;
  return 1;
}
URN_MS_ABI BOOL   cc_ImageList_SetIconSize(HANDLE, int32_t, int32_t) { return 1; }
URN_MS_ABI HANDLE cc_ImageList_GetIcon(HANDLE, int32_t, uint32_t) { return reinterpret_cast<HANDLE>(0x001C0001ULL); }
URN_MS_ABI HANDLE cc_CreatePropertySheetPage(const void*) { return reinterpret_cast<HANDLE>(0x001C0001ULL); }
URN_MS_ABI int32_t cc_PropertySheet(const void*) { return 0; }
URN_MS_ABI HANDLE cc_CreateUpDownControl(DWORD, int32_t, int32_t, int32_t, int32_t, HANDLE, int32_t, HANDLE, HANDLE, int32_t, int32_t, int32_t) { return nullptr; }

// Dual-ABI shlwapi / shell32 / comdlg32 promotions
URN_MS_ABI BOOL shlw_PathMatchSpecW(LPCWSTR, LPCWSTR) { return 0; }
URN_MS_ABI BOOL shlw_StrToIntExW(LPCWSTR s, DWORD flags, int32_t* out) {
  if (!s) return 0;
  std::string u = utf::wstr_to_utf8(s);
  char* end = nullptr;
  long v = std::strtol(u.c_str(), &end, (flags & 1u) ? 0 : 10);
  if (end == u.c_str()) return 0;
  if (out) *out = static_cast<int32_t>(v);
  return 1;
}
URN_MS_ABI void   shell_SHChangeNotify(int32_t, uint32_t, const void*, const void*) {}
URN_MS_ABI HANDLE shell_FindExecutableA(LPCSTR, LPCSTR, LPSTR) { return reinterpret_cast<HANDLE>(2); }
URN_MS_ABI HANDLE shell_FindExecutableW(LPCWSTR, LPCWSTR, LPWSTR) { return reinterpret_cast<HANDLE>(2); }
URN_MS_ABI BOOL   shell_Shell_NotifyIconA(DWORD, void*) { return 1; }
URN_MS_ABI BOOL   shell_Shell_NotifyIconW(DWORD, void*) { return 1; }
URN_MS_ABI HANDLE shell_ExtractAssociatedIconA(HANDLE, LPSTR, WORD*) { return reinterpret_cast<HANDLE>(0x001C0001ULL); }
URN_MS_ABI HANDLE shell_ExtractAssociatedIconW(HANDLE, LPWSTR, WORD*) { return reinterpret_cast<HANDLE>(0x001C0001ULL); }
URN_MS_ABI uint32_t shell_DragQueryFileA(HANDLE, uint32_t, LPSTR buf, uint32_t sz) {
  if (buf && sz > 0) buf[0] = '\0';
  return 0;
}
URN_MS_ABI void   shell_DragFinish(HANDLE) {}
URN_MS_ABI HANDLE shell_ExtractIconW(HANDLE, LPCWSTR, uint32_t) { return nullptr; }
URN_MS_ABI HANDLE shell_DuplicateIcon(HANDLE, HANDLE) { return reinterpret_cast<HANDLE>(0x001C0001ULL); }
URN_MS_ABI uint32_t shell_SHGetFileInfoW(LPCWSTR, DWORD, void* psfi, uint32_t cb, uint32_t) {
  if (psfi && cb > 0) std::memset(psfi, 0, cb);
  return 1;
}

// Dual-ABI IMalloc singleton for shell32!SHGetMalloc
struct ShellMallocObj {
  omg64::ComHeader vt{};
};
URN_MS_ABI int32_t imalloc_QI(ShellMallocObj* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t imalloc_AddRef(ShellMallocObj*)  { return 1; }
URN_MS_ABI uint32_t imalloc_Release(ShellMallocObj*) { return 1; }
URN_MS_ABI void* imalloc_Alloc(ShellMallocObj*, const void* cb_raw) {
  size_t cb = reinterpret_cast<uintptr_t>(cb_raw);
  return Runtime::instance().is_32bit_process() ? low32_malloc(cb ? cb : 1) : std::malloc(cb ? cb : 1);
}
URN_MS_ABI void* imalloc_Realloc(ShellMallocObj*, void* pv, const void* cb_raw) {
  size_t cb = reinterpret_cast<uintptr_t>(cb_raw);
  return Runtime::instance().is_32bit_process() ? low32_realloc(pv, cb) : std::realloc(pv, cb);
}
URN_MS_ABI void imalloc_Free(ShellMallocObj*, void* pv) {
  if (!pv) return;
  if (is_low32_ptr(pv)) low32_free(pv);
  else std::free(pv);
}
URN_MS_ABI void* imalloc_GetSize(ShellMallocObj*, void* pv) {
  if (!pv) return nullptr;
  size_t sz = is_low32_ptr(pv) ? low32_msize(pv) : 0;
  return reinterpret_cast<void*>(sz);
}
URN_MS_ABI int32_t imalloc_DidAlloc(ShellMallocObj*, void* pv) {
  if (!pv) return -1;
  return is_low32_ptr(pv) ? 1 : -1;
}
URN_MS_ABI void imalloc_HeapMinimize(ShellMallocObj*) {}

URN_MS_ABI LONG shell_SHGetMalloc(void** pp) {
  if (!pp) return static_cast<LONG>(0x80070057u);
  static ShellMallocObj* s_obj = nullptr;
  if (!s_obj) {
    static omg64::ComVtblDual s_vt = omg64::build_com_vtbl_dual("shell32.dll", "IMalloc", 9, {
      {0, omg64::com_slot_dual<&imalloc_QI>()},
      {1, omg64::com_slot_dual<&imalloc_AddRef>()},
      {2, omg64::com_slot_dual<&imalloc_Release>()},
      {3, omg64::com_slot_dual<&imalloc_Alloc>()},
      {4, omg64::com_slot_dual<&imalloc_Realloc>()},
      {5, omg64::com_slot_dual<&imalloc_Free>()},
      {6, omg64::com_slot_dual<&imalloc_GetSize>()},
      {7, omg64::com_slot_dual<&imalloc_DidAlloc>()},
      {8, omg64::com_slot_dual<&imalloc_HeapMinimize>()},
    });
    s_obj = new (low32_calloc(1, sizeof(ShellMallocObj))) ShellMallocObj();
    s_vt.bind(&s_obj->vt, Runtime::instance().is_32bit_process());
  }
  *pp = s_obj;
  return 0;
}

URN_MS_ABI LONG shell_SHGetDesktopFolder(void** pp) {
  if (pp) *pp = nullptr;
  return static_cast<LONG>(0x80004001u);
}

struct SdlDlgSync {
  std::atomic<bool> done{false};
  std::string chosen;
};
void SDLCALL on_sdl_file_dlg(void* userdata, const char* const* filelist, int) {
  auto* st = static_cast<SdlDlgSync*>(userdata);
  if (filelist && filelist[0]) st->chosen = filelist[0];
  st->done.store(true);
}

std::string run_sdl_dialog_common(int mode /*0=open, 1=save, 2=folder*/) {
  const char* drv = SDL_GetCurrentVideoDriver();
  if (!drv || std::strcmp(drv, "dummy") == 0 || std::strcmp(drv, "offscreen") == 0) return {};
  SdlDlgSync sync;
  SDL_Window* win = wm::primary_sdl_window();
  std::string def_dir = Runtime::instance().vfs.save_root.string();
  if (mode == 2)      SDL_ShowOpenFolderDialog(on_sdl_file_dlg, &sync, win, def_dir.c_str(), false);
  else if (mode == 1) SDL_ShowSaveFileDialog(on_sdl_file_dlg, &sync, win, nullptr, 0, def_dir.c_str());
  else                SDL_ShowOpenFileDialog(on_sdl_file_dlg, &sync, win, nullptr, 0, def_dir.c_str(), false);
  while (!sync.done.load()) SDL_WaitEventTimeout(nullptr, 16);
  return sync.chosen;
}

URN_MS_ABI void* shell_SHBrowseForFolderW(void* bi) {
  if (!bi) return nullptr;
  std::string chosen = run_sdl_dialog_common(2);
  if (chosen.empty()) return nullptr;
  auto* idl = static_cast<uint32_t*>(low32_calloc(2, 4));
  idl[0] = 0x5049444Cu;
  idl[1] = 0x0005u;
  return idl;
}

BOOL cdlg_open_save_common(void* ofn_raw, bool is_save, bool is_wide) {
  if (!ofn_raw) return 0;
  bool is32 = Runtime::instance().is_32bit_process();
  const auto* b = static_cast<const uint8_t*>(ofn_raw);
  void*    dst_ptr = nullptr;
  uint32_t max_cch = 0;
  if (is32) {
    uint32_t p32_va = 0;
    std::memcpy(&p32_va,  b + 28, 4);
    std::memcpy(&max_cch, b + 32, 4);
    dst_ptr = p32(p32_va);
  } else {
    std::memcpy(&dst_ptr, b + 48, 8);
    std::memcpy(&max_cch, b + 56, 4);
  }
  if (!dst_ptr || max_cch == 0) return 0;
  std::string chosen = run_sdl_dialog_common(is_save ? 1 : 0);
  if (chosen.empty()) return 0;
  std::string win_path = Runtime::instance().vfs.to_win_path(chosen);
  if (is_wide) {
    std::u16string w = utf::utf8_to_utf16(win_path);
    uint32_t c = std::min<uint32_t>(static_cast<uint32_t>(w.size()), max_cch - 1);
    auto* dst = static_cast<char16_t*>(dst_ptr);
    if (c > 0) std::memcpy(dst, w.data(), c * 2);
    dst[c] = 0;
  } else {
    uint32_t c = std::min<uint32_t>(static_cast<uint32_t>(win_path.size()), max_cch - 1);
    auto* dst = static_cast<char*>(dst_ptr);
    if (c > 0) std::memcpy(dst, win_path.data(), c);
    dst[c] = '\0';
  }
  return 1;
}

URN_MS_ABI BOOL  cdlg_GetOpenFileNameW(void* ofn) { return cdlg_open_save_common(ofn, false, true); }
URN_MS_ABI BOOL  cdlg_GetSaveFileNameW(void* ofn) { return cdlg_open_save_common(ofn, true,  true); }
URN_MS_ABI BOOL  cdlg_GetOpenFileNameA(void* ofn) { return cdlg_open_save_common(ofn, false, false); }
URN_MS_ABI BOOL  cdlg_GetSaveFileNameA(void* ofn) { return cdlg_open_save_common(ofn, true,  false); }
URN_MS_ABI DWORD cdlg_CommDlgExtendedError64() { return 0; }
URN_MS_ABI int16_t cdlg_GetFileTitleA64(LPCSTR s, LPSTR buf, uint16_t cb) {
  if (!s) return -1;
  const char* base = s;
  for (const char* p = s; *p; ++p) if (*p == '\\' || *p == '/') base = p + 1;
  size_t n = std::strlen(base);
  if (!buf || cb == 0) return static_cast<int16_t>(n + 1);
  size_t copy = std::min<size_t>(cb - 1, n);
  if (copy > 0) std::memcpy(buf, base, copy);
  buf[copy] = '\0';
  return 0;
}

void register_shell_ole_apis(Runtime& rt) {
  rt.register_api("shell32.dll", "CommandLineToArgvW",   &shell_CommandLineToArgvW);
  rt.register_api("shell32.dll", "SHGetKnownFolderPath", &shell_SHGetKnownFolderPath);
  rt.register_api("shell32.dll", "SHGetFolderPathW",     &shell_SHGetFolderPathW);
  rt.register_api("shell32.dll", "SHGetFolderPathA",     &shell_SHGetFolderPathA);
  rt.register_api("shell32.dll", "SHGetSpecialFolderPathW", &shell_SHGetSpecialFolderPathW);
  rt.register_api("shell32.dll", "SHGetSpecialFolderPathA", &shell_SHGetSpecialFolderPathA);
  rt.register_api("shell32.dll", "SHGetSpecialFolderLocation", &shell_SHGetSpecialFolderLocation);
  rt.register_api("shell32.dll", "SHGetPathFromIDListA", &shell_SHGetPathFromIDListA);
  rt.register_api("shell32.dll", "SHGetPathFromIDListW", &shell_SHGetPathFromIDListW);
  rt.register_api_both<&shell_SHCreateDirectoryExW>("shell32.dll", "SHCreateDirectoryExW");
  rt.register_api_both<&shell_SHCreateDirectoryExA>("shell32.dll", "SHCreateDirectoryExA");
  rt.register_api_both<&shell_SHCreateDirectory>("shell32.dll",    "SHCreateDirectory");
  rt.register_api_both<&shell_SHCreateDirectory>("shell32.dll",    "ord_165");
  rt.register_api("shell32.dll", "ShellExecuteW",        &shell_ShellExecuteW);
  rt.register_api("shell32.dll", "ShellExecuteA",        &shell_ShellExecuteA);
  rt.register_api("shell32.dll", "ShellExecuteExW",      &shell_ShellExecuteExW);
  rt.register_api("shell32.dll", "ShellExecuteExA",      &shell_ShellExecuteExA);
  rt.register_api_both("shell32.dll", "SetCurrentProcessExplicitAppUserModelID", &shell_SetCurrentProcessExplicitAppUserModelID);
  rt.register_api_both<&shell_SHGetPropertyStoreForWindow>("shell32.dll",        "SHGetPropertyStoreForWindow");
  rt.register_api_both("shell32.dll", "DragAcceptFiles",                         &shell_DragAcceptFiles);
  rt.register_api_both("shell32.dll", "DragQueryFileW",                          &shell_DragQueryFileW);
  rt.register_api_both("shell32.dll", "DragQueryFileA",                          &shell_DragQueryFileA);
  rt.register_api_both("shell32.dll", "DragFinish",                              &shell_DragFinish);
  rt.register_api_both("shell32.dll", "Shell_NotifyIconGetRect",                 &shell_Shell_NotifyIconGetRect);
  rt.register_api_both("shell32.dll", "SHChangeNotify",                          &shell_SHChangeNotify);
  rt.register_api_both("shell32.dll", "FindExecutableA",                         &shell_FindExecutableA);
  rt.register_api_both("shell32.dll", "FindExecutableW",                         &shell_FindExecutableW);
  rt.register_api_both("shell32.dll", "Shell_NotifyIconA",                       &shell_Shell_NotifyIconA);
  rt.register_api_both("shell32.dll", "Shell_NotifyIconW",                       &shell_Shell_NotifyIconW);
  rt.register_api_both("shell32.dll", "ExtractAssociatedIconA",                  &shell_ExtractAssociatedIconA);
  rt.register_api_both("shell32.dll", "ExtractAssociatedIconW",                  &shell_ExtractAssociatedIconW);
  rt.register_api_both("shell32.dll", "ExtractIconW",                            &shell_ExtractIconW);
  rt.register_api_both("shell32.dll", "DuplicateIcon",                           &shell_DuplicateIcon);
  rt.register_api_both<&shell_SHGetFileInfoW>("shell32.dll",  "SHGetFileInfoW");
  rt.register_api_both<&shell_SHGetMalloc>("shell32.dll",     "SHGetMalloc");
  rt.register_api_both<&shell_SHGetDesktopFolder>("shell32.dll", "SHGetDesktopFolder");
  rt.register_api_both<&shell_SHBrowseForFolderW>("shell32.dll", "SHBrowseForFolderW");
  rt.register_api_both<&shell_SHBrowseForFolderW>("shell32.dll", "SHBrowseForFolderA");

  rt.register_api_both<&cdlg_GetOpenFileNameW>("comdlg32.dll", "GetOpenFileNameW");
  rt.register_api_both<&cdlg_GetOpenFileNameA>("comdlg32.dll", "GetOpenFileNameA");
  rt.register_api_both<&cdlg_GetSaveFileNameW>("comdlg32.dll", "GetSaveFileNameW");
  rt.register_api_both<&cdlg_GetSaveFileNameA>("comdlg32.dll", "GetSaveFileNameA");
  rt.register_api_both("comdlg32.dll", "GetFileTitleA",        &cdlg_GetFileTitleA64);
  rt.register_api_both("comdlg32.dll", "CommDlgExtendedError", &cdlg_CommDlgExtendedError64);

  rt.register_api("ole32.dll",        "CoInitializeEx",   &ole_CoInitializeEx);
  rt.register_api("ole32.dll",        "CoInitialize",     &ole_CoInitialize);
  rt.register_api_both("ole32.dll",   "OleInitialize",    &ole_CoInitialize);
  rt.register_api_both("ole32.dll",   "OleUninitialize",  &ole_CoUninitialize);
  rt.register_api_both("ole32.dll",   "RegisterDragDrop", &ole_RegisterDragDrop);
  rt.register_api_both("ole32.dll",   "RevokeDragDrop",   &ole_RevokeDragDrop);
  rt.register_api("ole32.dll",        "CoUninitialize",   &ole_CoUninitialize);
  rt.register_api("ole32.dll",        "CoTaskMemAlloc",   &ole_CoTaskMemAlloc);
  rt.register_api_with_32("ole32.dll","CoTaskMemRealloc", &ole_CoTaskMemRealloc, 2, w32_CoTaskMemRealloc);
  rt.register_api("ole32.dll",        "CoTaskMemFree",    &ole_CoTaskMemFree);
  rt.register_api("ole32.dll",        "CoCreateGuid",     &ole_CoCreateGuid);
  rt.register_api_both("rpcrt4.dll",  "UuidCreate",       &ole_CoCreateGuid);
  rt.register_api("ole32.dll",        "CoCreateInstance", &ole_CoCreateInstance);
  rt.register_api("ole32.dll",        "PropVariantClear", &ole_PropVariantClear);
  rt.register_api("ole32.dll",        "CoGetContextToken",&ole_CoGetContextToken);
  rt.register_api_with_32("ole32.dll","CoGetObjectContext",        &ole_CoGetObjectContext,       2, w32_CoGetObjectContext);
  rt.register_api_with_32("ole32.dll","CoWaitForMultipleHandles",  &ole_CoWaitForMultipleHandles, 5, w32_CoWaitForMultipleHandles);
  rt.register_api_both<&ole_CoRegisterInitializeSpy>("ole32.dll",  "CoRegisterInitializeSpy");
  rt.register_api_with_32("ole32.dll","CoRevokeInitializeSpy",     &ole_CoRevokeInitializeSpy,    2, w32_CoRevokeInitializeSpy);
  rt.register_api("ole32.dll",        "CoGetApartmentType",        &ole_CoGetApartmentType);
  rt.register_api("combase.dll",      "CoInitializeEx",            &ole_CoInitializeEx);
  rt.register_api("combase.dll",      "CoUninitialize",            &ole_CoUninitialize);
  rt.register_api("combase.dll",      "CoTaskMemAlloc",            &ole_CoTaskMemAlloc);
  rt.register_api_with_32("combase.dll","CoTaskMemRealloc",        &ole_CoTaskMemRealloc,         2, w32_CoTaskMemRealloc);
  rt.register_api("combase.dll",      "CoTaskMemFree",             &ole_CoTaskMemFree);
  rt.register_api_both<&propsys_PropVariantToStringAlloc>("propsys.dll", "PropVariantToStringAlloc");
  rt.register_api_both<&propsys_PropVariantToDouble>("propsys.dll",      "PropVariantToDouble");
  rt.register_api_both<&propsys_PropVariantToInt64>("propsys.dll",       "PropVariantToInt64");
  rt.register_api("combase.dll",      "CoGetContextToken",         &ole_CoGetContextToken);
  rt.register_api_with_32("combase.dll","CoGetObjectContext",      &ole_CoGetObjectContext,       2, w32_CoGetObjectContext);
  rt.register_api_with_32("combase.dll","CoWaitForMultipleHandles",&ole_CoWaitForMultipleHandles, 5, w32_CoWaitForMultipleHandles);
  rt.register_api("combase.dll",      "CoGetApartmentType",        &ole_CoGetApartmentType);
  rt.register_api("combase.dll",      "RoInitialize",              &ole_CoInitialize);
  rt.register_api("combase.dll",      "RoUninitialize",            &ole_CoUninitialize);
  rt.register_api_both("shlwapi.dll", "PathCanonicalizeW",         &shlw_PathCanonicalizeW);
  rt.register_api_both("shlwapi.dll", "SHDeleteKeyW",              &shlw_SHDeleteKeyW);
  rt.register_api_both("shlwapi.dll", "PathMatchSpecW",            &shlw_PathMatchSpecW);
  rt.register_api_both("shlwapi.dll", "StrToIntExW",               &shlw_StrToIntExW);
  rt.register_api_both("shlwapi.dll", "PathFileExistsW",           &shlw_PathFileExistsW);
  rt.register_api_both("shlwapi.dll", "PathFileExistsA",           &shlw_PathFileExistsA);
  rt.register_api_both("shlwapi.dll", "PathIsDirectoryW",          &shlw_PathIsDirectoryW);
  rt.register_api_both("shlwapi.dll", "PathIsDirectoryA",          &shlw_PathIsDirectoryA);
  rt.register_api_both("shlwapi.dll", "PathFindFileNameW",         &shlw_PathFindFileNameW);
  rt.register_api_both("shlwapi.dll", "PathFindFileNameA",         &shlw_PathFindFileNameA);
  rt.register_api_both<&shlw_PathFindExtensionW>("shlwapi.dll",    "PathFindExtensionW");
  rt.register_api_both<&shlw_PathFindExtensionA>("shlwapi.dll",    "PathFindExtensionA");
  rt.register_api_both<&shlw_PathRemoveExtensionW>("shlwapi.dll",  "PathRemoveExtensionW");
  rt.register_api_both<&shlw_PathRemoveExtensionA>("shlwapi.dll",  "PathRemoveExtensionA");
  rt.register_api_both<&shlw_IsOS>("shlwapi.dll",                  "IsOS");
  rt.register_api_both<&shlw_IsOS>("shlwapi.dll",                  "ord_437");
  rt.register_api_both("shcore.dll",  "GetDpiForMonitor",          &shcore_GetDpiForMonitor);
  rt.register_api_both("shcore.dll",  "SetProcessDpiAwareness",    &shcore_SetProcessDpiAwareness);
  rt.register_api_both("shcore.dll",  "GetProcessDpiAwareness",    &shcore_GetProcessDpiAwareness);
  rt.register_api_both("shcore.dll",  "GetScaleFactorForMonitor",  &shcore_GetScaleFactorForMonitor);
  rt.register_api_both("comctl32.dll","InitCommonControlsEx",      &cc_InitCommonControlsEx);
  rt.register_api_both("comctl32.dll","InitCommonControls",        &cc_InitCommonControls);
  rt.register_api_both("comctl32.dll","ord_17",                    &cc_InitCommonControls);
  rt.register_api_both<&cc_CreateUpDownControl>("comctl32.dll",    "ord_16");
  rt.register_api_both<&cc_CreateUpDownControl>("comctl32.dll",    "CreateUpDownControl");
  rt.register_api_both("comctl32.dll","CreatePropertySheetPageA",  &cc_CreatePropertySheetPage);
  rt.register_api_both("comctl32.dll","CreatePropertySheetPageW",  &cc_CreatePropertySheetPage);
  rt.register_api_both("comctl32.dll","PropertySheetA",            &cc_PropertySheet);
  rt.register_api_both("comctl32.dll","PropertySheetW",            &cc_PropertySheet);
  rt.register_api_both("comctl32.dll","ImageList_Create",          &cc_ImageList_Create);
  rt.register_api_both("comctl32.dll","ImageList_Destroy",         &cc_ImageList_Destroy);
  rt.register_api_both("comctl32.dll","ImageList_GetImageCount",   &cc_ImageList_GetImageCount);
  rt.register_api_both("comctl32.dll","ImageList_Add",             &cc_ImageList_Add);
  rt.register_api_both("comctl32.dll","ImageList_ReplaceIcon",     &cc_ImageList_ReplaceIcon);
  rt.register_api_both("comctl32.dll","ImageList_SetBkColor",      &cc_ImageList_SetBkColor);
  rt.register_api_both("comctl32.dll","ImageList_GetBkColor",      &cc_ImageList_GetBkColor);
  rt.register_api_both("comctl32.dll","ImageList_Draw",            &cc_ImageList_Draw);
  rt.register_api_both("comctl32.dll","ImageList_Replace",         &cc_ImageList_Replace);
  rt.register_api_both("comctl32.dll","ImageList_DrawEx",          &cc_ImageList_DrawEx);
  rt.register_api_both("comctl32.dll","ImageList_Remove",          &cc_ImageList_Remove);
  rt.register_api_both("comctl32.dll","ImageList_BeginDrag",       &cc_ImageList_BeginDrag);
  rt.register_api_both("comctl32.dll","ImageList_EndDrag",         &cc_ImageList_EndDrag);
  rt.register_api_both("comctl32.dll","ImageList_DragEnter",       &cc_ImageList_DragEnter);
  rt.register_api_both("comctl32.dll","ImageList_DragLeave",       &cc_ImageList_DragLeave);
  rt.register_api_both("comctl32.dll","ImageList_DragMove",        &cc_ImageList_DragMove);
  rt.register_api_both("comctl32.dll","ImageList_SetDragCursorImage", &cc_ImageList_SetDragCursorImage);
  rt.register_api_both("comctl32.dll","ImageList_DragShowNolock",  &cc_ImageList_DragShowNolock);
  rt.register_api_both("comctl32.dll","ImageList_GetDragImage",    &cc_ImageList_GetDragImage);
  rt.register_api_both("comctl32.dll","ImageList_Read",            &cc_ImageList_Read);
  rt.register_api_both("comctl32.dll","ImageList_Write",           &cc_ImageList_Write);
  rt.register_api_both("comctl32.dll","ImageList_GetIconSize",     &cc_ImageList_GetIconSize);
  rt.register_api_both("comctl32.dll","ImageList_SetIconSize",     &cc_ImageList_SetIconSize);
  rt.register_api_both("comctl32.dll","ImageList_GetIcon",         &cc_ImageList_GetIcon);
}

} // namespace urn::win32
