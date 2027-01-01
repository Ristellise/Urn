#include "runtime/win32_types.hpp"
#include "ashes/kernel/object_table.hpp"
#include "cpu/win64_seh.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace urn::win32 {

namespace fs = std::filesystem;

bool try_read_guest_hooked_nt_file(std::string_view win_path, std::vector<uint8_t>* out_bytes);
HANDLE try_open_named_pipe_client(std::string_view win_path);

namespace {

const HANDLE kStdInHandle  = reinterpret_cast<HANDLE>(0x100);
const HANDLE kStdOutHandle = reinterpret_cast<HANDLE>(0x101);
const HANDLE kStdErrHandle = reinterpret_cast<HANDLE>(0x102);

struct FileHandleObj {
  int fd = -1;
  bool is_dir = false;
  bool poolable_ro = false;
  fs::path host_path;
};

struct FindHandleObj {
  std::vector<fs::path> entries;
  size_t index = 0;
};

struct WIN32_FIND_DATAW {
  DWORD    dwFileAttributes;
  FILETIME ftCreationTime;
  FILETIME ftLastAccessTime;
  FILETIME ftLastWriteTime;
  DWORD    nFileSizeHigh;
  DWORD    nFileSizeLow;
  DWORD    dwReserved0;
  DWORD    dwReserved1;
  char16_t cFileName[260];
  char16_t cAlternateFileName[14];
};

struct WIN32_FILE_ATTRIBUTE_DATA {
  DWORD    dwFileAttributes;
  FILETIME ftCreationTime;
  FILETIME ftLastAccessTime;
  FILETIME ftLastWriteTime;
  DWORD    nFileSizeHigh;
  DWORD    nFileSizeLow;
};

std::mutex g_file_mtx;
std::unordered_map<HANDLE, FileHandleObj*> g_files;
std::unordered_map<HANDLE, FindHandleObj*> g_finds;

bool wildcard_match(std::string_view pat, std::string_view str) {
  // Windows DOS/FindFirstFile semantics: "*.*" matches all files & directories (even without a dot),
  // and trailing ".*" matches names with no extension as well.
  if (pat == "*" || pat == "*.*") return true;
  if (pat.ends_with(".*") && str.find('.') == std::string_view::npos) {
    pat.remove_suffix(2);
  }
  size_t p = 0, s = 0, star = std::string_view::npos, match = 0;
  while (s < str.size()) {
    if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
      ++p; ++s;
    } else if (p < pat.size() && pat[p] == '*') {
      star = p++; match = s;
    } else if (star != std::string_view::npos) {
      p = star + 1; s = ++match;
    } else {
      return false;
    }
  }
  while (p < pat.size() && pat[p] == '*') ++p;
  return p == pat.size();
}

struct OVERLAPPED {
  ULONG_PTR Internal;
  ULONG_PTR InternalHigh;
  union {
    struct {
      DWORD Offset;
      DWORD OffsetHigh;
    };
    void* Pointer;
  };
  HANDLE hEvent;
};

FILETIME timespec_to_filetime(const struct timespec& ts) {
  uint64_t t100 = urn::timespec_to_filetime_100ns(ts);
  return FILETIME{static_cast<DWORD>(t100 & 0xFFFFFFFFULL), static_cast<DWORD>(t100 >> 32)};
}

void fill_find_data(const fs::path& p, WIN32_FIND_DATAW* out) {
  std::memset(out, 0, sizeof(WIN32_FIND_DATAW));
  struct stat st{};
  if (::stat(p.c_str(), &st) == 0) {
    bool is_dir = S_ISDIR(st.st_mode);
    out->dwFileAttributes = is_dir ? 0x10u : 0x80u;
    out->ftCreationTime   = timespec_to_filetime(st.st_ctim);
    out->ftLastAccessTime = timespec_to_filetime(st.st_atim);
    out->ftLastWriteTime  = timespec_to_filetime(st.st_mtim);
    if (!is_dir) {
      uint64_t sz = static_cast<uint64_t>(st.st_size);
      out->nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFULL);
      out->nFileSizeHigh = static_cast<DWORD>(sz >> 32);
    }
  } else {
    out->dwFileAttributes = 0x80u;
  }
  std::u16string name = utf::utf8_to_utf16(p.filename().string());
  size_t n = std::min<size_t>(name.size(), 259);
  std::memcpy(out->cFileName, name.data(), n * sizeof(char16_t));
  out->cFileName[n] = 0;
}

URN_MS_ABI HANDLE k32_GetStdHandle(DWORD nStdHandle) {
  switch (static_cast<int32_t>(nStdHandle)) {
    case -10: return kStdInHandle;
    case -11: return kStdOutHandle;
    case -12: return kStdErrHandle;
    default:  return kInvalidHandle;
  }
}

URN_MS_ABI BOOL k32_SetStdHandle(DWORD, HANDLE) { return 1; }

URN_MS_ABI DWORD k32_GetFileType(HANDLE h) {
  if (h == kStdInHandle || h == kStdOutHandle || h == kStdErrHandle) return 2; // FILE_TYPE_CHAR
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it != g_files.end()) fd = it->second->fd;
  }
  if (fd >= 0) {
    struct stat st{};
    if (::fstat(fd, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))) {
      return 3; // FILE_TYPE_PIPE
    }
  }
  return 1; // FILE_TYPE_DISK
}

DWORD& console_output_cp_storage() {
  static DWORD cp = 65001;
  return cp;
}

URN_MS_ABI DWORD k32_GetConsoleOutputCP() { return console_output_cp_storage(); }
URN_MS_ABI BOOL  k32_SetConsoleOutputCP(DWORD cp) { console_output_cp_storage() = cp; return 1; }
URN_MS_ABI BOOL  k32_SetConsoleCP(DWORD cp)       { console_output_cp_storage() = cp; return 1; }

URN_MS_ABI BOOL k32_GetConsoleScreenBufferInfo(HANDLE /*h*/, void* info_out) {
  if (!info_out) {
    cpu::set_last_error(87); // ERROR_INVALID_PARAMETER
    return 0;
  }
  auto* info = static_cast<uint16_t*>(info_out);
  info[0] = 80;   // dwSize.X
  info[1] = 25;   // dwSize.Y
  info[2] = 0;    // dwCursorPosition.X
  info[3] = 0;    // dwCursorPosition.Y
  info[4] = 0x07; // wAttributes
  auto* rc = reinterpret_cast<int16_t*>(info + 5);
  rc[0] = 0; rc[1] = 0; rc[2] = 79; rc[3] = 24;
  info[9] = 80;   // dwMaximumWindowSize.X
  info[10] = 25;  // dwMaximumWindowSize.Y
  return 1;
}

URN_MS_ABI BOOL k32_SetConsoleTextAttribute(HANDLE /*h*/, DWORD /*attrs*/) { return 1; }
URN_MS_ABI BOOL k32_SetConsoleCursorPosition(HANDLE /*h*/, DWORD /*packed_coord*/) { return 1; }
URN_MS_ABI BOOL k32_FillConsoleOutputCharacterW(HANDLE /*h*/, DWORD /*ch*/, DWORD /*len*/,
                                                DWORD /*packed_coord*/, DWORD* written) {
  if (written) *written = 0;
  return 1;
}
URN_MS_ABI BOOL k32_FillConsoleOutputAttribute(HANDLE /*h*/, DWORD /*attr*/, DWORD /*len*/,
                                               DWORD /*packed_coord*/, DWORD* written) {
  if (written) *written = 0;
  return 1;
}
URN_MS_ABI BOOL k32_GetConsoleCursorInfo(HANDLE /*h*/, DWORD* info) {
  if (info) { info[0] = 25; info[1] = 1; } // dwSize=25%, bVisible=TRUE
  return 1;
}
URN_MS_ABI BOOL k32_SetConsoleCursorInfo(HANDLE /*h*/, const void* /*info*/) { return 1; }
URN_MS_ABI BOOL k32_GetConsoleDisplayMode(DWORD* mode) { if (mode) *mode = 0; return 1; }
URN_MS_ABI BOOL k32_WriteConsoleInputW(HANDLE /*h*/, const void* /*buf*/, DWORD n, DWORD* written) {
  if (written) *written = n;
  return 1;
}
URN_MS_ABI BOOL  k32_GetConsoleMode(HANDLE, DWORD* mode) { if (mode) *mode = 0; return 0; }
URN_MS_ABI BOOL  k32_AttachConsole(DWORD) { cpu::set_last_error(5); return 0; }
URN_MS_ABI BOOL  k32_AllocConsole()       { return 1; }
URN_MS_ABI BOOL  k32_FreeConsole()        { return 1; }

URN_MS_ABI BOOL k32_WriteConsoleW(HANDLE h, LPCWSTR buf, DWORD chars, DWORD* written, void*) {
  if (h != kStdOutHandle && h != kStdErrHandle) {
    cpu::set_last_error(kErrorInvalidHandle);
    return 0;
  }
  if (buf && chars > 0) {
    FILE* out = (h == kStdErrHandle) ? stderr : stdout;
    std::string u8 = utf::utf16_to_utf8(std::u16string_view(buf, chars));
    std::fwrite(u8.data(), 1, u8.size(), out);
    std::fflush(out);
  }
  if (written) *written = chars;
  return 1;
}

URN_MS_ABI BOOL k32_WriteConsoleA(HANDLE h, const char* buf, DWORD chars, DWORD* written, void*) {
  if (h != kStdOutHandle && h != kStdErrHandle) {
    cpu::set_last_error(kErrorInvalidHandle);
    return 0;
  }
  if (buf && chars > 0) {
    FILE* out = (h == kStdErrHandle) ? stderr : stdout;
    std::fwrite(buf, 1, chars, out);
    std::fflush(out);
  }
  if (written) *written = chars;
  return 1;
}

// Zero-copy Read-Only FD LRU Pool (64 slots):
// On Android 12+, MediaProvider's FuseDaemon binds the lower f2fs `struct file*` into the kernel
// via `FUSE_DEV_IOC_PASSTHROUGH_OPEN` until the fd is closed. Checking out & parking exclusive
// read-only fds across `CreateFileW -> ReadFile -> CloseHandle` bursts keeps kernel FUSE passthrough
// pinned with zero duplicate file copies, zero flash wear, and zero cursor sharing between handles!
constexpr size_t kMaxIdleRoFds = 64;

struct IdleRoFd {
  std::string path;
  int fd = -1;
};

std::mutex g_ro_pool_mtx;
std::deque<IdleRoFd> g_idle_ro_fds;

int checkout_ro_fd(const fs::path& host_path) {
  std::string key = host_path.string();
  int found_fd = -1;
  {
    std::lock_guard<std::mutex> lk(g_ro_pool_mtx);
    for (auto it = g_idle_ro_fds.rbegin(); it != g_idle_ro_fds.rend(); ++it) {
      if (it->path == key) {
        found_fd = it->fd;
        g_idle_ro_fds.erase(std::next(it).base());
        break;
      }
    }
  }
  if (found_fd >= 0) {
    ::lseek(found_fd, 0, SEEK_SET);
  }
  return found_fd;
}

void evict_ro_fds_for_path(const fs::path& host_path) {
  std::string key = host_path.string();
  std::vector<int> to_close;
  {
    std::lock_guard<std::mutex> lk(g_ro_pool_mtx);
    for (auto it = g_idle_ro_fds.begin(); it != g_idle_ro_fds.end();) {
      if (it->path == key) {
        to_close.push_back(it->fd);
        it = g_idle_ro_fds.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (int fd : to_close) {
    if (fd >= 0) ::close(fd);
  }
}

void park_or_close_ro_fd(int fd, const fs::path& host_path) {
  if (fd < 0) return;
  if (host_path.empty()) {
    ::close(fd);
    return;
  }
  int evicted_fd = -1;
  {
    std::lock_guard<std::mutex> lk(g_ro_pool_mtx);
    if (g_idle_ro_fds.size() >= kMaxIdleRoFds) {
      evicted_fd = g_idle_ro_fds.front().fd;
      g_idle_ro_fds.pop_front();
    }
    g_idle_ro_fds.push_back(IdleRoFd{host_path.string(), fd});
  }
  if (evicted_fd >= 0) ::close(evicted_fd);
}

URN_MS_ABI HANDLE k32_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD /*share*/,
                                  void* /*sa*/, DWORD dwCreationDisposition, DWORD /*flags*/, HANDLE /*tmpl*/) {
  if (!lpFileName) {
    cpu::set_last_error(kErrorInvalidParameter);
    return kInvalidHandle;
  }
  std::string win_path = utf::wstr_to_utf8(lpFileName);
  if (win_path == "CONOUT$" || win_path == "CONIN$" || win_path == "NUL") {
    return (win_path == "CONIN$") ? kStdInHandle : kStdOutHandle;
  }
  if (utf::ascii_lower(win_path).starts_with("\\\\.\\pipe\\")) {
    return try_open_named_pipe_client(win_path);
  }

  bool wants_write = (dwDesiredAccess & (0x40000000u /*GENERIC_WRITE*/ |
                                         0x10000000u /*GENERIC_ALL*/ |
                                         0x00000002u /*FILE_WRITE_DATA*/ |
                                         0x00000004u /*FILE_APPEND_DATA*/)) != 0 ||
                     dwCreationDisposition == 1 /*CREATE_NEW*/ ||
                     dwCreationDisposition == 2 /*CREATE_ALWAYS*/ ||
                     dwCreationDisposition == 4 /*OPEN_ALWAYS*/ ||
                     dwCreationDisposition == 5 /*TRUNCATE_EXISTING*/;
  fs::path host = Runtime::instance().vfs.to_host_path(win_path, wants_write);

  std::error_code ec_ex;
  bool existed_before = fs::exists(host, ec_ex);
  if (wants_write && !existed_before && dwCreationDisposition != 1 /*CREATE_NEW*/) {
    // Copy-on-write if the file exists in read-only game_root but not yet in _game_overlay
    fs::path ro_host = Runtime::instance().vfs.to_host_path(win_path, false);
    if (ro_host != host && fs::is_regular_file(ro_host, ec_ex)) {
      std::error_code ec_cp;
      fs::copy_file(ro_host, host, fs::copy_options::overwrite_existing, ec_cp);
      existed_before = !ec_cp;
    }
  }

  int flags = O_CLOEXEC;
  bool wants_read = (dwDesiredAccess & (0x80000000u /*GENERIC_READ*/ |
                                        0x10000000u /*GENERIC_ALL*/ |
                                        0x00000001u /*FILE_READ_DATA*/)) != 0;
  if (wants_read && wants_write) flags |= O_RDWR;
  else if (wants_write) flags |= O_WRONLY;
  else flags |= O_RDONLY;

  switch (dwCreationDisposition) {
    case 1: flags |= O_CREAT | O_EXCL; break;  // CREATE_NEW
    case 2: flags |= O_CREAT | O_TRUNC; break; // CREATE_ALWAYS
    case 3: break;                             // OPEN_EXISTING
    case 4: flags |= O_CREAT; break;           // OPEN_ALWAYS
    case 5: flags |= O_TRUNC; break;           // TRUNCATE_EXISTING
  }

  const auto& gr = Runtime::instance().vfs.game_root;
  bool poolable_ro = (!wants_write && dwCreationDisposition == 3 /*OPEN_EXISTING*/ &&
                      !gr.empty() && host.string().starts_with(gr.string()));
  if (wants_write) {
    evict_ro_fds_for_path(host);
  }

  int fd = poolable_ro ? checkout_ro_fd(host) : -1;
  if (fd < 0) {
    fd = ::open(host.c_str(), flags, 0644);
    if (fd >= 0 && poolable_ro) {
      struct stat st{};
      if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_NORMAL);
      } else {
        poolable_ro = false;
      }
    } else {
      poolable_ro = false;
    }
  }
  if (fd < 0) {
    if (dwCreationDisposition == 3 /*OPEN_EXISTING*/ || dwCreationDisposition == 4 /*OPEN_ALWAYS*/) {
      std::string full_win = (win_path.find(':') != std::string::npos || win_path.starts_with("\\\\"))
          ? win_path
          : (Runtime::instance().vfs.current_win_dir() + "\\" + win_path);
      std::vector<uint8_t> vbytes;
      if (try_read_guest_hooked_nt_file(full_win, &vbytes)) {
        int mfd = static_cast<int>(syscall(SYS_memfd_create, "urn_vfile", 1u /*MFD_CLOEXEC*/));
        if (mfd >= 0) {
          size_t off = 0;
          while (off < vbytes.size()) {
            ssize_t w = ::write(mfd, vbytes.data() + off, vbytes.size() - off);
            if (w <= 0) break;
            off += static_cast<size_t>(w);
          }
          ::lseek(mfd, 0, SEEK_SET);
          cpu::set_last_error(0);
          auto* vobj = new FileHandleObj{mfd, false, false, fs::path(full_win)};
          std::lock_guard<std::mutex> lock(g_file_mtx);
          g_files[vobj] = vobj;
          return vobj;
        }
      }
    }
    if (errno == EEXIST) cpu::set_last_error(80 /*ERROR_FILE_EXISTS*/);
    else if (errno == EACCES || errno == EPERM) cpu::set_last_error(5 /*ERROR_ACCESS_DENIED*/);
    else cpu::set_last_error(kErrorFileNotFound);
    URN_TRACE("file", "CreateFileW('%s' -> '%s') FAILED (errno=%d)", win_path.c_str(), host.string().c_str(), errno);
    return kInvalidHandle;
  }
  if ((dwCreationDisposition == 2 || dwCreationDisposition == 4) && existed_before) {
    cpu::set_last_error(183 /*ERROR_ALREADY_EXISTS*/);
  } else {
    cpu::set_last_error(0);
  }
  URN_TRACE("file", "CreateFileW('%s' -> '%s') -> fd=%d", win_path.c_str(), host.string().c_str(), fd);

  auto* obj = new FileHandleObj{fd, false, poolable_ro, host};
  std::lock_guard<std::mutex> lock(g_file_mtx);
  g_files[obj] = obj;
  return obj;
}

URN_MS_ABI HANDLE k32_CreateFileA(LPCSTR lpFileName, DWORD acc, DWORD share, void* sa,
                                  DWORD disp, DWORD flags, HANDLE tmpl) {
  if (!lpFileName) return kInvalidHandle;
  std::u16string w = utf::ansi_to_utf16(lpFileName);
  return k32_CreateFileW(w.c_str(), acc, share, sa, disp, flags, tmpl);
}

URN_MS_ABI BOOL k32_ReadFile(HANDLE h, LPVOID buf, DWORD to_read, DWORD* read_out, OVERLAPPED* ov) {
  if (read_out) *read_out = 0;
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it == g_files.end()) {
      cpu::set_last_error(kErrorInvalidHandle);
      return 0;
    }
    fd = it->second->fd;
  }
  ssize_t n = 0;
  if (ov) {
    off_t off = static_cast<off_t>((static_cast<uint64_t>(ov->OffsetHigh) << 32) | ov->Offset);
    n = ::pread(fd, buf, to_read, off);
    if (n < 0 && errno == ESPIPE) n = ::read(fd, buf, to_read);
  } else {
    n = ::read(fd, buf, to_read);
  }
  if (n < 0) return 0;
  perf::record_io_bytes(static_cast<size_t>(n));
  if (read_out) *read_out = static_cast<DWORD>(n);
  if (ov) {
    ov->Internal = 0;
    ov->InternalHigh = static_cast<ULONG_PTR>(n);
    if (ov->hEvent) kernel::set_event(ov->hEvent);
  }
  return 1;
}

URN_MS_ABI BOOL k32_WriteFile(HANDLE h, LPCVOID buf, DWORD to_write, DWORD* written_out, OVERLAPPED* ov) {
  if (written_out) *written_out = 0;
  if (h == kStdOutHandle || h == kStdErrHandle) {
    FILE* out = (h == kStdErrHandle) ? stderr : stdout;
    size_t w = std::fwrite(buf, 1, to_write, out);
    std::fflush(out);
    if (written_out) *written_out = static_cast<DWORD>(w);
    return 1;
  }
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it == g_files.end()) {
      cpu::set_last_error(kErrorInvalidHandle);
      return 0;
    }
    fd = it->second->fd;
  }
  ssize_t n = 0;
  if (ov) {
    off_t off = static_cast<off_t>((static_cast<uint64_t>(ov->OffsetHigh) << 32) | ov->Offset);
    n = ::pwrite(fd, buf, to_write, off);
    if (n < 0 && errno == ESPIPE) n = ::write(fd, buf, to_write);
  } else {
    n = ::write(fd, buf, to_write);
  }
  if (n < 0) return 0;
  if (written_out) *written_out = static_cast<DWORD>(n);
  if (ov) {
    ov->Internal = 0;
    ov->InternalHigh = static_cast<ULONG_PTR>(n);
    if (ov->hEvent) kernel::set_event(ov->hEvent);
  }
  return 1;
}

URN_MS_ABI BOOL k32_SetFilePointerEx(HANDLE h, int64_t dist, int64_t* new_pos, DWORD method) {
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return 0;
    fd = it->second->fd;
  }
  int whence = (method == 0) ? SEEK_SET : (method == 1 ? SEEK_CUR : SEEK_END);
  off_t res = ::lseek(fd, dist, whence);
  if (res < 0) return 0;
  if (new_pos) *new_pos = static_cast<int64_t>(res);
  return 1;
}

URN_MS_ABI BOOL k32_GetFileSizeEx(HANDLE h, int64_t* size_out) {
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return 0;
    fd = it->second->fd;
  }
  struct stat st{};
  if (::fstat(fd, &st) != 0) return 0;
  if (size_out) *size_out = static_cast<int64_t>(st.st_size);
  return 1;
}

URN_MS_ABI BOOL k32_FlushFileBuffers(HANDLE h) {
  if (h == kStdOutHandle) { std::fflush(stdout); return 1; }
  if (h == kStdErrHandle) { std::fflush(stderr); return 1; }
  return 1;
}

URN_MS_ABI DWORD k32_GetFileAttributesW(LPCWSTR lpFileName) {
  if (!lpFileName) return 0xFFFFFFFFu;
  std::string win_path = utf::wstr_to_utf8(lpFileName);
  std::string low = utf::ascii_lower(win_path);
  for (char& c : low) { if (c == '/') c = '\\'; }
  while (low.size() > 3 && low.back() == '\\') low.pop_back();
  if (low == "c:\\windows" || low == "c:\\windows\\system32" || low == "c:\\windows\\syswow64") {
    return 0x10u; // FILE_ATTRIBUTE_DIRECTORY
  }
  if ((low.starts_with("c:\\windows\\system32\\") || low.starts_with("c:\\windows\\syswow64\\")) &&
      low.ends_with(".dll")) {
    return 0x80u; // FILE_ATTRIBUTE_NORMAL (synthetic OS / DirectX DLLs)
  }
  int fast = Runtime::instance().vfs.fast_stat_game_path(win_path);
  if (fast == 0) {
    cpu::set_last_error(kErrorFileNotFound);
    return 0xFFFFFFFFu;
  }
  if (fast == 1) return 0x80u;
  if (fast == 2) return 0x10u;
  fs::path host = Runtime::instance().vfs.to_host_path(win_path);
  std::error_code ec;
  if (!fs::exists(host, ec)) {
    cpu::set_last_error(kErrorFileNotFound);
    return 0xFFFFFFFFu;
  }
  return fs::is_directory(host, ec) ? 0x10u : 0x80u;
}

URN_MS_ABI BOOL k32_GetFileAttributesExW(LPCWSTR lpFileName, DWORD /*info_level*/, WIN32_FILE_ATTRIBUTE_DATA* out) {
  if (!lpFileName || !out) return 0;
  std::string win_path = utf::wstr_to_utf8(lpFileName);
  fs::path host = Runtime::instance().vfs.to_host_path(win_path);
  struct stat st{};
  if (::stat(host.c_str(), &st) != 0) {
    cpu::set_last_error(kErrorFileNotFound);
    return 0;
  }
  std::memset(out, 0, sizeof(WIN32_FILE_ATTRIBUTE_DATA));
  bool is_dir = S_ISDIR(st.st_mode);
  out->dwFileAttributes = is_dir ? 0x10u : 0x80u;
  out->ftCreationTime   = timespec_to_filetime(st.st_ctim);
  out->ftLastAccessTime = timespec_to_filetime(st.st_atim);
  out->ftLastWriteTime  = timespec_to_filetime(st.st_mtim);
  if (!is_dir) {
    uint64_t sz = static_cast<uint64_t>(st.st_size);
    out->nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFULL);
    out->nFileSizeHigh = static_cast<DWORD>(sz >> 32);
  }
  return 1;
}

URN_MS_ABI HANDLE k32_FindFirstFileExW(LPCWSTR lpFileName, DWORD, WIN32_FIND_DATAW* lpFindData, DWORD, void*, DWORD) {
  if (!lpFileName || !lpFindData) return kInvalidHandle;
  std::string win_path = utf::wstr_to_utf8(lpFileName);
  for (char& c : win_path) if (c == '\\') c = '/';

  auto slash = win_path.find_last_of('/');
  std::string dir_part = (slash == std::string::npos) ? "" : win_path.substr(0, slash);
  std::string pat = utf::ascii_lower((slash == std::string::npos) ? win_path : win_path.substr(slash + 1));

  auto host_dirs = Runtime::instance().vfs.to_host_dirs(dir_part.empty() ? "." : dir_part);
  std::error_code ec;
  auto* fh = new FindHandleObj();
  std::unordered_set<std::string> seen;
  for (const auto& host_dir : host_dirs) {
    if (!fs::is_directory(host_dir, ec)) continue;
    for (const auto& e : fs::directory_iterator(host_dir, ec)) {
      std::string low = utf::ascii_lower(e.path().filename().string());
      if (wildcard_match(pat, low) && seen.insert(low).second) {
        fh->entries.push_back(e.path());
      }
    }
  }
  if (fh->entries.empty()) {
    delete fh;
    cpu::set_last_error(kErrorFileNotFound);
    return kInvalidHandle;
  }
  fill_find_data(fh->entries[0], lpFindData);
  fh->index = 1;
  std::lock_guard<std::mutex> lock(g_file_mtx);
  g_finds[fh] = fh;
  return fh;
}

URN_MS_ABI HANDLE k32_FindFirstFileW(LPCWSTR lpFileName, WIN32_FIND_DATAW* data) {
  return k32_FindFirstFileExW(lpFileName, 0, data, 0, nullptr, 0);
}

URN_MS_ABI BOOL k32_FindNextFileW(HANDLE h, WIN32_FIND_DATAW* data) {
  std::lock_guard<std::mutex> lock(g_file_mtx);
  auto it = g_finds.find(h);
  if (it == g_finds.end() || it->second->index >= it->second->entries.size()) {
    cpu::set_last_error(kErrorNoMoreFiles);
    return 0;
  }
  fill_find_data(it->second->entries[it->second->index++], data);
  return 1;
}

URN_MS_ABI BOOL k32_FindClose(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_file_mtx);
  auto it = g_finds.find(h);
  if (it == g_finds.end()) return 0;
  delete it->second;
  g_finds.erase(it);
  return 1;
}

URN_MS_ABI BOOL k32_CreatePipe(HANDLE* hReadPipe, HANDLE* hWritePipe, void* /*sa*/, DWORD /*sz*/) {
  int fds[2]{-1, -1};
  if (::pipe(fds) != 0) return 0;
  auto* r = new FileHandleObj{fds[0], false, false, {}};
  auto* w = new FileHandleObj{fds[1], false, false, {}};
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    g_files[r] = r;
    g_files[w] = w;
  }
  if (hReadPipe)  *hReadPipe  = r;
  if (hWritePipe) *hWritePipe = w;
  return 1;
}

URN_MS_ABI BOOL k32_SetHandleInformation(HANDLE, DWORD, DWORD) { return 1; }

URN_MS_ABI DWORD k32_GetCurrentDirectoryW(DWORD nBufferLength, LPWSTR lpBuffer) {
  std::u16string w = utf::utf8_to_utf16(Runtime::instance().vfs.current_win_dir());
  if (!lpBuffer || nBufferLength <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(lpBuffer, w.data(), w.size() * sizeof(char16_t));
  lpBuffer[w.size()] = 0;
  return static_cast<DWORD>(w.size());
}

URN_MS_ABI BOOL k32_SetCurrentDirectoryW(LPCWSTR lpPathName) {
  if (!lpPathName) return 0;
  std::string p = utf::wstr_to_utf8(lpPathName);
  return Runtime::instance().vfs.set_current_win_dir(p) ? 1 : 0;
}

URN_MS_ABI BOOL k32_CreateDirectoryW(LPCWSTR lpPathName, void* /*sa*/) {
  if (!lpPathName) return 0;
  std::string win = utf::wstr_to_utf8(lpPathName);
  fs::path host = Runtime::instance().vfs.to_host_path(win, false);
  std::error_code ec;
  if (fs::exists(host, ec)) {
    cpu::set_last_error(kErrorAlreadyExists);
    return 0;
  }
  return fs::create_directories(host, ec) ? 1 : 0;
}

URN_MS_ABI DWORD k32_GetTempPathW(DWORD nBufferLength, LPWSTR lpBuffer) {
  std::u16string w = u"C:\\Temp\\";
  if (!lpBuffer || nBufferLength <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(lpBuffer, w.data(), w.size() * sizeof(char16_t));
  lpBuffer[w.size()] = 0;
  return static_cast<DWORD>(w.size());
}

URN_MS_ABI DWORD k32_GetSystemDirectoryW(LPWSTR lpBuffer, DWORD uSize) {
  std::u16string w = u"C:\\Windows\\System32";
  if (!lpBuffer || uSize <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(lpBuffer, w.data(), w.size() * sizeof(char16_t));
  lpBuffer[w.size()] = 0;
  return static_cast<DWORD>(w.size());
}

URN_MS_ABI DWORD k32_GetWindowsDirectoryW(LPWSTR lpBuffer, DWORD uSize) {
  std::u16string w = u"C:\\Windows";
  if (!lpBuffer || uSize <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(lpBuffer, w.data(), w.size() * sizeof(char16_t));
  lpBuffer[w.size()] = 0;
  return static_cast<DWORD>(w.size());
}

URN_MS_ABI DWORD k32_GetLongPathNameW(LPCWSTR lpszShortPath, LPWSTR lpszLongPath, DWORD cchBuffer) {
  if (!lpszShortPath) return 0;
  size_t len = w16len(lpszShortPath);
  if (!lpszLongPath || cchBuffer <= len) return static_cast<DWORD>(len + 1);
  if (lpszLongPath != lpszShortPath) {
    std::memmove(lpszLongPath, lpszShortPath, (len + 1) * sizeof(char16_t));
  }
  return static_cast<DWORD>(len);
}

URN_MS_ABI DWORD k32_GetFullPathNameW(LPCWSTR lpFileName, DWORD nBufferLength, LPWSTR lpBuffer, LPWSTR* lpFilePart) {
  if (!lpFileName) return 0;
  std::string win = utf::wstr_to_utf8(lpFileName);
  fs::path host = Runtime::instance().vfs.to_host_path(win, false);
  std::string canon = Runtime::instance().vfs.to_win_path(host);
  std::u16string w = utf::utf8_to_utf16(canon);
  if (!lpBuffer || nBufferLength <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(lpBuffer, w.data(), w.size() * sizeof(char16_t));
  lpBuffer[w.size()] = 0;
  if (lpFilePart) {
    auto pos = w.find_last_of(u'\\');
    *lpFilePart = (pos == std::u16string::npos) ? lpBuffer : (lpBuffer + pos + 1);
  }
  return static_cast<DWORD>(w.size());
}

struct WIN32_FIND_DATAA_LOCAL {
  DWORD    dwFileAttributes;
  FILETIME ftCreationTime;
  FILETIME ftLastAccessTime;
  FILETIME ftLastWriteTime;
  DWORD    nFileSizeHigh;
  DWORD    nFileSizeLow;
  DWORD    dwReserved0;
  DWORD    dwReserved1;
  char     cFileName[260];
  char     cAlternateFileName[14];
};
static_assert(sizeof(WIN32_FIND_DATAA_LOCAL) == 320);

void find_data_w_to_a(const WIN32_FIND_DATAW& w, WIN32_FIND_DATAA_LOCAL* a) {
  std::memset(a, 0, sizeof(*a));
  a->dwFileAttributes = w.dwFileAttributes;
  a->ftCreationTime   = w.ftCreationTime;
  a->ftLastAccessTime = w.ftLastAccessTime;
  a->ftLastWriteTime  = w.ftLastWriteTime;
  a->nFileSizeHigh    = w.nFileSizeHigh;
  a->nFileSizeLow     = w.nFileSizeLow;
  a->dwReserved0      = w.dwReserved0;
  a->dwReserved1      = w.dwReserved1;
  std::string fn = utf::wstr_to_utf8(w.cFileName);
  std::snprintf(a->cFileName, sizeof(a->cFileName), "%s", fn.c_str());
  std::string alt = utf::wstr_to_utf8(w.cAlternateFileName);
  std::snprintf(a->cAlternateFileName, sizeof(a->cAlternateFileName), "%s", alt.c_str());
}

URN_MS_ABI HANDLE k32_FindFirstFileExA(LPCSTR lpFileName, DWORD info_lvl, void* lpFindData,
                                       DWORD search_op, void* filter, DWORD flags) {
  if (!lpFileName || !lpFindData) return kInvalidHandle;
  std::u16string wpath = utf::ansi_to_utf16(lpFileName);
  WIN32_FIND_DATAW wd{};
  HANDLE h = k32_FindFirstFileExW(wpath.c_str(), info_lvl, &wd, search_op, filter, flags);
  if (h != kInvalidHandle) find_data_w_to_a(wd, static_cast<WIN32_FIND_DATAA_LOCAL*>(lpFindData));
  return h;
}

URN_MS_ABI HANDLE k32_FindFirstFileA(LPCSTR lpFileName, void* data) {
  return k32_FindFirstFileExA(lpFileName, 0, data, 0, nullptr, 0);
}

URN_MS_ABI BOOL k32_FindNextFileA(HANDLE h, void* data) {
  if (!data) return 0;
  WIN32_FIND_DATAW wd{};
  if (!k32_FindNextFileW(h, &wd)) return 0;
  find_data_w_to_a(wd, static_cast<WIN32_FIND_DATAA_LOCAL*>(data));
  return 1;
}

URN_MS_ABI DWORD k32_GetFullPathNameA(LPCSTR lpFileName, DWORD nBufferLength, LPSTR lpBuffer, LPSTR* lpFilePart) {
  if (!lpFileName) return 0;
  std::string win = utf::ansi_to_utf8(lpFileName);
  fs::path host = Runtime::instance().vfs.to_host_path(win, false);
  std::string canon = Runtime::instance().vfs.to_win_path(host);
  if (!lpBuffer || nBufferLength <= canon.size()) return static_cast<DWORD>(canon.size() + 1);
  std::memcpy(lpBuffer, canon.data(), canon.size() + 1);
  if (lpFilePart) {
    auto pos = canon.find_last_of('\\');
    *lpFilePart = (pos == std::string::npos) ? lpBuffer : (lpBuffer + pos + 1);
  }
  return static_cast<DWORD>(canon.size());
}

URN_MS_ABI BOOL k32_GetFileTime(HANDLE h, FILETIME* ct, FILETIME* at, FILETIME* wt) {
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it != g_files.end()) fd = it->second->fd;
  }
  if (fd < 0) { cpu::set_last_error(6u /*ERROR_INVALID_HANDLE*/); return 0; }
  struct stat st{};
  if (::fstat(fd, &st) != 0) { cpu::set_last_error(6u); return 0; }
  auto to_ft = [](time_t sec, long nsec) -> FILETIME {
    uint64_t t = (static_cast<uint64_t>(sec) + 11644473600ULL) * 10000000ULL +
                 static_cast<uint64_t>(nsec) / 100ULL;
    return FILETIME{static_cast<DWORD>(t & 0xFFFFFFFFULL), static_cast<DWORD>(t >> 32)};
  };
  if (ct) *ct = to_ft(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
  if (at) *at = to_ft(st.st_atim.tv_sec, st.st_atim.tv_nsec);
  if (wt) *wt = to_ft(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
  return 1;
}

URN_MS_ABI BOOL k32_SetFileTime(HANDLE h, const FILETIME*, const FILETIME*, const FILETIME*) {
  std::lock_guard<std::mutex> lock(g_file_mtx);
  return (g_files.find(h) != g_files.end()) ? 1 : 0;
}

URN_MS_ABI BOOL k32_CloseHandle(HANDLE h) {
  if (!h || h == kInvalidHandle || h == kStdInHandle || h == kStdOutHandle || h == kStdErrHandle) {
    return 1;
  }
  close_ntdir_handle(h);
  if (close_file_handle(h)) return 1;
  if (close_mapping_handle(h)) return 1;
  if (close_sync_handle(h)) return 1;
  return 1;
}

URN_MS_ABI BOOL k32_CreateDirectoryA(LPCSTR path, void* sa) {
  if (!path) { cpu::set_last_error(3); return 0; }
  std::u16string w = utf::ansi_to_utf16(path);
  return k32_CreateDirectoryW(w.c_str(), sa);
}
URN_MS_ABI BOOL k32_VerifyConsoleIoHandle(HANDLE) { return 0; }
URN_MS_ABI BOOL k32_LockFile(HANDLE, DWORD, DWORD, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL k32_UnlockFile(HANDLE, DWORD, DWORD, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL k32_SetConsoleMode(HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL k32_GetNumberOfConsoleInputEvents(HANDLE, DWORD* out) {
  if (out) *out = 0;
  return 1;
}
URN_MS_ABI BOOL k32_GetDiskFreeSpaceW(LPCWSTR, DWORD* spc, DWORD* bps, DWORD* free_c, DWORD* total_c) {
  if (spc) *spc = 8;
  if (bps) *bps = 512;
  if (free_c) *free_c = 10485760;
  if (total_c) *total_c = 20971520;
  return 1;
}

URN_MS_ABI DWORD k32_GetWindowsDirectoryA(LPSTR lpBuffer, DWORD uSize) {
  static constexpr char kDir[] = "C:\\Windows";
  if (!lpBuffer || uSize <= sizeof(kDir) - 1) return static_cast<DWORD>(sizeof(kDir));
  std::memcpy(lpBuffer, kDir, sizeof(kDir));
  return static_cast<DWORD>(sizeof(kDir) - 1);
}

URN_MS_ABI DWORD k32_GetTempPathA(DWORD nBufferLength, LPSTR lpBuffer) {
  static constexpr char kTmp[] = "C:\\Temp\\";
  if (!lpBuffer || nBufferLength <= sizeof(kTmp) - 1) return static_cast<DWORD>(sizeof(kTmp));
  std::memcpy(lpBuffer, kTmp, sizeof(kTmp));
  return static_cast<DWORD>(sizeof(kTmp) - 1);
}

URN_MS_ABI BOOL k32_GetFileAttributesExA(LPCSTR lpFileName, DWORD level, WIN32_FILE_ATTRIBUTE_DATA* lpInfo) {
  if (!lpFileName) return 0;
  std::u16string w = utf::ansi_to_utf16(lpFileName);
  return k32_GetFileAttributesExW(w.c_str(), level, lpInfo);
}

URN_MS_ABI BOOL k32_CreateHardLinkW(LPCWSTR lpFileName, LPCWSTR lpExistingFileName, void*) {
  if (!lpFileName || !lpExistingFileName) return 0;
  auto dst = Runtime::instance().vfs.to_host_path(utf::wstr_to_utf8(lpFileName), true);
  auto src = Runtime::instance().vfs.to_host_path(utf::wstr_to_utf8(lpExistingFileName), false);
  return (::link(src.c_str(), dst.c_str()) == 0) ? 1 : 0;
}

URN_MS_ABI BOOL k32_GetDiskFreeSpaceA(LPCSTR root, DWORD* spc, DWORD* bps, DWORD* nfc, DWORD* tnc) {
  std::u16string w = root ? utf::ansi_to_utf16(root) : std::u16string{};
  return k32_GetDiskFreeSpaceW(root ? w.c_str() : nullptr, spc, bps, nfc, tnc);
}

URN_MS_ABI DWORD k32_GetDriveTypeA(LPCSTR) { return 3u; /*DRIVE_FIXED*/ }

URN_MS_ABI BOOL k32_CheckRemoteDebuggerPresent(HANDLE, BOOL* pb) {
  if (pb) *pb = 0;
  return 1;
}

URN_MS_ABI DWORD k32_GetVersion() { return 0x4A65000Au; /*Win10 10.0.19045*/ }

URN_MS_ABI BOOL k32_GetVersionExA(void* lpVersionInfo) {
  if (!lpVersionInfo) return 0;
  auto* v = static_cast<uint32_t*>(lpVersionInfo);
  uint32_t sz = v[0];
  if (sz < 148) return 0;
  std::memset(v + 1, 0, sz - 4);
  v[1] = 10; v[2] = 0; v[3] = 19045; v[4] = 2; // VER_PLATFORM_WIN32_NT
  if (sz >= 156) {
    auto* p = static_cast<uint8_t*>(lpVersionInfo);
    uint16_t sp_maj = 0, sp_min = 0, suite = 0x100;
    std::memcpy(p + 148, &sp_maj, 2);
    std::memcpy(p + 150, &sp_min, 2);
    std::memcpy(p + 152, &suite,  2);
    p[154] = 1; // VER_NT_WORKSTATION
  }
  return 1;
}

URN_MS_ABI BOOL k32_DeviceIoControl(HANDLE, DWORD, void*, DWORD, void*, DWORD, DWORD* lpBytesReturned, void*) {
  if (lpBytesReturned) *lpBytesReturned = 0;
  cpu::set_last_error(1u /*ERROR_INVALID_FUNCTION*/);
  return 0;
}

URN_MS_ABI BOOL k32_FileTimeToDosDateTime(const FILETIME* ft, WORD* fatDate, WORD* fatTime) {
  if (!ft || !fatDate || !fatTime) return 0;
  uint64_t ticks = (static_cast<uint64_t>(ft->dwHighDateTime) << 32) | ft->dwLowDateTime;
  time_t unix_s = (ticks > 116444736000000000ULL)
      ? static_cast<time_t>((ticks - 116444736000000000ULL) / 10000000ULL) : 0;
  struct tm t{};
  gmtime_r(&unix_s, &t);
  int yr = std::clamp(t.tm_year + 1900 - 1980, 0, 127);
  *fatDate = static_cast<WORD>((yr << 9) | ((t.tm_mon + 1) << 5) | t.tm_mday);
  *fatTime = static_cast<WORD>((t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec / 2));
  return 1;
}

URN_MS_ABI BOOL k32_DosDateTimeToFileTime(WORD fatDate, WORD fatTime, FILETIME* ft) {
  if (!ft) return 0;
  struct tm t{};
  t.tm_year = ((fatDate >> 9) & 0x7F) + 80;
  t.tm_mon  = std::max(0, ((fatDate >> 5) & 0x0F) - 1);
  t.tm_mday = std::max(1, fatDate & 0x1F);
  t.tm_hour = (fatTime >> 11) & 0x1F;
  t.tm_min  = (fatTime >> 5) & 0x3F;
  t.tm_sec  = (fatTime & 0x1F) * 2;
  time_t unix_s = timegm(&t);
  uint64_t ticks = (unix_s > 0 ? static_cast<uint64_t>(unix_s) : 0ULL) * 10000000ULL + 116444736000000000ULL;
  ft->dwLowDateTime  = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
  ft->dwHighDateTime = static_cast<DWORD>(ticks >> 32);
  return 1;
}

URN_MS_ABI BOOL k32_CopyFileA(LPCSTR lpExisting, LPCSTR lpNew, BOOL bFailIfExists) {
  if (!lpExisting || !lpNew) return 0;
  auto src = Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(lpExisting), false);
  auto dst = Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(lpNew), true);
  std::error_code ec;
  auto opt = bFailIfExists ? fs::copy_options::none : fs::copy_options::overwrite_existing;
  return fs::copy_file(src, dst, opt, ec) ? 1 : 0;
}

} // namespace

int get_fd_for_file_handle(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_file_mtx);
  auto it = g_files.find(h);
  return (it == g_files.end()) ? -1 : it->second->fd;
}

HANDLE alloc_fd_file_handle(int fd) {
  if (fd < 0) return kInvalidHandle;
  auto* obj = new FileHandleObj{fd, false, false, {}};
  std::lock_guard<std::mutex> lock(g_file_mtx);
  g_files[obj] = obj;
  return obj;
}

bool replace_fd_for_file_handle(HANDLE h, int new_fd, bool close_old) {
  int old_fd = -1;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    old_fd = it->second->fd;
    it->second->fd = new_fd;
  }
  if (close_old && old_fd >= 0 && old_fd != new_fd) ::close(old_fd);
  return true;
}

bool get_path_for_file_handle(HANDLE h, std::filesystem::path* out_path) {
  std::lock_guard<std::mutex> lock(g_file_mtx);
  auto it = g_files.find(h);
  if (it == g_files.end() || it->second->host_path.empty()) return false;
  if (out_path) *out_path = it->second->host_path;
  return true;
}

bool close_file_handle(HANDLE h) {
  FileHandleObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_file_mtx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    obj = it->second;
    g_files.erase(it);
  }
  if (obj->fd >= 0) {
    if (obj->poolable_ro) {
      park_or_close_ro_fd(obj->fd, obj->host_path);
    } else {
      ::close(obj->fd);
    }
  }
  delete obj;
  return true;
}

int get_host_fd(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_file_mtx);
  auto it = g_files.find(h);
  return (it != g_files.end() && it->second) ? it->second->fd : -1;
}

HANDLE register_host_fd_handle(int fd, std::string_view tag) {
  auto* obj = new FileHandleObj{fd, false, false, fs::path(tag)};
  std::lock_guard<std::mutex> lock(g_file_mtx);
  g_files[obj] = obj;
  return obj;
}

static URN_MS_ABI int32_t k32_lopen(LPCSTR path, int32_t mode) {
  if (!path) return -1;
  auto hp = Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(path), (mode & 3) != 0);
  int fl = ((mode & 3) == 1) ? O_WRONLY : ((mode & 3) == 2) ? O_RDWR : O_RDONLY;
  return ::open(hp.c_str(), fl);
}
static URN_MS_ABI uint32_t k32_lread(int32_t fd, void* buf, uint32_t bytes) {
  if (fd < 0 || !buf) return 0xFFFFFFFFu;
  ssize_t r = ::read(fd, buf, bytes);
  return (r < 0) ? 0xFFFFFFFFu : static_cast<uint32_t>(r);
}
static URN_MS_ABI int32_t k32_lclose(int32_t fd) {
  return (fd >= 0 && ::close(fd) == 0) ? 0 : -1;
}
static URN_MS_ABI int32_t lz32_LZOpenFileA(LPSTR path, void*, WORD style) {
  if (!path) return -1;
  auto hp = Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(path), (style & 3) != 0);
  return ::open(hp.c_str(), ((style & 3) == 1) ? (O_WRONLY | O_CREAT) : O_RDONLY, 0644);
}
static URN_MS_ABI int32_t lz32_LZCopy(int32_t src, int32_t dst) {
  if (src < 0 || dst < 0) return -1;
  uint8_t buf[8192];
  int32_t total = 0;
  for (;;) {
    ssize_t r = ::read(src, buf, sizeof(buf));
    if (r <= 0) break;
    ssize_t w = ::write(dst, buf, static_cast<size_t>(r));
    if (w < 0) return -1;
    total += static_cast<int32_t>(w);
  }
  return total;
}
static URN_MS_ABI void lz32_LZClose(int32_t fd) { if (fd >= 0) ::close(fd); }
static URN_MS_ABI int32_t lz32_GetExpandedNameA(LPSTR src, LPSTR dst) {
  if (!src || !dst) return -1;
  std::strcpy(dst, src);
  return 1;
}

void register_k32_file(Runtime& rt) {
  URN_REG_K32(rt, "GetStdHandle",          k32_GetStdHandle);
  URN_REG_K32(rt, "SetStdHandle",          k32_SetStdHandle);
  URN_REG_K32(rt, "GetFileType",           k32_GetFileType);
  URN_REG_K32(rt, "GetConsoleOutputCP",    k32_GetConsoleOutputCP);
  URN_REG_K32_BOTH(rt, "SetConsoleOutputCP",         k32_SetConsoleOutputCP);
  URN_REG_K32_BOTH(rt, "SetConsoleCP",               k32_SetConsoleCP);
  URN_REG_K32_BOTH(rt, "GetConsoleScreenBufferInfo", k32_GetConsoleScreenBufferInfo);
  URN_REG_K32_BOTH(rt, "SetConsoleTextAttribute",    k32_SetConsoleTextAttribute);
  URN_REG_K32_BOTH(rt, "SetConsoleCursorPosition",   k32_SetConsoleCursorPosition);
  URN_REG_K32_BOTH(rt, "FillConsoleOutputCharacterW", k32_FillConsoleOutputCharacterW);
  URN_REG_K32_BOTH(rt, "FillConsoleOutputAttribute",  k32_FillConsoleOutputAttribute);
  URN_REG_K32_BOTH(rt, "GetConsoleCursorInfo",        k32_GetConsoleCursorInfo);
  URN_REG_K32_BOTH(rt, "SetConsoleCursorInfo",        k32_SetConsoleCursorInfo);
  URN_REG_K32_BOTH(rt, "GetConsoleDisplayMode",       k32_GetConsoleDisplayMode);
  URN_REG_K32_BOTH(rt, "WriteConsoleInputW",          k32_WriteConsoleInputW);
  URN_REG_K32(rt, "GetConsoleMode",        k32_GetConsoleMode);
  URN_REG_K32(rt, "AttachConsole",         k32_AttachConsole);
  URN_REG_K32(rt, "AllocConsole",          k32_AllocConsole);
  URN_REG_K32(rt, "FreeConsole",           k32_FreeConsole);
  URN_REG_K32(rt, "WriteConsoleW",         k32_WriteConsoleW);
  URN_REG_K32_BOTH(rt, "WriteConsoleA",    k32_WriteConsoleA);
  URN_REG_K32(rt, "CreateFileW",           k32_CreateFileW);
  URN_REG_K32(rt, "CreateFileA",           k32_CreateFileA);
  URN_REG_K32(rt, "ReadFile",              k32_ReadFile);
  URN_REG_K32(rt, "WriteFile",             k32_WriteFile);
  URN_REG_K32(rt, "SetFilePointerEx",      k32_SetFilePointerEx);
  URN_REG_K32(rt, "GetFileSizeEx",         k32_GetFileSizeEx);
  URN_REG_K32(rt, "FlushFileBuffers",      k32_FlushFileBuffers);
  URN_REG_K32(rt, "GetFileAttributesW",    k32_GetFileAttributesW);
  URN_REG_K32(rt, "GetFileAttributesExW",  k32_GetFileAttributesExW);
  URN_REG_K32(rt, "FindFirstFileExW",      k32_FindFirstFileExW);
  URN_REG_K32(rt, "FindFirstFileW",        k32_FindFirstFileW);
  URN_REG_K32(rt, "FindNextFileW",         k32_FindNextFileW);
  URN_REG_K32(rt, "FindFirstFileExA",      k32_FindFirstFileExA);
  URN_REG_K32(rt, "FindFirstFileA",        k32_FindFirstFileA);
  URN_REG_K32(rt, "FindNextFileA",         k32_FindNextFileA);
  URN_REG_K32(rt, "FindClose",             k32_FindClose);
  URN_REG_K32(rt, "GetFileTime",           k32_GetFileTime);
  URN_REG_K32(rt, "SetFileTime",           k32_SetFileTime);
  URN_REG_K32(rt, "CreatePipe",            k32_CreatePipe);
  URN_REG_K32(rt, "SetHandleInformation",  k32_SetHandleInformation);
  URN_REG_K32(rt, "GetCurrentDirectoryW",  k32_GetCurrentDirectoryW);
  URN_REG_K32(rt, "SetCurrentDirectoryW",  k32_SetCurrentDirectoryW);
  URN_REG_K32(rt, "CreateDirectoryW",      k32_CreateDirectoryW);
  URN_REG_K32(rt, "GetTempPathW",          k32_GetTempPathW);
  URN_REG_K32(rt, "GetTempPath2W",         k32_GetTempPathW);
  URN_REG_K32(rt, "GetTempPathA",          k32_GetTempPathA);
  URN_REG_K32(rt, "GetSystemDirectoryW",   k32_GetSystemDirectoryW);
  URN_REG_K32(rt, "GetWindowsDirectoryW",  k32_GetWindowsDirectoryW);
  URN_REG_K32(rt, "GetSystemWindowsDirectoryW", k32_GetWindowsDirectoryW);
  URN_REG_K32(rt, "GetWindowsDirectoryA",  k32_GetWindowsDirectoryA);
  URN_REG_K32(rt, "GetSystemWindowsDirectoryA", k32_GetWindowsDirectoryA);
  URN_REG_K32(rt, "GetFileAttributesExA",  k32_GetFileAttributesExA);
  URN_REG_K32(rt, "CreateHardLinkW",       k32_CreateHardLinkW);
  URN_REG_K32(rt, "CopyFileA",             k32_CopyFileA);
  URN_REG_K32(rt, "GetDriveTypeA",         k32_GetDriveTypeA);
  URN_REG_K32(rt, "GetDiskFreeSpaceA",     k32_GetDiskFreeSpaceA);
  URN_REG_K32(rt, "CheckRemoteDebuggerPresent", k32_CheckRemoteDebuggerPresent);
  URN_REG_K32(rt, "GetVersion",            k32_GetVersion);
  URN_REG_K32(rt, "GetVersionExA",         k32_GetVersionExA);
  URN_REG_K32(rt, "DeviceIoControl",       k32_DeviceIoControl);
  URN_REG_K32(rt, "FileTimeToDosDateTime", k32_FileTimeToDosDateTime);
  URN_REG_K32_BOTH(rt, "DosDateTimeToFileTime", k32_DosDateTimeToFileTime);
  URN_REG_K32(rt, "GetFullPathNameW",      k32_GetFullPathNameW);
  URN_REG_K32(rt, "GetFullPathNameA",      k32_GetFullPathNameA);
  URN_REG_K32(rt, "GetLongPathNameW",      k32_GetLongPathNameW);
  URN_REG_K32(rt, "GetShortPathNameW",     k32_GetLongPathNameW);
  URN_REG_K32(rt, "CreateDirectoryA",      k32_CreateDirectoryA);
  URN_REG_K32(rt, "VerifyConsoleIoHandle", k32_VerifyConsoleIoHandle);
  URN_REG_K32(rt, "LockFile",              k32_LockFile);
  URN_REG_K32(rt, "UnlockFile",            k32_UnlockFile);
  URN_REG_K32(rt, "SetConsoleMode",        k32_SetConsoleMode);
  URN_REG_K32(rt, "GetNumberOfConsoleInputEvents", k32_GetNumberOfConsoleInputEvents);
  URN_REG_K32(rt, "GetDiskFreeSpaceW",     k32_GetDiskFreeSpaceW);
  URN_REG_K32(rt, "CloseHandle",           k32_CloseHandle);
  URN_REG_K32_BOTH(rt, "_lopen",           k32_lopen);
  URN_REG_K32_BOTH(rt, "_lread",           k32_lread);
  URN_REG_K32_BOTH(rt, "_lclose",          k32_lclose);
  rt.register_api_both<&lz32_LZOpenFileA>("lz32.dll",     "LZOpenFileA");
  rt.register_api_both<&lz32_LZCopy>("lz32.dll",          "LZCopy");
  rt.register_api_both<&lz32_LZClose>("lz32.dll",         "LZClose");
  rt.register_api_both<&lz32_GetExpandedNameA>("lz32.dll","GetExpandedNameA");
  rt.register_soft_stub("kernel32.dll", "ReadConsoleA", StubBehavior::ReturnZero);
}

} // namespace urn::win32
