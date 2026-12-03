#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "win32/win32_types.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// 32-bit PE .rsrc Resource Lookup (FindResourceW / SizeofResource / LoadResource / LockResource)
// ---------------------------------------------------------------------------

struct RsrcEntryInfo {
  uint8_t* data = nullptr;
  uint32_t size = 0;
};

std::mutex g_rsrc_mtx;
std::vector<RsrcEntryInfo> g_rsrc_handles; // hResInfo = 0x20000 + idx * 4

bool match_rsrc_id_or_name(const uint8_t* rsrc_base, size_t rsrc_sz, uint32_t name_field, uint32_t query) {
  bool is_str_entry = (name_field & 0x80000000u) != 0;
  bool is_str_query = (query >= 0x10000u);
  if (is_str_entry != is_str_query) return false;
  if (!is_str_entry) return (name_field & 0xFFFFu) == (query & 0xFFFFu);

  uint32_t str_off = name_field & 0x7FFFFFFFu;
  if (str_off + 2 > rsrc_sz) return false;
  uint16_t len = 0;
  std::memcpy(&len, rsrc_base + str_off, 2);
  if (str_off + 2 + static_cast<size_t>(len) * 2 > rsrc_sz) return false;

  const auto* q = static_cast<const char16_t*>(p32(query));
  if (w16len(q) != len) return false;
  const auto* e = reinterpret_cast<const char16_t*>(rsrc_base + str_off + 2);
  for (uint16_t i = 0; i < len; ++i) {
    char16_t a = e[i], b = q[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char16_t>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char16_t>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

uint32_t find_rsrc_dir_child(const uint8_t* rsrc_base, size_t rsrc_sz, uint32_t dir_off,
                             uint32_t query, bool any_first) {
  if (dir_off + 16 > rsrc_sz) return 0xFFFFFFFFu;
  uint16_t n_named = 0, n_id = 0;
  std::memcpy(&n_named, rsrc_base + dir_off + 12, 2);
  std::memcpy(&n_id,    rsrc_base + dir_off + 14, 2);
  uint32_t total = static_cast<uint32_t>(n_named) + n_id;
  for (uint32_t i = 0; i < total; ++i) {
    size_t eoff = dir_off + 16 + static_cast<size_t>(i) * 8;
    if (eoff + 8 > rsrc_sz) break;
    uint32_t name_f = 0, off_f = 0;
    std::memcpy(&name_f, rsrc_base + eoff, 4);
    std::memcpy(&off_f,  rsrc_base + eoff + 4, 4);
    if (any_first || match_rsrc_id_or_name(rsrc_base, rsrc_sz, name_f, query)) {
      return off_f;
    }
  }
  return 0xFFFFFFFFu;
}

uint32_t w32_FindResourceW(const uint32_t* a, cpu::Guest32Regs*) {
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (!find_pe_rsrc_data(a[0], a[2], a[1], &data, &sz)) {
    cpu::set_last_error(1813); // ERROR_RESOURCE_TYPE_NOT_FOUND
    return 0;
  }
  std::lock_guard<std::mutex> lock(g_rsrc_mtx);
  uint32_t idx = static_cast<uint32_t>(g_rsrc_handles.size());
  g_rsrc_handles.push_back(RsrcEntryInfo{const_cast<uint8_t*>(data), sz});
  return 0x20000u + idx * 4u;
}

uint32_t w32_SizeofResource(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t h = a[1];
  if (h < 0x20000u) return 0;
  uint32_t idx = (h - 0x20000u) / 4u;
  std::lock_guard<std::mutex> lock(g_rsrc_mtx);
  return (idx < g_rsrc_handles.size()) ? g_rsrc_handles[idx].size : 0;
}

uint32_t w32_LoadResource(const uint32_t* a, cpu::Guest32Regs*) {
  return a[1]; // HGLOBAL == HRSRC handle
}

uint32_t w32_LockResource(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t h = a[0];
  if (h < 0x20000u) return 0;
  uint32_t idx = (h - 0x20000u) / 4u;
  std::lock_guard<std::mutex> lock(g_rsrc_mtx);
  return (idx < g_rsrc_handles.size()) ? to32(g_rsrc_handles[idx].data) : 0;
}

// ---------------------------------------------------------------------------
// 32-bit Threads (real pthread -> TEB32 -> call_guest32)
// ---------------------------------------------------------------------------

struct Thread32Launch {
  uint32_t start32 = 0;
  uint32_t param32 = 0;
  bool suspended = false;
  bool tid_ready = false;
  uint32_t tid = 0;
  bool signaled = false;
  std::mutex mtx;
  std::condition_variable cv;
};

std::mutex g_threads32_mtx;
std::unordered_map<void*, Thread32Launch*> g_threads32;
thread_local Thread32Launch* t_cur_thread32 = nullptr;

void* thread32_trampoline(void* raw) {
  auto* t = static_cast<Thread32Launch*>(raw);
  t_cur_thread32 = t;
  auto* teb64 = cpu::init_current_thread_teb();
  auto* teb32 = cpu::init_current_thread_teb32();
  Runtime::instance().init_thread_static_tls(teb64);
  {
    std::lock_guard<std::mutex> lock(t->mtx);
    t->tid = teb32->ClientIdUniqueThread;
    t->tid_ready = true;
  }
  t->cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(t->mtx);
    t->cv.wait(lock, [&]() { return !t->suspended; });
  }
  cpu::call_guest32(t->start32, &t->param32, 1);
  {
    std::lock_guard<std::mutex> lock(t->mtx);
    t->signaled = true;
  }
  t->cv.notify_all();
  cpu::cleanup_current_thread_teb32();
  return nullptr;
}

uint32_t w32_CreateThread(const uint32_t* a, cpu::Guest32Regs*) {
  auto* t = new Thread32Launch();
  t->start32 = a[2];
  t->param32 = a[3];
  t->suspended = (a[4] & 0x04u) != 0;
  {
    std::lock_guard<std::mutex> lock(g_threads32_mtx);
    g_threads32[t] = t;
  }
  pthread_t pt{};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int rc = pthread_create(&pt, &attr, thread32_trampoline, t);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    std::lock_guard<std::mutex> lock(g_threads32_mtx);
    g_threads32.erase(t);
    delete t;
    return 0;
  }
  {
    std::unique_lock<std::mutex> lock(t->mtx);
    t->cv.wait(lock, [&]() { return t->tid_ready; });
  }
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = t->tid;
  return wrap_h32(t);
}

uint32_t w32_ResumeThread(const uint32_t* a, cpu::Guest32Regs*) {
  Thread32Launch* t = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_threads32_mtx);
    auto it = g_threads32.find(unwrap_h32(a[0]));
    if (it != g_threads32.end()) t = it->second;
  }
  if (!t) return 0xFFFFFFFFu;
  uint32_t prev = 0;
  {
    std::lock_guard<std::mutex> lock(t->mtx);
    if (t->suspended) { prev = 1; t->suspended = false; }
  }
  t->cv.notify_all();
  return prev;
}

uint32_t w32_SuspendThread(const uint32_t* a, cpu::Guest32Regs*) {
  Thread32Launch* t = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_threads32_mtx);
    auto it = g_threads32.find(unwrap_h32(a[0]));
    if (it != g_threads32.end()) t = it->second;
  }
  if (!t) return 0;
  std::lock_guard<std::mutex> lock(t->mtx);
  uint32_t prev = t->suspended ? 1u : 0u;
  t->suspended = true;
  return prev;
}

uint32_t w32_ExitThread(const uint32_t* a, cpu::Guest32Regs*) {
  on_current_thread_exit(a[0]);
  cpu::cleanup_current_thread_teb32();
  if (t_cur_thread32) {
    {
      std::lock_guard<std::mutex> lock(t_cur_thread32->mtx);
      t_cur_thread32->signaled = true;
    }
    t_cur_thread32->cv.notify_all();
  }
  pthread_exit(nullptr);
}

uint32_t w32_OpenProcess(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t pid = a[2];
  if (pid == static_cast<uint32_t>(getpid())) return 0xFFFFFFFFu;
  cpu::set_last_error(5); // ERROR_ACCESS_DENIED
  return 0;
}

uint32_t w32_GetProcessAffinityMask(const uint32_t* a, cpu::Guest32Regs*) {
  unsigned cores = std::max(1u, std::thread::hardware_concurrency());
  uint32_t mask = (cores >= 32) ? 0xFFFFFFFFu : ((1u << cores) - 1u);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = mask;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = mask;
  return 1;
}

uint32_t w32_SetThreadAffinityMask(const uint32_t* a, cpu::Guest32Regs*) {
  return a[1] ? a[1] : 1u;
}

uint32_t w32_DuplicateHandle(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  *static_cast<uint32_t*>(p32(a[3])) = a[1];
  return 1;
}

uint32_t w32_GetPriorityClass(const uint32_t*, cpu::Guest32Regs*) { return 0x20; /* NORMAL_PRIORITY_CLASS */ }
uint32_t w32_SetPriorityClass(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_GetShortPathNameW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* src = static_cast<LPCWSTR>(p32(a[0]));
  uint32_t len = static_cast<uint32_t>(w16len(src));
  if (!a[1] || a[2] <= len) return len + 1;
  std::memcpy(p32(a[1]), src, (len + 1) * sizeof(char16_t));
  return len;
}
uint32_t w32_GetFullPathNameW(const uint32_t* a, cpu::Guest32Regs*) {
  // DWORD GetFullPathNameW(LPCWSTR lpFileName, DWORD nBufferLength, LPWSTR lpBuffer, LPWSTR* lpFilePart)
  using Fn = DWORD (URN_MS_ABI*)(LPCWSTR, DWORD, LPWSTR, LPWSTR*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFullPathNameW"));
  LPWSTR file_part64 = nullptr;
  DWORD r = fn ? fn(static_cast<LPCWSTR>(p32(a[0])), a[1], static_cast<LPWSTR>(p32(a[2])),
                    a[3] ? &file_part64 : nullptr) : 0;
  if (a[3]) {
    *static_cast<uint32_t*>(p32(a[3])) = file_part64 ? to32(file_part64) : 0;
  }
  return r;
}

uint32_t w32_FormatMessageW(const uint32_t* a, cpu::Guest32Regs*) {
  // DWORD FormatMessageW(DWORD flags, LPCVOID src, DWORD msg_id, DWORD lang, LPWSTR buf, DWORD size, va_list*)
  DWORD flags = a[0], msg_id = a[2], size = a[5];
  if (!a[4]) return 0;
  const char* desc = nullptr;
  switch (msg_id) {
    case 0:   desc = "The operation completed successfully."; break;
    case 2:   desc = "The system cannot find the file specified."; break;
    case 3:   desc = "The system cannot find the path specified."; break;
    case 5:   desc = "Access is denied."; break;
    case 32:  desc = "The process cannot access the file because it is being used by another process."; break;
    case 80:
    case 183: desc = "Cannot create a file when that file already exists."; break;
    default:  break;
  }
  char tmp[128];
  if (!desc) {
    std::snprintf(tmp, sizeof(tmp), "Win32 error %u", msg_id);
    desc = tmp;
  }
  std::u16string w = utf::utf8_to_utf16(desc);
  if (flags & 0x00000100u /*FORMAT_MESSAGE_ALLOCATE_BUFFER*/) {
    auto* out = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
    if (!out) return 0;
    std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
    *static_cast<uint32_t*>(p32(a[4])) = to32(out);
    return static_cast<uint32_t>(w.size());
  }
  if (size == 0) return 0;
  uint32_t copy = static_cast<uint32_t>(std::min<size_t>(w.size(), size - 1));
  auto* dst = static_cast<char16_t*>(p32(a[4]));
  std::memcpy(dst, w.data(), copy * sizeof(char16_t));
  dst[copy] = 0;
  return copy;
}

uint32_t w32_FormatMessageA(const uint32_t* a, cpu::Guest32Regs*) {
  DWORD flags = a[0], msg_id = a[2], size = a[5];
  if (!a[4]) return 0;
  char tmp[128];
  int len = std::snprintf(tmp, sizeof(tmp), "Win32 error %u", msg_id);
  if (flags & 0x00000100u) {
    auto* out = static_cast<char*>(low32_malloc(static_cast<size_t>(len) + 1));
    if (!out) return 0;
    std::memcpy(out, tmp, static_cast<size_t>(len) + 1);
    *static_cast<uint32_t*>(p32(a[4])) = to32(out);
    return static_cast<uint32_t>(len);
  }
  if (size == 0) return 0;
  uint32_t copy = static_cast<uint32_t>(std::min<size_t>(static_cast<size_t>(len), size - 1));
  auto* dst = static_cast<char*>(p32(a[4]));
  std::memcpy(dst, tmp, copy);
  dst[copy] = '\0';
  return copy;
}

uint32_t w32_GetLongPathNameW(const uint32_t* a, cpu::Guest32Regs*) {
  return w32_GetShortPathNameW(a, nullptr);
}
uint32_t w32_GetSystemDirectoryW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t s[] = u"C:\\Windows\\System32";
  uint32_t len = 19;
  if (!a[0] || a[1] <= len) return len + 1;
  std::memcpy(p32(a[0]), s, (len + 1) * sizeof(char16_t));
  return len;
}
uint32_t w32_GetWindowsDirectoryW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t s[] = u"C:\\Windows";
  uint32_t len = 10;
  if (!a[0] || a[1] <= len) return len + 1;
  std::memcpy(p32(a[0]), s, (len + 1) * sizeof(char16_t));
  return len;
}
uint32_t w32_GetDiskFreeSpaceExW(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t avail = 64ULL * 1024 * 1024 * 1024;
  uint64_t total = 256ULL * 1024 * 1024 * 1024;
  if (a[1]) std::memcpy(p32(a[1]), &avail, 8);
  if (a[2]) std::memcpy(p32(a[2]), &total, 8);
  if (a[3]) std::memcpy(p32(a[3]), &avail, 8);
  return 1;
}

// ---------------------------------------------------------------------------
// Handle-wrapping 32-bit adapters (FindFirstFile, Mutex, Semaphore, Wait, Registry, Shell)
// ---------------------------------------------------------------------------

uint32_t w32_FindFirstFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(LPCWSTR, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FindFirstFileW"));
  return wrap_h32(fn ? fn(static_cast<LPCWSTR>(p32(a[0])), p32(a[1])) : kInvalidHandle);
}
uint32_t w32_FindNextFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FindNextFileW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]))) : 0;
}
uint32_t w32_FindClose(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FindClose"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}

uint32_t w32_CreateEventA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, BOOL, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateEventW"));
  std::u16string wname = a[3] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[3]))) : std::u16string{};
  HANDLE h = fn ? fn(p32(a[0]), static_cast<BOOL>(a[1]), static_cast<BOOL>(a[2]),
                     a[3] ? wname.c_str() : nullptr) : nullptr;
  return wrap_h32(h);
}
uint32_t w32_CreateEventExW(const uint32_t* a, cpu::Guest32Regs*) {
  // HANDLE CreateEventExW(LPSECURITY_ATTRIBUTES, LPCWSTR lpName, DWORD dwFlags, DWORD dwDesiredAccess)
  using Fn = HANDLE (URN_MS_ABI *)(void*, BOOL, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateEventW"));
  BOOL manual_reset = (a[2] & 1u) ? 1 : 0;
  BOOL initial_state = (a[2] & 2u) ? 1 : 0;
  HANDLE h = fn ? fn(p32(a[0]), manual_reset, initial_state, static_cast<LPCWSTR>(p32(a[1]))) : nullptr;
  return wrap_h32(h);
}
uint32_t w32_CreateEventExA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, BOOL, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateEventW"));
  std::u16string wname = a[1] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[1]))) : std::u16string{};
  BOOL manual_reset = (a[2] & 1u) ? 1 : 0;
  BOOL initial_state = (a[2] & 2u) ? 1 : 0;
  HANDLE h = fn ? fn(p32(a[0]), manual_reset, initial_state, a[1] ? wname.c_str() : nullptr) : nullptr;
  return wrap_h32(h);
}
uint32_t w32_CreateMutexA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateMutexW"));
  std::u16string wname = a[2] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[2]))) : std::u16string{};
  HANDLE h = fn ? fn(p32(a[0]), static_cast<BOOL>(a[1]), a[2] ? wname.c_str() : nullptr) : nullptr;
  cpu::set_last_error(0);
  return wrap_h32(h);
}
uint32_t w32_CreateSemaphoreA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, LONG, LONG, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateSemaphoreW"));
  std::u16string wname = a[3] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[3]))) : std::u16string{};
  HANDLE h = fn ? fn(p32(a[0]), static_cast<LONG>(a[1]), static_cast<LONG>(a[2]),
                     a[3] ? wname.c_str() : nullptr) : nullptr;
  return wrap_h32(h);
}
uint32_t w32_CreateFileMappingA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(HANDLE, void*, DWORD, DWORD, DWORD, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateFileMappingW"));
  std::u16string wname = a[5] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[5]))) : std::u16string{};
  HANDLE h = fn ? fn(unwrap_h32(a[0]), p32(a[1]), a[2], a[3], a[4], a[5] ? wname.c_str() : nullptr) : nullptr;
  return wrap_h32(h);
}
uint32_t w32_CreateDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateDirectoryW"));
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  return fn ? static_cast<uint32_t>(fn(w.c_str(), p32(a[1]))) : 0;
}
uint32_t w32_RemoveDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "RemoveDirectoryW"));
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  return fn ? static_cast<uint32_t>(fn(w.c_str())) : 0;
}
uint32_t w32_MoveFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, LPCWSTR, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MoveFileExW"));
  std::u16string s = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  std::u16string d = utf::utf8_to_utf16(static_cast<const char*>(p32(a[1])));
  return fn ? static_cast<uint32_t>(fn(s.c_str(), d.c_str(), 1)) : 0;
}
uint32_t w32_CopyFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, LPCWSTR, BOOL);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CopyFileW"));
  std::u16string s = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  std::u16string d = utf::utf8_to_utf16(static_cast<const char*>(p32(a[1])));
  return fn ? static_cast<uint32_t>(fn(s.c_str(), d.c_str(), static_cast<BOOL>(a[2]))) : 0;
}

uint32_t w32_CreateMutexW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, BOOL, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateMutexW"));
  HANDLE h = fn ? fn(p32(a[0]), static_cast<BOOL>(a[1]), static_cast<LPCWSTR>(p32(a[2]))) : nullptr;
  cpu::set_last_error(0); // fresh mutex, not ERROR_ALREADY_EXISTS
  return wrap_h32(h);
}
uint32_t w32_ReleaseMutex(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "ReleaseMutex"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 0;
}
uint32_t w32_CreateSemaphoreW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(void*, LONG, LONG, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateSemaphoreW"));
  return wrap_h32(fn ? fn(p32(a[0]), static_cast<LONG>(a[1]), static_cast<LONG>(a[2]), static_cast<LPCWSTR>(p32(a[3]))) : nullptr);
}
uint32_t w32_CreateSemaphoreExW(const uint32_t* a, cpu::Guest32Regs*) {
  return w32_CreateSemaphoreW(a, nullptr);
}
uint32_t w32_ReleaseSemaphore(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, LONG, LONG*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "ReleaseSemaphore"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<LONG>(a[1]), static_cast<LONG*>(p32(a[2])))) : 0;
}
uint32_t w32_WaitForMultipleObjects(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = DWORD (URN_MS_ABI *)(DWORD, const HANDLE*, BOOL, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "WaitForMultipleObjects"));
  if (!fn || a[0] == 0 || a[0] > 64) return 0xFFFFFFFFu;
  HANDLE h64[64]{};
  const auto* h32 = static_cast<const uint32_t*>(p32(a[1]));
  for (uint32_t i = 0; i < a[0]; ++i) h64[i] = unwrap_h32(h32[i]);
  return fn(a[0], h64, static_cast<BOOL>(a[2]), a[3]);
}

uint32_t w32_GlobalMemoryStatus(const uint32_t* a, cpu::Guest32Regs*) {
  struct MEMORYSTATUS32 {
    uint32_t dwLength, dwMemoryLoad, dwTotalPhys, dwAvailPhys, dwTotalPageFile, dwAvailPageFile, dwTotalVirtual, dwAvailVirtual;
  };
  auto* ms = static_cast<MEMORYSTATUS32*>(p32(a[0]));
  if (!ms) return 0;
  struct sysinfo si{};
  sysinfo(&si);
  uint64_t tot = static_cast<uint64_t>(si.totalram) * si.mem_unit;
  uint64_t avl = static_cast<uint64_t>(si.freeram) * si.mem_unit;
  ms->dwLength = sizeof(MEMORYSTATUS32);
  ms->dwMemoryLoad = tot ? static_cast<uint32_t>(((tot - avl) * 100) / tot) : 25;
  ms->dwTotalPhys = static_cast<uint32_t>(std::min<uint64_t>(tot, 0x7FFFFFFFu));
  ms->dwAvailPhys = static_cast<uint32_t>(std::min<uint64_t>(avl, 0x7FFFFFFFu));
  ms->dwTotalPageFile = ms->dwTotalPhys;
  ms->dwAvailPageFile = ms->dwAvailPhys;
  ms->dwTotalVirtual = 0x7FFE0000u;
  ms->dwAvailVirtual = 0x60000000u;
  return 0;
}

uint32_t w32_GetDriveTypeW(const uint32_t*, cpu::Guest32Regs*) { return 3; /* DRIVE_FIXED */ }

uint32_t w32_SetEndOfFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetEndOfFile"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 1;
}
uint32_t w32_FlushFileBuffers(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FlushFileBuffers"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 1;
}
uint32_t w32_GetFileSizeEx(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, int64_t*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileSizeEx"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<int64_t*>(p32(a[1])))) : 0;
}
uint32_t w32_SetFilePointerEx(const uint32_t* a, cpu::Guest32Regs*) {
  // SetFilePointerEx(HANDLE h, LARGE_INTEGER dist [lo=a[1], hi=a[2]], PLARGE_INTEGER newPos=a[3], DWORD method=a[4]) -> 5 uint32_t slots (20 bytes)!
  int64_t dist = static_cast<int64_t>((static_cast<uint64_t>(a[2]) << 32) | a[1]);
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, int64_t, int64_t*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetFilePointerEx"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), dist, static_cast<int64_t*>(p32(a[3])), a[4])) : 0;
}
uint32_t w32_GetFileInformationByHandle(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileInformationByHandle"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]))) : 0;
}
uint32_t w32_GetFileTime(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*, void*, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileTime"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), p32(a[2]), p32(a[3]))) : 0;
}
uint32_t w32_SetFileTime(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, const void*, const void*, const void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetFileTime"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), p32(a[2]), p32(a[3]))) : 1;
}
uint32_t w32_GetStringTypeA(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL GetStringTypeA(LCID, DWORD dwInfoType, LPCSTR lpSrcStr, int cchSrc, LPWORD lpCharType)
  if (!a[2] || !a[4]) return 0;
  const char* s = static_cast<const char*>(p32(a[2]));
  int32_t n = static_cast<int32_t>(a[3]);
  if (n < 0) n = static_cast<int32_t>(std::strlen(s)) + 1;
  std::u16string w = utf::utf8_to_utf16(std::string_view(s, static_cast<size_t>(n)));
  using Fn = BOOL (URN_MS_ABI *)(DWORD, LPCWSTR, int32_t, WORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetStringTypeW"));
  return fn ? static_cast<uint32_t>(fn(a[1], w.c_str(), static_cast<int32_t>(w.size()), static_cast<WORD*>(p32(a[4])))) : 1;
}

uint32_t w32_LCMapStringA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  const char* src = static_cast<const char*>(p32(a[2]));
  int32_t n = static_cast<int32_t>(a[3]);
  if (n < 0) n = static_cast<int32_t>(std::strlen(src)) + 1;
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return static_cast<uint32_t>(n);
  int32_t copy = std::min<int32_t>(n, static_cast<int32_t>(a[5]));
  auto* dst = static_cast<char*>(p32(a[4]));
  for (int32_t i = 0; i < copy; ++i) {
    char c = src[i];
    if ((a[1] & 0x100u) && c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if ((a[1] & 0x200u) && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    dst[i] = c;
  }
  return static_cast<uint32_t>(copy);
}

uint32_t w32_GetTempPathA(const uint32_t* a, cpu::Guest32Regs*) {
  const char tmp[] = "C:\\Temp\\";
  if (a[1] && a[0] > 8) { std::memcpy(p32(a[1]), tmp, 9); return 8; }
  return 9;
}

uint32_t w32_MulDiv(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t num = static_cast<int32_t>(a[0]);
  int32_t mul = static_cast<int32_t>(a[1]);
  int32_t den = static_cast<int32_t>(a[2]);
  if (den == 0) return 0xFFFFFFFFu;
  int64_t prod = static_cast<int64_t>(num) * static_cast<int64_t>(mul);
  int64_t res = (prod >= 0) ? ((prod + (std::abs(static_cast<int64_t>(den)) / 2)) / den)
                            : ((prod - (std::abs(static_cast<int64_t>(den)) / 2)) / den);
  return static_cast<uint32_t>(static_cast<int32_t>(res));
}

uint32_t w32_SetHandleCount(const uint32_t* a, cpu::Guest32Regs*) { return a[0]; }
uint32_t w32_GetEnvironmentStringsA(const uint32_t*, cpu::Guest32Regs*) {
  static const char kEnv[] = "OS=Windows_NT\0USERPROFILE=C:\\Users\\urn\0TEMP=C:\\Temp\0TMP=C:\\Temp\0";
  auto* p = static_cast<char*>(low32_calloc(1, sizeof(kEnv) + 2));
  std::memcpy(p, kEnv, sizeof(kEnv));
  return to32(p);
}
uint32_t w32_FreeEnvironmentStringsA(const uint32_t* a, cpu::Guest32Regs*) {
  low32_free(p32(a[0]));
  return 1;
}
uint32_t w32_HeapValidate(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_SetStdHandle(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t w32_SetHandleInformation(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_GetConsoleOutputCP(const uint32_t*, cpu::Guest32Regs*) { return 65001; }

uint32_t w32_GetTempPathW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t tmp[] = u"C:\\Temp\\";
  uint32_t len = 8;
  if (a[1] && a[0] > len) {
    std::memcpy(p32(a[1]), tmp, (len + 1) * sizeof(char16_t));
    return len;
  }
  return len + 1;
}

uint32_t w32_RegOpenKeyExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegOpenKeyExW"));
  HANDLE out64 = nullptr;
  // Sign-extend HKEY_CURRENT_USER (0x80000001) -> 0xFFFFFFFF80000001ULL for 64-bit advapi32_reg
  HANDLE hkey = (a[0] >= 0x80000000u)
      ? reinterpret_cast<HANDLE>(static_cast<uintptr_t>(static_cast<int32_t>(a[0])))
      : unwrap_h32(a[0]);
  LONG rc = fn ? fn(hkey, static_cast<LPCWSTR>(p32(a[1])), a[2], a[3], &out64) : 2;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = wrap_h32(out64);
  return static_cast<uint32_t>(rc);
}
uint32_t w32_RegQueryValueExW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = LONG (URN_MS_ABI *)(HANDLE, LPCWSTR, DWORD*, DWORD*, BYTE*, DWORD*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "RegQueryValueExW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<LPCWSTR>(p32(a[1])),
                                       static_cast<DWORD*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])),
                                       static_cast<BYTE*>(p32(a[4])), static_cast<DWORD*>(p32(a[5]))))
            : 2;
}
uint32_t w32_RegCloseKey(const uint32_t* a, cpu::Guest32Regs*) {
  release_h32(a[0]);
  return 0;
}

uint32_t w32_CommandLineToArgvW(const uint32_t* a, cpu::Guest32Regs*) {
  std::u16string cmd = a[0] ? std::u16string(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))
                            : u"C:\\Game\\Game.exe";
  std::vector<std::u16string> args;
  size_t i = 0;
  while (i < cmd.size()) {
    while (i < cmd.size() && (cmd[i] == u' ' || cmd[i] == u'\t')) ++i;
    if (i >= cmd.size()) break;
    std::u16string tok;
    bool in_q = false;
    while (i < cmd.size()) {
      char16_t c = cmd[i++];
      if (c == u'"') { in_q = !in_q; continue; }
      if (!in_q && (c == u' ' || c == u'\t')) break;
      tok.push_back(c);
    }
    args.push_back(std::move(tok));
  }
  if (args.empty()) args.push_back(u"C:\\Game\\Game.exe");
  size_t ptr_bytes = (args.size() + 1) * sizeof(uint32_t);
  size_t str_chars = 0;
  for (const auto& s : args) str_chars += s.size() + 1;
  auto* blk = static_cast<uint8_t*>(low32_calloc(1, ptr_bytes + str_chars * sizeof(char16_t)));
  auto* argv = reinterpret_cast<uint32_t*>(blk);
  auto* dst = reinterpret_cast<char16_t*>(blk + ptr_bytes);
  for (size_t k = 0; k < args.size(); ++k) {
    argv[k] = to32(dst);
    std::memcpy(dst, args[k].data(), args[k].size() * sizeof(char16_t));
    dst[args[k].size()] = 0;
    dst += args[k].size() + 1;
  }
  if (a[1]) *static_cast<int32_t*>(p32(a[1])) = static_cast<int32_t>(args.size());
  return to32(blk);
}

uint32_t w32_GetThreadTimes(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*, void*, void*, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetThreadTimes"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), p32(a[2]), p32(a[3]), p32(a[4]))) : 1;
}

// 32-bit SLIST_HEADER (8 bytes: uint32_t Next; uint16_t Depth; uint16_t Sequence)
std::mutex g_slist32_mtx;

uint32_t w32_InitializeSListHead(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) std::memset(p32(a[0]), 0, 8);
  return 0;
}
uint32_t w32_InterlockedPushEntrySList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::lock_guard<std::mutex> lock(g_slist32_mtx);
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  auto* ent = static_cast<uint32_t*>(p32(a[1]));
  uint32_t prev = hdr[0];
  ent[0] = prev;
  hdr[0] = a[1];
  uint16_t depth = static_cast<uint16_t>(hdr[1] & 0xFFFFu) + 1;
  uint16_t seq   = static_cast<uint16_t>(hdr[1] >> 16) + 1;
  hdr[1] = static_cast<uint32_t>(depth) | (static_cast<uint32_t>(seq) << 16);
  return prev;
}
uint32_t w32_InterlockedPopEntrySList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::lock_guard<std::mutex> lock(g_slist32_mtx);
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  uint32_t first = hdr[0];
  if (!first) return 0;
  hdr[0] = *static_cast<uint32_t*>(p32(first));
  uint16_t depth = static_cast<uint16_t>(hdr[1] & 0xFFFFu);
  if (depth > 0) --depth;
  uint16_t seq = static_cast<uint16_t>(hdr[1] >> 16) + 1;
  hdr[1] = static_cast<uint32_t>(depth) | (static_cast<uint32_t>(seq) << 16);
  return first;
}
uint32_t w32_InterlockedFlushSList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::lock_guard<std::mutex> lock(g_slist32_mtx);
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  uint32_t first = hdr[0];
  hdr[0] = 0;
  hdr[1] = (hdr[1] & 0xFFFF0000u);
  return first;
}
uint32_t w32_QueryDepthSList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  return hdr[1] & 0xFFFFu;
}

uint32_t w32_IsDBCSLeadByte(const uint32_t* a, cpu::Guest32Regs*) {
  // CP932 Shift-JIS lead bytes if locale is ja-JP, else 0
  uint8_t c = static_cast<uint8_t>(a[0] & 0xFFu);
  return ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) ? 1u : 0u;
}

std::mutex g_atoms32_mtx;
std::unordered_map<std::string, uint16_t> g_atoms32;
uint16_t g_next_atom32_k = 0xC001;

uint32_t w32_GlobalAddAtomW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::string s = utf::ascii_lower(utf::utf16_to_utf8(
      std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))));
  std::lock_guard<std::mutex> lock(g_atoms32_mtx);
  if (auto it = g_atoms32.find(s); it != g_atoms32.end()) return it->second;
  uint16_t id = g_next_atom32_k++;
  g_atoms32[s] = id;
  return id;
}
uint32_t w32_GlobalDeleteAtom(const uint32_t* a, cpu::Guest32Regs*) {
  uint16_t id = static_cast<uint16_t>(a[0] & 0xFFFFu);
  std::lock_guard<std::mutex> lock(g_atoms32_mtx);
  std::erase_if(g_atoms32, [&](const auto& kv) { return kv.second == id; });
  return 0;
}

uint32_t w32_GetProcessHeaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] >= 1 && a[1]) *static_cast<uint32_t*>(p32(a[1])) = cpu::get_process_peb32()->ProcessHeap;
  return 1;
}

uint32_t w32_MoveFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, LPCWSTR, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MoveFileExW"));
  return fn ? static_cast<uint32_t>(fn(static_cast<LPCWSTR>(p32(a[0])), static_cast<LPCWSTR>(p32(a[1])), 1)) : 0;
}

uint32_t w32_DeleteFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "DeleteFileW"));
  return fn ? static_cast<uint32_t>(fn(w.c_str())) : 0;
}

uint32_t w32_GetVolumeInformationW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1] && a[2] > 3) std::memcpy(p32(a[1]), u"URN", 8);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0x12345678u;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 255;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 0x00000003u; // CASE_PRESERVED_NAMES | UNICODE_ON_DISK
  if (a[6] && a[7] > 4) std::memcpy(p32(a[6]), u"NTFS", 10);
  return 1;
}

uint32_t w32_GetDateFormatW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t d[] = u"2026/01/01";
  int32_t need = 11;
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return static_cast<uint32_t>(need);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[5]) - 1, 10);
  std::memcpy(p32(a[4]), d, static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[4]))[copy] = 0;
  return static_cast<uint32_t>(copy + 1);
}

uint32_t w32_GetTimeFormatW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t t[] = u"12:00:00";
  int32_t need = 9;
  if (!a[4] || static_cast<int32_t>(a[5]) == 0) return static_cast<uint32_t>(need);
  int32_t copy = std::min<int32_t>(static_cast<int32_t>(a[5]) - 1, 8);
  std::memcpy(p32(a[4]), t, static_cast<size_t>(copy) * 2);
  static_cast<char16_t*>(p32(a[4]))[copy] = 0;
  return static_cast<uint32_t>(copy + 1);
}

uint32_t w32_GetTempFileNameW(const uint32_t* a, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_seq{1};
  uint32_t id = a[2] ? a[2] : s_seq.fetch_add(1);
  std::string dir = a[0] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[0])), w16len(static_cast<LPCWSTR>(p32(a[0]))))) : "C:\\Temp\\";
  std::string pfx = a[1] ? utf::utf16_to_utf8(std::u16string_view(static_cast<LPCWSTR>(p32(a[1])), w16len(static_cast<LPCWSTR>(p32(a[1]))))) : "urn";
  if (!dir.empty() && dir.back() != '\\') dir.push_back('\\');
  char num[16];
  std::snprintf(num, sizeof(num), "%04X.tmp", id & 0xFFFFu);
  std::u16string full = utf::utf8_to_utf16(dir + pfx.substr(0, 3) + num);
  if (a[3]) {
    std::memcpy(p32(a[3]), full.data(), (full.size() + 1) * sizeof(char16_t));
  }
  return id;
}

uint32_t w32_CreateFileMappingW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(HANDLE, void*, DWORD, DWORD, DWORD, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateFileMappingW"));
  return wrap_h32(fn ? fn(unwrap_h32(a[0]), p32(a[1]), a[2], a[3], a[4], static_cast<LPCWSTR>(p32(a[5]))) : nullptr);
}

std::mutex g_views32_mtx;
std::unordered_map<uint32_t, size_t> g_views32;

uint32_t w32_MapViewOfFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = void* (URN_MS_ABI *)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MapViewOfFile"));
  void* view64 = fn ? fn(unwrap_h32(a[0]), a[1], a[2], a[3], a[4]) : nullptr;
  if (!view64) return 0;
  if (is_low32_ptr(view64)) return to32(view64);
  size_t sz = a[4] ? static_cast<size_t>(a[4]) : 65536u;
  void* low = alloc_low32_pages(sz, 0, PROT_READ | PROT_WRITE);
  if (low) {
    std::memcpy(low, view64, sz);
    std::lock_guard<std::mutex> lock(g_views32_mtx);
    g_views32[to32(low)] = sz;
  }
  return to32(low);
}

uint32_t w32_UnmapViewOfFile(const uint32_t* a, cpu::Guest32Regs*) {
  std::lock_guard<std::mutex> lock(g_views32_mtx);
  if (auto it = g_views32.find(a[0]); it != g_views32.end()) {
    munmap(p32(a[0]), it->second);
    g_views32.erase(it);
    return 1;
  }
  return 1;
}

uint32_t w32_GetConsoleCP(const uint32_t*, cpu::Guest32Regs*) { return 65001; }
uint32_t w32_HeapCompact(const uint32_t*, cpu::Guest32Regs*) { return 65536; }
uint32_t w32_HeapQueryInformation(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2] && a[3] >= 4) *static_cast<uint32_t*>(p32(a[2])) = 0;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 4;
  return 1;
}

uint32_t w32_CoCreateInstance(const uint32_t* a, cpu::Guest32Regs*) {
  // HRESULT CoCreateInstance(REFCLSID rclsid, LPUNKNOWN, DWORD dwClsContext, REFIID riid, LPVOID* ppv)
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
  if (a[0]) {
    const auto* g = static_cast<const uint32_t*>(p32(a[0]));
    // CLSID_FilterGraph = {e436ebb3-524f-11ce-9f53-0020af0ba770}
    if (g[0] == 0xe436ebb3u && (g[1] & 0xFFFFu) == 0x524fu) {
      return create_dshow_filter_graph32(a[3], a[4]);
    }
    URN_INFO("ole32", "CoCreateInstance(32) CLSID={%08x-%04x-%04x-...} -> REGDB_E_CLASSNOTREG",
             g[0], g[1] & 0xFFFFu, g[1] >> 16);
  }
  return 0x80040154u; // REGDB_E_CLASSNOTREG
}

uint32_t w32_GetModuleHandleExW(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule)
  // Must write strictly 4 bytes into phModule (64-bit HMODULE* would clobber 4 bytes on the 32-bit stack!).
  uint32_t flags = a[0];
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  pe::LoadedModule* mod = nullptr;
  if (flags & 4u /*GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS*/) {
    mod = Runtime::instance().find_module_containing_address(a[1]);
  } else if (!a[1]) {
    mod = Runtime::instance().main_module();
  } else {
    auto* ws = static_cast<LPCWSTR>(p32(a[1]));
    std::string nm = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
    mod = Runtime::instance().find_loaded_module(nm);
  }
  if (!mod) {
    cpu::set_last_error(kErrorModNotFound);
    return 0;
  }
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(mod->base);
  return 1;
}

uint32_t w32_CoGetContextToken(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x00C07001u;
  return 0; // S_OK
}

uint32_t w32_CoTaskMemAlloc(const uint32_t* a, cpu::Guest32Regs*) {
  return to32(low32_malloc(a[0]));
}
uint32_t w32_CoTaskMemFree(const uint32_t* a, cpu::Guest32Regs*) {
  low32_free(p32(a[0]));
  return 0;
}
uint32_t w32_SHGetKnownFolderPath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0x80070057u;
  const auto* g = static_cast<const uint32_t*>(p32(a[0]));
  std::string win_path = "C:\\Users\\urn\\AppData\\Local";
  if (g) {
    if (g[0] == 0x3EB685DBu) win_path = "C:\\Users\\urn\\AppData\\Roaming";
    else if (g[0] == 0xA520A1A4u) win_path = "C:\\Users\\urn\\AppData\\LocalLow";
    else if (g[0] == 0xFDD39AD0u) win_path = "C:\\Users\\urn\\Documents";
    else if (g[0] == 0xFD228CB7u) win_path = "C:\\Windows\\Fonts";
  }
  std::u16string w = utf::utf8_to_utf16(win_path);
  auto* out = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
  std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
  *static_cast<uint32_t*>(p32(a[3])) = to32(out);
  return 0; // S_OK
}

uint32_t w32_SHGetSpecialFolderPathW(const uint32_t* a, cpu::Guest32Regs*) {
  // BOOL SHGetSpecialFolderPathW(HWND, LPWSTR pszPath, int csidl, BOOL fCreate)
  if (!a[1]) return 0;
  using Fn = LONG (URN_MS_ABI *)(HANDLE, int32_t, HANDLE, DWORD, LPWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("shell32.dll", "SHGetFolderPathW"));
  return (fn && fn(nullptr, static_cast<int32_t>(a[2]), nullptr, 0, static_cast<LPWSTR>(p32(a[1]))) == 0) ? 1u : 0u;
}

uint32_t w32_SHGetSpecialFolderLocation(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* idl = static_cast<uint32_t*>(low32_calloc(2, sizeof(uint32_t)));
  idl[0] = 0x5049444Cu; // 'PIDL'
  idl[1] = a[1];        // csidl
  *static_cast<uint32_t*>(p32(a[2])) = to32(idl);
  return 0; // S_OK
}

uint32_t w32_SHGetPathFromIDListW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  const auto* idl = static_cast<const uint32_t*>(p32(a[0]));
  int32_t csidl = (idl[0] == 0x5049444Cu) ? static_cast<int32_t>(idl[1]) : 0x05;
  using Fn = LONG (URN_MS_ABI *)(HANDLE, int32_t, HANDLE, DWORD, LPWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("shell32.dll", "SHGetFolderPathW"));
  return (fn && fn(nullptr, csidl, nullptr, 0, static_cast<LPWSTR>(p32(a[1]))) == 0) ? 1u : 0u;
}

uint32_t w32_CryptAcquireContextW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = 0x00C87001u;
  return 1;
}
uint32_t w32_CryptReleaseContext(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_CryptGenRandom(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, BYTE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptGenRandom"));
  return fn ? static_cast<uint32_t>(fn(nullptr, a[1], static_cast<BYTE*>(p32(a[2])))) : 0;
}
uint32_t w32_CryptCreateHash(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, HANDLE, DWORD, HANDLE*);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptCreateHash"));
  HANDLE h64 = nullptr;
  BOOL ok = fn ? fn(nullptr, a[1], nullptr, a[3], &h64) : 0;
  if (ok && a[4]) *static_cast<uint32_t*>(p32(a[4])) = wrap_h32(h64);
  return static_cast<uint32_t>(ok);
}
uint32_t w32_CryptHashData(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, const BYTE*, DWORD, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptHashData"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<const BYTE*>(p32(a[1])), a[2], a[3])) : 0;
}
uint32_t w32_CryptGetHashParam(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, BYTE*, DWORD*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptGetHashParam"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1], static_cast<BYTE*>(p32(a[2])), static_cast<DWORD*>(p32(a[3])), a[4])) : 0;
}
uint32_t w32_CryptDestroyHash(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("advapi32.dll", "CryptDestroyHash"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}

uint32_t w32_timeGetDevCaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] < 8) return 11; // MMSYSERR_INVALPARAM
  auto* caps = static_cast<uint32_t*>(p32(a[0]));
  caps[0] = 1;       // wPeriodMin = 1 ms
  caps[1] = 1000000; // wPeriodMax = 1000000 ms
  return 0;          // TIMERR_NOERROR
}

uint32_t w32_WNetGetUniversalNameW(const uint32_t*, cpu::Guest32Regs*) {
  return 2250u; // ERROR_NOT_CONNECTED (local drive, not a Windows SMB network share)
}

uint32_t w32_DragAcceptFiles(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t w32_PathFileExistsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string wp = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  std::error_code ec;
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  return std::filesystem::exists(hp, ec) ? 1u : 0u;
}

uint32_t w32_PathIsDirectoryW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string wp = utf::utf16_to_utf8(std::u16string_view(ws, w16len(ws)));
  std::error_code ec;
  auto hp = Runtime::instance().vfs.to_host_path(wp);
  return std::filesystem::is_directory(hp, ec) ? 16u /*FILE_ATTRIBUTE_DIRECTORY*/ : 0u;
}

uint32_t w32_PathFindFileNameW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  size_t len = w16len(ws);
  size_t pos = 0;
  for (size_t i = 0; i < len; ++i) {
    if (ws[i] == u'\\' || ws[i] == u'/') pos = i + 1;
  }
  return a[0] + static_cast<uint32_t>(pos * sizeof(char16_t));
}

uint32_t w32_GetFileVersionInfoSizeW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  auto* mod = Runtime::instance().main_module();
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (mod && find_pe_rsrc_data(to32(mod->base), 16 /*RT_VERSION*/, 1, &data, &sz)) {
    return sz;
  }
  return 0;
}

uint32_t w32_GetFileVersionInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  auto* mod = Runtime::instance().main_module();
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (mod && a[3] && find_pe_rsrc_data(to32(mod->base), 16 /*RT_VERSION*/, 1, &data, &sz)) {
    std::memcpy(p32(a[3]), data, std::min<uint32_t>(a[2], sz));
    return 1;
  }
  return 0;
}

uint32_t w32_VerQueryValueW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || !a[2] || !a[3]) return 0;
  auto* sub = static_cast<LPCWSTR>(p32(a[1]));
  std::string s = utf::utf16_to_utf8(std::u16string_view(sub, w16len(sub)));
  if (s == "\\") {
    // VS_FIXEDFILEINFO sits right after "VS_VERSION_INFO\0" header (aligned to 4 bytes, offset 40)
    const auto* blk = static_cast<const uint8_t*>(p32(a[0]));
    for (size_t off = 32; off + 52 <= 128; off += 4) {
      uint32_t sig = 0;
      std::memcpy(&sig, blk + off, 4);
      if (sig == 0xFEEF04BDu) {
        *static_cast<uint32_t*>(p32(a[2])) = a[0] + static_cast<uint32_t>(off);
        *static_cast<uint32_t*>(p32(a[3])) = 52;
        return 1;
      }
    }
  }
  return 0;
}

} // namespace

bool find_pe_rsrc_data(uint32_t hmod32, uint32_t type_id, uint32_t name_id,
                       const uint8_t** out_data, uint32_t* out_size) {
  auto* mod = Runtime::instance().find_module_by_handle(p32(hmod32));
  if (!mod || mod->is_synthetic || !mod->base) return false;
  uint32_t pe_off = 0;
  std::memcpy(&pe_off, mod->base + 0x3C, 4);
  size_t dd_off = pe_off + 24 + (mod->is_64bit ? 112u : 96u);
  uint32_t rsrc_rva = 0, rsrc_sz = 0;
  std::memcpy(&rsrc_rva, mod->base + dd_off + 2 * 8, 4);
  std::memcpy(&rsrc_sz,  mod->base + dd_off + 2 * 8 + 4, 4);
  if (!rsrc_rva || rsrc_rva + rsrc_sz > mod->mapped_size) return false;

  const uint8_t* rbase = mod->base + rsrc_rva;
  uint32_t t_off = find_rsrc_dir_child(rbase, rsrc_sz, 0, type_id, false);
  if (t_off == 0xFFFFFFFFu || !(t_off & 0x80000000u)) return false;
  uint32_t n_off = find_rsrc_dir_child(rbase, rsrc_sz, t_off & 0x7FFFFFFFu, name_id, false);
  if (n_off == 0xFFFFFFFFu || !(n_off & 0x80000000u)) return false;
  uint32_t l_off = find_rsrc_dir_child(rbase, rsrc_sz, n_off & 0x7FFFFFFFu, 0, true);
  if (l_off == 0xFFFFFFFFu || (l_off & 0x80000000u)) return false;
  if (l_off + 16 > rsrc_sz) return false;

  uint32_t data_rva = 0, data_sz = 0;
  std::memcpy(&data_rva, rbase + l_off + 0, 4);
  std::memcpy(&data_sz,  rbase + l_off + 4, 4);
  if (data_rva + data_sz > mod->mapped_size) return false;

  if (out_data) *out_data = mod->base + data_rva;
  if (out_size) *out_size = data_sz;
  return true;
}

bool wait_thread32_handle(void* raw_handle, uint32_t timeout_ms, uint32_t* out_result) {
  Thread32Launch* t = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_threads32_mtx);
    auto it = g_threads32.find(raw_handle);
    if (it == g_threads32.end()) return false;
    t = it->second;
  }
  std::unique_lock<std::mutex> lock(t->mtx);
  if (timeout_ms == 0xFFFFFFFFu) {
    t->cv.wait(lock, [&]() { return t->signaled; });
    if (out_result) *out_result = 0; // WAIT_OBJECT_0
  } else {
    bool ok = t->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() { return t->signaled; });
    if (out_result) *out_result = ok ? 0u : 0x00000102u;
  }
  return true;
}

void register_wow32_k32_extra() {
  reg32_custom("kernel32.dll", "GetThreadTimes",        5, w32_GetThreadTimes);
  reg32_custom("kernel32.dll", "FindResourceW",         3, w32_FindResourceW);
  reg32_custom("kernel32.dll", "SizeofResource",        2, w32_SizeofResource);
  reg32_custom("kernel32.dll", "LoadResource",          2, w32_LoadResource);
  reg32_custom("kernel32.dll", "LockResource",          1, w32_LockResource);
  reg32_custom("kernel32.dll", "CreateThread",          6, w32_CreateThread);
  reg32_custom("kernel32.dll", "ResumeThread",          1, w32_ResumeThread);
  reg32_custom("kernel32.dll", "SuspendThread",         1, w32_SuspendThread);
  reg32_custom("kernel32.dll", "ExitThread",            1, w32_ExitThread);
  reg32_custom("kernel32.dll", "OpenProcess",           3, w32_OpenProcess);
  reg32_custom("kernel32.dll", "GetProcessAffinityMask",3, w32_GetProcessAffinityMask);
  reg32_custom("kernel32.dll", "SetThreadAffinityMask", 2, w32_SetThreadAffinityMask);
  reg32_custom("kernel32.dll", "DuplicateHandle",       7, w32_DuplicateHandle);
  reg32_custom("kernel32.dll", "GetPriorityClass",      1, w32_GetPriorityClass);
  reg32_custom("kernel32.dll", "SetPriorityClass",      2, w32_SetPriorityClass);
  reg32_custom("kernel32.dll", "GetShortPathNameW",     3, w32_GetShortPathNameW);
  reg32_custom("kernel32.dll", "GetLongPathNameW",      3, w32_GetLongPathNameW);
  reg32_custom("kernel32.dll", "GetSystemDirectoryW",   2, w32_GetSystemDirectoryW);
  reg32_custom("kernel32.dll", "GetWindowsDirectoryW",  2, w32_GetWindowsDirectoryW);
  reg32_custom("kernel32.dll", "GetDiskFreeSpaceExW",   4, w32_GetDiskFreeSpaceExW);
  reg32_custom("kernel32.dll", "FindFirstFileW",        2, w32_FindFirstFileW);
  reg32_custom("kernel32.dll", "FindNextFileW",         2, w32_FindNextFileW);
  reg32_custom("kernel32.dll", "FindClose",             1, w32_FindClose);
  reg32_custom("kernel32.dll", "CreateEventA",          4, w32_CreateEventA);
  reg32_custom("kernel32.dll", "CreateEventExW",        4, w32_CreateEventExW);
  reg32_custom("kernel32.dll", "CreateEventExA",        4, w32_CreateEventExA);
  reg32_custom("kernel32.dll", "CreateMutexW",          3, w32_CreateMutexW);
  reg32_custom("kernel32.dll", "CreateMutexA",          3, w32_CreateMutexA);
  reg32_custom("kernel32.dll", "ReleaseMutex",          1, w32_ReleaseMutex);
  reg32_custom("kernel32.dll", "CreateSemaphoreW",      4, w32_CreateSemaphoreW);
  reg32_custom("kernel32.dll", "CreateSemaphoreA",      4, w32_CreateSemaphoreA);
  reg32_custom("kernel32.dll", "CreateSemaphoreExW",    6, w32_CreateSemaphoreExW);
  reg32_custom("kernel32.dll", "CreateFileMappingA",    6, w32_CreateFileMappingA);
  reg32_custom("kernel32.dll", "CreateDirectoryA",      2, w32_CreateDirectoryA);
  reg32_custom("kernel32.dll", "RemoveDirectoryA",      1, w32_RemoveDirectoryA);
  reg32_custom("kernel32.dll", "MoveFileA",             2, w32_MoveFileA);
  reg32_custom("kernel32.dll", "CopyFileA",             3, w32_CopyFileA);
  reg32_fwd("kernel32.dll",    "FlsGetValue2",          1);
  reg32_fwd("kernel32.dll",    "CreateSymbolicLinkW",   3);
  reg32_fwd("kernel32.dll",    "GetDateFormatEx",       7);
  reg32_fwd("kernel32.dll",    "GetTimeFormatEx",       6);
  reg32_fwd("iphlpapi.dll",    "if_nametoindex",        1);
  reg32_fwd("iphlpapi.dll",    "if_indextoname",        2);
  reg32_custom("kernel32.dll", "ReleaseSemaphore",      3, w32_ReleaseSemaphore);
  reg32_custom("kernel32.dll", "WaitForMultipleObjects",4, w32_WaitForMultipleObjects);
  reg32_custom("kernel32.dll", "GlobalMemoryStatus",    1, w32_GlobalMemoryStatus);
  reg32_custom("kernel32.dll", "GetDriveTypeW",         1, w32_GetDriveTypeW);
  reg32_custom("kernel32.dll", "GetTempPathW",          2, w32_GetTempPathW);
  reg32_custom("kernel32.dll", "GetTempPath2W",         2, w32_GetTempPathW);
  reg32_custom("kernel32.dll", "SetEndOfFile",          1, w32_SetEndOfFile);
  reg32_custom("kernel32.dll", "FlushFileBuffers",      1, w32_FlushFileBuffers);
  reg32_custom("kernel32.dll", "GetFileSizeEx",         2, w32_GetFileSizeEx);
  reg32_custom("kernel32.dll", "SetFilePointerEx",      5, w32_SetFilePointerEx);
  reg32_custom("kernel32.dll", "GetFileInformationByHandle", 2, w32_GetFileInformationByHandle);
  reg32_custom("kernel32.dll", "GetFileTime",           4, w32_GetFileTime);
  reg32_custom("kernel32.dll", "SetFileTime",           4, w32_SetFileTime);
  reg32_custom("kernel32.dll", "SetHandleInformation",  3, w32_SetHandleInformation);
  reg32_custom("kernel32.dll", "SetHandleCount",        1, w32_SetHandleCount);
  reg32_custom("kernel32.dll", "MulDiv",                3, w32_MulDiv);
  reg32_custom("kernel32.dll", "GetStringTypeA",        5, w32_GetStringTypeA);
  reg32_custom("kernel32.dll", "LCMapStringA",          6, w32_LCMapStringA);
  reg32_custom("kernel32.dll", "GetTempPathA",          2, w32_GetTempPathA);
  reg32_custom("kernel32.dll", "GetEnvironmentStrings", 0, w32_GetEnvironmentStringsA);
  reg32_custom("kernel32.dll", "GetEnvironmentStringsA",0, w32_GetEnvironmentStringsA);
  reg32_custom("kernel32.dll", "FreeEnvironmentStringsA",1, w32_FreeEnvironmentStringsA);
  reg32_custom("kernel32.dll", "HeapValidate",          3, w32_HeapValidate);
  reg32_custom("kernel32.dll", "SetStdHandle",          2, w32_SetStdHandle);
  reg32_custom("kernel32.dll", "GetConsoleOutputCP",    0, w32_GetConsoleOutputCP);
  reg32_fwd("kernel32.dll",    "AreFileApisANSI",       0);
  reg32_fwd("kernel32.dll",    "GetSystemTimePreciseAsFileTime", 1);
  reg32_fwd("kernel32.dll",    "InitializeSRWLock",     1);
  reg32_fwd("kernel32.dll",    "AcquireSRWLockExclusive", 1);
  reg32_fwd("kernel32.dll",    "ReleaseSRWLockExclusive", 1);
  reg32_fwd("kernel32.dll",    "AcquireSRWLockShared",  1);
  reg32_fwd("kernel32.dll",    "ReleaseSRWLockShared",  1);
  reg32_fwd("kernel32.dll",    "InitializeConditionVariable", 1);
  reg32_fwd("kernel32.dll",    "WakeConditionVariable", 1);
  reg32_fwd("kernel32.dll",    "WakeAllConditionVariable", 1);
  reg32_fwd("kernel32.dll",    "SleepConditionVariableSRW", 4);
  reg32_custom("kernel32.dll", "InitializeSListHead",       1, w32_InitializeSListHead);
  reg32_custom("kernel32.dll", "InterlockedPushEntrySList", 2, w32_InterlockedPushEntrySList);
  reg32_custom("kernel32.dll", "InterlockedPopEntrySList",  1, w32_InterlockedPopEntrySList);
  reg32_custom("kernel32.dll", "InterlockedFlushSList",     1, w32_InterlockedFlushSList);
  reg32_custom("kernel32.dll", "QueryDepthSList",           1, w32_QueryDepthSList);
  reg32_custom("kernel32.dll", "IsDBCSLeadByte",            1, w32_IsDBCSLeadByte);
  reg32_custom("kernel32.dll", "GlobalAddAtomW",            1, w32_GlobalAddAtomW);
  reg32_custom("kernel32.dll", "GlobalDeleteAtom",          1, w32_GlobalDeleteAtom);
  reg32_custom("kernel32.dll", "GetProcessHeaps",           2, w32_GetProcessHeaps);
  reg32_custom("kernel32.dll", "DeleteFileA",               1, w32_DeleteFileA);
  reg32_custom("kernel32.dll", "MoveFileW",                 2, w32_MoveFileW);
  reg32_custom("kernel32.dll", "GetVolumeInformationW",     8, w32_GetVolumeInformationW);
  reg32_custom("kernel32.dll", "GetDateFormatW",            6, w32_GetDateFormatW);
  reg32_custom("kernel32.dll", "GetTimeFormatW",            6, w32_GetTimeFormatW);
  reg32_custom("kernel32.dll", "GetTempFileNameW",          4, w32_GetTempFileNameW);
  reg32_custom("kernel32.dll", "CreateFileMappingW",        6, w32_CreateFileMappingW);
  reg32_custom("kernel32.dll", "MapViewOfFile",             5, w32_MapViewOfFile);
  reg32_custom("kernel32.dll", "UnmapViewOfFile",           1, w32_UnmapViewOfFile);
  reg32_custom("kernel32.dll", "GetConsoleCP",              0, w32_GetConsoleCP);
  reg32_custom("kernel32.dll", "HeapCompact",               2, w32_HeapCompact);
  reg32_custom("kernel32.dll", "HeapQueryInformation",      5, w32_HeapQueryInformation);

  reg32_fwd("kernel32.dll", "GlobalMemoryStatusEx",       1);
  reg32_fwd("kernel32.dll", "FileTimeToLocalFileTime",    2);
  reg32_fwd("kernel32.dll", "FileTimeToSystemTime",       2);
  reg32_fwd("kernel32.dll", "SystemTimeToFileTime",       2);
  reg32_fwd("kernel32.dll", "FlushProcessWriteBuffers",   0);
  reg32_fwd("kernel32.dll", "GetCurrentProcessorNumber",  0);
  reg32_fwd("kernel32.dll", "GetProcessTimes",            5);
  reg32_fwd("kernel32.dll", "GetEnvironmentVariableW",    3);
  reg32_fwd("kernel32.dll", "SetEnvironmentVariableW",    2);
  reg32_fwd("kernel32.dll", "CompareStringEx",            9);
  reg32_fwd("kernel32.dll", "GetLocaleInfoEx",            4);
  reg32_fwd("kernel32.dll", "LCMapStringEx",              9);
  reg32_fwd("kernel32.dll", "GetUserDefaultLocaleName",   2);
  reg32_fwd("kernel32.dll", "IsValidLocaleName",          1);
  reg32_fwd("kernel32.dll", "GetUserDefaultUILanguage",   0);
  reg32_fwd("kernel32.dll", "GetThreadLocale",            0);
  reg32_fwd("kernel32.dll", "SetThreadLocale",            1);
  reg32_fwd("kernel32.dll", "SetThreadPriority",          2);
  reg32_fwd("kernel32.dll", "GetThreadPriority",          1);
  reg32_fwd("kernel32.dll", "SetThreadGroupAffinity",     3);
  reg32_fwd("kernel32.dll", "GetThreadGroupAffinity",     2);
  reg32_fwd("kernel32.dll", "GetCurrentProcessorNumberEx",1);
  reg32_fwd("kernel32.dll", "GetNumaHighestNodeNumber",   1);
  reg32_fwd("kernel32.dll", "GetNumaNodeProcessorMaskEx", 2);
  reg32_fwd("kernel32.dll", "GetActiveProcessorGroupCount", 0);
  reg32_fwd("kernel32.dll", "GetMaximumProcessorGroupCount", 0);
  reg32_fwd("kernel32.dll", "GetActiveProcessorCount",    1);
  reg32_fwd("kernel32.dll", "GetMaximumProcessorCount",   1);
  reg32_fwd("kernel32.dll", "GetLogicalProcessorInformation", 2);
  reg32_fwd("kernel32.dll", "GetLogicalProcessorInformationEx", 3);
  reg32_fwd("kernel32.dll", "MoveFileExW",                3);
  reg32_fwd("kernel32.dll", "CopyFileW",                  3);
  reg32_fwd("kernel32.dll", "RemoveDirectoryW",           1);
  reg32_fwd("kernel32.dll", "GetFileAttributesA",         1);
  reg32_custom("kernel32.dll", "GetFullPathNameW",        4, w32_GetFullPathNameW);
  reg32_custom("kernel32.dll", "FormatMessageW",          7, w32_FormatMessageW);
  reg32_custom("kernel32.dll", "FormatMessageA",          7, w32_FormatMessageA);

  reg32_custom("advapi32.dll", "RegOpenKeyExW",         5, w32_RegOpenKeyExW);
  reg32_custom("advapi32.dll", "RegQueryValueExW",      6, w32_RegQueryValueExW);
  reg32_custom("advapi32.dll", "RegCloseKey",           1, w32_RegCloseKey);
  reg32_custom("advapi32.dll", "CryptAcquireContextW",  5, w32_CryptAcquireContextW);
  reg32_custom("advapi32.dll", "CryptAcquireContextA",  5, w32_CryptAcquireContextW);
  reg32_custom("advapi32.dll", "CryptReleaseContext",   2, w32_CryptReleaseContext);
  reg32_custom("advapi32.dll", "CryptGenRandom",        3, w32_CryptGenRandom);
  reg32_custom("advapi32.dll", "CryptCreateHash",       5, w32_CryptCreateHash);
  reg32_custom("advapi32.dll", "CryptHashData",         4, w32_CryptHashData);
  reg32_custom("advapi32.dll", "CryptGetHashParam",     5, w32_CryptGetHashParam);
  reg32_custom("advapi32.dll", "CryptDestroyHash",      1, w32_CryptDestroyHash);
  reg32_fwd("bcrypt.dll",      "BCryptGenRandom",       4);

  reg32_custom("shell32.dll",  "CommandLineToArgvW",    2, w32_CommandLineToArgvW);
  reg32_custom("shell32.dll",  "SHGetKnownFolderPath",  4, w32_SHGetKnownFolderPath);
  reg32_custom("shell32.dll",  "SHGetSpecialFolderPathW", 4, w32_SHGetSpecialFolderPathW);
  reg32_custom("shell32.dll",  "SHGetSpecialFolderLocation", 3, w32_SHGetSpecialFolderLocation);
  reg32_custom("shell32.dll",  "SHGetPathFromIDListW",  2, w32_SHGetPathFromIDListW);
  reg32_custom("shell32.dll",  "DragAcceptFiles",       2, w32_DragAcceptFiles);
  reg32_custom("kernel32.dll", "GetModuleHandleExW",    3, w32_GetModuleHandleExW);
  reg32_custom("ole32.dll",    "CoTaskMemAlloc",        1, w32_CoTaskMemAlloc);
  reg32_custom("ole32.dll",    "CoTaskMemFree",         1, w32_CoTaskMemFree);
  reg32_custom("ole32.dll",    "CoCreateInstance",      5, w32_CoCreateInstance);
  reg32_fwd("ole32.dll",       "CoGetApartmentType",    2);
  reg32_custom("ole32.dll",    "CoGetContextToken",     1, w32_CoGetContextToken);
  reg32_fwd("ole32.dll",       "CoCreateGuid",          1);
  reg32_fwd("ntdll.dll",       "RtlGetVersion",         1);
  reg32_fwd("kernel32.dll",    "SwitchToThread",        0);
  reg32_custom("combase.dll",  "CoTaskMemAlloc",        1, w32_CoTaskMemAlloc);
  reg32_custom("combase.dll",  "CoTaskMemFree",         1, w32_CoTaskMemFree);
  reg32_fwd("combase.dll",     "CoInitializeEx",        2);
  reg32_fwd("combase.dll",     "CoUninitialize",        0);
  reg32_fwd("combase.dll",     "CoGetApartmentType",    2);
  reg32_custom("combase.dll",  "CoGetContextToken",     1, w32_CoGetContextToken);
  reg32_fwd("combase.dll",     "RoInitialize",          1);
  reg32_fwd("combase.dll",     "RoUninitialize",        0);
  reg32_fwd("shell32.dll",     "SHGetFolderPathW",      5);
  reg32_fwd("shell32.dll",     "ShellExecuteW",         6);
  reg32_custom("shlwapi.dll",  "PathFileExistsW",       1, w32_PathFileExistsW);
  reg32_custom("shlwapi.dll",  "PathIsDirectoryW",      1, w32_PathIsDirectoryW);
  reg32_custom("shlwapi.dll",  "PathFindFileNameW",     1, w32_PathFindFileNameW);
  reg32_custom("mpr.dll",      "WNetGetUniversalNameW", 4, w32_WNetGetUniversalNameW);
  reg32_custom("version.dll",  "GetFileVersionInfoSizeW", 2, w32_GetFileVersionInfoSizeW);
  reg32_custom("version.dll",  "GetFileVersionInfoW",   4, w32_GetFileVersionInfoW);
  reg32_custom("version.dll",  "VerQueryValueW",        4, w32_VerQueryValueW);
  reg32_custom("winmm.dll",    "timeGetDevCaps",        2, w32_timeGetDevCaps);
  for (const char* xi : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
    reg32_fwd(xi, "XInputGetState",              2);
    reg32_fwd(xi, "XInputSetState",              2);
    reg32_fwd(xi, "XInputGetCapabilities",       3);
    reg32_fwd(xi, "XInputEnable",                1);
    reg32_fwd(xi, "XInputGetBatteryInformation", 3);
  }
}

} // namespace urn::win32
