#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <cstring>
#include <filesystem>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>

namespace urn::win32 {

namespace fs = std::filesystem;

// Helper provided by k32_file.cpp
int get_fd_for_file_handle(HANDLE h);

namespace {

struct FileMappingObj {
  int fd = -1;
  uint64_t max_size = 0;
  DWORD protect = 0;
  ~FileMappingObj() {
    if (fd >= 0) ::close(fd);
  }
};

struct MappedViewObj {
  void* addr = nullptr;
  size_t length = 0;
};

std::mutex g_map_mtx;
std::unordered_map<HANDLE, FileMappingObj*> g_mappings;
std::unordered_map<void*, MappedViewObj> g_views;

URN_MS_ABI BOOL k32_MoveFileExW(LPCWSTR lpExisting, LPCWSTR lpNew, DWORD /*flags*/) {
  if (!lpExisting || !lpNew) return 0;
  std::string src_w = utf::wstr_to_utf8(lpExisting);
  std::string dst_w = utf::wstr_to_utf8(lpNew);
  fs::path src = Runtime::instance().vfs.to_host_path(src_w, false);
  fs::path dst = Runtime::instance().vfs.to_host_path(dst_w, true);
  std::error_code ec;
  if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
  ec.clear();
  fs::rename(src, dst, ec);
  if (ec) {
    // Cross-device move fallback (e.g. game_root -> _game_overlay)
    ec.clear();
    if (fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec)) {
      std::error_code ec_rm;
      fs::remove(src, ec_rm);
      return 1;
    }
    cpu::set_last_error(kErrorFileNotFound);
    return 0;
  }
  return 1;
}

URN_MS_ABI BOOL k32_CopyFileExW(LPCWSTR lpExisting, LPCWSTR lpNew, void*, void*, BOOL*, DWORD flags) {
  if (!lpExisting || !lpNew) return 0;
  std::string src_w = utf::wstr_to_utf8(lpExisting);
  std::string dst_w = utf::wstr_to_utf8(lpNew);
  fs::path src = Runtime::instance().vfs.to_host_path(src_w, false);
  fs::path dst = Runtime::instance().vfs.to_host_path(dst_w, true);
  std::error_code ec;
  auto opts = (flags & 1) ? fs::copy_options::none : fs::copy_options::overwrite_existing;
  if (!fs::copy_file(src, dst, opts, ec)) {
    cpu::set_last_error(kErrorFileNotFound);
    return 0;
  }
  return 1;
}

URN_MS_ABI BOOL k32_CopyFileW(LPCWSTR lpExisting, LPCWSTR lpNew, BOOL fail_if_exists) {
  return k32_CopyFileExW(lpExisting, lpNew, nullptr, nullptr, nullptr, fail_if_exists ? 1u : 0u);
}

URN_MS_ABI BOOL k32_ReplaceFileW(LPCWSTR lpReplaced, LPCWSTR lpReplacement, LPCWSTR lpBackup, DWORD, void*, void*) {
  if (!lpReplaced || !lpReplacement) return 0;
  if (lpBackup) k32_CopyFileW(lpReplaced, lpBackup, 0);
  return k32_MoveFileExW(lpReplacement, lpReplaced, 1);
}

URN_MS_ABI BOOL k32_DeleteFileW(LPCWSTR lpFileName) {
  if (!lpFileName) return 0;
  std::string w = utf::wstr_to_utf8(lpFileName);
  fs::path p = Runtime::instance().vfs.to_host_path(w, false);
  std::error_code ec;
  return fs::remove(p, ec) ? 1 : 0;
}

URN_MS_ABI BOOL k32_RemoveDirectoryW(LPCWSTR lpPathName) {
  return k32_DeleteFileW(lpPathName);
}

URN_MS_ABI BOOL k32_SetEndOfFile(HANDLE h) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) return 0;
  off_t cur = ::lseek(fd, 0, SEEK_CUR);
  if (cur < 0) return 0;
  return ::ftruncate(fd, cur) == 0 ? 1 : 0;
}

URN_MS_ABI DWORD k32_SetFilePointer(HANDLE h, LONG dist_lo, LONG* dist_hi, DWORD method) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) return 0xFFFFFFFFu;
  int64_t dist = static_cast<uint32_t>(dist_lo);
  if (dist_hi) dist |= (static_cast<int64_t>(*dist_hi) << 32);
  else dist = dist_lo;
  int whence = (method == 0) ? SEEK_SET : (method == 1 ? SEEK_CUR : SEEK_END);
  off_t pos = ::lseek(fd, dist, whence);
  if (pos < 0) return 0xFFFFFFFFu;
  if (dist_hi) *dist_hi = static_cast<LONG>(pos >> 32);
  return static_cast<DWORD>(pos & 0xFFFFFFFFULL);
}

URN_MS_ABI DWORD k32_GetFileSize(HANDLE h, DWORD* hi_out) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0) return 0xFFFFFFFFu;
  struct stat st{};
  if (::fstat(fd, &st) != 0) return 0xFFFFFFFFu;
  if (hi_out) *hi_out = static_cast<DWORD>(static_cast<uint64_t>(st.st_size) >> 32);
  return static_cast<DWORD>(static_cast<uint64_t>(st.st_size) & 0xFFFFFFFFULL);
}

URN_MS_ABI HANDLE k32_CreateFileMappingW(HANDLE hFile, void* /*sa*/, DWORD flProtect,
                                         DWORD max_hi, DWORD max_lo, LPCWSTR /*name*/) {
  int raw_fd = (hFile == kInvalidHandle) ? -1 : get_fd_for_file_handle(hFile);
  if (hFile != kInvalidHandle && raw_fd < 0) {
    cpu::set_last_error(kErrorInvalidHandle);
    return nullptr;
  }
  uint64_t max_sz = (static_cast<uint64_t>(max_hi) << 32) | max_lo;
  int fd = -1;
  if (raw_fd >= 0) {
    fd = ::dup(raw_fd);
    if (fd >= 0) {
      struct stat st{};
      if (::fstat(fd, &st) == 0) {
        uint64_t cur_sz = static_cast<uint64_t>(std::max<off_t>(0, st.st_size));
        if (max_sz == 0) {
          max_sz = cur_sz;
          if (max_sz == 0) {
            ::close(fd);
            cpu::set_last_error(1006u /*ERROR_FILE_INVALID*/);
            return nullptr;
          }
        } else if (max_sz > cur_sz) {
          // Per Win32 CreateFileMapping semantics, a writable file mapping larger than
          // the backing file automatically extends the file to max_sz.
          DWORD base_prot = flProtect & 0xFFu;
          bool writable = (base_prot == 0x04u || base_prot == 0x40u || base_prot == 0x08u || base_prot == 0x80u);
          if (writable) {
            if (::ftruncate(fd, static_cast<off_t>(max_sz)) != 0) {
              ::close(fd);
              cpu::set_last_error(112u /*ERROR_DISK_FULL*/);
              return nullptr;
            }
          }
        }
      }
    }
  } else {
    // Back anonymous (pagefile) mappings with memfd so multiple MapViewOfFile views
    // (e.g. CoreCLR W^X dual RX + RW mappings!) alias the exact same physical pages!
    if (max_sz == 0) max_sz = 4096;
    fd = static_cast<int>(::syscall(SYS_memfd_create, "urn_filemap", 0x0001u /*MFD_CLOEXEC*/));
    if (fd >= 0) {
      if (::ftruncate(fd, static_cast<off_t>(max_sz)) != 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }
  auto* obj = new FileMappingObj{fd, max_sz, flProtect};
  std::lock_guard<std::mutex> lock(g_map_mtx);
  g_mappings[obj] = obj;
  return obj;
}

static LPVOID map_view_impl(HANDLE hMap, DWORD access, DWORD off_hi, DWORD off_lo,
                            SIZE_T num_bytes, LPVOID base_hint) {
  FileMappingObj* obj = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_map_mtx);
    auto it = g_mappings.find(hMap);
    if (it == g_mappings.end()) return nullptr;
    obj = it->second;
  }
  uint64_t off = (static_cast<uint64_t>(off_hi) << 32) | off_lo;
  size_t len = num_bytes ? static_cast<size_t>(num_bytes)
                         : ((obj->max_size > off) ? static_cast<size_t>(obj->max_size - off) : 0);
  if (len == 0) len = 4096;
  int prot = PROT_READ | ((access & 0x02) ? PROT_WRITE : 0) | ((access & 0x20) ? PROT_EXEC : 0);
  // FILE_MAP_COPY (0x01) -> MAP_PRIVATE; all other shared/pagefile views -> MAP_SHARED!
  bool is_copy = (access & 0x01u) != 0 && (access & 0x02u) == 0;
  int flags = (obj->fd >= 0) ? (is_copy ? MAP_PRIVATE : MAP_SHARED)
                             : (MAP_PRIVATE | MAP_ANONYMOUS);
  void* ptr = MAP_FAILED;
  if (Runtime::instance().is_32bit_process()) {
    void* slot = alloc_low32_pages(len, 0, (obj->fd >= 0) ? PROT_NONE : prot);
    if (!slot) return nullptr;
    if (obj->fd >= 0) {
      ptr = ::mmap(slot, len, prot, flags | MAP_FIXED, obj->fd, static_cast<off_t>(off));
      if (ptr == MAP_FAILED) { ::munmap(slot, len); return nullptr; }
    } else {
      ptr = slot;
    }
  } else {
    if (base_hint) {
#ifdef MAP_FIXED_NOREPLACE
      ptr = ::mmap(base_hint, len, prot, flags | MAP_FIXED_NOREPLACE, obj->fd, static_cast<off_t>(off));
#else
      ptr = ::mmap(base_hint, len, prot, flags, obj->fd, static_cast<off_t>(off));
#endif
    }
    if (ptr == MAP_FAILED) {
      ptr = ::mmap(nullptr, len, prot, flags, obj->fd, static_cast<off_t>(off));
    }
    if (ptr == MAP_FAILED) return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_map_mtx);
  g_views[ptr] = MappedViewObj{ptr, len};
  return ptr;
}

URN_MS_ABI LPVOID k32_MapViewOfFile(HANDLE hMap, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T num_bytes) {
  return map_view_impl(hMap, access, off_hi, off_lo, num_bytes, nullptr);
}

URN_MS_ABI BOOL k32_UnmapViewOfFile(LPCVOID base) {
  std::lock_guard<std::mutex> lock(g_map_mtx);
  auto it = g_views.find(const_cast<void*>(base));
  if (it == g_views.end()) return 1;
  ::munmap(it->second.addr, it->second.length);
  g_views.erase(it);
  return 1;
}

URN_MS_ABI BOOL k32_GetVolumePathNameW(LPCWSTR /*file*/, LPWSTR out, DWORD len) {
  std::u16string v = u"C:\\";
  if (!out || len <= v.size()) return 0;
  std::memcpy(out, v.data(), (v.size() + 1) * sizeof(char16_t));
  return 1;
}

URN_MS_ABI BOOL k32_GetFileInformationByHandle(HANDLE h, void* info_out) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0 || !info_out) return 0;
  struct stat st{};
  if (::fstat(fd, &st) != 0) return 0;
  struct BY_HANDLE_FILE_INFORMATION {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD dwVolumeSerialNumber;
    DWORD nFileSizeHigh, nFileSizeLow;
    DWORD nNumberOfLinks;
    DWORD nFileIndexHigh, nFileIndexLow;
  };
  auto* out = static_cast<BY_HANDLE_FILE_INFORMATION*>(info_out);
  std::memset(out, 0, sizeof(BY_HANDLE_FILE_INFORMATION));
  out->dwFileAttributes = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
  constexpr uint64_t kDiff = 116444736000000000ULL;
  auto conv = [](const struct timespec& ts) {
    uint64_t t = static_cast<uint64_t>(ts.tv_sec) * 10000000ULL + static_cast<uint64_t>(ts.tv_nsec) / 100ULL + kDiff;
    return FILETIME{static_cast<DWORD>(t & 0xFFFFFFFFULL), static_cast<DWORD>(t >> 32)};
  };
  out->ftCreationTime   = conv(st.st_ctim);
  out->ftLastAccessTime = conv(st.st_atim);
  out->ftLastWriteTime  = conv(st.st_mtim);
  out->dwVolumeSerialNumber = 0x55524E31u;
  uint64_t sz = static_cast<uint64_t>(st.st_size);
  out->nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFULL);
  out->nFileSizeHigh = static_cast<DWORD>(sz >> 32);
  out->nNumberOfLinks = static_cast<DWORD>(st.st_nlink);
  uint64_t ino = static_cast<uint64_t>(st.st_ino);
  out->nFileIndexLow = static_cast<DWORD>(ino & 0xFFFFFFFFULL);
  out->nFileIndexHigh = static_cast<DWORD>(ino >> 32);
  return 1;
}

URN_MS_ABI BOOL k32_GetFileInformationByHandleEx(HANDLE h, DWORD info_class, void* buf, DWORD sz) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0 || !buf) return 0;
  struct stat st{};
  if (::fstat(fd, &st) != 0) return 0;
  if (info_class == 0 && sz >= 36) { // FileBasicInfo
    struct FileBasicInfo {
      int64_t CreationTime;
      int64_t LastAccessTime;
      int64_t LastWriteTime;
      int64_t ChangeTime;
      DWORD   FileAttributes;
    };
    auto* out = static_cast<FileBasicInfo*>(buf);
    std::memset(out, 0, sizeof(FileBasicInfo));
    constexpr int64_t kDiff = 116444736000000000LL;
    auto to_ft = [](const struct timespec& ts) -> int64_t {
      return static_cast<int64_t>(ts.tv_sec) * 10000000LL + static_cast<int64_t>(ts.tv_nsec) / 100LL + kDiff;
    };
    out->CreationTime   = to_ft(st.st_ctim);
    out->LastAccessTime = to_ft(st.st_atim);
    out->LastWriteTime  = to_ft(st.st_mtim);
    out->ChangeTime     = to_ft(st.st_ctim);
    out->FileAttributes = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    return 1;
  }
  if (info_class == 1 && sz >= 24) { // FileStandardInfo
    struct FileStandardInfo {
      int64_t AllocationSize;
      int64_t EndOfFile;
      DWORD   NumberOfLinks;
      BYTE    DeletePending;
      BYTE    Directory;
      WORD    Pad;
    };
    auto* out = static_cast<FileStandardInfo*>(buf);
    std::memset(out, 0, sizeof(FileStandardInfo));
    out->AllocationSize = static_cast<int64_t>(st.st_size);
    out->EndOfFile = static_cast<int64_t>(st.st_size);
    out->NumberOfLinks = static_cast<DWORD>(st.st_nlink);
    out->Directory = S_ISDIR(st.st_mode) ? 1 : 0;
    return 1;
  }
  return 0;
}

URN_MS_ABI BOOL k32_SetFileInformationByHandle(HANDLE h, DWORD info_class, void* buf, DWORD sz) {
  int fd = get_fd_for_file_handle(h);
  if (fd < 0 || !buf) return 0;
  if (info_class == 6 /*FileEndOfFileInfo*/ && sz >= 8) {
    int64_t new_len = 0;
    std::memcpy(&new_len, buf, 8);
    return (::ftruncate(fd, static_cast<off_t>(new_len)) == 0) ? 1 : 0;
  }
  if (info_class == 0 /*FileBasicInfo*/ && sz >= 32) {
    constexpr int64_t kDiff = 116444736000000000LL;
    auto to_ts = [](int64_t ft) -> struct timespec {
      if (ft <= 0) return {0, UTIME_OMIT};
      int64_t u = ft - kDiff;
      return {static_cast<time_t>(u / 10000000LL), static_cast<long>((u % 10000000LL) * 100LL)};
    };
    const auto* fts = static_cast<const int64_t*>(buf);
    struct timespec times[2] = {to_ts(fts[1]), to_ts(fts[2])};
    ::futimens(fd, times);
    return 1;
  }
  return 1;
}

URN_MS_ABI BOOL k32_CreateSymbolicLinkW(LPCWSTR link_path, LPCWSTR target_path, DWORD) {
  if (!link_path || !target_path) return 0;
  std::string l8 = utf::wstr_to_utf8(link_path);
  std::string t8 = utf::wstr_to_utf8(target_path);
  auto hl = Runtime::instance().vfs.to_host_path(l8, true);
  auto ht = Runtime::instance().vfs.to_host_path(t8, false);
  return (::symlink(ht.c_str(), hl.c_str()) == 0) ? 1 : 0;
}

URN_MS_ABI BOOL k32_GetDiskFreeSpaceExW(LPCWSTR dir, ULONGLONG* avail, ULONGLONG* total, ULONGLONG* free_b) {
  std::string p8 = dir ? utf::wstr_to_utf8(dir) : "C:\\Game";
  auto hp = Runtime::instance().vfs.to_host_path(p8);
  struct statvfs sv{};
  if (::statvfs(hp.c_str(), &sv) != 0) {
    ::statvfs(Runtime::instance().vfs.save_root.c_str(), &sv);
  }
  ULONGLONG bs = sv.f_frsize ? sv.f_frsize : 4096ULL;
  if (avail)  *avail  = static_cast<ULONGLONG>(sv.f_bavail) * bs;
  if (total)  *total  = static_cast<ULONGLONG>(sv.f_blocks) * bs;
  if (free_b) *free_b = static_cast<ULONGLONG>(sv.f_bfree)  * bs;
  return 1;
}

URN_MS_ABI BOOL k32_MoveFileW(LPCWSTR lpExisting, LPCWSTR lpNew) {
  return k32_MoveFileExW(lpExisting, lpNew, 0);
}
URN_MS_ABI BOOL k32_MoveFileExA(LPCSTR lpExisting, LPCSTR lpNew, DWORD flags) {
  if (!lpExisting || !lpNew) return 0;
  std::u16string w1 = utf::ansi_to_utf16(lpExisting);
  std::u16string w2 = utf::ansi_to_utf16(lpNew);
  return k32_MoveFileExW(w1.c_str(), w2.c_str(), flags);
}
URN_MS_ABI BOOL k32_MoveFileA(LPCSTR lpExisting, LPCSTR lpNew) {
  return k32_MoveFileExA(lpExisting, lpNew, 0);
}
URN_MS_ABI BOOL k32_FlushViewOfFile(const void* base, SIZE_T bytes) {
  if (!base) return 0;
  uintptr_t page = reinterpret_cast<uintptr_t>(base) & ~uintptr_t(0xFFF);
  size_t len = bytes ? (bytes + (reinterpret_cast<uintptr_t>(base) - page)) : 4096;
  ::msync(reinterpret_cast<void*>(page), len, MS_SYNC);
  return 1;
}

URN_MS_ABI BOOL k32_DeleteFileA(LPCSTR lpFileName) {
  if (!lpFileName) return 0;
  std::u16string w = utf::ansi_to_utf16(lpFileName);
  return k32_DeleteFileW(w.c_str());
}

URN_MS_ABI DWORD k32_GetLogicalDriveStringsW(DWORD nBufferLength, LPWSTR lpBuffer) {
  const char16_t drives[] = u"C:\\\0";
  constexpr DWORD kChars = 4; // 'C', ':', '\\', '\0' (+ extra '\0' terminator)
  if (!lpBuffer || nBufferLength <= kChars) return kChars + 1;
  std::memcpy(lpBuffer, drives, sizeof(drives));
  lpBuffer[kChars] = 0;
  return kChars;
}

URN_MS_ABI BOOL k32_GetVolumeInformationW(LPCWSTR, LPWSTR vol_name, DWORD vol_sz,
                                          DWORD* serial, DWORD* max_comp, DWORD* fs_flags,
                                          LPWSTR fs_name, DWORD fs_sz) {
  if (vol_name && vol_sz > 0) {
    const char16_t* vn = u"UrnDisk";
    DWORD c = std::min<DWORD>(7u, vol_sz - 1);
    std::memcpy(vol_name, vn, c * sizeof(char16_t));
    vol_name[c] = 0;
  }
  if (serial)   *serial   = 0x55524E30u;
  if (max_comp) *max_comp = 255u;
  if (fs_flags) *fs_flags = 0x0000000Fu; // CASE_PRESERVED | UNICODE_ON_DISK
  if (fs_name && fs_sz > 0) {
    const char16_t* fn = u"NTFS";
    DWORD c = std::min<DWORD>(4u, fs_sz - 1);
    std::memcpy(fs_name, fn, c * sizeof(char16_t));
    fs_name[c] = 0;
  }
  return 1;
}

URN_MS_ABI BOOL k32_CancelSynchronousIo(HANDLE) {
  cpu::set_last_error(1168); // ERROR_NOT_FOUND
  return 0;
}

URN_MS_ABI HANDLE k32_CreateFileMappingA(HANDLE hFile, void* sa, DWORD flProtect,
                                         DWORD maxHi, DWORD maxLo, LPCSTR lpName) {
  std::u16string wn = lpName ? utf::ansi_to_utf16(lpName) : std::u16string{};
  return k32_CreateFileMappingW(hFile, sa, flProtect, maxHi, maxLo, lpName ? wn.c_str() : nullptr);
}

URN_MS_ABI LPVOID k32_MapViewOfFileEx(HANDLE hMap, DWORD access, DWORD offHi, DWORD offLo,
                                      SIZE_T bytes, LPVOID baseHint) {
  return map_view_impl(hMap, access, offHi, offLo, bytes, baseHint);
}

} // namespace

bool close_mapping_handle(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_map_mtx);
  auto it = g_mappings.find(h);
  if (it == g_mappings.end()) return false;
  delete it->second;
  g_mappings.erase(it);
  return true;
}

void register_k32_fs_extra(Runtime& rt) {
  URN_REG_K32(rt, "MoveFileExW",        k32_MoveFileExW);
  URN_REG_K32(rt, "MoveFileW",          k32_MoveFileW);
  URN_REG_K32(rt, "MoveFileExA",        k32_MoveFileExA);
  URN_REG_K32(rt, "MoveFileA",          k32_MoveFileA);
  URN_REG_K32(rt, "FlushViewOfFile",    k32_FlushViewOfFile);
  URN_REG_K32_BOTH(rt, "CopyFileExW",                k32_CopyFileExW);
  URN_REG_K32(rt, "CopyFileW",          k32_CopyFileW);
  URN_REG_K32(rt, "ReplaceFileW",       k32_ReplaceFileW);
  URN_REG_K32(rt, "DeleteFileW",        k32_DeleteFileW);
  URN_REG_K32(rt, "DeleteFileA",        k32_DeleteFileA);
  URN_REG_K32(rt, "GetLogicalDriveStringsW", k32_GetLogicalDriveStringsW);
  URN_REG_K32(rt, "GetVolumeInformationW",   k32_GetVolumeInformationW);
  URN_REG_K32(rt, "CancelSynchronousIo",     k32_CancelSynchronousIo);
  URN_REG_K32(rt, "RemoveDirectoryW",   k32_RemoveDirectoryW);
  URN_REG_K32(rt, "SetEndOfFile",       k32_SetEndOfFile);
  URN_REG_K32(rt, "SetFilePointer",     k32_SetFilePointer);
  URN_REG_K32(rt, "GetFileSize",        k32_GetFileSize);
  URN_REG_K32(rt, "CreateFileMappingW", k32_CreateFileMappingW);
  URN_REG_K32(rt, "CreateFileMappingA", k32_CreateFileMappingA);
  URN_REG_K32(rt, "MapViewOfFile",      k32_MapViewOfFile);
  URN_REG_K32(rt, "MapViewOfFileEx",    k32_MapViewOfFileEx);
  URN_REG_K32(rt, "UnmapViewOfFile",    k32_UnmapViewOfFile);
  URN_REG_K32(rt, "GetVolumePathNameW", k32_GetVolumePathNameW);
  URN_REG_K32(rt, "GetFileInformationByHandle",   k32_GetFileInformationByHandle);
  URN_REG_K32(rt, "GetFileInformationByHandleEx", k32_GetFileInformationByHandleEx);
  URN_REG_K32_BOTH(rt, "SetFileInformationByHandle", k32_SetFileInformationByHandle);
  URN_REG_K32(rt, "CreateSymbolicLinkW",          k32_CreateSymbolicLinkW);
  URN_REG_K32(rt, "GetDiskFreeSpaceExW",k32_GetDiskFreeSpaceExW);
}

} // namespace urn::win32
