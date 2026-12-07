#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "kernel/object_table.hpp"
#include "runtime/runtime.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Timer Queue (real background timer threads invoking MS_ABI WAITORTIMERCALLBACK)
// ---------------------------------------------------------------------------
using WaitOrTimerCb = void (URN_MS_ABI*)(void* param, uint8_t timer_or_wait_fired);

struct TimerQueueTimerObj {
  std::atomic<bool> cancelled{false};
  std::mutex mtx;
  std::condition_variable cv;
  DWORD due_ms = 0;
  DWORD period_ms = 0;
  std::thread th;
};

struct TimerQueueObj {
  uint32_t magic = 0x54515545u;
};

struct RegisteredWaitObj {
  std::atomic<bool> cancelled{false};
  std::thread th;
};

URN_MS_ABI HANDLE k32_CreateTimerQueue() {
  return new TimerQueueObj{};
}

URN_MS_ABI BOOL k32_CreateTimerQueueTimer(HANDLE* phNewTimer, HANDLE /*queue*/, WaitOrTimerCb cb,
                                          void* param, DWORD due_ms, DWORD period_ms, ULONG flags) {
  if (!phNewTimer || !cb) return 0;
  auto* t = new TimerQueueTimerObj{};
  t->due_ms = due_ms;
  t->period_ms = period_ms;
  bool execute_once = (flags & 0x00000008u /*WT_EXECUTEONLYONCE*/) != 0 || period_ms == 0;
  t->th = std::thread([t, cb, param, execute_once]() {
    cpu::backend().init_thread_teb64();
    struct ExitGuard { ~ExitGuard() { on_current_thread_exit(0); } } guard;
    std::unique_lock<std::mutex> lock(t->mtx);
    DWORD wait_ms = t->due_ms;
    while (!t->cancelled.load()) {
      if (t->cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return t->cancelled.load(); })) {
        break;
      }
      lock.unlock();
      cpu::backend().call_guest64(
          reinterpret_cast<uint64_t>(cb),
          reinterpret_cast<uint64_t>(param),
          1ULL);
      if (execute_once) break;
      lock.lock();
      wait_ms = t->period_ms;
      if (wait_ms == 0) break;
    }
  });
  *phNewTimer = t;
  return 1;
}

URN_MS_ABI BOOL k32_ChangeTimerQueueTimer(HANDLE /*queue*/, HANDLE hTimer, ULONG due_ms, ULONG period_ms) {
  if (!hTimer) return 0;
  auto* t = static_cast<TimerQueueTimerObj*>(hTimer);
  {
    std::lock_guard<std::mutex> lock(t->mtx);
    t->due_ms = due_ms;
    t->period_ms = period_ms;
  }
  t->cv.notify_all();
  return 1;
}

URN_MS_ABI BOOL k32_DeleteTimerQueueTimer(HANDLE /*queue*/, HANDLE hTimer, HANDLE completion_event) {
  if (!hTimer) return 0;
  auto* t = static_cast<TimerQueueTimerObj*>(hTimer);
  t->cancelled.store(true);
  t->cv.notify_all();
  if (t->th.joinable()) {
    if (completion_event == kInvalidHandle) t->th.join();
    else t->th.detach();
  }
  if (completion_event && completion_event != kInvalidHandle) {
    using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
    if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"))) {
      fn(completion_event);
    }
  }
  delete t;
  return 1;
}

URN_MS_ABI BOOL k32_RegisterWaitForSingleObject(HANDLE* phNewWait, HANDLE hObj, WaitOrTimerCb cb,
                                                void* ctx, ULONG timeout_ms, ULONG flags) {
  if (!phNewWait || !cb) return 0;
  auto* w = new RegisteredWaitObj{};
  bool once = (flags & 0x00000008u /*WT_EXECUTEONLYONCE*/) != 0;
  w->th = std::thread([w, hObj, cb, ctx, timeout_ms, once]() {
    cpu::backend().init_thread_teb64();
    struct ExitGuard { ~ExitGuard() { on_current_thread_exit(0); } } guard;
    using WaitFn = DWORD (URN_MS_ABI*)(HANDLE, DWORD);
    auto wait_fn = reinterpret_cast<WaitFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "WaitForSingleObject"));
    while (!w->cancelled.load()) {
      DWORD step = (timeout_ms == 0xFFFFFFFFu) ? 50u : std::min<DWORD>(timeout_ms, 50u);
      DWORD r = wait_fn ? wait_fn(hObj, step) : 0x00000102u;
      if (w->cancelled.load()) break;
      if (r == 0 /*WAIT_OBJECT_0*/) {
        cpu::backend().call_guest64(
            reinterpret_cast<uint64_t>(cb),
            reinterpret_cast<uint64_t>(ctx),
            0ULL);
        if (once) break;
      } else if (timeout_ms != 0xFFFFFFFFu) {
        cpu::backend().call_guest64(
            reinterpret_cast<uint64_t>(cb),
            reinterpret_cast<uint64_t>(ctx),
            1ULL);
        if (once) break;
      }
    }
  });
  *phNewWait = w;
  return 1;
}

URN_MS_ABI BOOL k32_UnregisterWaitEx(HANDLE hWait, HANDLE completion_event) {
  if (!hWait) return 0;
  auto* w = static_cast<RegisteredWaitObj*>(hWait);
  w->cancelled.store(true);
  if (w->th.joinable()) {
    if (completion_event == kInvalidHandle) w->th.join();
    else w->th.detach();
  }
  delete w;
  return 1;
}

URN_MS_ABI BOOL k32_UnregisterWait(HANDLE hWait) {
  return k32_UnregisterWaitEx(hWait, nullptr);
}

URN_MS_ABI DWORD k32_SignalObjectAndWait(HANDLE hToSignal, HANDLE hToWaitOn, DWORD ms, BOOL alertable) {
  auto* m = Runtime::instance().find_loaded_module("kernel32.dll");
  if (!m) return 0xFFFFFFFFu;
  using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
  using WaitExFn = DWORD (URN_MS_ABI*)(HANDLE, DWORD, BOOL);
  if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"))) {
    fn(hToSignal);
  }
  if (auto wfn = reinterpret_cast<WaitExFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "WaitForSingleObjectEx"))) {
    return wfn(hToWaitOn, ms, alertable);
  }
  return 0;
}

URN_MS_ABI HANDLE k32_CreateWaitableTimerA(void* sa, BOOL manual, LPCSTR name) {
  using Fn = HANDLE (URN_MS_ABI*)(void*, BOOL, LPCWSTR);
  auto* m = Runtime::instance().find_loaded_module("kernel32.dll");
  auto fn = m ? reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CreateWaitableTimerW")) : nullptr;
  std::u16string w = name ? utf::utf8_to_utf16(name) : std::u16string{};
  return fn ? fn(sa, manual, name ? w.c_str() : nullptr) : nullptr;
}

URN_MS_ABI HANDLE k32_OpenFileMappingW(DWORD /*access*/, BOOL /*inherit*/, LPCWSTR /*name*/) {
  cpu::set_last_error(kErrorFileNotFound);
  return nullptr;
}

URN_MS_ABI HANDLE k32_OpenThread(DWORD /*access*/, BOOL /*inherit*/, DWORD tid) {
  if (tid == 0) return nullptr;
  if (auto h = lookup_thread_handle_by_tid(tid)) return h;
  cpu::set_last_error(kErrorInvalidParameter);
  return nullptr;
}

// ---------------------------------------------------------------------------
// Toolhelp32 Snapshot (/proc/self/task thread enumeration)
// ---------------------------------------------------------------------------
struct ToolhelpSnap {
  std::vector<DWORD> tids;
  size_t idx = 0;
};

struct THREADENTRY32 {
  DWORD dwSize;
  DWORD cntUsage;
  DWORD th32ThreadID;
  DWORD th32OwnerProcessID;
  LONG  tpBasePri;
  LONG  tpDeltaPri;
  DWORD dwFlags;
};

URN_MS_ABI HANDLE k32_CreateToolhelp32Snapshot(DWORD /*flags*/, DWORD /*pid*/) {
  auto* s = new ToolhelpSnap{};
  if (DIR* d = ::opendir("/proc/self/task")) {
    while (auto* ent = ::readdir(d)) {
      if (ent->d_name[0] >= '0' && ent->d_name[0] <= '9') {
        s->tids.push_back(static_cast<DWORD>(std::strtoul(ent->d_name, nullptr, 10)));
      }
    }
    ::closedir(d);
  }
  return s;
}

URN_MS_ABI BOOL k32_Thread32First(HANDLE hSnap, THREADENTRY32* te) {
  if (!hSnap || hSnap == kInvalidHandle || !te) return 0;
  auto* s = static_cast<ToolhelpSnap*>(hSnap);
  s->idx = 0;
  if (s->tids.empty()) { cpu::set_last_error(18 /*ERROR_NO_MORE_FILES*/); return 0; }
  te->cntUsage = 0;
  te->th32ThreadID = s->tids[s->idx++];
  te->th32OwnerProcessID = static_cast<DWORD>(::getpid());
  te->tpBasePri = 8;
  te->tpDeltaPri = 0;
  te->dwFlags = 0;
  return 1;
}

URN_MS_ABI BOOL k32_Thread32Next(HANDLE hSnap, THREADENTRY32* te) {
  if (!hSnap || hSnap == kInvalidHandle || !te) return 0;
  auto* s = static_cast<ToolhelpSnap*>(hSnap);
  if (s->idx >= s->tids.size()) { cpu::set_last_error(18); return 0; }
  te->cntUsage = 0;
  te->th32ThreadID = s->tids[s->idx++];
  te->th32OwnerProcessID = static_cast<DWORD>(::getpid());
  te->tpBasePri = 8;
  te->tpDeltaPri = 0;
  te->dwFlags = 0;
  return 1;
}

// ---------------------------------------------------------------------------
// Process / Memory / Power / CPU / System Info
// ---------------------------------------------------------------------------
struct PROCESS_MEMORY_COUNTERS {
  DWORD  cb;
  DWORD  PageFaultCount;
  size_t PeakWorkingSetSize;
  size_t WorkingSetSize;
  size_t QuotaPeakPagedPoolUsage;
  size_t QuotaPagedPoolUsage;
  size_t QuotaPeakNonPagedPoolUsage;
  size_t QuotaNonPagedPoolUsage;
  size_t PagefileUsage;
  size_t PeakPagefileUsage;
};

URN_MS_ABI BOOL k32_K32GetProcessMemoryInfo(HANDLE /*proc*/, PROCESS_MEMORY_COUNTERS* pmc, DWORD cb) {
  if (!pmc || cb < sizeof(PROCESS_MEMORY_COUNTERS)) return 0;
  std::memset(pmc, 0, cb);
  pmc->cb = cb;
  size_t vm_pages = 0, rss_pages = 0;
  std::ifstream f("/proc/self/statm");
  if (f >> vm_pages >> rss_pages) {
    size_t pgsz = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    pmc->WorkingSetSize = rss_pages * pgsz;
    pmc->PeakWorkingSetSize = pmc->WorkingSetSize;
    pmc->PagefileUsage = vm_pages * pgsz;
    pmc->PeakPagefileUsage = pmc->PagefileUsage;
  }
  return 1;
}

URN_MS_ABI DWORD k32_K32GetModuleBaseNameW(HANDLE /*proc*/, HMODULE hmod, LPWSTR out, DWORD nsize) {
  if (!out || nsize == 0) return 0;
  std::string name;
  if (auto* m = Runtime::instance().find_module_by_handle(hmod)) {
    name = m->name;
  } else if (auto* mm = Runtime::instance().main_module()) {
    name = mm->name;
  }
  std::u16string w = utf::utf8_to_utf16(name);
  DWORD c = static_cast<DWORD>(std::min<size_t>(w.size(), nsize - 1));
  std::memcpy(out, w.data(), c * sizeof(char16_t));
  out[c] = 0;
  return c;
}

URN_MS_ABI DWORD k32_K32GetProcessImageFileNameW(HANDLE /*proc*/, LPWSTR out, DWORD nsize) {
  if (!out || nsize == 0) return 0;
  std::string p;
  if (auto* mm = Runtime::instance().main_module()) {
    p = Runtime::instance().vfs.to_win_path(mm->host_path);
  }
  std::u16string w = utf::utf8_to_utf16(p);
  DWORD c = static_cast<DWORD>(std::min<size_t>(w.size(), nsize - 1));
  std::memcpy(out, w.data(), c * sizeof(char16_t));
  out[c] = 0;
  return c;
}

URN_MS_ABI BOOL k32_ReadProcessMemory(HANDLE /*proc*/, LPCVOID base, LPVOID buf, size_t n, size_t* read_out) {
  if (!base || !buf) return 0;
  struct iovec loc{buf, n};
  struct iovec rem{const_cast<void*>(base), n};
  ssize_t r = ::process_vm_readv(::getpid(), &loc, 1, &rem, 1, 0);
  if (r < 0) {
    cpu::set_last_error(299 /*ERROR_PARTIAL_COPY*/);
    if (read_out) *read_out = 0;
    return 0;
  }
  if (read_out) *read_out = static_cast<size_t>(r);
  return 1;
}

URN_MS_ABI DWORD k32_GetProcessId(HANDLE /*h*/) { return static_cast<DWORD>(::getpid()); }
URN_MS_ABI BOOL  k32_GetExitCodeProcess(HANDLE /*h*/, DWORD* code) {
  if (code) *code = 0;
  return 1;
}

struct SYSTEM_POWER_STATUS {
  uint8_t ACLineStatus;
  uint8_t BatteryFlag;
  uint8_t BatteryLifePercent;
  uint8_t SystemStatusFlag;
  DWORD   BatteryLifeTime;
  DWORD   BatteryFullLifeTime;
};

URN_MS_ABI BOOL k32_GetSystemPowerStatus(SYSTEM_POWER_STATUS* sps) {
  if (!sps) return 0;
  std::memset(sps, 0, sizeof(*sps));
  int secs = -1, pct = -1;
  SDL_PowerState st = SDL_GetPowerInfo(&secs, &pct);
  sps->ACLineStatus = (st == SDL_POWERSTATE_ON_BATTERY) ? 0 : 1;
  sps->BatteryFlag = (st == SDL_POWERSTATE_NO_BATTERY) ? 128 : (st == SDL_POWERSTATE_CHARGING ? 8 : 1);
  sps->BatteryLifePercent = (pct >= 0 && pct <= 100) ? static_cast<uint8_t>(pct) : 255;
  sps->BatteryLifeTime = (secs >= 0) ? static_cast<DWORD>(secs) : 0xFFFFFFFFu;
  sps->BatteryFullLifeTime = 0xFFFFFFFFu;
  return 1;
}

struct SYSTEM_LOGICAL_PROCESSOR_INFORMATION {
  uintptr_t ProcessorMask;
  DWORD     Relationship;
  DWORD     pad;
  uint64_t  Reserved[2];
};

URN_MS_ABI BOOL k32_GetLogicalProcessorInformation(SYSTEM_LOGICAL_PROCESSOR_INFORMATION* buf, DWORD* len) {
  if (!len) return 0;
  long ncpu = std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN));
  DWORD need = static_cast<DWORD>(ncpu) * sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
  if (!buf || *len < need) {
    *len = need;
    cpu::set_last_error(kErrorInsufficientBuffer);
    return 0;
  }
  std::memset(buf, 0, need);
  for (long i = 0; i < ncpu; ++i) {
    buf[i].ProcessorMask = (i < 64) ? (uintptr_t{1} << i) : 1;
    buf[i].Relationship = 0; // RelationProcessorCore
  }
  *len = need;
  return 1;
}

URN_MS_ABI BOOL k32_GetComputerNameW(LPWSTR buf, DWORD* sz) {
  if (!sz) return 0;
  char host[256] = "urn-host";
  ::gethostname(host, sizeof(host) - 1);
  host[sizeof(host) - 1] = '\0';
  std::u16string w = utf::utf8_to_utf16(host);
  if (!buf || *sz <= w.size()) {
    *sz = static_cast<DWORD>(w.size() + 1);
    cpu::set_last_error(111 /*ERROR_BUFFER_OVERFLOW*/);
    return 0;
  }
  std::memcpy(buf, w.data(), (w.size() + 1) * sizeof(char16_t));
  *sz = static_cast<DWORD>(w.size());
  return 1;
}

URN_MS_ABI DWORD k32_GetLogicalDrives() { return (1u << 2) | (1u << 25); /* C: and Z: */ }
URN_MS_ABI uint32_t k32_GetDriveTypeW(LPCWSTR /*root*/) { return 3; /* DRIVE_FIXED */ }
URN_MS_ABI BOOL  k32_DeleteVolumeMountPointW(LPCWSTR /*mp*/) { return 0; }

URN_MS_ABI DWORD k32_ExpandEnvironmentStringsW(LPCWSTR src, LPWSTR dst, DWORD nsize) {
  if (!src) return 0;
  std::string in = utf::utf16_to_utf8(std::u16string_view(src, w16len(src)));
  std::string out;
  for (size_t i = 0; i < in.size();) {
    if (in[i] == '%') {
      size_t end = in.find('%', i + 1);
      if (end != std::string::npos && end > i + 1) {
        std::string var = in.substr(i + 1, end - i - 1);
        std::string lo = utf::ascii_lower(var);
        if (lo == "userprofile") out += "C:\\Users\\urn";
        else if (lo == "appdata") out += "C:\\Users\\urn\\AppData\\Roaming";
        else if (lo == "localappdata") out += "C:\\Users\\urn\\AppData\\Local";
        else if (lo == "temp" || lo == "tmp") out += "C:\\Temp";
        else if (lo == "windir" || lo == "systemroot") out += "C:\\Windows";
        else if (const char* ev = std::getenv(var.c_str())) out += ev;
        else out += in.substr(i, end - i + 1);
        i = end + 1;
        continue;
      }
    }
    out.push_back(in[i++]);
  }
  std::u16string w = utf::utf8_to_utf16(out);
  DWORD need = static_cast<DWORD>(w.size() + 1);
  if (dst && nsize >= need) std::memcpy(dst, w.data(), need * sizeof(char16_t));
  return need;
}

URN_MS_ABI DWORD k32_GetEnvironmentVariableA(LPCSTR name, LPSTR buf, DWORD sz) {
  if (!name) { cpu::set_last_error(203); return 0; }
  std::u16string wn = utf::utf8_to_utf16(name);
  char16_t tmp[1024]{};
  using Fn = DWORD (URN_MS_ABI*)(LPCWSTR, LPWSTR, DWORD);
  auto* m = Runtime::instance().find_loaded_module("kernel32.dll");
  auto fn = m ? reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "GetEnvironmentVariableW")) : nullptr;
  DWORD r = fn ? fn(wn.c_str(), tmp, 1024) : 0;
  if (r == 0) return 0;
  std::string u8 = utf::utf16_to_utf8(std::u16string_view(tmp, std::min<DWORD>(r, 1023)));
  if (!buf || sz <= u8.size()) return static_cast<DWORD>(u8.size() + 1);
  std::memcpy(buf, u8.c_str(), u8.size() + 1);
  return static_cast<DWORD>(u8.size());
}

URN_MS_ABI DWORD k32_GetCurrentDirectoryA(DWORD sz, LPSTR buf) {
  std::string cur = Runtime::instance().vfs.current_win_dir();
  if (!buf || sz <= cur.size()) return static_cast<DWORD>(cur.size() + 1);
  std::memcpy(buf, cur.c_str(), cur.size() + 1);
  return static_cast<DWORD>(cur.size());
}

URN_MS_ABI uint32_t k32_GetSystemDirectoryA(LPSTR buf, uint32_t sz) {
  const char* s = "C:\\Windows\\System32";
  uint32_t len = static_cast<uint32_t>(std::strlen(s));
  if (!buf || sz <= len) return len + 1;
  std::memcpy(buf, s, len + 1);
  return len;
}

URN_MS_ABI void k32_GetStartupInfoA(void* info) {
  if (!info) return;
  std::memset(info, 0, 104);
  *static_cast<DWORD*>(info) = 104;
}

URN_MS_ABI DWORD k32_GetFileAttributesA(LPCSTR path) {
  if (!path) return 0xFFFFFFFFu;
  std::u16string w = utf::utf8_to_utf16(path);
  using Fn = DWORD (URN_MS_ABI*)(LPCWSTR);
  auto* m = Runtime::instance().find_loaded_module("kernel32.dll");
  auto fn = m ? reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "GetFileAttributesW")) : nullptr;
  return fn ? fn(w.c_str()) : 0xFFFFFFFFu;
}

URN_MS_ABI BOOL k32_SetFileAttributesW(LPCWSTR path, DWORD attrs) {
  if (!path) return 0;
  std::string wp = utf::utf16_to_utf8(std::u16string_view(path, w16len(path)));
  fs::path hp = Runtime::instance().vfs.to_host_path(wp, false);
  struct stat st{};
  if (::stat(hp.c_str(), &st) != 0) { cpu::set_last_error(kErrorFileNotFound); return 0; }
  mode_t mode = (attrs & 1u /*FILE_ATTRIBUTE_READONLY*/) ? (st.st_mode & ~0222u) : (st.st_mode | 0200u);
  ::chmod(hp.c_str(), mode);
  return 1;
}

URN_MS_ABI BOOL k32_SetFileTime(HANDLE h, const FILETIME* /*ctime*/, const FILETIME* atime, const FILETIME* mtime) {
  int fd = get_host_fd(h);
  if (fd < 0) { cpu::set_last_error(kErrorInvalidHandle); return 0; }
  constexpr uint64_t kDiff = 116444736000000000ULL;
  auto ft_to_ts = [](const FILETIME* ft) -> timespec {
    if (!ft) return timespec{0, UTIME_OMIT};
    uint64_t v = (static_cast<uint64_t>(ft->dwHighDateTime) << 32) | ft->dwLowDateTime;
    if (v <= kDiff) return timespec{0, UTIME_OMIT};
    uint64_t u = v - kDiff;
    return timespec{static_cast<time_t>(u / 10000000ULL), static_cast<long>((u % 10000000ULL) * 100ULL)};
  };
  timespec ts[2] = {ft_to_ts(atime), ft_to_ts(mtime)};
  ::futimens(fd, ts);
  return 1;
}

URN_MS_ABI uint32_t k32_GetTempFileNameW(LPCWSTR dir, LPCWSTR prefix, uint32_t uniq, LPWSTR out) {
  if (!dir || !out) return 0;
  static std::atomic<uint32_t> s_seq{1};
  uint32_t n = uniq ? uniq : s_seq.fetch_add(1);
  std::string d = utf::utf16_to_utf8(std::u16string_view(dir, w16len(dir)));
  std::string p = prefix ? utf::utf16_to_utf8(std::u16string_view(prefix, std::min<size_t>(3, w16len(prefix)))) : "urn";
  if (!d.empty() && d.back() != '\\' && d.back() != '/') d.push_back('\\');
  char nm[64];
  std::snprintf(nm, sizeof(nm), "%s%04X.tmp", p.c_str(), n & 0xFFFFu);
  std::string full = d + nm;
  if (uniq == 0) {
    fs::path hp = Runtime::instance().vfs.to_host_path(full, true);
    int fd = ::open(hp.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd >= 0) ::close(fd);
  }
  std::u16string w = utf::utf8_to_utf16(full);
  std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
  return n;
}

URN_MS_ABI BOOL k32_EnumSystemLocalesW(void* cb_ptr, DWORD /*flags*/) {
  if (!cb_ptr) return 0;
  static const char16_t* kLcids[] = {u"00000409", u"00000411", u"00000804"};
  for (auto* s : kLcids) {
    char16_t buf[16]{};
    std::memcpy(buf, s, 9 * sizeof(char16_t));
    BOOL cont = static_cast<BOOL>(cpu::backend().call_guest64(
        reinterpret_cast<uint64_t>(cb_ptr),
        reinterpret_cast<uint64_t>(buf)));
    if (!cont) break;
  }
  return 1;
}

URN_MS_ABI BOOL k32_GetVersionExW(void* vi) {
  if (!vi) return 0;
  auto* d = static_cast<DWORD*>(vi);
  DWORD sz = d[0];
  if (sz < 20) return 0;
  d[1] = 10; d[2] = 0; d[3] = 19045; d[4] = 2; // Windows 10 22H2
  return 1;
}

URN_MS_ABI BOOL k32_HeapQueryInformation(HANDLE /*h*/, int cls, void* info, size_t len, size_t* ret_len) {
  if (cls == 0 /*HeapCompatibilityInformation*/ && info && len >= 4) {
    *static_cast<ULONG*>(info) = 2; // LFH
    if (ret_len) *ret_len = 4;
    return 1;
  }
  return 0;
}

URN_MS_ABI LPVOID k32_GlobalLock(HANDLE h) { return h; }
URN_MS_ABI BOOL   k32_GlobalUnlock(HANDLE /*h*/) { return 1; }

struct OVERLAPPED_EX {
  uintptr_t Internal;
  uintptr_t InternalHigh;
  DWORD Offset;
  DWORD OffsetHigh;
  HANDLE hEvent;
};

URN_MS_ABI BOOL k32_CancelIo(HANDLE /*h*/) { return 1; }
URN_MS_ABI BOOL k32_CancelIoEx(HANDLE /*h*/, OVERLAPPED_EX* /*ov*/) { return 1; }
URN_MS_ABI BOOL k32_GetOverlappedResult(HANDLE /*h*/, OVERLAPPED_EX* ov, DWORD* transferred, BOOL /*wait*/) {
  if (transferred) *transferred = ov ? static_cast<DWORD>(ov->InternalHigh) : 0;
  return 1;
}

URN_MS_ABI BOOL k32_PeekNamedPipe(HANDLE h, void* buf, DWORD sz, DWORD* read_out, DWORD* avail_out, DWORD* left_out) {
  int fd = get_host_fd(h);
  int avail = 0;
  if (fd >= 0) ::ioctl(fd, FIONREAD, &avail);
  if (avail_out) *avail_out = static_cast<DWORD>(std::max(0, avail));
  if (left_out) *left_out = static_cast<DWORD>(std::max(0, avail));
  if (read_out) *read_out = 0;
  if (fd >= 0 && buf && sz > 0 && avail > 0) {
    ssize_t n = ::read(fd, buf, std::min<DWORD>(sz, static_cast<DWORD>(avail)));
    if (n > 0 && read_out) *read_out = static_cast<DWORD>(n);
  }
  return fd >= 0 ? 1 : 0;
}

URN_MS_ABI BOOL k32_ReadConsoleW(HANDLE /*h*/, void* /*buf*/, DWORD /*n*/, DWORD* read_out, void*) {
  if (read_out) *read_out = 0;
  return 0;
}
URN_MS_ABI uint32_t k32_GetConsoleCP() { return 65001; }
URN_MS_ABI BOOL k32_SetConsoleCtrlHandler(void* /*cb*/, BOOL /*add*/) { return 1; }
URN_MS_ABI void k32_DebugBreak() { URN_WARN("k32", "DebugBreak() called by guest"); }

URN_MS_ABI void k32_RtlUnwind(void* target_frame, void* target_ip, void* rec, void* ret_val) {
  using Fn = void (URN_MS_ABI*)(void*, void*, void*, void*, void*, void*);
  auto* m = Runtime::instance().find_loaded_module("ntdll.dll");
  if (m) {
    if (auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "RtlUnwindEx"))) {
      fn(target_frame, target_ip, rec, ret_val, nullptr, nullptr);
    }
  }
}

URN_MS_ABI int32_t k32_lstrcmpA(LPCSTR s1, LPCSTR s2) {
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  return std::strcmp(s1, s2);
}

URN_MS_ABI int32_t k32_lstrcmpiA(LPCSTR s1, LPCSTR s2) {
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  while (*s1 && *s2) {
    int c1 = std::tolower(static_cast<unsigned char>(*s1++));
    int c2 = std::tolower(static_cast<unsigned char>(*s2++));
    if (c1 != c2) return c1 - c2;
  }
  return std::tolower(static_cast<unsigned char>(*s1)) - std::tolower(static_cast<unsigned char>(*s2));
}

URN_MS_ABI int32_t k32_lstrcmpiW(LPCWSTR s1, LPCWSTR s2) {
  if (!s1 || !s2) return (s1 == s2) ? 0 : (s1 ? 1 : -1);
  auto lo = [](char16_t c) -> char16_t { return (c >= 'A' && c <= 'Z') ? static_cast<char16_t>(c + 32) : c; };
  while (*s1 && lo(*s1) == lo(*s2)) { ++s1; ++s2; }
  return static_cast<int32_t>(lo(*s1)) - static_cast<int32_t>(lo(*s2));
}

URN_MS_ABI DWORD k32_GetPrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR def,
                                              LPWSTR out, DWORD nsize, LPCWSTR file) {
  if (!out || nsize == 0) return 0;
  std::string result = def ? utf::utf16_to_utf8(std::u16string_view(def, w16len(def))) : "";
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
  };
  auto unquote = [](std::string s) {
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
      return s.substr(1, s.size() - 2);
    }
    return s;
  };
  if (file) {
    std::string fpath = utf::utf16_to_utf8(std::u16string_view(file, w16len(file)));
    fs::path hp = Runtime::instance().vfs.to_host_path(fpath, false);
    std::ifstream ifs(hp, std::ios::binary);
    if (ifs.is_open()) {
      std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        size_t wlen = (raw.size() - 2) / 2;
        std::u16string u16(wlen, u'\0');
        std::memcpy(u16.data(), raw.data() + 2, wlen * 2);
        raw = utf::utf16_to_utf8(u16);
      } else if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
                 static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
      }
      if (!app || !key) {
        std::string sec_want = app ? utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(app, w16len(app)))) : "";
        std::vector<std::u16string> items;
        std::string cur_sec;
        size_t pos = 0;
        while (pos <= raw.size()) {
          size_t nl = raw.find('\n', pos);
          std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
          pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
          if (line.empty() || line[0] == ';' || line[0] == '#') continue;
          if (line.front() == '[' && line.back() == ']') {
            std::string sname = trim(line.substr(1, line.size() - 2));
            cur_sec = utf::ascii_lower(sname);
            if (!app) items.push_back(utf::utf8_to_utf16(sname));
            continue;
          }
          if (app && !key && cur_sec == sec_want) {
            size_t eq = line.find('=');
            if (eq != std::string::npos) items.push_back(utf::utf8_to_utf16(trim(line.substr(0, eq))));
          }
        }
        if (nsize <= 2) { out[0] = 0; if (nsize == 2) out[1] = 0; return 0; }
        DWORD written = 0;
        for (const auto& it : items) {
          for (char16_t ch : it) {
            if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
            out[written++] = ch;
          }
          if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
          out[written++] = 0;
        }
        out[written] = 0;
        if (written == 0 && nsize >= 2) out[1] = 0;
        return written > 0 ? (written - 1) : 0;
      }
      std::string sec_want = utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(app, w16len(app))));
      std::string key_want = utf::ascii_lower(utf::utf16_to_utf8(std::u16string_view(key, w16len(key))));
      std::string cur_sec;
      size_t pos = 0;
      while (pos <= raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
          cur_sec = utf::ascii_lower(trim(line.substr(1, line.size() - 2)));
          continue;
        }
        if (cur_sec == sec_want) {
          size_t eq = line.find('=');
          if (eq != std::string::npos) {
            std::string k = utf::ascii_lower(trim(line.substr(0, eq)));
            if (k == key_want) {
              result = unquote(trim(line.substr(eq + 1)));
              break;
            }
          }
        }
      }
    }
  }
  std::u16string w = utf::utf8_to_utf16(result);
  DWORD c = static_cast<DWORD>(std::min<size_t>(w.size(), nsize - 1));
  std::memcpy(out, w.data(), c * sizeof(char16_t));
  out[c] = 0;
  return c;
}

URN_MS_ABI DWORD k32_GetPrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def,
                                              LPSTR out, DWORD nsize, LPCSTR file) {
  if (!out || nsize == 0) return 0;
  std::string result = def ? std::string(def) : "";
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
  };
  auto unquote = [](std::string s) {
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
      return s.substr(1, s.size() - 2);
    }
    return s;
  };
  if (file && app && key) {
    fs::path hp = Runtime::instance().vfs.to_host_path(file, false);
    std::ifstream ifs(hp, std::ios::binary);
    if (ifs.is_open()) {
      std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
          static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
      }
      std::string sec_want = utf::ascii_lower(app);
      std::string key_want = utf::ascii_lower(key);
      std::string cur_sec;
      size_t pos = 0;
      while (pos <= raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = trim(raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = (nl == std::string::npos) ? (raw.size() + 1) : (nl + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
          cur_sec = utf::ascii_lower(trim(line.substr(1, line.size() - 2)));
          continue;
        }
        if (cur_sec == sec_want) {
          size_t eq = line.find('=');
          if (eq != std::string::npos && utf::ascii_lower(trim(line.substr(0, eq))) == key_want) {
            result = unquote(trim(line.substr(eq + 1)));
            break;
          }
        }
      }
    }
    DWORD c = static_cast<DWORD>(std::min<size_t>(result.size(), nsize - 1));
    std::memcpy(out, result.data(), c);
    out[c] = 0;
    return c;
  }
  std::u16string wapp  = app  ? utf::ansi_to_utf16(app)  : std::u16string{};
  std::u16string wkey  = key  ? utf::ansi_to_utf16(key)  : std::u16string{};
  std::u16string wdef  = def  ? utf::ansi_to_utf16(def)  : std::u16string{};
  std::u16string wfile = file ? utf::ansi_to_utf16(file) : std::u16string{};
  std::vector<char16_t> wbuf(std::max<size_t>(nsize * 2, 16), 0);
  k32_GetPrivateProfileStringW(app ? wapp.c_str() : nullptr,
                               key ? wkey.c_str() : nullptr,
                               def ? wdef.c_str() : nullptr,
                               wbuf.data(), static_cast<DWORD>(wbuf.size()),
                               file ? wfile.c_str() : nullptr);
  DWORD written = 0;
  size_t i = 0;
  while (i < wbuf.size() && wbuf[i] != 0) {
    size_t slen = w16len(&wbuf[i]);
    std::string s = utf::utf16_to_utf8(std::u16string_view(&wbuf[i], slen));
    for (char ch : s) {
      if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
      out[written++] = ch;
    }
    if (written + 2 >= nsize) { out[written] = 0; out[written + 1] = 0; return nsize - 2; }
    out[written++] = 0;
    i += slen + 1;
  }
  out[written] = 0;
  if (written == 0 && nsize >= 2) out[1] = 0;
  return written > 0 ? (written - 1) : 0;
}

URN_MS_ABI DWORD k32_GetPrivateProfileIntW(LPCWSTR app, LPCWSTR key, int32_t def, LPCWSTR file) {
  char16_t buf[64]{};
  if (!app || !key || !file) return static_cast<DWORD>(def);
  char16_t sentinel[] = u"\x01\x02";
  k32_GetPrivateProfileStringW(app, key, sentinel, buf, 64, file);
  if (buf[0] == u'\x01' && buf[1] == u'\x02') return static_cast<DWORD>(def);
  std::string s = utf::utf16_to_utf8(std::u16string_view(buf, w16len(buf)));
  if (s.empty()) return 0;
  char* endp = nullptr;
  long v = std::strtol(s.c_str(), &endp, 0);
  return (endp == s.c_str()) ? static_cast<DWORD>(def) : static_cast<DWORD>(v);
}

URN_MS_ABI DWORD k32_GetPrivateProfileIntA(LPCSTR app, LPCSTR key, int32_t def, LPCSTR file) {
  std::u16string wapp  = app  ? utf::utf8_to_utf16(app)  : std::u16string{};
  std::u16string wkey  = key  ? utf::utf8_to_utf16(key)  : std::u16string{};
  std::u16string wfile = file ? utf::utf8_to_utf16(file) : std::u16string{};
  return k32_GetPrivateProfileIntW(app ? wapp.c_str() : nullptr,
                                   key ? wkey.c_str() : nullptr,
                                   def, file ? wfile.c_str() : nullptr);
}

URN_MS_ABI BOOL k32_WritePrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR val, LPCWSTR file) {
  if (!app || !file) return 1;
  std::string sec_name = utf::utf16_to_utf8(std::u16string_view(app, w16len(app)));
  std::string sec_want = utf::ascii_lower(sec_name);
  std::string key_name = key ? utf::utf16_to_utf8(std::u16string_view(key, w16len(key))) : "";
  std::string key_want = utf::ascii_lower(key_name);
  std::string val_str  = val ? utf::utf16_to_utf8(std::u16string_view(val, w16len(val))) : "";
  std::string fpath    = utf::utf16_to_utf8(std::u16string_view(file, w16len(file)));

  fs::path rd_path = Runtime::instance().vfs.to_host_path(fpath, false);
  fs::path wr_path = Runtime::instance().vfs.to_host_path(fpath, true);
  std::vector<std::string> lines;
  if (std::ifstream ifs(rd_path); ifs.is_open()) {
    std::string ln;
    while (std::getline(ifs, ln)) {
      if (!ln.empty() && ln.back() == '\r') ln.pop_back();
      lines.push_back(ln);
    }
  }
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
  };
  bool sec_found = false, key_done = false;
  size_t sec_end_idx = lines.size();
  std::string cur_sec;
  for (size_t i = 0; i < lines.size(); ++i) {
    std::string t = trim(lines[i]);
    if (!t.empty() && t.front() == '[' && t.back() == ']') {
      if (cur_sec == sec_want && !key_done) sec_end_idx = i;
      cur_sec = utf::ascii_lower(trim(t.substr(1, t.size() - 2)));
      if (cur_sec == sec_want) sec_found = true;
      continue;
    }
    if (cur_sec == sec_want && key) {
      size_t eq = t.find('=');
      if (eq != std::string::npos && utf::ascii_lower(trim(t.substr(0, eq))) == key_want) {
        if (val) lines[i] = key_name + "=" + val_str;
        else lines.erase(lines.begin() + static_cast<ptrdiff_t>(i));
        key_done = true;
        break;
      }
    }
  }
  if (key && val && !key_done) {
    if (!sec_found) {
      lines.push_back("[" + sec_name + "]");
      lines.push_back(key_name + "=" + val_str);
    } else {
      lines.insert(lines.begin() + static_cast<ptrdiff_t>(sec_end_idx), key_name + "=" + val_str);
    }
  }
  std::error_code ec;
  fs::create_directories(wr_path.parent_path(), ec);
  std::ofstream ofs(wr_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) return 0;
  for (const auto& l : lines) ofs << l << "\r\n";
  return 1;
}

URN_MS_ABI BOOL k32_WritePrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR val, LPCSTR file) {
  std::u16string wapp  = app  ? utf::utf8_to_utf16(app)  : std::u16string{};
  std::u16string wkey  = key  ? utf::utf8_to_utf16(key)  : std::u16string{};
  std::u16string wval  = val  ? utf::utf8_to_utf16(val)  : std::u16string{};
  std::u16string wfile = file ? utf::utf8_to_utf16(file) : std::u16string{};
  return k32_WritePrivateProfileStringW(app ? wapp.c_str() : nullptr,
                                        key ? wkey.c_str() : nullptr,
                                        val ? wval.c_str() : nullptr,
                                        file ? wfile.c_str() : nullptr);
}

URN_MS_ABI BOOL k32_AllocConsole() { return 1; }
URN_MS_ABI BOOL k32_FreeConsole()  { return 1; }

uint16_t atom_from_ptr_a(LPCSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  return kernel::add_atom(s);
}
uint16_t atom_from_ptr_w(LPCWSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  return kernel::add_atom(utf::utf16_to_utf8(std::u16string_view(s, w16len(s))));
}

URN_MS_ABI WORD k32_AddAtomA(LPCSTR s)  { return atom_from_ptr_a(s); }
URN_MS_ABI WORD k32_AddAtomW(LPCWSTR s) { return atom_from_ptr_w(s); }
URN_MS_ABI WORD k32_FindAtomA(LPCSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  uint16_t a = kernel::find_atom(s);
  if (!a) cpu::set_last_error(kErrorFileNotFound);
  return a;
}
URN_MS_ABI WORD k32_FindAtomW(LPCWSTR s) {
  auto v = reinterpret_cast<uintptr_t>(s);
  if (v == 0) return 0;
  if (v < 0x10000ULL) return static_cast<uint16_t>(v);
  uint16_t a = kernel::find_atom(utf::utf16_to_utf8(std::u16string_view(s, w16len(s))));
  if (!a) cpu::set_last_error(kErrorFileNotFound);
  return a;
}
URN_MS_ABI DWORD k32_GetAtomNameA(WORD atom, LPSTR buf, int32_t size) {
  if (!buf || size <= 0) return 0;
  std::string s = kernel::get_atom_name(atom);
  if (s.empty()) { cpu::set_last_error(kErrorInvalidHandle); return 0; }
  size_t n = std::min<size_t>(s.size(), static_cast<size_t>(size - 1));
  std::memcpy(buf, s.data(), n);
  buf[n] = '\0';
  return static_cast<DWORD>(n);
}
URN_MS_ABI DWORD k32_GetAtomNameW(WORD atom, LPWSTR buf, int32_t size) {
  if (!buf || size <= 0) return 0;
  std::string s = kernel::get_atom_name(atom);
  if (s.empty()) { cpu::set_last_error(kErrorInvalidHandle); return 0; }
  std::u16string w = utf::utf8_to_utf16(s);
  size_t n = std::min<size_t>(w.size(), static_cast<size_t>(size - 1));
  std::memcpy(buf, w.data(), n * sizeof(char16_t));
  buf[n] = 0;
  return static_cast<DWORD>(n);
}
URN_MS_ABI WORD k32_DeleteAtom(WORD a) { kernel::delete_atom(a); return 0; }

URN_MS_ABI WORD  k32_GetSystemDefaultLangID() { return 0x0411u; }
URN_MS_ABI WORD  k32_GetUserDefaultLangID()   { return 0x0411u; }
URN_MS_ABI DWORD k32_GetProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def, LPSTR out, DWORD size) {
  return k32_GetPrivateProfileStringA(app, key, def, out, size, "win.ini");
}
URN_MS_ABI DWORD k32_GetShortPathNameA(LPCSTR src, LPSTR dst, DWORD cch) {
  if (!src) return 0;
  size_t n = std::strlen(src);
  if (!dst || cch <= n) return static_cast<DWORD>(n + 1);
  std::memcpy(dst, src, n + 1);
  return static_cast<DWORD>(n);
}
URN_MS_ABI DWORD k32_WinExec(LPCSTR, DWORD) { return 33u; }
URN_MS_ABI BOOL  k32_CreateProcessA(LPCSTR, LPSTR, void*, void*, BOOL, DWORD, void*, LPCSTR, void*, void*) {
  cpu::set_last_error(kErrorFileNotFound);
  return 0;
}

} // namespace

void register_k32_extra(Runtime& rt) {
  URN_REG_K32(rt, "CreateTimerQueue",               k32_CreateTimerQueue);
  URN_REG_K32(rt, "CreateTimerQueueTimer",          k32_CreateTimerQueueTimer);
  URN_REG_K32(rt, "ChangeTimerQueueTimer",          k32_ChangeTimerQueueTimer);
  URN_REG_K32(rt, "DeleteTimerQueueTimer",          k32_DeleteTimerQueueTimer);
  URN_REG_K32(rt, "RegisterWaitForSingleObject",    k32_RegisterWaitForSingleObject);
  URN_REG_K32(rt, "UnregisterWait",                 k32_UnregisterWait);
  URN_REG_K32(rt, "UnregisterWaitEx",               k32_UnregisterWaitEx);
  URN_REG_K32(rt, "SignalObjectAndWait",            k32_SignalObjectAndWait);
  URN_REG_K32(rt, "CreateWaitableTimerA",           k32_CreateWaitableTimerA);
  URN_REG_K32(rt, "OpenFileMappingW",               k32_OpenFileMappingW);
  URN_REG_K32(rt, "OpenThread",                     k32_OpenThread);
  URN_REG_K32(rt, "CreateToolhelp32Snapshot",       k32_CreateToolhelp32Snapshot);
  URN_REG_K32(rt, "Thread32First",                  k32_Thread32First);
  URN_REG_K32(rt, "Thread32Next",                   k32_Thread32Next);
  URN_REG_K32(rt, "K32GetProcessMemoryInfo",        k32_K32GetProcessMemoryInfo);
  URN_REG_K32(rt, "K32GetModuleBaseNameW",          k32_K32GetModuleBaseNameW);
  URN_REG_K32(rt, "K32GetProcessImageFileNameW",    k32_K32GetProcessImageFileNameW);
  URN_REG_K32(rt, "ReadProcessMemory",              k32_ReadProcessMemory);
  URN_REG_K32(rt, "GetProcessId",                   k32_GetProcessId);
  URN_REG_K32(rt, "GetExitCodeProcess",             k32_GetExitCodeProcess);
  URN_REG_K32(rt, "GetSystemPowerStatus",           k32_GetSystemPowerStatus);
  URN_REG_K32(rt, "GetLogicalProcessorInformation", k32_GetLogicalProcessorInformation);
  URN_REG_K32(rt, "GetComputerNameW",               k32_GetComputerNameW);
  URN_REG_K32(rt, "GetLogicalDrives",               k32_GetLogicalDrives);
  URN_REG_K32(rt, "GetDriveTypeW",                  k32_GetDriveTypeW);
  URN_REG_K32(rt, "DeleteVolumeMountPointW",        k32_DeleteVolumeMountPointW);
  URN_REG_K32(rt, "ExpandEnvironmentStringsW",      k32_ExpandEnvironmentStringsW);
  URN_REG_K32(rt, "GetEnvironmentVariableA",        k32_GetEnvironmentVariableA);
  URN_REG_K32(rt, "GetCurrentDirectoryA",           k32_GetCurrentDirectoryA);
  URN_REG_K32(rt, "GetSystemDirectoryA",            k32_GetSystemDirectoryA);
  URN_REG_K32(rt, "GetStartupInfoA",                k32_GetStartupInfoA);
  URN_REG_K32(rt, "GetFileAttributesA",             k32_GetFileAttributesA);
  URN_REG_K32(rt, "SetFileAttributesW",             k32_SetFileAttributesW);
  URN_REG_K32(rt, "SetFileTime",                    k32_SetFileTime);
  URN_REG_K32(rt, "GetTempFileNameW",               k32_GetTempFileNameW);
  URN_REG_K32(rt, "EnumSystemLocalesW",             k32_EnumSystemLocalesW);
  URN_REG_K32(rt, "GetVersionExW",                  k32_GetVersionExW);
  URN_REG_K32(rt, "HeapQueryInformation",           k32_HeapQueryInformation);
  URN_REG_K32(rt, "GlobalLock",                     k32_GlobalLock);
  URN_REG_K32(rt, "GlobalUnlock",                   k32_GlobalUnlock);
  URN_REG_K32(rt, "CancelIo",                       k32_CancelIo);
  URN_REG_K32(rt, "CancelIoEx",                     k32_CancelIoEx);
  URN_REG_K32(rt, "GetOverlappedResult",            k32_GetOverlappedResult);
  URN_REG_K32(rt, "PeekNamedPipe",                  k32_PeekNamedPipe);
  URN_REG_K32(rt, "ReadConsoleW",                   k32_ReadConsoleW);
  URN_REG_K32(rt, "GetConsoleCP",                   k32_GetConsoleCP);
  URN_REG_K32(rt, "SetConsoleCtrlHandler",          k32_SetConsoleCtrlHandler);
  URN_REG_K32(rt, "DebugBreak",                     k32_DebugBreak);
  URN_REG_K32(rt, "RtlUnwind",                      k32_RtlUnwind);
  URN_REG_K32(rt, "lstrcmpA",                       k32_lstrcmpA);
  URN_REG_K32(rt, "lstrcmpiA",                      k32_lstrcmpiA);
  URN_REG_K32(rt, "lstrcmpiW",                      k32_lstrcmpiW);
  URN_REG_K32(rt, "GetPrivateProfileStringW",       k32_GetPrivateProfileStringW);
  URN_REG_K32(rt, "GetPrivateProfileStringA",       k32_GetPrivateProfileStringA);
  URN_REG_K32(rt, "GetPrivateProfileIntW",          k32_GetPrivateProfileIntW);
  URN_REG_K32(rt, "GetPrivateProfileIntA",          k32_GetPrivateProfileIntA);
  URN_REG_K32(rt, "WritePrivateProfileStringW",     k32_WritePrivateProfileStringW);
  URN_REG_K32(rt, "WritePrivateProfileStringA",     k32_WritePrivateProfileStringA);
  URN_REG_K32(rt, "AllocConsole",                   k32_AllocConsole);
  URN_REG_K32(rt, "FreeConsole",                    k32_FreeConsole);
  URN_REG_K32(rt, "AddAtomA",                       k32_AddAtomA);
  URN_REG_K32(rt, "AddAtomW",                       k32_AddAtomW);
  URN_REG_K32(rt, "FindAtomA",                      k32_FindAtomA);
  URN_REG_K32(rt, "FindAtomW",                      k32_FindAtomW);
  URN_REG_K32(rt, "GetAtomNameA",                   k32_GetAtomNameA);
  URN_REG_K32(rt, "GetAtomNameW",                   k32_GetAtomNameW);
  URN_REG_K32(rt, "DeleteAtom",                     k32_DeleteAtom);
  URN_REG_K32(rt, "GlobalAddAtomA",                 k32_AddAtomA);
  URN_REG_K32(rt, "GlobalAddAtomW",                 k32_AddAtomW);
  URN_REG_K32(rt, "GlobalFindAtomA",                k32_FindAtomA);
  URN_REG_K32(rt, "GlobalFindAtomW",                k32_FindAtomW);
  URN_REG_K32(rt, "GlobalGetAtomNameA",             k32_GetAtomNameA);
  URN_REG_K32(rt, "GlobalGetAtomNameW",             k32_GetAtomNameW);
  URN_REG_K32(rt, "GlobalDeleteAtom",               k32_DeleteAtom);
  URN_REG_K32(rt, "GetSystemDefaultLangID",         k32_GetSystemDefaultLangID);
  URN_REG_K32(rt, "GetUserDefaultLangID",           k32_GetUserDefaultLangID);
  URN_REG_K32(rt, "GetProfileStringA",              k32_GetProfileStringA);
  URN_REG_K32(rt, "GetShortPathNameA",              k32_GetShortPathNameA);
  URN_REG_K32(rt, "GetLongPathNameA",               k32_GetShortPathNameA);
  URN_REG_K32(rt, "WinExec",                        k32_WinExec);
  URN_REG_K32(rt, "CreateProcessA",                 k32_CreateProcessA);
}

} // namespace urn::win32
