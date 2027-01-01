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
#include <string>
#include <unistd.h>

namespace urn::win32 {

int get_fd_for_file_handle(HANDLE h);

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
  if (ret_len) *ret_len = 5; // "C:\\\0\0"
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

URN_MS_ABI BOOL k32_FindNextVolumeW(HANDLE /*h*/, LPWSTR /*buf*/, DWORD /*len*/) {
  cpu::set_last_error(18 /*ERROR_NO_MORE_FILES*/);
  return 0;
}

URN_MS_ABI BOOL k32_FindVolumeClose(HANDLE /*h*/) { return 1; }

URN_MS_ABI HANDLE k32_FindFirstChangeNotificationW(LPCWSTR /*path*/, BOOL /*watch_sub*/, DWORD /*filter*/) {
  // Return an unsignaled manual-reset event handle so WaitForSingleObject/MultipleObjects sleeps cleanly!
  return kernel::create_event(/*manual_reset=*/true, /*initial_state=*/false);
}

URN_MS_ABI BOOL k32_FindCloseChangeNotification(HANDLE h) {
  return kernel::close_object_handle(h) ? 1 : 0;
}

URN_MS_ABI BOOL k32_ReadDirectoryChangesW(HANDLE /*hDir*/, void* /*buf*/, DWORD /*len*/, BOOL /*sub*/,
                                          DWORD /*filter*/, DWORD* bytes_ret, void* /*ov*/, void* /*cb*/) {
  if (bytes_ret) *bytes_ret = 0;
  cpu::set_last_error(50 /*ERROR_NOT_SUPPORTED*/);
  return 0;
}

// ---------------------------------------------------------------------------
// 2. Named Pipes
// ---------------------------------------------------------------------------
URN_MS_ABI HANDLE k32_CreateNamedPipeW(LPCWSTR, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, void*) {
  cpu::set_last_error(5 /*ERROR_ACCESS_DENIED*/);
  return kInvalidHandle;
}

URN_MS_ABI BOOL k32_WaitNamedPipeW(LPCWSTR /*name*/, DWORD /*timeout*/) {
  cpu::set_last_error(2 /*ERROR_FILE_NOT_FOUND*/);
  return 0;
}

URN_MS_ABI BOOL k32_SetNamedPipeHandleState(HANDLE /*h*/, DWORD* /*mode*/, DWORD* /*max_coll*/, DWORD* /*collect_t*/) {
  return 1;
}

URN_MS_ABI BOOL k32_GetNamedPipeHandleStateA(HANDLE /*h*/, DWORD* state, DWORD* cur_inst,
                                             DWORD* max_coll, DWORD* collect_t, LPSTR user, DWORD max_user) {
  if (state) *state = 0;
  if (cur_inst) *cur_inst = 1;
  if (max_coll) *max_coll = 0;
  if (collect_t) *collect_t = 0;
  if (user && max_user > 0) user[0] = '\0';
  return 1;
}

URN_MS_ABI BOOL k32_TransactNamedPipe(HANDLE /*h*/, void* /*in*/, DWORD /*in_sz*/, void* /*out*/,
                                      DWORD /*out_sz*/, DWORD* bytes_read, void* /*ov*/) {
  if (bytes_read) *bytes_read = 0;
  cpu::set_last_error(6 /*ERROR_INVALID_HANDLE*/);
  return 0;
}

// ---------------------------------------------------------------------------
// 3. Serial Communications (Comm*)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL k32_ClearCommError(HANDLE /*h*/, DWORD* errs, void* comstat) {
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

// Thin 32-bit handle-unwrapping adapters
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

} // namespace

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
  URN_REG_K32_BOTH(rt, "CreateNamedPipeW",                   k32_CreateNamedPipeW);
  URN_REG_K32_BOTH(rt, "WaitNamedPipeW",                     k32_WaitNamedPipeW);
  URN_REG_K32_BOTH(rt, "SetNamedPipeHandleState",            k32_SetNamedPipeHandleState);
  URN_REG_K32_BOTH(rt, "GetNamedPipeHandleStateA",           k32_GetNamedPipeHandleStateA);
  URN_REG_K32_BOTH(rt, "TransactNamedPipe",                  k32_TransactNamedPipe);
  reg32_fwd("kernel32.dll", "CreateNamedPipeA",              8);
  reg32_fwd("kernel32.dll", "ConnectNamedPipe",              2);
  reg32_fwd("kernel32.dll", "DisconnectNamedPipe",           1);
  reg32_fwd("kernel32.dll", "ReplaceFileW",                  6);
  reg32_fwd("kernel32.dll", "GetVolumePathNameW",            3);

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
