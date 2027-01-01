#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "common/utf.hpp"

#include <cstring>
#include <mutex>
#include <unordered_set>

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// 1. userenv.dll (PE64 + PE32)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL ue_GetUserProfileDirectoryW(HANDLE /*tok*/, LPWSTR buf, DWORD* size) {
  if (!size) return 0;
  const char16_t kDir[] = u"C:\\Users\\urn";
  constexpr DWORD kNeed = 13;
  if (!buf || *size < kNeed) {
    *size = kNeed;
    cpu::set_last_error(122 /*ERROR_INSUFFICIENT_BUFFER*/);
    return 0;
  }
  std::memcpy(buf, kDir, kNeed * sizeof(char16_t));
  *size = kNeed;
  return 1;
}

URN_MS_ABI BOOL ue_CreateEnvironmentBlock(void** out_env, HANDLE /*tok*/, BOOL /*inherit*/) {
  if (!out_env) return 0;
  const char16_t kBlock[] = u"PATH=C:\\Windows\\system32;C:\\Windows\0SystemRoot=C:\\Windows\0USERPROFILE=C:\\Users\\urn\0\0";
  void* mem = Runtime::instance().is_32bit_process()
      ? low32_malloc(sizeof(kBlock))
      : std::malloc(sizeof(kBlock));
  if (!mem) { *out_env = nullptr; return 0; }
  std::memcpy(mem, kBlock, sizeof(kBlock));
  *out_env = mem;
  return 1;
}

uint32_t w32_ue_CreateEnvironmentBlock(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  void* env = nullptr;
  if (!ue_CreateEnvironmentBlock(&env, nullptr, static_cast<BOOL>(a[2]))) {
    *static_cast<uint32_t*>(p32(a[0])) = 0;
    return 0;
  }
  *static_cast<uint32_t*>(p32(a[0])) = to32(env);
  return 1;
}

URN_MS_ABI BOOL ue_DestroyEnvironmentBlock(void* env) {
  if (!env) return 1;
  if (is_low32_ptr(env)) low32_free(env);
  else std::free(env);
  return 1;
}

URN_MS_ABI BOOL ue_RegisterGPNotification(HANDLE, BOOL) { return 1; }
URN_MS_ABI BOOL ue_UnregisterGPNotification(HANDLE)     { return 1; }

// ---------------------------------------------------------------------------
// 2. winspool.drv (PE64 + PE32: headless 0-printer spooler)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL sp_OpenPrinterW(LPCWSTR, HANDLE* ph, void*) {
  if (ph) *ph = nullptr;
  cpu::set_last_error(1801 /*ERROR_INVALID_PRINTER_NAME*/);
  return 0;
}
uint32_t w32_sp_OpenPrinterW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  cpu::set_last_error(1801);
  return 0;
}
URN_MS_ABI BOOL sp_ClosePrinter(HANDLE) { return 1; }
URN_MS_ABI BOOL sp_EnumPrintersW(DWORD, LPWSTR, DWORD, BYTE*, DWORD, DWORD* needed, DWORD* returned) {
  if (needed) *needed = 0;
  if (returned) *returned = 0;
  return 1; // 0 printers enumerated cleanly
}
URN_MS_ABI BOOL sp_GetDefaultPrinterW(LPWSTR, DWORD* cch) {
  if (cch) *cch = 0;
  cpu::set_last_error(2 /*ERROR_FILE_NOT_FOUND*/);
  return 0;
}
URN_MS_ABI BOOL sp_GetPrinterW(HANDLE, DWORD, BYTE*, DWORD, DWORD* needed) {
  if (needed) *needed = 0;
  cpu::set_last_error(6);
  return 0;
}
URN_MS_ABI BOOL sp_GetPrinterDriverW(HANDLE, LPWSTR, DWORD, BYTE*, DWORD, DWORD* needed) {
  if (needed) *needed = 0;
  cpu::set_last_error(6);
  return 0;
}
URN_MS_ABI BOOL sp_GetJobW(HANDLE, DWORD, DWORD, BYTE*, DWORD, DWORD* needed) {
  if (needed) *needed = 0;
  cpu::set_last_error(6);
  return 0;
}
URN_MS_ABI int32_t sp_DocumentPropertiesW(HANDLE, HANDLE, LPWSTR, void*, void*, DWORD) { return -1; }
URN_MS_ABI int32_t sp_DeviceCapabilitiesW(LPCWSTR, LPCWSTR, uint32_t, LPWSTR, const void*) { return -1; }
URN_MS_ABI HANDLE  sp_FindFirstPrinterChangeNotification(HANDLE, DWORD, DWORD, void*) { return kInvalidHandle; }
URN_MS_ABI BOOL    sp_FindNextPrinterChangeNotification(HANDLE, DWORD*, void*, void**) { return 0; }
uint32_t w32_sp_FindNextPrinterChange(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  return 0;
}
URN_MS_ABI BOOL    sp_FindClosePrinterChangeNotification(HANDLE) { return 1; }

// ---------------------------------------------------------------------------
// 3. uiautomationcore.dll (PE64 + PE32: UI Automation accessibility stubs)
// ---------------------------------------------------------------------------
URN_MS_ABI int32_t uia_ReservedValue64(void** out_unk) {
  if (!out_unk) return static_cast<int32_t>(0x80004003u);
  *out_unk = nullptr;
  return static_cast<int32_t>(0x80004001u); // E_NOTIMPL
}
uint32_t w32_uia_ReservedValue(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0x80004003u;
  *static_cast<uint32_t*>(p32(a[0])) = 0;
  return 0x80004001u;
}
URN_MS_ABI int32_t uia_HostProviderFromHwnd(HANDLE, void** pp_prov) {
  if (!pp_prov) return static_cast<int32_t>(0x80004003u);
  *pp_prov = nullptr;
  return static_cast<int32_t>(0x80004001u);
}
uint32_t w32_uia_HostProviderFromHwnd(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0x80004003u;
  *static_cast<uint32_t*>(p32(a[1])) = 0;
  return 0x80004001u;
}
URN_MS_ABI int32_t uia_RaiseAutomationEvent(void*, int32_t) { return 0; }
URN_MS_ABI int32_t uia_RaisePropertyChanged64(void*, int32_t, const void*, const void*) { return 0; }
uint32_t w32_uia_RaisePropertyChanged(const uint32_t*, cpu::Guest32Regs*) { return 0; }
URN_MS_ABI int32_t uia_RaiseStructureChangedEvent(void*, int32_t, int32_t*, int32_t) { return 0; }
URN_MS_ABI HANDLE  uia_ReturnRawElementProvider(HANDLE, HANDLE, HANDLE, void*) { return nullptr; }

// ---------------------------------------------------------------------------
// 4. wtsapi32.dll (Remote Desktop / Local Console Session Queries)
// ---------------------------------------------------------------------------
std::mutex g_wts_mtx;
std::unordered_set<uintptr_t> g_wts_notified_hwnds;

URN_MS_ABI void wts_WTSFreeMemory(void* p) {
  if (!p) return;
  if (is_low32_ptr(p)) low32_free(p);
  else std::free(p);
}

URN_MS_ABI BOOL wts_WTSQuerySessionInformationW(HANDLE /*hServer*/, DWORD /*SessionId*/,
                                                DWORD WTSInfoClass, void** ppBuffer, DWORD* pBytesReturned) {
  if (!ppBuffer || !pBytesReturned) {
    cpu::set_last_error(87u);
    return 0;
  }
  *ppBuffer = nullptr;
  *pBytesReturned = 0;

  auto alloc_str = [&](std::u16string_view s) -> BOOL {
    size_t bytes = (s.size() + 1) * sizeof(char16_t);
    auto* buf = static_cast<char16_t*>(low32_calloc(1, bytes));
    if (!buf) { cpu::set_last_error(8u); return 0; }
    std::memcpy(buf, s.data(), s.size() * sizeof(char16_t));
    *ppBuffer = buf;
    *pBytesReturned = static_cast<DWORD>(bytes);
    return 1;
  };
  auto alloc_u32 = [&](uint32_t v) -> BOOL {
    auto* buf = static_cast<uint32_t*>(low32_calloc(1, 4));
    if (!buf) { cpu::set_last_error(8u); return 0; }
    *buf = v;
    *ppBuffer = buf;
    *pBytesReturned = 4;
    return 1;
  };
  auto alloc_u16 = [&](uint16_t v) -> BOOL {
    auto* buf = static_cast<uint16_t*>(low32_calloc(1, 2));
    if (!buf) { cpu::set_last_error(8u); return 0; }
    *buf = v;
    *ppBuffer = buf;
    *pBytesReturned = 2;
    return 1;
  };

  switch (WTSInfoClass) {
    case 4:  return alloc_u32(1u);            // WTSSessionId = 1 (interactive console)
    case 5:  return alloc_str(u"urn");        // WTSUserName
    case 6:  return alloc_str(u"Console");    // WTSWinStationName
    case 7:  return alloc_str(u"WORKGROUP");  // WTSDomainName
    case 8:  return alloc_u32(0u);            // WTSConnectState = WTSActive (0)
    case 10: return alloc_str(u"");           // WTSClientName (local console)
    case 16: return alloc_u16(0u);            // WTSClientProtocolType = 0 (Console)
    case 29: return alloc_u32(0u);            // WTSIsRemoteSession = FALSE
    default:
      cpu::set_last_error(50u /*ERROR_NOT_SUPPORTED*/);
      return 0;
  }
}

URN_MS_ABI BOOL wts_WTSRegisterSessionNotification(HANDLE hWnd, DWORD /*dwFlags*/) {
  if (!hWnd) { cpu::set_last_error(1400u /*ERROR_INVALID_WINDOW_HANDLE*/); return 0; }
  std::lock_guard<std::mutex> lk(g_wts_mtx);
  g_wts_notified_hwnds.insert(reinterpret_cast<uintptr_t>(hWnd));
  return 1;
}

URN_MS_ABI BOOL wts_WTSUnRegisterSessionNotification(HANDLE hWnd) {
  if (!hWnd) { cpu::set_last_error(1400u); return 0; }
  std::lock_guard<std::mutex> lk(g_wts_mtx);
  g_wts_notified_hwnds.erase(reinterpret_cast<uintptr_t>(hWnd));
  return 1;
}

} // namespace

void register_winspool_uia_userenv_apis(Runtime& rt) {
  // userenv.dll
  rt.register_api_both("userenv.dll", "GetUserProfileDirectoryW", &ue_GetUserProfileDirectoryW);
  rt.register_api("userenv.dll",      "CreateEnvironmentBlock",   &ue_CreateEnvironmentBlock);
  reg32_custom("userenv.dll",         "CreateEnvironmentBlock",   3, w32_ue_CreateEnvironmentBlock);
  rt.register_api_both("userenv.dll", "DestroyEnvironmentBlock",  &ue_DestroyEnvironmentBlock);
  rt.register_api_both("userenv.dll", "RegisterGPNotification",   &ue_RegisterGPNotification);
  rt.register_api_both("userenv.dll", "UnregisterGPNotification", &ue_UnregisterGPNotification);

  // winspool.drv
  rt.register_api("winspool.drv",      "OpenPrinterW",                       &sp_OpenPrinterW);
  reg32_custom("winspool.drv",         "OpenPrinterW",                       3, w32_sp_OpenPrinterW);
  rt.register_api_both("winspool.drv", "ClosePrinter",                       &sp_ClosePrinter);
  rt.register_api_both("winspool.drv", "EnumPrintersW",                      &sp_EnumPrintersW);
  rt.register_api_both("winspool.drv", "GetDefaultPrinterW",                 &sp_GetDefaultPrinterW);
  rt.register_api_both("winspool.drv", "ord_203",                            &sp_GetDefaultPrinterW);
  rt.register_api_both("winspool.drv", "GetPrinterW",                        &sp_GetPrinterW);
  rt.register_api_both("winspool.drv", "GetPrinterDriverW",                  &sp_GetPrinterDriverW);
  rt.register_api_both("winspool.drv", "GetJobW",                            &sp_GetJobW);
  rt.register_api_both("winspool.drv", "DocumentPropertiesW",                &sp_DocumentPropertiesW);
  rt.register_api_both("winspool.drv", "DeviceCapabilitiesW",                &sp_DeviceCapabilitiesW);
  rt.register_api_both("winspool.drv", "FindFirstPrinterChangeNotification", &sp_FindFirstPrinterChangeNotification);
  rt.register_api("winspool.drv",      "FindNextPrinterChangeNotification",  &sp_FindNextPrinterChangeNotification);
  reg32_custom("winspool.drv",         "FindNextPrinterChangeNotification",  4, w32_sp_FindNextPrinterChange);
  rt.register_api_both("winspool.drv", "FindClosePrinterChangeNotification", &sp_FindClosePrinterChangeNotification);

  // uiautomationcore.dll
  rt.register_api("uiautomationcore.dll",      "UiaGetReservedMixedAttributeValue",    &uia_ReservedValue64);
  rt.register_api("uiautomationcore.dll",      "UiaGetReservedNotSupportedValue",      &uia_ReservedValue64);
  reg32_custom("uiautomationcore.dll",         "UiaGetReservedMixedAttributeValue",    1, w32_uia_ReservedValue);
  reg32_custom("uiautomationcore.dll",         "UiaGetReservedNotSupportedValue",      1, w32_uia_ReservedValue);
  rt.register_api("uiautomationcore.dll",      "UiaHostProviderFromHwnd",              &uia_HostProviderFromHwnd);
  reg32_custom("uiautomationcore.dll",         "UiaHostProviderFromHwnd",              2, w32_uia_HostProviderFromHwnd);
  rt.register_api_both("uiautomationcore.dll", "UiaRaiseAutomationEvent",              &uia_RaiseAutomationEvent);
  rt.register_api("uiautomationcore.dll",      "UiaRaiseAutomationPropertyChangedEvent", &uia_RaisePropertyChanged64);
  reg32_custom("uiautomationcore.dll",         "UiaRaiseAutomationPropertyChangedEvent", 10, w32_uia_RaisePropertyChanged);
  rt.register_api_both("uiautomationcore.dll", "UiaRaiseStructureChangedEvent",        &uia_RaiseStructureChangedEvent);
  rt.register_api_both("uiautomationcore.dll", "UiaReturnRawElementProvider",          &uia_ReturnRawElementProvider);

  // wtsapi32.dll
  rt.register_api_both<&wts_WTSFreeMemory>("wtsapi32.dll",                     "WTSFreeMemory");
  rt.register_api_both<&wts_WTSQuerySessionInformationW>("wtsapi32.dll",       "WTSQuerySessionInformationW");
  rt.register_api_both<&wts_WTSRegisterSessionNotification>("wtsapi32.dll",    "WTSRegisterSessionNotification");
  rt.register_api_both<&wts_WTSUnRegisterSessionNotification>("wtsapi32.dll",  "WTSUnRegisterSessionNotification");
}

} // namespace urn::win32
