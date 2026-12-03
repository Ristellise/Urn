#include "win32/win32_types.hpp"
#include "audio/xaudio2_sdl.hpp"
#include "win32/steam_condenser.hpp"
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
  register_k32_extra(rt);
  register_misc_core_extra(rt);
  register_user32_extra(rt);
  register_oleaut_com(rt);
  register_net_extra(rt);
  register_winmm_sdl(rt);
  register_hid_wgl(rt);
  cpu::register_seh_apis(rt);
  register_k32_sys(rt);
}

static int32_t URN_MS_ABI ntdll_wine_dbg_header(int32_t, void*, const char*, const char*) {
  return -1; // Suppress Wine internal debug output cleanly
}

static const char* URN_MS_ABI ntdll_wine_dbg_strdup(const char*) {
  return "";
}

static int32_t URN_MS_ABI ntdll_NtQuerySystemTime(int64_t* sys_time) {
  if (!sys_time) return static_cast<int32_t>(0xC0000005u);
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  *sys_time = static_cast<int64_t>(ts.tv_sec) * 10000000LL +
              static_cast<int64_t>(ts.tv_nsec) / 100LL +
              116444736000000000LL;
  return 0; // STATUS_SUCCESS
}

static BOOL URN_MS_ABI k32_CreateDirectoryA_fwd(LPCSTR path, void* /*sa*/) {
  if (!path) {
    cpu::set_last_error(3);
    return 0;
  }
  std::error_code ec;
  auto host = Runtime::instance().vfs.to_host_path(path, /*for_write=*/true);
  if (std::filesystem::exists(host, ec)) {
    cpu::set_last_error(183); // ERROR_ALREADY_EXISTS
    return 0;
  }
  bool ok = std::filesystem::create_directory(host, ec);
  if (!ok) cpu::set_last_error(3);
  return ok ? 1 : 0;
}

static BOOL URN_MS_ABI imagehlp_MakeSureDirectoryPathExists(LPCSTR dir_path) {
  if (!dir_path || !dir_path[0]) return 0;
  std::string s(dir_path);
  // Per MSDN, if path does not end with '\', the last component is a filename, not a directory.
  if (auto pos = s.find_last_of("\\/"); pos != std::string::npos) {
    s.resize(pos);
  }
  if (s.empty()) return 1;
  std::error_code ec;
  auto host = Runtime::instance().vfs.to_host_path(s, /*for_write=*/true);
  std::filesystem::create_directories(host, ec);
  return ec ? 0 : 1;
}

static HANDLE URN_MS_ABI k32_LoadLibraryExA(LPCSTR name, HANDLE /*hFile*/, DWORD /*flags*/) {
  if (!name) return nullptr;
  auto* mod = Runtime::instance().load_module(name, true);
  return mod ? reinterpret_cast<HANDLE>(mod->base) : nullptr;
}

static BOOL URN_MS_ABI k32_SetEnvironmentVariableA(LPCSTR name, LPCSTR value) {
  if (!name) return 0;
  if (value) setenv(name, value, 1);
  else unsetenv(name);
  return 1;
}

struct RECT_M { int32_t left, top, right, bottom; };
struct WINDOWINFO_M {
  DWORD cbSize;
  RECT_M rcWindow;
  RECT_M rcClient;
  DWORD dwStyle;
  DWORD dwExStyle;
  DWORD dwWindowStatus;
  uint32_t cxWindowBorders;
  uint32_t cyWindowBorders;
  WORD atomWindowType;
  WORD wCreatorVersion;
};

static BOOL URN_MS_ABI user32_AdjustWindowRect(RECT_M* rc, DWORD /*style*/, BOOL /*bMenu*/) {
  return rc ? 1 : 0;
}

static BOOL URN_MS_ABI user32_GetWindowInfo(HANDLE hwnd, WINDOWINFO_M* pwi) {
  if (!pwi) return 0;
  std::memset(pwi, 0, sizeof(WINDOWINFO_M));
  pwi->cbSize = sizeof(WINDOWINFO_M);
  using RectFn = BOOL (URN_MS_ABI*)(HANDLE, RECT_M*);
  auto fn_wrect = reinterpret_cast<RectFn>(Runtime::instance().get_host_proc_address("user32.dll", "GetWindowRect"));
  auto fn_crect = reinterpret_cast<RectFn>(Runtime::instance().get_host_proc_address("user32.dll", "GetClientRect"));
  if (!fn_wrect || !fn_wrect(hwnd, &pwi->rcWindow)) {
    pwi->rcWindow = {0, 0, 1280, 720};
  }
  if (!fn_crect || !fn_crect(hwnd, &pwi->rcClient)) {
    pwi->rcClient = pwi->rcWindow;
  }
  pwi->dwStyle = 0x10CF0000u; // WS_VISIBLE | WS_OVERLAPPEDWINDOW
  pwi->dwWindowStatus = 1;    // WS_ACTIVECAPTION
  return 1;
}

static uint32_t URN_MS_ABI user32_SendInput(uint32_t cInputs, void* /*pInputs*/, int32_t /*cbSize*/) {
  return cInputs;
}

static BOOL URN_MS_ABI k32_VerifyConsoleIoHandle(HANDLE) { return 0; }
static BOOL URN_MS_ABI k32_LockFile(HANDLE, DWORD, DWORD, DWORD, DWORD) { return 1; }
static BOOL URN_MS_ABI k32_UnlockFile(HANDLE, DWORD, DWORD, DWORD, DWORD) { return 1; }
static BOOL URN_MS_ABI k32_SetConsoleMode(HANDLE, DWORD) { return 1; }
static BOOL URN_MS_ABI k32_Beep(DWORD, DWORD) { return 1; }
static BOOL URN_MS_ABI k32_GetNumberOfConsoleInputEvents(HANDLE, DWORD* out) {
  if (out) *out = 0;
  return 1;
}
static BOOL URN_MS_ABI k32_GetDiskFreeSpaceW(LPCWSTR, DWORD* spc, DWORD* bps, DWORD* free_c, DWORD* total_c) {
  if (spc) *spc = 8;
  if (bps) *bps = 512;
  if (free_c) *free_c = 10485760;
  if (total_c) *total_c = 20971520;
  return 1;
}
static int32_t URN_MS_ABI k32_CompareStringA(DWORD /*lcid*/, DWORD flags,
                                             const char* s1, int32_t cch1,
                                             const char* s2, int32_t cch2) {
  if (!s1 || !s2) return 0;
  size_t l1 = (cch1 < 0) ? std::strlen(s1) : static_cast<size_t>(cch1);
  size_t l2 = (cch2 < 0) ? std::strlen(s2) : static_cast<size_t>(cch2);
  bool nocase = (flags & 1u) != 0; // NORM_IGNORECASE
  size_t n = std::min(l1, l2);
  for (size_t i = 0; i < n; ++i) {
    unsigned char a = static_cast<unsigned char>(s1[i]);
    unsigned char b = static_cast<unsigned char>(s2[i]);
    if (nocase) {
      if (a >= 'A' && a <= 'Z') a += 32;
      if (b >= 'A' && b <= 'Z') b += 32;
    }
    if (a < b) return 1; // CSTR_LESS_THAN
    if (a > b) return 3; // CSTR_GREATER_THAN
  }
  if (l1 < l2) return 1;
  if (l1 > l2) return 3;
  return 2; // CSTR_EQUAL
}

struct IMAGE_DELAYLOAD_DESC {
  uint32_t AllAttributes;
  uint32_t DllNameRVA;
  uint32_t ModuleHandleRVA;
  uint32_t ImportAddressTableRVA;
  uint32_t ImportNameTableRVA;
  uint32_t BoundImportAddressTableRVA;
  uint32_t UnloadInformationTableRVA;
  uint32_t TimeDateStamp;
};

static void* URN_MS_ABI k32_ResolveDelayLoadedAPI(void* parent_base,
                                                  const IMAGE_DELAYLOAD_DESC* desc,
                                                  void* /*failure_dll_hook*/,
                                                  void* /*failure_sys_hook*/,
                                                  void** thunk_addr,
                                                  DWORD /*flags*/) {
  if (!parent_base || !desc || !thunk_addr) return nullptr;
  auto* base = static_cast<uint8_t*>(parent_base);
  const char* dll_name = reinterpret_cast<const char*>(base + desc->DllNameRVA);
  auto& rt = Runtime::instance();
  pe::LoadedModule* mod = rt.load_module(dll_name, true);
  if (!mod) {
    URN_WARN("loader", "ResolveDelayLoadedAPI: failed to load '%s'", dll_name ? dll_name : "");
    return nullptr;
  }
  if (desc->ModuleHandleRVA) {
    *reinterpret_cast<void**>(base + desc->ModuleHandleRVA) = mod->base;
  }
  auto iat_base = reinterpret_cast<uintptr_t>(base + desc->ImportAddressTableRVA);
  size_t idx = (reinterpret_cast<uintptr_t>(thunk_addr) - iat_base) / sizeof(uint64_t);
  uint64_t entry = reinterpret_cast<const uint64_t*>(base + desc->ImportNameTableRVA)[idx];
  bool by_ord = (entry & (1ULL << 63)) != 0;
  uint16_t ord = static_cast<uint16_t>(entry & 0xFFFFu);
  std::string fname = by_ord ? std::string() : std::string(reinterpret_cast<const char*>(base + entry + 2));
  void* fn = rt.get_proc_address(mod, fname, ord, by_ord, /*allow_stub=*/true);
  if (fn) *thunk_addr = fn;
  URN_INFO("loader", "ResolveDelayLoadedAPI('%s', '%s') -> %p", dll_name, fname.c_str(), fn);
  return fn;
}

struct MSGBOXPARAMSW_M {
  uint32_t cbSize;
  uint32_t pad0;
  HANDLE hwndOwner;
  HANDLE hInstance;
  LPCWSTR lpszText;
  LPCWSTR lpszCaption;
  DWORD dwStyle;
};

static int32_t URN_MS_ABI user32_MessageBoxIndirectW(const MSGBOXPARAMSW_M* p) {
  std::string cap = (p && p->lpszCaption) ? utf::utf16_to_utf8(std::u16string_view(p->lpszCaption)) : "";
  std::string txt = (p && p->lpszText) ? utf::utf16_to_utf8(std::u16string_view(p->lpszText)) : "";
  URN_WARN("msgbox", "[%s] %s", cap.c_str(), txt.c_str());
  return 1; // IDOK
}

// --- Minimal 64-bit IDirectInput8 / IDirectInputDevice8 COM shim ---
struct DI8Obj64 {
  void** vtable;
  std::atomic<uint32_t> refs{1};
};

static LONG URN_MS_ABI di8_QueryInterface(DI8Obj64* self, const void*, void** ppv) {
  if (ppv) *ppv = self;
  if (self) self->refs.fetch_add(1);
  return 0;
}
static uint32_t URN_MS_ABI di8_AddRef(DI8Obj64* self) {
  return self ? self->refs.fetch_add(1) + 1 : 1;
}
static uint32_t URN_MS_ABI di8_Release(DI8Obj64* self) {
  if (!self) return 0;
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) delete self;
  return r;
}
static LONG URN_MS_ABI di8_ReturnOk(DI8Obj64*) { return 0; }
static LONG URN_MS_ABI di8_DevGetDeviceState(DI8Obj64*, DWORD cbData, void* lpvData) {
  if (!lpvData || cbData == 0) return 0;
  std::memset(lpvData, 0, cbData);
  using GetKeyFn = int16_t (URN_MS_ABI*)(int32_t);
  auto fn = reinterpret_cast<GetKeyFn>(
      Runtime::instance().get_host_proc_address("user32.dll", "GetAsyncKeyState"));
  if (!fn) return 0;
  auto is_down = [&](int32_t vk) -> uint8_t {
    return (fn(vk) & 0x8000) ? 0x80u : 0x00u;
  };
  if (cbData == 256) {
    // DirectInput8 keyboard state (256-byte DIK_* scancode array)
    auto* k = static_cast<uint8_t*>(lpvData);
    k[0x01] = is_down(0x1B); // DIK_ESCAPE
    k[0x1C] = is_down(0x0D); // DIK_RETURN
    k[0x39] = is_down(0x20); // DIK_SPACE
    k[0x0F] = is_down(0x09); // DIK_TAB
    k[0x1D] = is_down(0x11); // DIK_LCONTROL
    k[0x2A] = is_down(0x10); // DIK_LSHIFT
    k[0xC8] = is_down(0x26); // DIK_UP
    k[0xD0] = is_down(0x28); // DIK_DOWN
    k[0xCB] = is_down(0x25); // DIK_LEFT
    k[0xCD] = is_down(0x27); // DIK_RIGHT
    k[0x2C] = is_down('Z');  // DIK_Z
    k[0x2D] = is_down('X');  // DIK_X
    k[0x2E] = is_down('C');  // DIK_C
    k[0x1E] = is_down('A');  // DIK_A
    k[0x1F] = is_down('S');  // DIK_S
    k[0x20] = is_down('D');  // DIK_D
    k[0x11] = is_down('W');  // DIK_W
  } else if (cbData == 16 || cbData == 20) {
    // DIMOUSESTATE / DIMOUSESTATE2: int32 lX, lY, lZ; uint8 rgbButtons[4 or 8]
    auto* b = static_cast<uint8_t*>(lpvData);
    b[12] = is_down(0x01); // LMB
    b[13] = is_down(0x02); // RMB
    b[14] = is_down(0x04); // MMB
  }
  return 0;
}
static LONG URN_MS_ABI di8_DevGetDeviceData(DI8Obj64*, DWORD, void*, DWORD* pdwInOut, DWORD) {
  if (pdwInOut) *pdwInOut = 0;
  return 0;
}
static void* g_di8_dev_vt[36];
static void* g_di8_vt[16];
static bool g_di8_vt_inited = false;

static LONG URN_MS_ABI di8_CreateDevice(DI8Obj64*, const void*, void** ppDev, void*) {
  if (!ppDev) return static_cast<LONG>(0x80070057u);
  auto* dev = new DI8Obj64{g_di8_dev_vt};
  *ppDev = dev;
  return 0;
}

static LONG URN_MS_ABI dinput8_DirectInput8Create(HANDLE /*hinst*/, DWORD dwVersion,
                                                  const void* /*riid*/, void** ppvOut, void* /*outer*/) {
  if (!g_di8_vt_inited) {
    g_di8_vt_inited = true;
    void* ok_thunk = ::urn::cpu::wrap_com64_slot(&di8_ReturnOk);
    for (auto& s : g_di8_vt) s = ok_thunk;
    g_di8_vt[0] = ::urn::cpu::wrap_com64_slot(&di8_QueryInterface);
    g_di8_vt[1] = ::urn::cpu::wrap_com64_slot(&di8_AddRef);
    g_di8_vt[2] = ::urn::cpu::wrap_com64_slot(&di8_Release);
    g_di8_vt[3] = ::urn::cpu::wrap_com64_slot(&di8_CreateDevice);
    for (auto& s : g_di8_dev_vt) s = ok_thunk;
    g_di8_dev_vt[0]  = g_di8_vt[0];
    g_di8_dev_vt[1]  = g_di8_vt[1];
    g_di8_dev_vt[2]  = g_di8_vt[2];
    g_di8_dev_vt[9]  = ::urn::cpu::wrap_com64_slot(&di8_DevGetDeviceState);
    g_di8_dev_vt[10] = ::urn::cpu::wrap_com64_slot(&di8_DevGetDeviceData);
  }
  if (!ppvOut) return static_cast<LONG>(0x80070057u);
  auto* obj = new DI8Obj64{g_di8_vt};
  *ppvOut = obj;
  URN_INFO("dinput8", "DirectInput8Create(ver=0x%x) -> %p", dwVersion, static_cast<void*>(obj));
  return 0; // DI_OK
}

void register_misc_apis(Runtime& rt) {
  register_shell_ole_apis(rt);
  register_advapi_ntdll_apis(rt);
  register_ntdll_fs_apis(rt);
  register_crypt32_apis(rt);
  register_iphlpapi_apis(rt);
  register_ws2_apis(rt);
  register_user32_apis(rt);
  register_user32_input_apis(rt);
  register_xinput_apis(rt);
  audio::register_xaudio2_apis(rt);
  register_steam_condenser(rt);
  gpu::register_dxvk_apis(rt);
  register_dxvk_d3d9_apis(rt);
  video::register_mf_apis(rt);
  rt.register_api("bcrypt.dll",   "BCryptGenRandom",      &bcrypt_GenRandom);
  rt.register_api("advapi32.dll", "CryptAcquireContextW", &adv_CryptAcquireContextW);
  rt.register_api("advapi32.dll", "CryptAcquireContextA", &adv_CryptAcquireContextA);
  rt.register_api("advapi32.dll", "CryptGenRandom",       &adv_CryptGenRandom);
  rt.register_api("advapi32.dll", "CryptReleaseContext",  &adv_CryptReleaseContext);
  rt.register_api("winmm.dll",  "timeGetTime",     &winmm_timeGetTime);
  rt.register_api("winmm.dll",    "timeBeginPeriod",      &winmm_timeBeginPeriod);
  rt.register_api("winmm.dll",    "timeEndPeriod",        &winmm_timeEndPeriod);
  rt.register_api("hid.dll",      "HidD_GetHidGuid",      &hid_GetHidGuid);
  rt.register_api("setupapi.dll", "SetupDiGetClassDevsW", &setupapi_GetClassDevsW);
  rt.register_api("setupapi.dll", "SetupDiGetClassDevsA", &setupapi_GetClassDevsW);
  rt.register_api("setupapi.dll", "SetupDiEnumDeviceInterfaces", &setupapi_EnumDeviceInterfaces);
  rt.register_api("setupapi.dll", "SetupDiDestroyDeviceInfoList",&setupapi_DestroyDeviceInfoList);

  rt.register_api("kernel32.dll", "OutputDebugStringA", &k32_OutputDebugStringA);
  rt.register_api("kernel32.dll", "OutputDebugStringW", &k32_OutputDebugStringW);
  // Register synthetic OS DLL markers so LoadLibraryW resolves WoW32-only DLLs cleanly
  rt.register_api("dinput8.dll",  "DirectInput8Create", &dinput8_DirectInput8Create);
  rt.register_api("dsound.dll",   "DirectSoundCreate",  &k32_OutputDebugStringA);
  rt.register_api("d2d1.dll",     "D2D1CreateFactory",  &k32_OutputDebugStringA);
  rt.register_api("gdiplus.dll",  "GdiplusStartup",     &k32_OutputDebugStringA);

  // Ensure key system DLL names are recognized as synthetic OS DLLs for LoadLibrary probing
  rt.register_soft_stub("user32.dll",   "SetProcessDpiAwarenessContext", StubBehavior::ReturnOne);
  rt.register_soft_stub("user32.dll",   "SetProcessDPIAware",       StubBehavior::ReturnOne);
  rt.register_soft_stub("advapi32.dll", "EventRegister",            StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventUnregister",          StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventSetInformation",      StubBehavior::ReturnZero);
  rt.register_soft_stub("advapi32.dll", "EventWriteTransfer",       StubBehavior::ReturnZero);
  // Wine-built PE redistributables (ucrtbase.dll, d3dcompiler_47.dll) call these debug helpers
  rt.register_soft_stub("ntdll.dll",    "__wine_dbg_get_channel_flags", StubBehavior::ReturnZero);
  rt.register_api("ntdll.dll",          "__wine_dbg_header",            &ntdll_wine_dbg_header);
  rt.register_soft_stub("ntdll.dll",    "__wine_dbg_output",            StubBehavior::ReturnZero);
  rt.register_api("ntdll.dll",          "__wine_dbg_strdup",            &ntdll_wine_dbg_strdup);
  rt.register_api("ntdll.dll",          "NtQuerySystemTime",            &ntdll_NtQuerySystemTime);
  rt.register_api("kernel32.dll",       "CreateDirectoryA",             &k32_CreateDirectoryA_fwd);
  rt.register_api("kernel32.dll",       "LoadLibraryExA",               &k32_LoadLibraryExA);
  rt.register_api("kernel32.dll",       "SetEnvironmentVariableA",      &k32_SetEnvironmentVariableA);
  rt.register_api("kernel32.dll",       "VerifyConsoleIoHandle",        &k32_VerifyConsoleIoHandle);
  rt.register_api("kernel32.dll",       "LockFile",                     &k32_LockFile);
  rt.register_api("kernel32.dll",       "UnlockFile",                   &k32_UnlockFile);
  rt.register_api("kernel32.dll",       "SetConsoleMode",               &k32_SetConsoleMode);
  rt.register_api("kernel32.dll",       "Beep",                         &k32_Beep);
  rt.register_api("kernel32.dll",       "GetNumberOfConsoleInputEvents",&k32_GetNumberOfConsoleInputEvents);
  rt.register_api("kernel32.dll",       "GetDiskFreeSpaceW",            &k32_GetDiskFreeSpaceW);
  rt.register_api("kernel32.dll",       "CompareStringA",               &k32_CompareStringA);
  rt.register_api("kernel32.dll",       "ResolveDelayLoadedAPI",        &k32_ResolveDelayLoadedAPI);
  rt.register_api("ntdll.dll",          "LdrResolveDelayLoadedAPI",     &k32_ResolveDelayLoadedAPI);
  rt.register_soft_stub("kernel32.dll", "PeekConsoleInputA",            StubBehavior::ReturnZero);
  rt.register_soft_stub("kernel32.dll", "ReadConsoleA",                 StubBehavior::ReturnZero);
  rt.register_soft_stub("kernel32.dll", "ReadConsoleInputA",            StubBehavior::ReturnZero);
  rt.register_soft_stub("kernel32.dll", "ReadConsoleInputW",            StubBehavior::ReturnZero);
  rt.register_api("imagehlp.dll",       "MakeSureDirectoryPathExists",  &imagehlp_MakeSureDirectoryPathExists);
  rt.register_api("user32.dll",         "AdjustWindowRect",             &user32_AdjustWindowRect);
  rt.register_api("user32.dll",         "GetWindowInfo",                &user32_GetWindowInfo);
  rt.register_api("user32.dll",         "SendInput",                    &user32_SendInput);
  rt.register_api("user32.dll",         "MessageBoxIndirectW",          &user32_MessageBoxIndirectW);
  rt.register_soft_stub("ntdll.dll",    "_vsnprintf",                   StubBehavior::ReturnZero);
}

} // namespace urn::win32
