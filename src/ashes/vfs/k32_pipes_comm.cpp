#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "ashes/kernel/object_table.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace urn::win32 {

int    get_fd_for_file_handle(HANDLE h);
HANDLE alloc_fd_file_handle(int fd);
bool   replace_fd_for_file_handle(HANDLE h, int new_fd, bool close_old);

namespace {

// ---------------------------------------------------------------------------
// 1. Extended File & Volume APIs
// ---------------------------------------------------------------------------
URN_MS_ABI DWORD k32_GetFinalPathNameByHandleW(HANDLE h, LPWSTR out, DWORD len, DWORD flags) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) {
    cpu::set_last_error(6 /*ERROR_INVALID_HANDLE*/);
    return 0;
  }
  char link_path[64];
  std::snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", fd);
  char host_buf[4096];
  ssize_t n = ::readlink(link_path, host_buf, sizeof(host_buf) - 1);
  if (n <= 0) {
    cpu::set_last_error(2 /*ERROR_FILE_NOT_FOUND*/);
    return 0;
  }
  host_buf[n] = '\0';
  std::string win_path = Runtime::instance().vfs.to_win_path(std::filesystem::path(host_buf));
  if ((flags & 0x0Eu) == 0 && !win_path.starts_with("\\\\?\\")) {
    win_path = "\\\\?\\" + win_path;
  }
  std::u16string w = utf::utf8_to_utf16(win_path);
  if (!out || len <= w.size()) {
    return static_cast<DWORD>(w.size() + 1);
  }
  std::memcpy(out, w.data(), (w.size() + 1) * sizeof(char16_t));
  return static_cast<DWORD>(w.size());
}

URN_MS_ABI HANDLE k32_ReOpenFile(HANDLE hOrig, DWORD /*access*/, DWORD /*share*/, DWORD /*flags*/) {
  int fd = get_fd_for_file_handle(hOrig);
  if (fd < 0) {
    cpu::set_last_error(6);
    return kInvalidHandle;
  }
  char link_path[64];
  std::snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", fd);
  char host_buf[4096];
  ssize_t n = ::readlink(link_path, host_buf, sizeof(host_buf) - 1);
  if (n <= 0) return kInvalidHandle;
  host_buf[n] = '\0';
  std::u16string w = utf::utf8_to_utf16(Runtime::instance().vfs.to_win_path(std::filesystem::path(host_buf)));
  using CfFn = HANDLE (URN_MS_ABI *)(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  auto fn = reinterpret_cast<CfFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CreateFileW"));
  return fn ? fn(w.c_str(), 0x80000000u, 7u, nullptr, 3u, 0x80u, nullptr) : kInvalidHandle;
}

URN_MS_ABI BOOL k32_LockFileEx(HANDLE h, DWORD flags, DWORD /*res*/, DWORD len_lo, DWORD len_hi, void* /*ov*/) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) return 0;
  struct flock fl{};
  fl.l_type   = (flags & 0x02u /*LOCKFILE_EXCLUSIVE_LOCK*/) ? F_WRLCK : F_RDLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start  = 0;
  fl.l_len    = static_cast<off_t>((static_cast<uint64_t>(len_hi) << 32) | len_lo);
  int cmd = (flags & 0x01u /*LOCKFILE_FAIL_IMMEDIATELY*/) ? F_SETLK : F_SETLKW;
  if (::fcntl(fd, cmd, &fl) != 0) {
    cpu::set_last_error(33 /*ERROR_LOCK_VIOLATION*/);
    return 0;
  }
  return 1;
}

URN_MS_ABI BOOL k32_UnlockFileEx(HANDLE h, DWORD /*res*/, DWORD len_lo, DWORD len_hi, void* /*ov*/) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) return 0;
  struct flock fl{};
  fl.l_type   = F_UNLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start  = 0;
  fl.l_len    = static_cast<off_t>((static_cast<uint64_t>(len_hi) << 32) | len_lo);
  (void)::fcntl(fd, F_SETLK, &fl);
  return 1;
}

const char16_t kVolGuid[] = u"\\\\?\\Volume{55524e31-0000-0000-0000-000000000001}\\";

URN_MS_ABI BOOL k32_GetVolumeNameForVolumeMountPointW(LPCWSTR /*mp*/, LPWSTR buf, DWORD len) {
  constexpr DWORD kLen = 49;
  if (!buf || len <= kLen) {
    cpu::set_last_error(206 /*ERROR_FILENAME_EXCED_RANGE*/);
    return 0;
  }
  std::memcpy(buf, kVolGuid, (kLen + 1) * sizeof(char16_t));
  return 1;
}

URN_MS_ABI BOOL k32_GetVolumePathNamesForVolumeNameW(LPCWSTR /*vol*/, LPWSTR buf, DWORD len, DWORD* ret_len) {
  if (ret_len) *ret_len = 5;
  if (!buf || len < 5) {
    cpu::set_last_error(234 /*ERROR_MORE_DATA*/);
    return 0;
  }
  buf[0] = u'C'; buf[1] = u':'; buf[2] = u'\\'; buf[3] = 0; buf[4] = 0;
  return 1;
}

URN_MS_ABI HANDLE k32_FindFirstVolumeW(LPWSTR buf, DWORD len) {
  if (!k32_GetVolumeNameForVolumeMountPointW(nullptr, buf, len)) return kInvalidHandle;
  return reinterpret_cast<HANDLE>(0x00560001ULL);
}
URN_MS_ABI BOOL k32_FindNextVolumeW(HANDLE, LPWSTR, DWORD) { cpu::set_last_error(18); return 0; }
URN_MS_ABI BOOL k32_FindVolumeClose(HANDLE) { return 1; }

URN_MS_ABI HANDLE k32_FindFirstChangeNotificationW(LPCWSTR, BOOL, DWORD) {
  return kernel::create_event(/*manual_reset=*/true, /*initial_state=*/false);
}
URN_MS_ABI BOOL k32_FindCloseChangeNotification(HANDLE h) {
  return kernel::close_object_handle(h) ? 1 : 0;
}
URN_MS_ABI BOOL k32_ReadDirectoryChangesW(HANDLE, void*, DWORD, BOOL, DWORD, DWORD* bytes_ret, void*, void*) {
  if (bytes_ret) *bytes_ret = 0;
  cpu::set_last_error(50 /*ERROR_NOT_SUPPORTED*/);
  return 0;
}

// ---------------------------------------------------------------------------
// 2. Real Linux/Android Abstract AF_UNIX Named Pipes (\\.\pipe\<name>)
// ---------------------------------------------------------------------------
std::string normalize_pipe_key(std::string_view raw) {
  std::string s = utf::ascii_lower(raw);
  for (char& c : s) if (c == '/') c = '\\';
  if (s.starts_with("\\\\.\\pipe\\")) s.erase(0, 9);
  return s;
}

socklen_t fill_abstract_un(std::string_view pipe_key, sockaddr_un* un) {
  std::memset(un, 0, sizeof(*un));
  un->sun_family = AF_UNIX;
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : pipe_key) { h ^= c; h *= 1099511628211ULL; }
  char tag[96];
  int n = std::snprintf(tag, sizeof(tag), "urn_pipe_%u_%016llx_%.*s",
                        static_cast<unsigned>(::getuid()),
                        static_cast<unsigned long long>(h),
                        48, std::string(pipe_key).c_str());
  if (n < 0) n = 0;
  size_t copy = std::min<size_t>(static_cast<size_t>(n), sizeof(un->sun_path) - 2);
  un->sun_path[0] = '\0'; // Linux/Android abstract socket namespace
  std::memcpy(un->sun_path + 1, tag, copy);
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + copy);
}

struct UnixPipeHub {
  int listen_fd = -1;
  ~UnixPipeHub() { if (listen_fd >= 0) ::close(listen_fd); }
};

struct NamedPipeInst {
  std::shared_ptr<UnixPipeHub> hub;
  bool connected = false;
};

std::mutex g_pipe_mtx;
std::unordered_map<std::string, std::weak_ptr<UnixPipeHub>> g_pipe_hubs;
std::unordered_map<HANDLE, NamedPipeInst> g_pipe_insts;

HANDLE create_named_pipe_core(std::string_view raw_name, DWORD open_mode) {
  std::string key = normalize_pipe_key(raw_name);
  if (key.empty() || key.starts_with("dotnet-diagnostic-")) {
    cpu::set_last_error(5 /*ERROR_ACCESS_DENIED*/);
    return kInvalidHandle;
  }

  std::shared_ptr<UnixPipeHub> hub;
  bool existed = false;
  {
    std::lock_guard<std::mutex> lk(g_pipe_mtx);
    if (auto it = g_pipe_hubs.find(key); it != g_pipe_hubs.end()) {
      hub = it->second.lock();
    }
    if (hub) {
      existed = true;
      if (open_mode & 0x00080000u /*FILE_FLAG_FIRST_PIPE_INSTANCE*/) {
        cpu::set_last_error(5 /*ERROR_ACCESS_DENIED*/);
        return kInvalidHandle;
      }
    } else {
      int lfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (lfd < 0) { cpu::set_last_error(5); return kInvalidHandle; }
      sockaddr_un un{};
      socklen_t slen = fill_abstract_un(key, &un);
      if (::bind(lfd, reinterpret_cast<sockaddr*>(&un), slen) != 0 || ::listen(lfd, 32) != 0) {
        ::close(lfd);
        cpu::set_last_error(231 /*ERROR_PIPE_BUSY*/);
        return kInvalidHandle;
      }
      hub = std::make_shared<UnixPipeHub>();
      hub->listen_fd = lfd;
      g_pipe_hubs[key] = hub;
    }
  }

  // Reserve a dummy placeholder fd until ConnectNamedPipe swaps in the accepted client socket fd
  int placeholder = ::dup(hub->listen_fd);
  if (placeholder < 0) { cpu::set_last_error(6); return kInvalidHandle; }
  HANDLE h = alloc_fd_file_handle(placeholder);
  {
    std::lock_guard<std::mutex> lk(g_pipe_mtx);
    g_pipe_insts[h] = NamedPipeInst{hub, false};
  }
  cpu::set_last_error(existed ? 183u /*ERROR_ALREADY_EXISTS*/ : 0u);
  return h;
}

BOOL connect_named_pipe_core(HANDLE h, HANDLE ov_event, bool is_overlapped) {
  std::shared_ptr<UnixPipeHub> hub;
  {
    std::lock_guard<std::mutex> lk(g_pipe_mtx);
    auto it = g_pipe_insts.find(h);
    if (it == g_pipe_insts.end() || !it->second.hub) {
      cpu::set_last_error(6 /*ERROR_INVALID_HANDLE*/);
      return 0;
    }
    if (it->second.connected) {
      cpu::set_last_error(535 /*ERROR_PIPE_CONNECTED*/);
      return 0;
    }
    hub = it->second.hub;
  }

  if (is_overlapped) {
    // Non-blocking immediate accept check first
    int cfd = ::accept4(hub->listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (cfd >= 0) {
      int fl = ::fcntl(cfd, F_GETFL, 0);
      if (fl >= 0) ::fcntl(cfd, F_SETFL, fl & ~O_NONBLOCK);
      replace_fd_for_file_handle(h, cfd, true);
      {
        std::lock_guard<std::mutex> lk(g_pipe_mtx);
        if (auto it = g_pipe_insts.find(h); it != g_pipe_insts.end()) it->second.connected = true;
      }
      if (ov_event) kernel::set_event(ov_event);
      cpu::set_last_error(535 /*ERROR_PIPE_CONNECTED*/);
      return 0;
    }
    // Spawn lightweight accept waiter to signal ov_event when client connects
    std::thread([h, hub, ov_event]() {
      int acc = ::accept4(hub->listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (acc >= 0) {
        if (!replace_fd_for_file_handle(h, acc, true)) {
          ::close(acc);
          return;
        }
        {
          std::lock_guard<std::mutex> lk(g_pipe_mtx);
          if (auto it = g_pipe_insts.find(h); it != g_pipe_insts.end()) it->second.connected = true;
        }
        if (ov_event) kernel::set_event(ov_event);
      }
    }).detach();
    cpu::set_last_error(997 /*ERROR_IO_PENDING*/);
    return 0;
  }

  int cfd = ::accept4(hub->listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
  if (cfd < 0) {
    cpu::set_last_error(109 /*ERROR_BROKEN_PIPE*/);
    return 0;
  }
  replace_fd_for_file_handle(h, cfd, true);
  {
    std::lock_guard<std::mutex> lk(g_pipe_mtx);
    if (auto it = g_pipe_insts.find(h); it != g_pipe_insts.end()) it->second.connected = true;
  }
  return 1;
}

struct PipeOverlapped64 {
  uintptr_t Internal;
  uintptr_t InternalHigh;
  DWORD     Offset;
  DWORD     OffsetHigh;
  HANDLE    hEvent;
};

URN_MS_ABI HANDLE k32_CreateNamedPipeW(LPCWSTR name, DWORD open_mode, DWORD, DWORD, DWORD, DWORD, DWORD, void*) {
  if (!name) { cpu::set_last_error(87); return kInvalidHandle; }
  return create_named_pipe_core(utf::wstr_to_utf8(name), open_mode);
}
URN_MS_ABI HANDLE k32_CreateNamedPipeA(LPCSTR name, DWORD open_mode, DWORD, DWORD, DWORD, DWORD, DWORD, void*) {
  if (!name) { cpu::set_last_error(87); return kInvalidHandle; }
  return create_named_pipe_core(name, open_mode);
}
URN_MS_ABI BOOL k32_ConnectNamedPipe(HANDLE h, PipeOverlapped64* ov) {
  return connect_named_pipe_core(h, ov ? ov->hEvent : nullptr, ov != nullptr);
}
URN_MS_ABI BOOL k32_DisconnectNamedPipe(HANDLE h) {
  std::lock_guard<std::mutex> lk(g_pipe_mtx);
  if (auto it = g_pipe_insts.find(h); it != g_pipe_insts.end()) it->second.connected = false;
  return 1;
}
URN_MS_ABI BOOL k32_WaitNamedPipeW(LPCWSTR name, DWORD /*timeout*/) {
  if (!name) return 0;
  std::string key = normalize_pipe_key(utf::wstr_to_utf8(name));
  std::lock_guard<std::mutex> lk(g_pipe_mtx);
  auto it = g_pipe_hubs.find(key);
  if (it != g_pipe_hubs.end() && !it->second.expired()) return 1;
  cpu::set_last_error(2 /*ERROR_FILE_NOT_FOUND*/);
  return 0;
}
URN_MS_ABI BOOL k32_SetNamedPipeHandleState(HANDLE, DWORD*, DWORD*, DWORD*) { return 1; }
URN_MS_ABI BOOL k32_GetNamedPipeHandleStateA(HANDLE, DWORD* state, DWORD* cur_inst,
                                             DWORD* max_coll, DWORD* collect_t, LPSTR user, DWORD max_user) {
  if (state) *state = 0;
  if (cur_inst) *cur_inst = 1;
  if (max_coll) *max_coll = 0;
  if (collect_t) *collect_t = 0;
  if (user && max_user > 0) user[0] = '\0';
  return 1;
}
URN_MS_ABI BOOL k32_TransactNamedPipe(HANDLE h, void* in_b, DWORD in_sz, void* out_b,
                                      DWORD out_sz, DWORD* bytes_read, PipeOverlapped64* ov) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) { if (bytes_read) *bytes_read = 0; cpu::set_last_error(6); return 0; }
  if (in_b && in_sz > 0) {
    if (::write(fd, in_b, in_sz) < 0) { cpu::set_last_error(109); return 0; }
  }
  ssize_t r = (out_b && out_sz > 0) ? ::read(fd, out_b, out_sz) : 0;
  if (r < 0) { if (bytes_read) *bytes_read = 0; cpu::set_last_error(109); return 0; }
  if (bytes_read) *bytes_read = static_cast<DWORD>(r);
  if (ov && ov->hEvent) kernel::set_event(ov->hEvent);
  return 1;
}

// ---------------------------------------------------------------------------
// 3. Serial Communications (Comm*)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL k32_ClearCommError(HANDLE, DWORD* errs, void* comstat) {
  if (errs) *errs = 0;
  if (comstat) std::memset(comstat, 0, 12);
  cpu::set_last_error(6);
  return 0;
}
URN_MS_ABI BOOL k32_EscapeCommFunction(HANDLE, DWORD) { cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_GetCommModemStatus(HANDLE, DWORD* st) { if (st) *st = 0; cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_GetCommState(HANDLE, void* dcb) { if (dcb) std::memset(dcb, 0, 28); cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_SetCommState(HANDLE, void*) { cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_SetCommMask(HANDLE, DWORD) { cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_SetCommTimeouts(HANDLE, void*) { cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_PurgeComm(HANDLE, DWORD) { cpu::set_last_error(6); return 0; }
URN_MS_ABI BOOL k32_WaitCommEvent(HANDLE, DWORD* mask, void*) { if (mask) *mask = 0; cpu::set_last_error(6); return 0; }

// Thin 32-bit handle-wrapping adapters
uint32_t w32_GetFinalPathNameByHandleW(const uint32_t* a, cpu::Guest32Regs*) {
  return k32_GetFinalPathNameByHandleW(unwrap_h32(a[0]), static_cast<LPWSTR>(p32(a[1])), a[2], a[3]);
}
uint32_t w32_ReOpenFile(const uint32_t* a, cpu::Guest32Regs*) {
  return wrap_h32(k32_ReOpenFile(unwrap_h32(a[0]), a[1], a[2], a[3]));
}
uint32_t w32_LockFileEx(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(k32_LockFileEx(unwrap_h32(a[0]), a[1], a[2], a[3], a[4], p32(a[5])));
}
uint32_t w32_UnlockFileEx(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(k32_UnlockFileEx(unwrap_h32(a[0]), a[1], a[2], a[3], p32(a[4])));
}
uint32_t w32_GetFileInfoByHandleEx(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, DWORD, void*, DWORD);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "GetFileInformationByHandleEx"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), a[1], p32(a[2]), a[3])) : 0;
}
uint32_t w32_FindFirstChangeNotificationW(const uint32_t* a, cpu::Guest32Regs*) {
  return wrap_h32(k32_FindFirstChangeNotificationW(static_cast<LPCWSTR>(p32(a[0])), static_cast<BOOL>(a[1]), a[2]));
}
uint32_t w32_FindCloseChangeNotification(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return static_cast<uint32_t>(k32_FindCloseChangeNotification(h));
}
uint32_t w32_CreateNamedPipeW(const uint32_t* a, cpu::Guest32Regs*) {
  return wrap_h32(k32_CreateNamedPipeW(static_cast<LPCWSTR>(p32(a[0])), a[1], a[2], a[3], a[4], a[5], a[6], p32(a[7])));
}
uint32_t w32_CreateNamedPipeA(const uint32_t* a, cpu::Guest32Regs*) {
  return wrap_h32(k32_CreateNamedPipeA(static_cast<LPCSTR>(p32(a[0])), a[1], a[2], a[3], a[4], a[5], a[6], p32(a[7])));
}
uint32_t w32_ConnectNamedPipe(const uint32_t* a, cpu::Guest32Regs*) {
  HANDLE ev = nullptr;
  if (a[1]) {
    uint32_t ev32 = static_cast<const uint32_t*>(p32(a[1]))[4]; // OVERLAPPED32.hEvent (+16)
    if (ev32) ev = unwrap_h32(ev32);
  }
  return static_cast<uint32_t>(connect_named_pipe_core(unwrap_h32(a[0]), ev, a[1] != 0));
}
uint32_t w32_DisconnectNamedPipe(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(k32_DisconnectNamedPipe(unwrap_h32(a[0])));
}
uint32_t w32_TransactNamedPipe(const uint32_t* a, cpu::Guest32Regs*) {
  PipeOverlapped64 ov{};
  if (a[6]) {
    uint32_t ev32 = static_cast<const uint32_t*>(p32(a[6]))[4];
    if (ev32) ov.hEvent = unwrap_h32(ev32);
  }
  return static_cast<uint32_t>(k32_TransactNamedPipe(
      unwrap_h32(a[0]), p32(a[1]), a[2], p32(a[3]), a[4],
      static_cast<DWORD*>(p32(a[5])), a[6] ? &ov : nullptr));
}

} // namespace

HANDLE try_open_named_pipe_client(std::string_view win_path) {
  std::string key = normalize_pipe_key(win_path);
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) { cpu::set_last_error(2); return kInvalidHandle; }
  sockaddr_un un{};
  socklen_t slen = fill_abstract_un(key, &un);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&un), slen) != 0) {
    ::close(fd);
    cpu::set_last_error(2 /*ERROR_FILE_NOT_FOUND*/);
    return kInvalidHandle;
  }
  cpu::set_last_error(0);
  return alloc_fd_file_handle(fd);
}

void register_k32_pipes_comm(Runtime& rt) {
  // Files / Volumes / Change Notifications
  URN_REG_K32(rt,      "GetFinalPathNameByHandleW",          k32_GetFinalPathNameByHandleW);
  URN_REG_K32(rt,      "ReOpenFile",                         k32_ReOpenFile);
  URN_REG_K32(rt,      "LockFileEx",                         k32_LockFileEx);
  URN_REG_K32(rt,      "UnlockFileEx",                       k32_UnlockFileEx);
  URN_REG_K32_BOTH(rt, "GetVolumeNameForVolumeMountPointW",  k32_GetVolumeNameForVolumeMountPointW);
  URN_REG_K32_BOTH(rt, "GetVolumePathNamesForVolumeNameW",   k32_GetVolumePathNamesForVolumeNameW);
  URN_REG_K32_BOTH(rt, "FindFirstVolumeW",                   k32_FindFirstVolumeW);
  URN_REG_K32_BOTH(rt, "FindNextVolumeW",                    k32_FindNextVolumeW);
  URN_REG_K32_BOTH(rt, "FindVolumeClose",                    k32_FindVolumeClose);
  URN_REG_K32(rt,      "FindFirstChangeNotificationW",       k32_FindFirstChangeNotificationW);
  URN_REG_K32(rt,      "FindCloseChangeNotification",        k32_FindCloseChangeNotification);
  URN_REG_K32_BOTH(rt, "ReadDirectoryChangesW",              k32_ReadDirectoryChangesW);

  // Named Pipes
  URN_REG_K32(rt,      "CreateNamedPipeW",                   k32_CreateNamedPipeW);
  URN_REG_K32(rt,      "CreateNamedPipeA",                   k32_CreateNamedPipeA);
  URN_REG_K32(rt,      "ConnectNamedPipe",                   k32_ConnectNamedPipe);
  URN_REG_K32(rt,      "DisconnectNamedPipe",                k32_DisconnectNamedPipe);
  URN_REG_K32_BOTH(rt, "WaitNamedPipeW",                     k32_WaitNamedPipeW);
  URN_REG_K32_BOTH(rt, "SetNamedPipeHandleState",            k32_SetNamedPipeHandleState);
  URN_REG_K32_BOTH(rt, "GetNamedPipeHandleStateA",           k32_GetNamedPipeHandleStateA);
  URN_REG_K32(rt,      "TransactNamedPipe",                  k32_TransactNamedPipe);
  reg32_custom("kernel32.dll", "CreateNamedPipeW",           8, w32_CreateNamedPipeW);
  reg32_custom("kernel32.dll", "CreateNamedPipeA",           8, w32_CreateNamedPipeA);
  reg32_custom("kernel32.dll", "ConnectNamedPipe",           2, w32_ConnectNamedPipe);
  reg32_custom("kernel32.dll", "DisconnectNamedPipe",        1, w32_DisconnectNamedPipe);
  reg32_custom("kernel32.dll", "TransactNamedPipe",          7, w32_TransactNamedPipe);
  reg32_fwd("kernel32.dll",    "ReplaceFileW",               6);
  reg32_fwd("kernel32.dll",    "GetVolumePathNameW",         3);

  // Serial Comm
  URN_REG_K32_BOTH(rt, "ClearCommError",                     k32_ClearCommError);
  URN_REG_K32_BOTH(rt, "EscapeCommFunction",                 k32_EscapeCommFunction);
  URN_REG_K32_BOTH(rt, "GetCommModemStatus",                 k32_GetCommModemStatus);
  URN_REG_K32_BOTH(rt, "GetCommState",                       k32_GetCommState);
  URN_REG_K32_BOTH(rt, "SetCommState",                       k32_SetCommState);
  URN_REG_K32_BOTH(rt, "SetCommMask",                        k32_SetCommMask);
  URN_REG_K32_BOTH(rt, "SetCommTimeouts",                    k32_SetCommTimeouts);
  URN_REG_K32_BOTH(rt, "PurgeComm",                          k32_PurgeComm);
  URN_REG_K32_BOTH(rt, "WaitCommEvent",                      k32_WaitCommEvent);

  // 32-bit handle-unwrapping adapters
  reg32_custom("kernel32.dll", "GetFinalPathNameByHandleW",    4, w32_GetFinalPathNameByHandleW);
  reg32_custom("kernel32.dll", "ReOpenFile",                   4, w32_ReOpenFile);
  reg32_custom("kernel32.dll", "LockFileEx",                   6, w32_LockFileEx);
  reg32_custom("kernel32.dll", "UnlockFileEx",                 5, w32_UnlockFileEx);
  reg32_custom("kernel32.dll", "GetFileInformationByHandleEx", 4, w32_GetFileInfoByHandleEx);
  reg32_custom("kernel32.dll", "FindFirstChangeNotificationW", 3, w32_FindFirstChangeNotificationW);
  reg32_custom("kernel32.dll", "FindCloseChangeNotification",  1, w32_FindCloseChangeNotification);
}

} // namespace urn::win32
