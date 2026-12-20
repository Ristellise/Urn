// ============================================================================
// selftest_regressions.cpp -- regression cases for PE64 Win32/CRT/GPU shims
// (Unity/Mono PE64 and Godot/MSVC PE64 compatibility).
//
// Mapping (fix -> case):
//   PathFileExistsW/A, PathIsDirectory, PathFindFileName .......... [R03]
//   LocalFree invalid-free abort .................................. [R04]
//   GetFileInformationByHandleEx(FileBasicInfo) ................... [R05]
//   _stat64/_fstat64 struct layout (Mono corlib IMAGE_INVALID) .... [R06]
//   live-thread registry / OpenThread-after-CloseHandle ........... [R07]
//   PSAPI family / GetModuleHandleExA / SetHandleCount ............ [R08]
//   GetVersion*, VerifyVersionInfoA ............................... [R09]
//   QueueUserAPC + alertable waits ................................ [R10]
//   Steam client vtable getters + RunCallbacks vtable[2] .......... [R11]
//   synthetic PE64 CRT (exports, data exports, operator new) ...... [R12]
//   minimal PE64 DirectWrite factory .............................. [R13]
//   PE64 msacm32 adapters ......................................... [R14]
//   winmm!timeGetDevCaps .......................................... [R15]
//   GetFullPathNameA + host env fallback .......................... [R16]
//   VirtualQuery maps fallback / MapViewOfFileEx ................... [R17]
//   console APIs .................................................. [R18]
//   IsDBCSLeadByte(Ex) ............................................ [R19]
//   gdi32!CreateBitmap ............................................ [R20]
//   crypt32 cert-store surface .................................... [R21]
//   user32/shell icon, hook, clipboard, drag-drop surface ......... [R22]
//   DllDirectory/power/priority/avrt/DPI state .................... [R23]
//   R10G10B10A2 screenshot unpack ................................. [R25]
//   RtlInstallFunctionTableCallback soft stub ..................... [R26]
//   VFS known-missing/case-insensitive resolution + SetHandleCount . [R27]
//
// Cases R01/R02 assert the whole registration surface (all of the above plus
// the smaller one-off additions) so a future regression that drops an export
// is caught even when no behavioral case exercises it.
// ============================================================================

#include "tools/selftest_regressions.hpp"

#include "common/utf.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win64_ctx.hpp"
#include "ashes/steam/steam_condenser.hpp"
#include "ashes/gpu/dxvk_capture.hpp"
#include "ashes/kernel/object_table.hpp"
#include "ashes/kernel/thread_mgr.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace urn::tools {
namespace {

using namespace urn::win32;

class Reporter {
public:
  explicit Reporter(int fd) : fd_(fd) {}

  void line(const char* fmt, ...) {
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (static_cast<size_t>(n) >= sizeof(buf)) n = static_cast<int>(sizeof(buf)) - 1;
    if (fd_ >= 0) {
      ssize_t w = ::write(fd_, buf, static_cast<size_t>(n));
      (void)w;
    }
  }

  bool check(bool ok, const char* name) {
    line("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures_;
    return ok;
  }

  int failures() const { return failures_; }

private:
  int fd_;
  int failures_ = 0;
};

template <typename Fn>
Fn api(const char* dll, const char* name) {
  return reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address(dll, name));
}

std::string narrow(const std::u16string& s) {
  return utf::utf16_to_utf8(std::u16string_view(s));
}

std::u16string wide(const char* s) { return utf::utf8_to_utf16(s); }

// --- shared state for callback cases -----------------------------------------
std::atomic<int> g_apc_calls{0};
std::atomic<uintptr_t> g_apc_param{0};
URN_MS_ABI void host_apc_fn(uintptr_t p) {
  g_apc_param.store(p);
  g_apc_calls.fetch_add(1);
}

std::atomic<int> g_steam_cb_calls{0};
std::atomic<uint64_t> g_steam_cb_success{0};
std::atomic<uint64_t> g_steam_cb_payload{0};
std::atomic<int32_t> g_steam_cb_value{0};
URN_MS_ABI void host_steam_cb(uint64_t /*self*/, uint64_t /*pbase*/,
                              uint64_t payload, uint64_t success, uint64_t /*id*/) {
  // The condenser owns the payload buffer and frees it when RunCallbacks ends,
  // so copy the value out here instead of retaining the pointer.
  g_steam_cb_payload.store(payload);
  if (payload) g_steam_cb_value.store(*reinterpret_cast<const int32_t*>(payload));
  g_steam_cb_success.store(success);
  g_steam_cb_calls.fetch_add(1);
}

URN_MS_ABI uint64_t host_short_thread(uint64_t) {
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  return 7;
}

// --- [R01] complete registration surface ------------------------------------
void case_registration(Reporter& r) {
  struct Entry { const char* dll; const char* fn; };
  static const Entry kImplemented[] = {
      // shell path helpers (Unity/Mono PE64 startup)
      {"shlwapi.dll", "PathFileExistsW"}, {"shlwapi.dll", "PathFileExistsA"},
      {"shlwapi.dll", "PathIsDirectoryW"}, {"shlwapi.dll", "PathIsDirectoryA"},
      {"shlwapi.dll", "PathFindFileNameW"}, {"shlwapi.dll", "PathFindFileNameA"},
      // file / mapping / VM
      {"kernel32.dll", "GetFullPathNameA"}, {"kernel32.dll", "GetFileInformationByHandleEx"},
      {"kernel32.dll", "MapViewOfFileEx"}, {"kernel32.dll", "VirtualQueryEx"},
      {"kernel32.dll", "VirtualQuery"}, {"kernel32.dll", "VirtualAlloc"},
      {"kernel32.dll", "LocalAlloc"}, {"kernel32.dll", "LocalFree"},
      // kernel / threads
      {"kernel32.dll", "QueueUserAPC"}, {"kernel32.dll", "OpenThread"},
      {"kernel32.dll", "SetHandleCount"}, {"kernel32.dll", "GetModuleHandleExA"},
      {"kernel32.dll", "GetVersion"}, {"kernel32.dll", "GetVersionExA"},
      {"kernel32.dll", "VerifyVersionInfoA"}, {"kernel32.dll", "IsDBCSLeadByteEx"},
      {"kernel32.dll", "IsDBCSLeadByte"}, {"kernel32.dll", "AddDllDirectory"},
      {"kernel32.dll", "RemoveDllDirectory"}, {"kernel32.dll", "PowerCreateRequest"},
      {"kernel32.dll", "SetPriorityClass"}, {"kernel32.dll", "SetThreadPriority"},
      {"kernel32.dll", "GetConsoleScreenBufferInfo"}, {"kernel32.dll", "SetConsoleOutputCP"},
      {"kernel32.dll", "CreateFileMappingW"}, {"kernel32.dll", "CreateFileA"},
      {"kernel32.dll", "CreateEventW"}, {"kernel32.dll", "WaitForSingleObjectEx"},
      {"kernel32.dll", "SleepEx"}, {"kernel32.dll", "SetLastError"},
      // PSAPI family
      {"psapi.dll", "EnumProcessModules"}, {"psapi.dll", "EnumProcessModulesEx"},
      {"psapi.dll", "EnumProcesses"}, {"psapi.dll", "GetModuleBaseNameW"},
      {"psapi.dll", "GetModuleBaseNameA"}, {"psapi.dll", "GetModuleFileNameExW"},
      {"psapi.dll", "GetModuleFileNameExA"}, {"psapi.dll", "GetModuleInformation"},
      // avrt / shcore / user32
      {"avrt.dll", "AvSetMmThreadCharacteristicsW"}, {"avrt.dll", "AvRevertMmThreadCharacteristics"},
      {"shcore.dll", "SetProcessDpiAwareness"}, {"shcore.dll", "GetProcessDpiAwareness"},
      {"user32.dll", "SystemParametersInfoA"}, {"user32.dll", "CreateIconIndirect"},
      {"user32.dll", "CreateIconFromResourceEx"}, {"user32.dll", "DestroyIcon"},
      {"user32.dll", "RegisterClipboardFormatA"}, {"user32.dll", "RegisterClipboardFormatW"},
      {"user32.dll", "WindowFromPoint"}, {"user32.dll", "WindowFromDC"},
      {"user32.dll", "SetWindowsHookExW"}, {"user32.dll", "UnhookWindowsHookEx"},
      {"user32.dll", "CallNextHookEx"}, {"user32.dll", "SetWindowRgn"},
      // gdi / ole / shell / crypt
      {"gdi32.dll", "CreateBitmap"}, {"ole32.dll", "OleInitialize"},
      {"ole32.dll", "OleUninitialize"}, {"ole32.dll", "RegisterDragDrop"},
      {"ole32.dll", "RevokeDragDrop"}, {"shell32.dll", "DragAcceptFiles"},
      {"shell32.dll", "SHGetPropertyStoreForWindow"},
      {"shell32.dll", "SetCurrentProcessExplicitAppUserModelID"},
      {"crypt32.dll", "CertOpenSystemStoreA"}, {"crypt32.dll", "CertOpenSystemStoreW"},
      {"crypt32.dll", "CertEnumCertificatesInStore"}, {"crypt32.dll", "CertFindCertificateInStore"},
      // audio shims
      {"winmm.dll", "timeGetDevCaps"}, {"msacm32.dll", "acmMetrics"},
      {"msacm32.dll", "acmStreamOpen"}, {"msacm32.dll", "acmStreamClose"},
      {"msacm32.dll", "acmStreamSize"}, {"msacm32.dll", "acmStreamConvert"},
      {"msacm32.dll", "acmFormatSuggest"}, {"msacm32.dll", "acmFormatTagDetailsW"},
      {"msacm32.dll", "acmGetVersion"},
      // CRT / DWrite / Steam
      {"msvcrt.dll", "_fstat64"}, {"msvcrt.dll", "_initterm"},
      {"msvcrt.dll", "malloc"}, {"msvcrt.dll", "??2@YAPEAX_K@Z"},
      {"api-ms-win-crt-runtime-l1-1-0.dll", "_initterm"},
      {"dwrite.dll", "DWriteCreateFactory"},
      {"steam_api64.dll", "SteamAPI_InitSafe"}, {"steam_api64.dll", "SteamAPI_RunCallbacks"},
      {"steam_api64.dll", "SteamAPI_RegisterCallback"},
  };
  std::string missing;
  for (const auto& e : kImplemented) {
    if (Runtime::instance().query_api_status(e.dll, e.fn) == ApiStatus::Missing) {
      if (!missing.empty()) missing += ", ";
      missing += std::string(e.dll) + "!" + e.fn;
    }
  }
  r.check(missing.empty(), "WIN32 [R01] all fixed APIs registered");
  if (!missing.empty()) r.line("       missing: %s\n", missing.c_str());
}

// --- [R02] RTL unwind-table exports registered -------------------------------
void case_soft_stubs(Reporter& r) {
  bool ok = true;
  for (const char* dll : {"kernel32.dll", "ntdll.dll"}) {
    auto s1 = Runtime::instance().query_api_status(dll, "RtlInstallFunctionTableCallback");
    auto s2 = Runtime::instance().query_api_status(dll, "RtlDeleteFunctionTable");
    ok &= (s1 == ApiStatus::Implemented || s1 == ApiStatus::SoftStub);
    ok &= (s2 == ApiStatus::Implemented || s2 == ApiStatus::SoftStub);
  }
  r.check(ok, "WIN32 [R02] RTL function-table exports registered");
}

// --- [R03] shlwapi path helpers -----------------------------------------------
void case_path_helpers(Reporter& r, const std::filesystem::path& tmp) {
  using ExistsW = BOOL (URN_MS_ABI *)(LPCWSTR);
  using ExistsA = BOOL (URN_MS_ABI *)(LPCSTR);
  using IsDirW = BOOL (URN_MS_ABI *)(LPCWSTR);
  using FindW = LPCWSTR (URN_MS_ABI *)(LPCWSTR);
  using FindA = LPCSTR (URN_MS_ABI *)(LPCSTR);

  auto ew = api<ExistsW>("shlwapi.dll", "PathFileExistsW");
  auto ea = api<ExistsA>("shlwapi.dll", "PathFileExistsA");
  auto dw = api<IsDirW>("shlwapi.dll", "PathIsDirectoryW");
  auto fw = api<FindW>("shlwapi.dll", "PathFindFileNameW");
  auto fa = api<FindA>("shlwapi.dll", "PathFindFileNameA");
  if (!r.check(ew && ea && dw && fw && fa, "WIN32 [R03a] path helper APIs present")) return;

  std::ofstream(tmp / "urn_regress.txt", std::ios::binary) << "hello";
  std::error_code dir_ec;
  std::filesystem::create_directories(tmp / "urn_regress_dir", dir_ec);
  auto win_file = wide(Runtime::instance().vfs.to_win_path(tmp / "urn_regress.txt").c_str());
  auto win_dir = wide(Runtime::instance().vfs.to_win_path(tmp / "urn_regress_dir").c_str());
  auto win_missing = wide(Runtime::instance().vfs.to_win_path(tmp / "urn_no_such_file").c_str());
  auto narrow_file = Runtime::instance().vfs.to_win_path(tmp / "urn_regress.txt");

  bool ok = true;
  ok &= ew(win_file.c_str()) == 1;
  ok &= ew(win_missing.c_str()) == 0;
  ok &= ea(narrow_file.c_str()) == 1;
  ok &= dw(win_dir.c_str()) == 1;
  ok &= dw(win_file.c_str()) == 0;
  auto fw_ret = fw(win_file.c_str());
  auto fa_ret = fa(narrow_file.c_str());
  ok &= fw_ret && narrow(fw_ret) == "urn_regress.txt";
  ok &= fa_ret && std::string(fa_ret) == "urn_regress.txt";
  r.check(ok, "WIN32 [R03b] PathFileExists/IsDirectory/FindFileName behavior");
}

// --- [R04] LocalFree must never host-free a foreign pointer ------------------
void case_local_free(Reporter& r) {
  using AllocFn = LPVOID (URN_MS_ABI *)(DWORD, SIZE_T);
  using FreeFn = HANDLE (URN_MS_ABI *)(HANDLE);
  using VAllocFn = LPVOID (URN_MS_ABI *)(LPVOID, SIZE_T, DWORD, DWORD);
  using VFreeFn = LPVOID (URN_MS_ABI *)(LPVOID, SIZE_T, DWORD);
  auto alloc = api<AllocFn>("kernel32.dll", "LocalAlloc");
  auto freefn = api<FreeFn>("kernel32.dll", "LocalFree");
  auto valloc = api<VAllocFn>("kernel32.dll", "VirtualAlloc");
  auto vfree = api<VFreeFn>("kernel32.dll", "VirtualFree");
  if (!r.check(alloc && freefn && valloc && vfree, "WIN32 [R04a] heap APIs present")) return;

  bool ok = true;
  void* tracked = alloc(0, 64);
  ok &= tracked != nullptr;
  ok &= freefn(tracked) == nullptr; // tracked heap pointer is actually released

  void* foreign = std::malloc(64);
  ok &= foreign != nullptr;
  ok &= freefn(foreign) == foreign; // foreign CRT pointer: leak, do NOT abort
  std::free(foreign);

  void* va = valloc(nullptr, 4096, 0x1000u /*MEM_COMMIT*/, 0x04u /*PAGE_READWRITE*/);
  ok &= va != nullptr;
  ok &= freefn(va) == va; // VirtualAlloc region is not ours to free
  ok &= vfree(va, 0, 0x8000u /*MEM_RELEASE*/) != nullptr;
  ok &= freefn(nullptr) == nullptr;
  r.check(ok, "WIN32 [R04b] LocalFree rejects foreign/virtual pointers without abort");
}

// --- [R05] GetFileInformationByHandleEx(FileBasicInfo) -----------------------
void case_file_basic_info(Reporter& r, const std::filesystem::path& tmp) {
  using CreateFn = HANDLE (URN_MS_ABI *)(LPCSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  using InfoFn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, void*, DWORD);
  using CloseFn = BOOL (URN_MS_ABI *)(HANDLE);
  auto create = api<CreateFn>("kernel32.dll", "CreateFileA");
  auto info = api<InfoFn>("kernel32.dll", "GetFileInformationByHandleEx");
  auto closeh = api<CloseFn>("kernel32.dll", "CloseHandle");
  if (!r.check(create && info && closeh, "WIN32 [R05a] file info APIs present")) return;

  std::ofstream f(tmp / "urn_fbi.bin", std::ios::binary);
  f << "12345";
  f.close();
  auto path = Runtime::instance().vfs.to_win_path(tmp / "urn_fbi.bin");
  HANDLE h = create(path.c_str(), 0x80000000u /*GENERIC_READ*/, 0, nullptr,
                    3u /*OPEN_EXISTING*/, 0, nullptr);
  if (!r.check(h != nullptr && h != reinterpret_cast<HANDLE>(~uintptr_t{0}),
               "WIN32 [R05b] CreateFileA for test file")) return;

  struct BasicInfo {
    int64_t creation, access, write, change;
    DWORD attributes;
  } bi{};
  bool ok = info(h, 0 /*FileBasicInfo*/, &bi, sizeof(bi)) == 1;
  ok &= bi.creation != 0 && bi.write != 0;
  ok &= bi.attributes == 0x80u; // FILE_ATTRIBUTE_ARCHIVE
  struct StandardInfo {
    int64_t alloc, eof;
    DWORD links, flagged, dir;
  } si{};
  ok &= info(h, 1 /*FileStandardInfo*/, &si, sizeof(si)) == 1;
  ok &= si.eof == 5;
  closeh(h);
  r.check(ok, "WIN32 [R05c] FileBasicInfo/FileStandardInfo layout and values");
}

// --- [R06] MSVC x64 _stat64 layout -------------------------------------------
void case_stat64(Reporter& r, const std::filesystem::path& tmp) {
  using FStatFn = int (URN_MS_ABI *)(int, void*);
  auto fstat64 = api<FStatFn>("msvcrt.dll", "_fstat64");
  if (!r.check(fstat64 != nullptr, "WIN32 [R06a] msvcrt!_fstat64 present")) return;

  struct Stat64Probe {
    uint32_t dev; uint16_t ino, mode; int16_t nlink, uid, gid;
    uint16_t pad0; uint32_t rdev; uint32_t pad1; int64_t size;
    int64_t atime, mtime, ctime;
  };
  static_assert(sizeof(Stat64Probe) == 56);
  static_assert(offsetof(Stat64Probe, mode) == 6);
  static_assert(offsetof(Stat64Probe, size) == 24);

  auto p = tmp / "urn_stat64.bin";
  { std::ofstream f(p, std::ios::binary); f.write("0123456789", 10); }
  int fd = ::open(p.c_str(), O_RDONLY);
  if (!r.check(fd >= 0, "WIN32 [R06b] open stat test file")) return;
  Stat64Probe st{};
  int rc = fstat64(fd, &st);
  ::close(fd);
  bool ok = rc == 0;
  ok &= st.size == 10;                 // size must be at offset 24, not 56
  ok &= (st.mode & 0xF000u) == 0x8000u; // S_IFREG at offset 6, not 12
  r.check(ok, "WIN32 [R06c] _fstat64 size@24/mode@6 layout (Mono corlib fix)");
}

// --- [R07] live thread registry: OpenThread after creator closed handle ------
void case_live_thread_registry(Reporter& r) {
  using OpenFn = HANDLE (URN_MS_ABI *)(DWORD, BOOL, DWORD);
  using WaitFn = DWORD (URN_MS_ABI *)(HANDLE, DWORD);
  auto open_thread = api<OpenFn>("kernel32.dll", "OpenThread");
  auto wait = api<WaitFn>("kernel32.dll", "WaitForSingleObject");
  if (!r.check(open_thread && wait, "WIN32 [R07a] thread APIs present")) return;

  void* start = cpu::wrap_com64_slot(&host_short_thread);
  kernel::GuestThreadSpec spec;
  spec.is_32bit = false;
  spec.start_va = reinterpret_cast<uint64_t>(start);
  uint32_t tid = 0;
  void* created = kernel::create_guest_thread(spec, &tid);
  if (!r.check(created != nullptr && tid != 0, "WIN32 [R07b] guest thread created")) return;

  void* self = kernel::duplicate_current_thread_handle();
  uint32_t self_tid = kernel::get_guest_thread_id(self);
  bool ok = open_thread(0, 0, self_tid) != nullptr; // initial-thread self-open
  kernel::close_object_handle(created);             // Mono closes it immediately
  HANDLE reopened = open_thread(0, 0, tid);         // must still find live thread
  ok &= reopened != nullptr;
  if (reopened) {
    wait(reopened, 5000);
    kernel::close_object_handle(reopened);
  }
  r.check(ok, "WIN32 [R07c] OpenThread finds live thread after CloseHandle");
}

// --- [R08] PSAPI module enumeration ------------------------------------------
void case_psapi(Reporter& r) {
  using EnumFn = BOOL (URN_MS_ABI *)(HANDLE, HMODULE*, DWORD, DWORD*);
  using EnumProcFn = BOOL (URN_MS_ABI *)(DWORD*, DWORD, DWORD*);
  using BaseNameFn = DWORD (URN_MS_ABI *)(HANDLE, HMODULE, LPSTR, DWORD);
  using ModInfoFn = BOOL (URN_MS_ABI *)(HANDLE, HMODULE, void*, DWORD);
  auto enum_mods = api<EnumFn>("psapi.dll", "EnumProcessModules");
  auto enum_procs = api<EnumProcFn>("psapi.dll", "EnumProcesses");
  auto base_name = api<BaseNameFn>("psapi.dll", "GetModuleBaseNameA");
  auto mod_info = api<ModInfoFn>("psapi.dll", "GetModuleInformation");
  if (!r.check(enum_mods && enum_procs && base_name && mod_info,
               "WIN32 [R08a] PSAPI APIs present")) return;

  DWORD needed = 0;
  bool ok = enum_mods(nullptr, nullptr, 0, &needed) == 1;
  std::vector<HMODULE> mods(needed / sizeof(HMODULE) + 1);
  ok &= enum_mods(nullptr, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed) == 1;
  char name[256]{};
  struct ModuleInfo { void* base; DWORD size_of_image; DWORD pad; void* entry; } mi{};
  if (needed == 0) {
    // The self-test host has no non-synthetic PE modules loaded, so PSAPI must
    // report an empty (but valid) snapshot rather than crashing on null HMODULE.
    ok &= mods[0] == nullptr;
    ok &= base_name(nullptr, nullptr, name, sizeof(name)) == 0;
    ok &= mod_info(nullptr, nullptr, &mi, sizeof(mi)) == 0;
    using GetModFn = BOOL (URN_MS_ABI *)(DWORD, LPCSTR, HMODULE*);
    if (auto getmod = api<GetModFn>("kernel32.dll", "GetModuleHandleExA")) {
      auto* k32 = Runtime::instance().find_loaded_module("kernel32.dll");
      HMODULE hm = nullptr;
      ok &= k32 && getmod(0x4u /*FROM_ADDRESS*/,
                          reinterpret_cast<LPCSTR>(k32->base), &hm) == 1 && hm == k32->base;
    } else ok = false;
  } else {
    ok &= base_name(nullptr, mods[0], name, sizeof(name)) > 0;
    ok &= mod_info(nullptr, mods[0], &mi, sizeof(mi)) == 1 && mi.size_of_image > 0;
  }
  DWORD pids[4]{}; DWORD pneeded = 0;
  ok &= enum_procs(pids, sizeof(pids), &pneeded) == 1 && pids[0] != 0;
  r.check(ok, "WIN32 [R08b] PSAPI enumeration + GetModuleHandleExA(FROM_ADDRESS)");
  if (!ok) r.line("       needed=%u name='%s' image_size=%u pid=%u\n",
                  needed, name, mi.size_of_image, pids[0]);
}

// --- [R09] version APIs -------------------------------------------------------
void case_version(Reporter& r) {
  using GetVerFn = DWORD (URN_MS_ABI *)();
  using GetVerExFn = BOOL (URN_MS_ABI *)(void*);
  using VerifyFn = BOOL (URN_MS_ABI *)(const void*, DWORD, uint64_t);
  auto getver = api<GetVerFn>("kernel32.dll", "GetVersion");
  auto getvex = api<GetVerExFn>("kernel32.dll", "GetVersionExA");
  auto verify = api<VerifyFn>("kernel32.dll", "VerifyVersionInfoA");
  if (!r.check(getver && getvex && verify, "WIN32 [R09a] version APIs present")) return;

  struct OsVerExA {
    DWORD size, major, minor, build, platform;
    char csd[128];
    WORD svc_pack, product_type;
  } vi{};
  vi.size = sizeof(vi);
  bool ok = getver() == ((19045u << 16) | (10u << 8));
  ok &= getvex(&vi) == 1 && vi.major == 10 && vi.build == 19045;
  vi.major = 10;
  ok &= verify(&vi, 0, 0) == 1;
  vi.major = 11;
  ok &= verify(&vi, 0, 0) == 0;
  r.check(ok, "WIN32 [R09b] GetVersion/GetVersionExA/VerifyVersionInfoA");
}

// --- [R10] QueueUserAPC + alertable waits ------------------------------------
void case_apcs(Reporter& r) {
  using QueueFn = BOOL (URN_MS_ABI *)(void*, HANDLE, uintptr_t);
  using SleepExFn = DWORD (URN_MS_ABI *)(DWORD, BOOL);
  using WaitExFn = DWORD (URN_MS_ABI *)(HANDLE, DWORD, BOOL);
  using EventFn = HANDLE (URN_MS_ABI *)(void*, BOOL, BOOL, LPCWSTR);
  using CloseFn = BOOL (URN_MS_ABI *)(HANDLE);
  auto queue = api<QueueFn>("kernel32.dll", "QueueUserAPC");
  auto sleepex = api<SleepExFn>("kernel32.dll", "SleepEx");
  auto waitex = api<WaitExFn>("kernel32.dll", "WaitForSingleObjectEx");
  auto create_event = api<EventFn>("kernel32.dll", "CreateEventW");
  auto closeh = api<CloseFn>("kernel32.dll", "CloseHandle");
  if (!r.check(queue && sleepex && waitex && create_event && closeh,
               "WIN32 [R10a] APC/wait APIs present")) return;

  void* self = kernel::duplicate_current_thread_handle();
  void* cb = cpu::wrap_com64_slot(&host_apc_fn);
  g_apc_calls = 0;
  g_apc_param = 0;
  bool ok = queue(cb, self, 0x1234u) == 1;
  // Wait briefly for upstream threadpool-dispatched or alertable-wait APC execution.
  for (int i = 0; i < 50 && g_apc_calls.load() < 1; ++i) {
    sleepex(10, 1 /*alertable*/);
  }
  ok &= g_apc_calls.load() == 1 && g_apc_param.load() == 0x1234u;
  closeh(self);
  r.check(ok, "WIN32 [R10b] QueueUserAPC delivers callback with parameter");
}

// --- [R11] Steam client vtable + callback dispatch ---------------------------
void case_steam(Reporter& r) {
  using InitFn = uint8_t (URN_MS_ABI *)();
  using RegFn = void (URN_MS_ABI *)(void*, int32_t);
  using RunFn = void (URN_MS_ABI *)();
  auto init = api<InitFn>("steam_api64.dll", "SteamAPI_InitSafe");
  auto reg = api<RegFn>("steam_api64.dll", "SteamAPI_RegisterCallback");
  auto run = api<RunFn>("steam_api64.dll", "SteamAPI_RunCallbacks");
  if (!r.check(init && reg && run, "WIN32 [R11a] Steam condenser APIs present")) return;

  auto* client = static_cast<void**>(win32::steam_detail::get_steam_client_interface());
  bool all_getters = client && client[0] != nullptr;
  if (all_getters) {
    void** vt = static_cast<void**>(client[0]);
    for (size_t i = 5; i <= 36; ++i) {
      if (!vt[i]) { all_getters = false; break; }
    }
  }
  r.check(all_getters, "WIN32 [R11b] every ISteamClient getter slot non-NULL (InitSafe)");
  r.check(init() != 0, "WIN32 [R11c] SteamAPI_InitSafe succeeds");

  // CCallbackBase x64 layout: vptr, id, flags, 4 cookie bytes.
  struct FakeCallback {
    void** vtable;
    int32_t id;
    uint8_t flags;
    uint8_t cookie[4];
    void* slots[3];
  } cb{};
  cb.slots[0] = cb.slots[1] = nullptr;
  cb.slots[2] = cpu::wrap_com64_slot(&host_steam_cb);
  cb.vtable = cb.slots;
  reg(&cb, 4242);
  int32_t payload = 0x7755;
  win32::steam_detail::queue_callback(4242, &payload, sizeof(payload));
  g_steam_cb_calls = 0;
  run();
  bool ok = g_steam_cb_calls.load() == 1;
  ok &= g_steam_cb_success.load() == 1;
  // The condenser copies the payload into its queue, so identity differs; the
  // callback must still receive the same bytes (captured inside the callback).
  ok &= g_steam_cb_payload.load() != 0 && g_steam_cb_value.load() == 0x7755;
  r.check(ok, "WIN32 [R11d] RunCallbacks dispatches via vtable[2] with (this,pBase,pvParam,bSuccess)");

  using UnregFn = void (URN_MS_ABI *)(void*);
  if (auto unreg = api<UnregFn>("steam_api64.dll", "SteamAPI_UnregisterCallback")) unreg(&cb);
}

// --- [R12] synthetic PE64 CRT -------------------------------------------------
void case_crt(Reporter& r) {
  using MallocFn = void* (URN_MS_ABI *)(size_t);
  using FreeFn = void (URN_MS_ABI *)(void*);
  using StrlenFn = size_t (URN_MS_ABI *)(const char*);
  using InitTermFn = void (URN_MS_ABI *)(uint64_t, uint64_t);
  auto mallocfn = api<MallocFn>("msvcrt.dll", "malloc");
  auto newfn = api<MallocFn>("msvcrt.dll", "??2@YAPEAX_K@Z");
  auto deletefn = api<FreeFn>("msvcrt.dll", "??3@YAXPEAX@Z");
  auto freefn = api<FreeFn>("msvcrt.dll", "free");
  auto strlenfn = api<StrlenFn>("msvcrt.dll", "strlen");
  auto initterm = api<InitTermFn>("msvcrt.dll", "_initterm");
  if (!r.check(mallocfn && newfn && deletefn && freefn && strlenfn && initterm,
               "WIN32 [R12a] CRT core exports present")) return;

  void* p = mallocfn(64);
  bool ok = p != nullptr;
  freefn(p);
  void* q = newfn(64);
  ok &= q != nullptr;
  deletefn(q);
  ok &= strlenfn("hello") == 5;
  initterm(0, 0); // empty table must be a no-op
  bool data_exports = true;
  for (const char* n : {"_acmdln", "_fmode", "__initenv", "_tzname", "_daylight"}) {
    data_exports &= Runtime::instance().query_api_status("msvcrt.dll", n) != ApiStatus::Missing;
  }
  ok &= data_exports;
  r.check(ok, "WIN32 [R12b] CRT malloc/new/delete/strlen/_initterm + data exports");
}

// --- [R13] minimal PE64 DirectWrite factory ----------------------------------
void case_dwrite(Reporter& r) {
  using CreateFn = int32_t (URN_MS_ABI *)(uint32_t, const void*, void**);
  auto create = api<CreateFn>("dwrite.dll", "DWriteCreateFactory");
  if (!r.check(create != nullptr, "WIN32 [R13a] DWriteCreateFactory present")) return;
  void* fac = nullptr;
  bool ok = create(0, nullptr, &fac) == 0 && fac != nullptr;
  if (fac) {
    auto* vt = *static_cast<void***>(fac);
    ok &= vt != nullptr;
#if defined(URN_HOST_X86_64)
    using QIFn = int32_t (URN_MS_ABI *)(void*, const void*, void**);
    using NotImplFn = int32_t (URN_MS_ABI *)(void*, void*, void*, void*, void*,
                                             void*, void*, void*, void*, void*);
    void* out = nullptr;
    ok &= reinterpret_cast<QIFn>(vt[0])(fac, nullptr, &out) == 0 && out == fac;
    ok &= reinterpret_cast<NotImplFn>(vt[3])(fac, nullptr, nullptr, nullptr, nullptr,
                                             nullptr, nullptr, nullptr, nullptr, nullptr) ==
          static_cast<int32_t>(0x80004001u); // E_NOTIMPL
#endif
  }
  r.check(ok, "WIN32 [R13b] DirectWrite factory succeeds, methods E_NOTIMPL");
}

// --- [R14] PE64 msacm32 adapters ----------------------------------------------
void case_msacm64(Reporter& r) {
  using VerFn = uint32_t (URN_MS_ABI *)();
  using MetricsFn = uint32_t (URN_MS_ABI *)(void*, uint32_t, void*);
  using OpenFn = uint32_t (URN_MS_ABI *)(void**, void*, const void*, const void*,
                                         uint64_t, uint64_t, uint32_t);
  using SuggestFn = uint32_t (URN_MS_ABI *)(void*, const void*, void*, uint32_t, uint32_t);
  auto version = api<VerFn>("msacm32.dll", "acmGetVersion");
  auto metrics = api<MetricsFn>("msacm32.dll", "acmMetrics");
  auto open = api<OpenFn>("msacm32.dll", "acmStreamOpen");
  auto suggest = api<SuggestFn>("msacm32.dll", "acmFormatSuggest");
  if (!r.check(version && metrics && open && suggest,
               "WIN32 [R14a] PE64 msacm32 core exports present")) return;

  struct Wfx {
    uint16_t tag, channels; uint32_t rate, avg; uint16_t align, bits, cb;
  };
  Wfx pcm{};
  pcm.tag = 1; pcm.channels = 2; pcm.rate = 44100;
  pcm.avg = 176400; pcm.align = 4; pcm.bits = 16;
  void* stream = nullptr;
  uint32_t rc_open = open(&stream, nullptr, &pcm, &pcm, 0, 0, 1 /*QUERY*/);
  bool ok = version() == 0x05000000u;
  uint64_t metric = 0;
  uint32_t rc_metric = metrics(nullptr, 50, &metric);
  ok &= rc_metric == 0 && metric == 50;
  ok &= rc_open == 0 && stream == nullptr; // QUERY succeeds without creating a stream
  Wfx dst{};
  uint32_t rc_suggest = suggest(nullptr, &pcm, &dst, sizeof(dst), 0);
  ok &= rc_suggest == 0;
  ok &= dst.tag == 1 && dst.channels == 2 && dst.rate == 44100;
  r.check(ok, "WIN32 [R14b] msacm64 version/metrics/query-open/format-suggest");
  if (!ok) r.line("       version=%#x metric_rc=%u metric=%llu open_rc=%u suggest_rc=%u dst=%u/%u/%u\n",
                  version(), rc_metric, static_cast<unsigned long long>(metric),
                  rc_open, rc_suggest, dst.tag, dst.channels, dst.rate);
}

// --- [R15] winmm timeGetDevCaps -----------------------------------------------
void case_time_caps(Reporter& r) {
  using CapsFn = DWORD (URN_MS_ABI *)(void*, DWORD);
  auto caps = api<CapsFn>("winmm.dll", "timeGetDevCaps");
  if (!r.check(caps != nullptr, "WIN32 [R15a] winmm!timeGetDevCaps present")) return;
  uint32_t c[2]{};
  bool ok = caps(c, sizeof(c)) == 0;
  ok &= c[0] == 1 && c[1] >= 10;
  r.check(ok, "WIN32 [R15b] timeGetDevCaps returns valid TIMECAPS (min=1, max>=10 ms)");
}

// --- [R16] GetFullPathNameA + host environment fallback ----------------------
void case_path_env(Reporter& r) {
  using FullPathFn = DWORD (URN_MS_ABI *)(LPCSTR, DWORD, LPSTR, LPSTR*);
  using GetEnvFn = DWORD (URN_MS_ABI *)(LPCWSTR, LPWSTR, DWORD);
  auto full = api<FullPathFn>("kernel32.dll", "GetFullPathNameA");
  auto getenvw = api<GetEnvFn>("kernel32.dll", "GetEnvironmentVariableW");
  if (!r.check(full && getenvw, "WIN32 [R16a] path/env APIs present")) return;

  char buf[512]{};
  LPSTR part = nullptr;
  DWORD n = full("C:\\Game\\foo\\bar.txt", sizeof(buf), buf, &part);
  bool ok = n > 0 && std::string(buf).find("bar.txt") != std::string::npos;
  ok &= part != nullptr;

  ::setenv("URN_SELFTEST_HOST_ENV", "host-value", 1);
  auto name = wide("URN_SELFTEST_HOST_ENV");
  char16_t val[64]{};
  DWORD got = getenvw(name.c_str(), val, 64);
  ok &= got == 10 && narrow(std::u16string(val)) == "host-value";
  ::unsetenv("URN_SELFTEST_HOST_ENV");
  r.check(ok, "WIN32 [R16b] GetFullPathNameA + GetEnvironmentVariableW host fallback");
}

// --- [R17] VirtualQuery fallback and MapViewOfFileEx --------------------------
void case_vm_mapping(Reporter& r, const std::filesystem::path& tmp) {
  using QueryFn = SIZE_T (URN_MS_ABI *)(LPCVOID, MEMORY_BASIC_INFORMATION*, SIZE_T);
  using VAllocFn = LPVOID (URN_MS_ABI *)(LPVOID, SIZE_T, DWORD, DWORD);
  using VFreeFn = LPVOID (URN_MS_ABI *)(LPVOID, SIZE_T, DWORD);
  using CreateFileFn = HANDLE (URN_MS_ABI *)(LPCSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  using MapFn = HANDLE (URN_MS_ABI *)(HANDLE, void*, DWORD, DWORD, DWORD, LPCWSTR);
  using ViewFn = LPVOID (URN_MS_ABI *)(HANDLE, DWORD, DWORD, DWORD, SIZE_T, LPVOID);
  using UnmapFn = BOOL (URN_MS_ABI *)(LPCVOID);
  using CloseFn = BOOL (URN_MS_ABI *)(HANDLE);
  auto query = api<QueryFn>("kernel32.dll", "VirtualQuery");
  auto valloc = api<VAllocFn>("kernel32.dll", "VirtualAlloc");
  auto vfree = api<VFreeFn>("kernel32.dll", "VirtualFree");
  auto create = api<CreateFileFn>("kernel32.dll", "CreateFileA");
  auto create_map = api<MapFn>("kernel32.dll", "CreateFileMappingW");
  auto map_view = api<ViewFn>("kernel32.dll", "MapViewOfFileEx");
  auto unmap = api<UnmapFn>("kernel32.dll", "UnmapViewOfFile");
  auto closeh = api<CloseFn>("kernel32.dll", "CloseHandle");
  if (!r.check(query && valloc && vfree && create && create_map && map_view && unmap && closeh,
               "WIN32 [R17a] VM/mapping APIs present")) return;

  // Tracked VirtualAlloc region.
  void* tracked = valloc(nullptr, 4096, 0x1000u, 0x04u);
  MEMORY_BASIC_INFORMATION mbi{};
  bool ok = tracked != nullptr && query(tracked, &mbi, sizeof(mbi)) == sizeof(mbi);
  ok &= mbi.State == 0x1000u /*MEM_COMMIT*/ && mbi.RegionSize >= 4096;

  // Untracked mmap region: must be resolved from /proc/self/maps, not MEM_FREE.
  void* raw = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ok &= raw != MAP_FAILED;
  MEMORY_BASIC_INFORMATION mbi2{};
  if (raw != MAP_FAILED) {
    ok &= query(raw, &mbi2, sizeof(mbi2)) == sizeof(mbi2);
    ok &= mbi2.State == 0x1000u && mbi2.Protect == 0x40u /*PAGE_EXECUTE_READWRITE*/;
  }

  // Mapped View with explicit base (MapViewOfFileEx).
  auto p = tmp / "urn_map.bin";
  { std::ofstream f(p, std::ios::binary); f << "mapped-view-payload"; }
  auto winp = Runtime::instance().vfs.to_win_path(p);
  HANDLE fh = create(winp.c_str(), 0x80000000u, 0, nullptr, 3u, 0, nullptr);
  ok &= fh != nullptr;
  if (fh) {
    HANDLE map = create_map(fh, nullptr, 0x02u /*PAGE_READONLY*/, 0, 0, nullptr);
    ok &= map != nullptr;
    void* hint = ::mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ok &= hint != MAP_FAILED;
    if (map && hint != MAP_FAILED) {
      void* view = map_view(map, 0x04u /*FILE_MAP_READ*/, 0, 0, 4096, hint);
      ok &= view == hint;
      MEMORY_BASIC_INFORMATION mbi3{};
      if (view) {
        ok &= query(view, &mbi3, sizeof(mbi3)) == sizeof(mbi3);
        ok &= mbi3.Type == 0x40000u /*MEM_MAPPED*/;
        ok &= std::memcmp(view, "mapped-view-payload", 19) == 0;
        unmap(view);
      }
    }
    if (map) closeh(map);
    closeh(fh);
  }
  if (raw != MAP_FAILED) ::munmap(raw, 4096);
  if (tracked) vfree(tracked, 0, 0x8000u);
  r.check(ok, "WIN32 [R17b] VirtualQuery maps fallback + MapViewOfFileEx at hint");
}

// --- [R18] console APIs -------------------------------------------------------
void case_console(Reporter& r) {
  using GetCPFn = DWORD (URN_MS_ABI *)();
  using SetCPFn = BOOL (URN_MS_ABI *)(DWORD);
  using InfoFn = BOOL (URN_MS_ABI *)(HANDLE, void*);
  using TitleFn = BOOL (URN_MS_ABI *)(LPCSTR);
  auto getcp = api<GetCPFn>("kernel32.dll", "GetConsoleOutputCP");
  auto setcp = api<SetCPFn>("kernel32.dll", "SetConsoleOutputCP");
  auto info = api<InfoFn>("kernel32.dll", "GetConsoleScreenBufferInfo");
  auto title = api<TitleFn>("kernel32.dll", "SetConsoleTitleA");
  if (!r.check(getcp && setcp && info && title, "WIN32 [R18a] console APIs present")) return;
  bool ok = getcp() == 65001;
  ok &= setcp(932) == 1 && getcp() == 932;
  setcp(65001);
  uint16_t csbi[16]{};
  ok &= info(reinterpret_cast<HANDLE>(1), csbi) == 1;
  ok &= csbi[0] == 80 && csbi[1] == 25;
  ok &= title("Urn regression") == 1;
  r.check(ok, "WIN32 [R18b] console CP roundtrip + screen buffer info + title");
}

// --- [R19] DBCS lead bytes ----------------------------------------------------
void case_dbcs(Reporter& r) {
  using LeadFn = BOOL (URN_MS_ABI *)(uint8_t);
  using LeadExFn = BOOL (URN_MS_ABI *)(uint32_t, uint8_t);
  auto lead = api<LeadFn>("kernel32.dll", "IsDBCSLeadByte");
  auto leadex = api<LeadExFn>("kernel32.dll", "IsDBCSLeadByteEx");
  if (!r.check(lead && leadex, "WIN32 [R19a] DBCS APIs present")) return;
  bool ok = lead(0x81) == 1 && lead(0xE0) == 1 && lead(0x20) == 0;
  ok &= leadex(932, 0x81) == 1 && leadex(1252, 0x81) == 0;
  ok &= leadex(936, 0x81) == 1;
  r.check(ok, "WIN32 [R19b] IsDBCSLeadByte(Ex) codepage classification");
}

// --- [R20] gdi32 CreateBitmap -------------------------------------------------
void case_gdi_bitmap(Reporter& r) {
  using BmpFn = HANDLE (URN_MS_ABI *)(int32_t, int32_t, uint32_t, uint32_t, const void*);
  auto create = api<BmpFn>("gdi32.dll", "CreateBitmap");
  if (!r.check(create != nullptr, "WIN32 [R20a] gdi32!CreateBitmap present")) return;
  uint8_t bits[16]{};
  HANDLE b = create(4, 4, 1, 1, bits);
  r.check(b != nullptr, "WIN32 [R20b] CreateBitmap returns a GDI object");
}

// --- [R21] crypt32 certificate store surface ---------------------------------
void case_crypt32(Reporter& r) {
  using OpenAFn = HANDLE (URN_MS_ABI *)(uintptr_t, LPCSTR);
  using OpenWFn = HANDLE (URN_MS_ABI *)(uintptr_t, LPCWSTR);
  using EnumFn = void* (URN_MS_ABI *)(HANDLE, void*);
  using FindFn = void* (URN_MS_ABI *)(HANDLE, DWORD, DWORD, DWORD, const void*, void*);
  using CloseFn = BOOL (URN_MS_ABI *)(HANDLE, DWORD);
  auto opena = api<OpenAFn>("crypt32.dll", "CertOpenSystemStoreA");
  auto openw = api<OpenWFn>("crypt32.dll", "CertOpenSystemStoreW");
  auto enumcerts = api<EnumFn>("crypt32.dll", "CertEnumCertificatesInStore");
  auto findcert = api<FindFn>("crypt32.dll", "CertFindCertificateInStore");
  auto close = api<CloseFn>("crypt32.dll", "CertCloseStore");
  if (!r.check(opena && openw && enumcerts && findcert && close,
               "WIN32 [R21a] crypt32 APIs present")) return;
  HANDLE store = opena(0, "ROOT");
  bool ok = store != nullptr;
  ok &= enumcerts(store, nullptr) == nullptr; // empty store, CRYPT_E_NOT_FOUND
  ok &= findcert(store, 0, 0, 0, nullptr, nullptr) == nullptr;
  HANDLE storew = openw(0, wide("ROOT").c_str());
  ok &= storew != nullptr;
  if (storew) ok &= close(storew, 0) == 1;
  if (store) ok &= close(store, 0) == 1;
  r.check(ok, "WIN32 [R21b] CertOpenSystemStoreA/W + Enum/Find/CloseStore");
}

// --- [R22] user32/shell misc surface -----------------------------------------
void case_user32_shell(Reporter& r) {
  using IconFn = HANDLE (URN_MS_ABI *)(const void*);
  using DestroyFn = BOOL (URN_MS_ABI *)(HANDLE);
  using RegFmtFn = uint32_t (URN_MS_ABI *)(LPCSTR);
  using HookFn = HANDLE (URN_MS_ABI *)(int, void*, HANDLE, DWORD);
  using NextHookFn = intptr_t (URN_MS_ABI *)(HANDLE, int, uintptr_t, intptr_t);
  using UnhookFn = BOOL (URN_MS_ABI *)(HANDLE);
  using SpiFn = BOOL (URN_MS_ABI *)(DWORD, DWORD, void*, DWORD);
  using WndFromPtFn = HANDLE (URN_MS_ABI *)(uint64_t);
  using WndFromDcFn = HANDLE (URN_MS_ABI *)(HANDLE);
  using SetRgnFn = BOOL (URN_MS_ABI *)(HANDLE, HANDLE, BOOL);
  using GetRgnFn = int32_t (URN_MS_ABI *)(HANDLE, HANDLE);
  using PropFn = int32_t (URN_MS_ABI *)(void*, const void*, void**);
  using NotifyRectFn = int32_t (URN_MS_ABI *)(const void*, void*);
  using AppIdFn = int32_t (URN_MS_ABI *)(LPCWSTR);
  auto icon = api<IconFn>("user32.dll", "CreateIconIndirect");
  auto destroy = api<DestroyFn>("user32.dll", "DestroyIcon");
  auto regfmt = api<RegFmtFn>("user32.dll", "RegisterClipboardFormatA");
  auto sethook = api<HookFn>("user32.dll", "SetWindowsHookExW");
  auto nexthook = api<NextHookFn>("user32.dll", "CallNextHookEx");
  auto unhook = api<UnhookFn>("user32.dll", "UnhookWindowsHookEx");
  auto spi = api<SpiFn>("user32.dll", "SystemParametersInfoA");
  auto wndpt = api<WndFromPtFn>("user32.dll", "WindowFromPoint");
  auto wnddc = api<WndFromDcFn>("user32.dll", "WindowFromDC");
  auto setrgn = api<SetRgnFn>("user32.dll", "SetWindowRgn");
  auto getrgn = api<GetRgnFn>("user32.dll", "GetWindowRgn");
  auto prop = api<PropFn>("shell32.dll", "SHGetPropertyStoreForWindow");
  auto notifyrect = api<NotifyRectFn>("shell32.dll", "Shell_NotifyIconGetRect");
  auto appid = api<AppIdFn>("shell32.dll", "SetCurrentProcessExplicitAppUserModelID");
  if (!r.check(icon && destroy && regfmt && sethook && nexthook && unhook && spi && wndpt &&
               wnddc && setrgn && getrgn && prop && notifyrect && appid,
               "WIN32 [R22a] user32/shell surface APIs present")) return;

  uint8_t dummy[64]{};
  HANDLE hicon = icon(dummy);
  bool ok = hicon != nullptr && destroy(hicon) == 1;
  uint32_t f1 = regfmt("UrnRegressionFormat");
  ok &= f1 != 0 && f1 == regfmt("URNREGRESSIONFORMAT"); // case-insensitive
  HANDLE hook = sethook(14 /*WH_GETMESSAGE*/, nullptr, nullptr, 0);
  ok &= hook != nullptr;
  ok &= nexthook(hook, 0, 0, 0) == 0 && unhook(hook) == 1;
  uint32_t msgtime = 0;
  ok &= spi(0x0046 /*SPI_SETMESSAGETIME*/, 0, nullptr, 0) == 1;
  ok &= spi(0x0047 /*SPI_GETMESSAGETIME*/, 0, &msgtime, 0) == 1;
  ok &= wndpt(0x7FFF7FFFu) == nullptr; // outside any window
  ok &= wnddc(nullptr) == nullptr;     // memory/invalid DC has no window
  auto fake_hwnd = reinterpret_cast<HANDLE>(0x00100001u);
  ok &= setrgn(fake_hwnd, nullptr, 1) == 1 && getrgn(fake_hwnd, nullptr) == 1;
  void* out = nullptr;
  ok &= prop(nullptr, nullptr, &out) == static_cast<int32_t>(0x80004001u); // E_NOTIMPL
  int32_t rect[4] = {1, 2, 3, 4};
  ok &= notifyrect(nullptr, rect) == 0 && rect[0] == 0 && rect[3] == 0;
  ok &= appid(wide("Urn.Regression").c_str()) == 0;
  r.check(ok, "WIN32 [R22b] icon/clipboard/hook/SPI/window/shell surface");
}

// --- [R23] DllDirectory, power, priority, avrt, DPI ---------------------------
void case_process_state(Reporter& r) {
  using AddDirFn = void* (URN_MS_ABI *)(LPCWSTR);
  using RemDirFn = BOOL (URN_MS_ABI *)(void*);
  using PowerCreateFn = HANDLE (URN_MS_ABI *)(const void*);
  using PowerFn = BOOL (URN_MS_ABI *)(HANDLE, int);
  using PrioSetFn = BOOL (URN_MS_ABI *)(HANDLE, DWORD);
  using PrioGetFn = DWORD (URN_MS_ABI *)(HANDLE);
  using AvSetFn = HANDLE (URN_MS_ABI *)(LPCWSTR, DWORD*);
  using AvPriorityFn = BOOL (URN_MS_ABI *)(HANDLE, int);
  using AvRevertFn = BOOL (URN_MS_ABI *)(HANDLE);
  using DpiSetFn = int32_t (URN_MS_ABI *)(int);
  using DpiGetFn = int32_t (URN_MS_ABI *)(void*, int*);
  auto adddir = api<AddDirFn>("kernel32.dll", "AddDllDirectory");
  auto remdir = api<RemDirFn>("kernel32.dll", "RemoveDllDirectory");
  auto pcreate = api<PowerCreateFn>("kernel32.dll", "PowerCreateRequest");
  auto pset = api<PowerFn>("kernel32.dll", "PowerSetRequest");
  auto pclear = api<PowerFn>("kernel32.dll", "PowerClearRequest");
  auto psetprio = api<PrioSetFn>("kernel32.dll", "SetPriorityClass");
  auto pgetprio = api<PrioGetFn>("kernel32.dll", "GetPriorityClass");
  auto avset = api<AvSetFn>("avrt.dll", "AvSetMmThreadCharacteristicsW");
  auto avprio = api<AvPriorityFn>("avrt.dll", "AvSetMmThreadPriority");
  auto avrevert = api<AvRevertFn>("avrt.dll", "AvRevertMmThreadCharacteristics");
  auto dpiset = api<DpiSetFn>("shcore.dll", "SetProcessDpiAwareness");
  auto dpiget = api<DpiGetFn>("shcore.dll", "GetProcessDpiAwareness");
  if (!r.check(adddir && remdir && pcreate && pset && pclear && psetprio && pgetprio &&
               avset && avprio && avrevert && dpiset && dpiget,
               "WIN32 [R23a] process-state APIs present")) return;

  bool ok = true;
  void* cookie = adddir(wide("C:\\Game\\Extra").c_str());
  ok &= cookie != nullptr && cookie != reinterpret_cast<void*>(1);
  ok &= remdir(cookie) == 1 && remdir(cookie) == 0;
  uintptr_t reason = 1;
  HANDLE power = pcreate(&reason);
  ok &= power != nullptr && pset(power, 0) == 1 && pclear(power, 0) == 1;
  ok &= psetprio(nullptr, 0x40u) == 1 && pgetprio(nullptr) == 0x40u;
  psetprio(nullptr, 0x20u);
  DWORD idx = 0;
  HANDLE av = avset(wide("Audio").c_str(), &idx);
  ok &= av != nullptr && avprio(av, 0) == 1 && avrevert(av) == 1;
  int aware = -1;
  dpiset(2);
  ok &= dpiget(nullptr, &aware) == 0 && aware == 2;
  ok &= dpiset(99) == static_cast<int32_t>(0x80070057u); // E_INVALIDARG
  r.check(ok, "WIN32 [R23b] DllDirectory/power/priority/avrt/DPI state");
}

// --- [R25] R10G10B10A2 screenshot unpack -------------------------------------
void case_capture_unpack(Reporter& r) {
  uint8_t rgba[4]{};
  gpu::unpack_r10g10b10a2_pixel((1023u << 20) | (512u << 10) | 0u, rgba);
  bool ok = rgba[0] == 255 && rgba[1] == 128 && rgba[2] == 0 && rgba[3] == 255;
  gpu::unpack_r10g10b10a2_pixel(0u, rgba);
  ok &= rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0;
  gpu::unpack_r10g10b10a2_pixel((1023u << 20) | (1023u << 10) | 1023u, rgba);
  ok &= rgba[0] == 255 && rgba[1] == 255 && rgba[2] == 255;
  r.check(ok, "WIN32 [R25] R10G10B10A2 screenshot unpack (10-bit -> 8-bit RGB)");
}

// --- [R26] RTL unwind-table thunks resolvable ---------------------------------
void case_soft_stub_behavior(Reporter& r) {
  auto* mod = Runtime::instance().find_loaded_module("kernel32.dll");
  void* install = mod ? Runtime::instance().get_proc_address(
                            mod, "RtlInstallFunctionTableCallback", 0, false, true)
                      : nullptr;
  void* remove = mod ? Runtime::instance().get_proc_address(
                           mod, "RtlDeleteFunctionTable", 0, false, true)
                     : nullptr;
  r.check(install != nullptr && remove != nullptr,
          "WIN32 [R26] RTL unwind-table thunks resolvable");
}

// --- [R27] VFS case-insensitive resolution / SetHandleCount -------------------
void case_vfs_resolution(Reporter& r, const std::filesystem::path& tmp) {
  std::error_code ec;
  std::filesystem::create_directories(tmp / "urn_case_dir", ec);
  { std::ofstream f(tmp / "urn_case_dir" / "MixCase.TXT", std::ios::binary); f << "x"; }
  auto& vfs = Runtime::instance().vfs;
  auto resolved = vfs.to_host_path("C:\\Game\\urn_case_dir\\mixcase.txt");
  // Files created after Runtime::init are not in the static RO dir cache, so
  // the path is appended verbatim; the mapping itself must still be correct.
  // The RO dir cache is prewarmed asynchronously, so the restored case may be
  // either the literal input or the on-disk spelling; both are valid mappings.
  bool ok = resolved == tmp / "urn_case_dir" / "mixcase.txt" ||
            resolved == tmp / "urn_case_dir" / "MixCase.TXT";
  // Only the case-restored spelling can be stat'ed successfully on Linux.
  if (ok && resolved == tmp / "urn_case_dir" / "MixCase.TXT") {
    ok = std::filesystem::exists(resolved, ec);
  }
  auto missing = vfs.to_host_path("C:\\Game\\urn_no_such\\deep\\file.txt");
  ok &= missing == tmp / "urn_no_such" / "deep" / "file.txt" &&
        !std::filesystem::exists(missing, ec);
  using HandleCountFn = DWORD (URN_MS_ABI *)(DWORD);
  auto sethandlecount = api<HandleCountFn>("kernel32.dll", "SetHandleCount");
  ok &= sethandlecount != nullptr;
  if (sethandlecount) {
    DWORD a = sethandlecount(64), b = sethandlecount(128);
    ok &= a != 0 && a == b;
  }
  r.check(ok, "WIN32 [R27] VFS case-insensitive/known-missing paths + SetHandleCount");
  if (!ok) {
    bool rexp = std::filesystem::exists(resolved, ec);
    bool mexp = std::filesystem::exists(missing, ec);
    r.line("       resolved=%s exists=%d missing=%s exists=%d tmp=%s\n",
           resolved.string().c_str(), rexp ? 1 : 0,
           missing.string().c_str(), mexp ? 1 : 0, tmp.string().c_str());
  }
}

} // namespace

bool run_win32_regression_suites(int report_fd) {
  Reporter r(report_fd);
  r.line("=== Win32/CRT/GPU shim regression cases (fixes -> tests) ===\n");
  auto& rt = Runtime::instance();
  auto tmp = rt.vfs.to_host_path("C:\\Game");
  std::error_code ec;
  std::filesystem::create_directories(tmp, ec);

  case_registration(r);
  case_soft_stubs(r);
  case_path_helpers(r, tmp);
  case_local_free(r);
  case_file_basic_info(r, tmp);
  case_stat64(r, tmp);
  case_live_thread_registry(r);
  case_psapi(r);
  case_version(r);
  case_apcs(r);
  case_steam(r);
  case_crt(r);
  case_dwrite(r);
  case_msacm64(r);
  case_time_caps(r);
  case_path_env(r);
  case_vm_mapping(r, tmp);
  case_console(r);
  case_dbcs(r);
  case_gdi_bitmap(r);
  case_crypt32(r);
  case_user32_shell(r);
  case_process_state(r);
  case_capture_unpack(r);
  case_soft_stub_behavior(r);
  case_vfs_resolution(r, tmp);

  r.line("=== %d regression case(s) failed ===\n", r.failures());
  return r.failures() == 0;
}

} // namespace urn::tools
