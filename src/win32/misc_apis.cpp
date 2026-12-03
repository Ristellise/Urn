#include "win32/win32_types.hpp"
#include "win32/user32_win.hpp"
#include "win32/input_sdl.hpp"
#include "cpu/win64_seh.hpp"
#include "gpu/dxvk_bridge.hpp"
#include "video/mf_internal.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <cstring>
#include <string>
#include <sys/random.h>

namespace urn::win32 {

namespace {

URN_MS_ABI LONG bcrypt_GenRandom(void* /*hAlg*/, BYTE* buf, ULONG len, ULONG /*flags*/) {
  if (!buf || len == 0) return 0;
  ssize_t got = getrandom(buf, len, 0);
  if (got < static_cast<ssize_t>(len)) {
    std::memset(buf, 0xA5, len);
  }
  return 0; // STATUS_SUCCESS
}

URN_MS_ABI BOOL adv_CryptAcquireContextW(HANDLE* prov, LPCWSTR, LPCWSTR, DWORD, DWORD) {
  if (prov) *prov = reinterpret_cast<HANDLE>(0xC87001ULL);
  return 1;
}
URN_MS_ABI BOOL adv_CryptAcquireContextA(HANDLE* prov, LPCSTR, LPCSTR, DWORD, DWORD) {
  if (prov) *prov = reinterpret_cast<HANDLE>(0xC87001ULL);
  return 1;
}
URN_MS_ABI BOOL adv_CryptGenRandom(HANDLE, DWORD len, BYTE* buf) {
  if (!buf || len == 0) return 1;
  ssize_t got = getrandom(buf, len, 0);
  if (got < static_cast<ssize_t>(len)) std::memset(buf, 0x5A, len);
  return 1;
}
URN_MS_ABI BOOL adv_CryptReleaseContext(HANDLE, DWORD) { return 1; }

URN_MS_ABI void hid_GetHidGuid(void* guid_out) {
  if (guid_out) std::memset(guid_out, 0, 16);
}
URN_MS_ABI HANDLE setupapi_GetClassDevsW(const void*, LPCWSTR, HANDLE, DWORD) {
  return kInvalidHandle;
}
URN_MS_ABI BOOL setupapi_EnumDeviceInterfaces(HANDLE, void*, const void*, DWORD, void*) { return 0; }
URN_MS_ABI BOOL setupapi_DestroyDeviceInfoList(HANDLE) { return 1; }

URN_MS_ABI DWORD winmm_timeGetTime() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<DWORD>(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

URN_MS_ABI DWORD winmm_timeBeginPeriod(DWORD) { return 0; }
URN_MS_ABI DWORD winmm_timeEndPeriod(DWORD)   { return 0; }

URN_MS_ABI void k32_OutputDebugStringA(LPCSTR s) {
  if (!s || !*s) return;
  std::string msg(s);
  while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
  if (!msg.empty()) URN_INFO("dbg", "%s", msg.c_str());
}

URN_MS_ABI void k32_OutputDebugStringW(LPCWSTR s) {
  if (!s || !*s) return;
  std::string msg = utf::utf16_to_utf8(std::u16string_view(s, w16len(s)));
  while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
  if (!msg.empty()) URN_INFO("dbg", "%s", msg.c_str());
}

struct CERT_CHAIN_POLICY_STATUS {
  DWORD cbSize;
  DWORD dwError;
  LONG  lChainIndex;
  LONG  lElementIndex;
  void* pvExtraPolicyStatus;
};

struct CERT_CHAIN_CONTEXT_MIN {
  DWORD cbSize;
  DWORD dwErrorStatus;
  DWORD dwInfoStatus;
  DWORD cChain;
  void* rgpChain;
  DWORD cLowerQualityChainContext;
  void* rgpLowerQualityChainContext;
  BOOL  fHasRevocationFreshnessTime;
  DWORD dwRevocationFreshnessTime;
};

URN_MS_ABI HANDLE crypt32_CertOpenStore(LPCSTR, DWORD, uintptr_t, DWORD, const void*) {
  return reinterpret_cast<HANDLE>(0xC327001ULL);
}
URN_MS_ABI BOOL crypt32_CertCloseStore(HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL crypt32_CertAddEncodedCertificateToStore(HANDLE, DWORD, const BYTE*, DWORD, DWORD, void** ppCertCtx) {
  if (ppCertCtx) *ppCertCtx = new uint64_t[8]{};
  return 1;
}
URN_MS_ABI BOOL crypt32_CertFreeCertificateContext(void* pCertCtx) {
  delete[] static_cast<uint64_t*>(pCertCtx);
  return 1;
}
URN_MS_ABI BOOL crypt32_CertGetCertificateChain(HANDLE, const void*, const void*, HANDLE, const void*,
                                                DWORD, void*, CERT_CHAIN_CONTEXT_MIN** ppChainCtx) {
  if (!ppChainCtx) return 0;
  auto* ctx = new CERT_CHAIN_CONTEXT_MIN{};
  ctx->cbSize = sizeof(CERT_CHAIN_CONTEXT_MIN);
  *ppChainCtx = ctx;
  return 1;
}
URN_MS_ABI void crypt32_CertFreeCertificateChain(CERT_CHAIN_CONTEXT_MIN* pChainCtx) {
  delete pChainCtx;
}
URN_MS_ABI BOOL crypt32_CertVerifyCertificateChainPolicy(LPCSTR, const void*, const void*,
                                                         CERT_CHAIN_POLICY_STATUS* pStatus) {
  if (pStatus) {
    pStatus->dwError = 0;
    pStatus->lChainIndex = -1;
    pStatus->lElementIndex = -1;
  }
  return 1;
}

} // namespace

void register_kernel32_apis(Runtime& rt) {
  register_k32_mem(rt);
  register_k32_tls(rt);
  register_k32_sync(rt);
  register_k32_proc(rt);
  register_k32_str(rt);
  register_k32_file(rt);
  register_k32_fs_extra(rt);
  register_k32_gc_ctx(rt);
  cpu::register_seh_apis(rt);
  register_k32_sys(rt);
}

void register_misc_apis(Runtime& rt) {
  register_shell_ole_apis(rt);
  register_advapi_ntdll_apis(rt);
  register_ntdll_fs_apis(rt);
  register_ws2_apis(rt);
  register_user32_apis(rt);
  register_user32_input_apis(rt);
  register_xinput_apis(rt);
  gpu::register_dxvk_apis(rt);
  video::register_mf_apis(rt);
  rt.register_api("bcrypt.dll",   "BCryptGenRandom",      reinterpret_cast<void*>(&bcrypt_GenRandom));
  rt.register_api("advapi32.dll", "CryptAcquireContextW", reinterpret_cast<void*>(&adv_CryptAcquireContextW));
  rt.register_api("advapi32.dll", "CryptAcquireContextA", reinterpret_cast<void*>(&adv_CryptAcquireContextA));
  rt.register_api("advapi32.dll", "CryptGenRandom",       reinterpret_cast<void*>(&adv_CryptGenRandom));
  rt.register_api("advapi32.dll", "CryptReleaseContext",  reinterpret_cast<void*>(&adv_CryptReleaseContext));
  rt.register_api("winmm.dll",  "timeGetTime",     reinterpret_cast<void*>(&winmm_timeGetTime));
  rt.register_api("winmm.dll",    "timeBeginPeriod",      reinterpret_cast<void*>(&winmm_timeBeginPeriod));
  rt.register_api("winmm.dll",    "timeEndPeriod",        reinterpret_cast<void*>(&winmm_timeEndPeriod));
  rt.register_api("hid.dll",      "HidD_GetHidGuid",      reinterpret_cast<void*>(&hid_GetHidGuid));
  rt.register_api("setupapi.dll", "SetupDiGetClassDevsW", reinterpret_cast<void*>(&setupapi_GetClassDevsW));
  rt.register_api("setupapi.dll", "SetupDiGetClassDevsA", reinterpret_cast<void*>(&setupapi_GetClassDevsW));
  rt.register_api("setupapi.dll", "SetupDiEnumDeviceInterfaces", reinterpret_cast<void*>(&setupapi_EnumDeviceInterfaces));
  rt.register_api("setupapi.dll", "SetupDiDestroyDeviceInfoList",reinterpret_cast<void*>(&setupapi_DestroyDeviceInfoList));

  rt.register_api("kernel32.dll", "OutputDebugStringA", reinterpret_cast<void*>(&k32_OutputDebugStringA));
  rt.register_api("kernel32.dll", "OutputDebugStringW", reinterpret_cast<void*>(&k32_OutputDebugStringW));
  rt.register_api("crypt32.dll",  "CertOpenStore",                    reinterpret_cast<void*>(&crypt32_CertOpenStore));
  rt.register_api("crypt32.dll",  "CertCloseStore",                   reinterpret_cast<void*>(&crypt32_CertCloseStore));
  rt.register_api("crypt32.dll",  "CertAddEncodedCertificateToStore", reinterpret_cast<void*>(&crypt32_CertAddEncodedCertificateToStore));
  rt.register_api("crypt32.dll",  "CertFreeCertificateContext",       reinterpret_cast<void*>(&crypt32_CertFreeCertificateContext));
  rt.register_api("crypt32.dll",  "CertGetCertificateChain",          reinterpret_cast<void*>(&crypt32_CertGetCertificateChain));
  rt.register_api("crypt32.dll",  "CertFreeCertificateChain",         reinterpret_cast<void*>(&crypt32_CertFreeCertificateChain));
  rt.register_api("crypt32.dll",  "CertVerifyCertificateChainPolicy", reinterpret_cast<void*>(&crypt32_CertVerifyCertificateChainPolicy));

  // Ensure key system DLL names are recognized as synthetic OS DLLs for LoadLibrary probing
  rt.register_soft_stub("user32.dll",   "SetProcessDpiAwarenessContext", StubBehavior::ReturnOne);
  rt.register_soft_stub("user32.dll",   "SetProcessDPIAware",       StubBehavior::ReturnOne);
  rt.register_soft_stub("advapi32.dll", "EventRegister",            StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventUnregister",          StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventSetInformation",      StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventWriteTransfer",       StubBehavior::ReturnZero);
}

} // namespace urn::win32
