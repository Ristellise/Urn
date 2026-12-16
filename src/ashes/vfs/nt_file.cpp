#include "runtime/win32_types.hpp"
#include "runtime/wow32_bridge.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace urn::win32 {

namespace fs = std::filesystem;

bool get_path_for_file_handle(HANDLE h, std::filesystem::path* out_path);
int  get_fd_for_file_handle(HANDLE h);

namespace {

constexpr LONG kStatusSuccess           = 0x00000000L;
constexpr LONG kStatusNoMoreFiles       = static_cast<LONG>(0x80000006u);
constexpr LONG kStatusBufferOverflow    = static_cast<LONG>(0x80000005u);
constexpr LONG kStatusObjectNameNotFound= static_cast<LONG>(0xC0000034u);
constexpr LONG kStatusInvalidHandle     = static_cast<LONG>(0xC0000008u);

struct UNICODE_STRING {
  WORD   Length;
  WORD   MaximumLength;
  WORD   Pad[2];
  LPWSTR Buffer;
};

struct OBJECT_ATTRIBUTES {
  ULONG           Length;
  ULONG           Pad0;
  HANDLE          RootDirectory;
  UNICODE_STRING* ObjectName;
  ULONG           Attributes;
  ULONG           Pad1;
  void*           SecurityDescriptor;
  void*           SecurityQualityOfService;
};

struct IO_STATUS_BLOCK {
  union {
    LONG  Status;
    void* Pointer;
  };
  ULONG_PTR Information;
};

struct NtDirHandle {
  fs::path host_path;
  std::vector<fs::path> entries;
  size_t cursor = 0;
  bool scanned = false;
};

std::mutex g_ntdir_mtx;
std::unordered_map<HANDLE, NtDirHandle*> g_ntdirs;

// Exact Win64 FILE_FULL_DIR_INFORMATION header (68 bytes + FileName[])
struct FILE_FULL_DIR_INFORMATION_HDR {
  ULONG    NextEntryOffset;
  ULONG    FileIndex;
  int64_t  CreationTime;
  int64_t  LastAccessTime;
  int64_t  LastWriteTime;
  int64_t  ChangeTime;
  int64_t  EndOfFile;
  int64_t  AllocationSize;
  ULONG    FileAttributes;
  ULONG    FileNameLength; // in BYTES
  ULONG    EaSize;
};
static_assert(offsetof(FILE_FULL_DIR_INFORMATION_HDR, EaSize) + 4 == 68);

URN_MS_ABI LONG ntdll_NtCreateFile(HANDLE* FileHandle, DWORD /*DesiredAccess*/,
                                   OBJECT_ATTRIBUTES* ObjAttr, IO_STATUS_BLOCK* IoStatus,
                                   int64_t* /*AllocSize*/, ULONG /*FileAttrs*/, ULONG /*Share*/,
                                   ULONG /*CreateDisp*/, ULONG /*CreateOpts*/, void*, ULONG) {
  if (!FileHandle || !ObjAttr || !ObjAttr->ObjectName) {
    return kStatusObjectNameNotFound;
  }
  const auto* us = ObjAttr->ObjectName;
  std::u16string_view wsv(us->Buffer, us->Length / 2);
  std::string win_path = utf::utf16_to_utf8(wsv);

  // Strip NT namespace prefixes: \??\C:\... or \DosDevices\C:\...
  if (win_path.starts_with("\\??\\")) win_path.erase(0, 4);
  else if (win_path.starts_with("\\DosDevices\\")) win_path.erase(0, 12);

  fs::path host;
  if (ObjAttr->RootDirectory) {
    std::lock_guard<std::mutex> lock(g_ntdir_mtx);
    auto it = g_ntdirs.find(ObjAttr->RootDirectory);
    if (it != g_ntdirs.end()) {
      host = it->second->host_path / win_path;
    }
  }
  if (host.empty()) {
    host = Runtime::instance().vfs.to_host_path(win_path, false);
  }

  std::error_code ec;
  if (!fs::exists(host, ec)) {
    if (IoStatus) { IoStatus->Status = kStatusObjectNameNotFound; IoStatus->Information = 0; }
    *FileHandle = nullptr;
    return kStatusObjectNameNotFound;
  }

  if (fs::is_directory(host, ec)) {
    auto* dh = new NtDirHandle{host, {}, 0, false};
    std::lock_guard<std::mutex> lock(g_ntdir_mtx);
    g_ntdirs[dh] = dh;
    *FileHandle = dh;
    if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = 1; }
    URN_TRACE("ntfs", "NtCreateFile(dir '%s' -> '%s') -> %p", win_path.c_str(), host.string().c_str(), static_cast<void*>(dh));
    return kStatusSuccess;
  }

  // Regular file -> delegate to CreateFileW
  using FnCreateFileW = HANDLE (URN_MS_ABI *)(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  auto cf = reinterpret_cast<FnCreateFileW>(Runtime::instance().get_host_proc_address("kernel32.dll", "CreateFileW"));
  std::u16string w = utf::utf8_to_utf16(win_path);
  HANDLE h = cf ? cf(w.c_str(), 0x80000000u, 7, nullptr, 3, 0x80, nullptr) : kInvalidHandle;
  if (h == kInvalidHandle) {
    if (IoStatus) { IoStatus->Status = kStatusObjectNameNotFound; IoStatus->Information = 0; }
    return kStatusObjectNameNotFound;
  }
  *FileHandle = h;
  if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = 1; }
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtQueryDirectoryFile(HANDLE FileHandle, HANDLE /*Event*/, void* /*Apc*/, void* /*ApcCtx*/,
                                           IO_STATUS_BLOCK* IoStatus, void* FileInformation, ULONG Length,
                                           ULONG FileInformationClass, BYTE ReturnSingleEntry,
                                           UNICODE_STRING* /*FileName*/, BYTE RestartScan) {
  NtDirHandle* dh = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_ntdir_mtx);
    auto it = g_ntdirs.find(FileHandle);
    if (it != g_ntdirs.end()) {
      dh = it->second;
    } else {
      fs::path host_p;
      if (get_path_for_file_handle(FileHandle, &host_p)) {
        std::error_code ec;
        if (fs::is_directory(host_p, ec)) {
          dh = new NtDirHandle{host_p, {}, 0, false};
          g_ntdirs[FileHandle] = dh;
        }
      }
    }
    if (!dh) return kStatusInvalidHandle;
  }

  if (!dh->scanned || RestartScan) {
    dh->entries.clear();
    dh->cursor = 0;
    dh->scanned = true;
    std::error_code ec;
    auto& vfs = Runtime::instance().vfs;
    std::vector<fs::path> dirs = vfs.to_host_dirs(vfs.to_win_path(dh->host_path));
    if (dirs.empty()) dirs.push_back(dh->host_path);
    std::unordered_set<std::string> seen;
    for (const auto& d : dirs) {
      for (const auto& e : fs::directory_iterator(d, ec)) {
        std::string low = utf::ascii_lower(e.path().filename().string());
        if (seen.insert(low).second) dh->entries.push_back(e.path());
      }
    }
  }

  if (dh->cursor >= dh->entries.size()) {
    if (IoStatus) { IoStatus->Status = kStatusNoMoreFiles; IoStatus->Information = 0; }
    return kStatusNoMoreFiles;
  }

  // Only FILE_FULL_DIR_INFORMATION (2) and FILE_BOTH_DIR_INFORMATION (3) are used by .NET FileSystemEnumerator
  const size_t hdr_sz = (FileInformationClass == 3) ? 94u : 68u;
  uint8_t* out = static_cast<uint8_t*>(FileInformation);
  size_t offset = 0;
  size_t last_entry_off = 0;
  bool wrote_any = false;

  while (dh->cursor < dh->entries.size()) {
    const fs::path& p = dh->entries[dh->cursor];
    std::u16string wname = utf::utf8_to_utf16(p.filename().string());
    size_t name_bytes = wname.size() * sizeof(char16_t);
    size_t rec_sz = hdr_sz + name_bytes;
    size_t aligned_sz = (rec_sz + 7u) & ~7u;

    if (offset + rec_sz > Length) {
      if (!wrote_any) {
        if (IoStatus) { IoStatus->Status = kStatusBufferOverflow; IoStatus->Information = 0; }
        return kStatusBufferOverflow;
      }
      break;
    }

    if (wrote_any) {
      ULONG delta = static_cast<ULONG>(offset - last_entry_off);
      std::memcpy(out + last_entry_off, &delta, 4);
    }

    std::memset(out + offset, 0, std::min(aligned_sz, static_cast<size_t>(Length) - offset));
    auto* hdr = reinterpret_cast<FILE_FULL_DIR_INFORMATION_HDR*>(out + offset);
    std::error_code ec;
    bool is_dir = fs::is_directory(p, ec);
    hdr->FileAttributes = is_dir ? 0x10u : 0x80u;
    if (!is_dir) {
      uint64_t sz = fs::file_size(p, ec);
      hdr->EndOfFile = static_cast<int64_t>(sz);
      hdr->AllocationSize = static_cast<int64_t>(sz);
    }
    hdr->FileNameLength = static_cast<ULONG>(name_bytes);
    std::memcpy(out + offset + hdr_sz, wname.data(), name_bytes);

    last_entry_off = offset;
    offset += aligned_sz;
    wrote_any = true;
    ++dh->cursor;
    if (ReturnSingleEntry) break;
  }

  if (IoStatus) {
    IoStatus->Status = kStatusSuccess;
    IoStatus->Information = offset;
  }
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtClose(HANDLE h) {
  {
    std::lock_guard<std::mutex> lock(g_ntdir_mtx);
    auto it = g_ntdirs.find(h);
    if (it != g_ntdirs.end()) {
      delete it->second;
      g_ntdirs.erase(it);
      return kStatusSuccess;
    }
  }
  close_file_handle(h);
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtOpenFile(HANDLE* FileHandle, DWORD DesiredAccess, OBJECT_ATTRIBUTES* ObjAttr,
                                 IO_STATUS_BLOCK* IoStatus, ULONG Share, ULONG OpenOpts) {
  return ntdll_NtCreateFile(FileHandle, DesiredAccess, ObjAttr, IoStatus, nullptr, 0x80, Share, 1, OpenOpts, nullptr, 0);
}

URN_MS_ABI LONG ntdll_NtReadFile(HANDLE FileHandle, HANDLE, void*, void*, IO_STATUS_BLOCK* IoStatus,
                                 void* Buffer, ULONG Length, int64_t* ByteOffset, ULONG*) {
  int fd = get_fd_for_file_handle(FileHandle);
  if (fd < 0 || !Buffer) return kStatusInvalidHandle;
  ssize_t r = (ByteOffset && *ByteOffset >= 0)
      ? ::pread(fd, Buffer, Length, static_cast<off_t>(*ByteOffset))
      : ::read(fd, Buffer, Length);
  if (r < 0) return static_cast<LONG>(0xC0000001u);
  if (r == 0 && Length > 0) {
    if (IoStatus) { IoStatus->Status = static_cast<LONG>(0xC0000011u); IoStatus->Information = 0; }
    return static_cast<LONG>(0xC0000011u);
  }
  if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = static_cast<ULONG_PTR>(r); }
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtWriteFile(HANDLE FileHandle, HANDLE, void*, void*, IO_STATUS_BLOCK* IoStatus,
                                  const void* Buffer, ULONG Length, int64_t* ByteOffset, ULONG*) {
  int fd = get_fd_for_file_handle(FileHandle);
  if (fd < 0 || !Buffer) return kStatusInvalidHandle;
  ssize_t w = (ByteOffset && *ByteOffset >= 0)
      ? ::pwrite(fd, Buffer, Length, static_cast<off_t>(*ByteOffset))
      : ::write(fd, Buffer, Length);
  if (w < 0) return static_cast<LONG>(0xC0000001u);
  if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = static_cast<ULONG_PTR>(w); }
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtQueryInformationFile(HANDLE FileHandle, IO_STATUS_BLOCK* IoStatus,
                                             void* FileInfo, ULONG Length, ULONG FileInfoClass) {
  int fd = get_fd_for_file_handle(FileHandle);
  if (fd >= 0 && FileInfo) {
    struct stat st{};
    if (FileInfoClass == 5 /*FileStandardInformation*/ && Length >= 24 && ::fstat(fd, &st) == 0) {
      std::memset(FileInfo, 0, 24);
      uint64_t sz = static_cast<uint64_t>(st.st_size);
      uint64_t alloc_sz = (sz + 4095u) & ~uint64_t(4095);
      uint32_t nlinks = 1;
      auto* b = static_cast<uint8_t*>(FileInfo);
      std::memcpy(b + 0, &alloc_sz, 8); std::memcpy(b + 8, &sz, 8); std::memcpy(b + 16, &nlinks, 4);
      b[21] = S_ISDIR(st.st_mode) ? 1 : 0;
      if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = 24; }
      return kStatusSuccess;
    }
    if (FileInfoClass == 14 /*FilePositionInformation*/ && Length >= 8) {
      off_t pos = ::lseek(fd, 0, SEEK_CUR);
      int64_t p64 = (pos >= 0) ? static_cast<int64_t>(pos) : 0;
      std::memcpy(FileInfo, &p64, 8);
      if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = 8; }
      return kStatusSuccess;
    }
  }
  if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = 0; }
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtSetInformationFile(HANDLE FileHandle, IO_STATUS_BLOCK* IoStatus,
                                           void* FileInfo, ULONG Length, ULONG FileInfoClass) {
  int fd = get_fd_for_file_handle(FileHandle);
  if (fd >= 0 && FileInfoClass == 14 && FileInfo && Length >= 8) {
    int64_t pos = *static_cast<const int64_t*>(FileInfo);
    ::lseek(fd, static_cast<off_t>(pos), SEEK_SET);
  }
  if (IoStatus) { IoStatus->Status = kStatusSuccess; IoStatus->Information = 0; }
  return kStatusSuccess;
}

URN_MS_ABI LONG ntdll_NtProtectVirtualMemory(HANDLE, void** BaseAddress, SIZE_T* RegionSize,
                                             ULONG NewProtect, ULONG* OldProtect) {
  if (!BaseAddress || !RegionSize) return static_cast<LONG>(0xC000000Du);
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uintptr_t lo = reinterpret_cast<uintptr_t>(*BaseAddress) & ~(ps - 1);
  size_t ln = ((reinterpret_cast<uintptr_t>(*BaseAddress) + *RegionSize - lo) + ps - 1) & ~(ps - 1);
  int prot = PROT_READ | ((NewProtect & 0xCCu) ? PROT_WRITE : 0) | ((NewProtect & 0xF0u) ? PROT_EXEC : 0);
  mprotect(reinterpret_cast<void*>(lo), ln, prot);
  if (OldProtect) *OldProtect = 0x40u;
  return kStatusSuccess;
}

URN_MS_ABI void ntdll_RtlInitUnicodeString(UNICODE_STRING* Dest, LPCWSTR Src) {
  if (!Dest) return;
  if (Src) {
    WORD bytes = static_cast<WORD>(w16len(Src) * 2);
    Dest->Length = bytes; Dest->MaximumLength = static_cast<WORD>(bytes + 2); Dest->Buffer = const_cast<LPWSTR>(Src);
  } else {
    Dest->Length = Dest->MaximumLength = 0; Dest->Buffer = nullptr;
  }
}

URN_MS_ABI void ntdll_RtlFreeUnicodeString(UNICODE_STRING* Str) {
  if (!Str) return;
  std::free(Str->Buffer);
  Str->Length = Str->MaximumLength = 0; Str->Buffer = nullptr;
}

URN_MS_ABI BYTE ntdll_RtlDosPathNameToNtPathName_U(LPCWSTR DosName, UNICODE_STRING* NtName,
                                                   LPWSTR* FilePart, void* RelativeName) {
  if (!DosName || !NtName) return 0;
  std::u16string s(DosName, w16len(DosName));
  for (auto& c : s) { if (c == u'/') c = u'\\'; }
  std::u16string nt = s.starts_with(u"\\??\\") ? s : (u"\\??\\" + s);
  auto* buf = static_cast<char16_t*>(std::malloc((nt.size() + 1) * 2));
  if (!buf) return 0;
  std::memcpy(buf, nt.data(), (nt.size() + 1) * 2);
  NtName->Length = static_cast<WORD>(nt.size() * 2);
  NtName->MaximumLength = static_cast<WORD>((nt.size() + 1) * 2);
  NtName->Buffer = buf;
  if (FilePart) {
    auto slash = nt.find_last_of(u'\\');
    *FilePart = (slash != std::u16string::npos && slash + 1 < nt.size()) ? (buf + slash + 1) : nullptr;
  }
  if (RelativeName) std::memset(RelativeName, 0, 24);
  return 1;
}

#if defined(URN_HOST_X86_64)
bool is_guest64_detoured(void* fn) {
  if (!fn) return false;
  const auto* b = static_cast<const uint8_t*>(fn);
  // Unhooked Urn Win64 hot-patchable stubs begin with `48 8D 64 24 00` (`lea rsp, [rsp+0]`).
  return !(b[0] == 0x48 && b[1] == 0x8D && b[2] == 0x64);
}
#endif

} // namespace

bool try_read_guest_hooked_nt_file(std::string_view win_path, std::vector<uint8_t>* out_bytes) {
  if (!out_bytes || win_path.empty()) return false;
  auto& rt = Runtime::instance();
  if (rt.is_32bit_process()) {
    return try_read_guest_hooked_nt_file32(win_path, out_bytes);
  }
#if defined(URN_HOST_X86_64)
  thread_local bool t_in_probe64 = false;
  if (t_in_probe64) return false;

  auto* nt = rt.find_loaded_module("ntdll.dll");
  if (!nt) return false;
  void* fn_open  = rt.get_proc_address(nt, "ZwOpenFile",   0, false, false);
  void* fn_creat = rt.get_proc_address(nt, "ZwCreateFile", 0, false, false);
  void* fn_read  = rt.get_proc_address(nt, "ZwReadFile",   0, false, false);
  void* fn_close = rt.get_proc_address(nt, "ZwClose",      0, false, false);
  if (!fn_read || !fn_close) return false;
  bool open_hooked  = is_guest64_detoured(fn_open);
  bool creat_hooked = is_guest64_detoured(fn_creat);
  if (!open_hooked && !creat_hooked) return false;

  t_in_probe64 = true;
  struct Guard { bool& f; ~Guard() { f = false; } } guard{t_in_probe64};

  std::string norm(win_path);
  for (char& c : norm) { if (c == '/') c = '\\'; }
  std::u16string nt_path = utf::utf8_to_utf16(norm.starts_with("\\??\\") ? norm : ("\\??\\" + norm));

  UNICODE_STRING us{};
  us.Length = static_cast<WORD>(nt_path.size() * 2);
  us.MaximumLength = static_cast<WORD>((nt_path.size() + 1) * 2);
  us.Buffer = nt_path.data();

  OBJECT_ATTRIBUTES oa{};
  oa.Length = sizeof(oa);
  oa.ObjectName = &us;
  oa.Attributes = 0x40u;

  IO_STATUS_BLOCK iosb{};
  HANDLE hfile = nullptr;
  LONG status = kStatusObjectNameNotFound;

  if (open_hooked) {
    using FnOpen = LONG (URN_MS_ABI *)(HANDLE*, DWORD, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, ULONG, ULONG);
    status = reinterpret_cast<FnOpen>(fn_open)(&hfile, 0x80100080u, &oa, &iosb, 7u, 0x20u);
  }
  if ((status < 0 || !hfile) && creat_hooked) {
    using FnCreate = LONG (URN_MS_ABI *)(HANDLE*, DWORD, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, int64_t*, ULONG, ULONG, ULONG, ULONG, void*, ULONG);
    status = reinterpret_cast<FnCreate>(fn_creat)(&hfile, 0x80100080u, &oa, &iosb, nullptr, 0x80u, 7u, 1u, 0x20u, nullptr, 0);
  }
  if (status < 0 || !hfile) return false;

  out_bytes->clear();
  std::vector<uint8_t> chunk(65536);
  int64_t offset = 0;
  using FnRead  = LONG (URN_MS_ABI *)(HANDLE, HANDLE, void*, void*, IO_STATUS_BLOCK*, void*, ULONG, int64_t*, ULONG*);
  using FnClose = LONG (URN_MS_ABI *)(HANDLE);
  for (int iter = 0; iter < 4096; ++iter) {
    iosb = {};
    LONG rs = reinterpret_cast<FnRead>(fn_read)(hfile, nullptr, nullptr, nullptr, &iosb,
                                                chunk.data(), static_cast<ULONG>(chunk.size()), &offset, nullptr);
    if (rs < 0 || iosb.Information == 0) break;
    size_t got = std::min<size_t>(static_cast<size_t>(iosb.Information), chunk.size());
    out_bytes->insert(out_bytes->end(), chunk.begin(), chunk.begin() + static_cast<ptrdiff_t>(got));
    offset += static_cast<int64_t>(got);
    if (got < chunk.size()) break;
  }
  reinterpret_cast<FnClose>(fn_close)(hfile);
  if (!out_bytes->empty()) {
    URN_INFO("loader", "Read virtualized file '%s' via guest-hooked ZwOpenFile64 (%zu bytes)",
             norm.c_str(), out_bytes->size());
    return true;
  }
#endif
  return false;
}

bool close_ntdir_handle(HANDLE h) {
  std::lock_guard<std::mutex> lock(g_ntdir_mtx);
  auto it = g_ntdirs.find(h);
  if (it == g_ntdirs.end()) return false;
  delete it->second;
  g_ntdirs.erase(it);
  return true;
}

URN_MS_ABI DWORD ntdll_RtlNtStatusToDosError(LONG status) {
  switch (static_cast<uint32_t>(status)) {
    case 0x00000000u: return kErrorSuccess;
    case 0x80000006u: return kErrorNoMoreFiles;
    case 0x80000005u: return kErrorInsufficientBuffer;
    case 0xC0000008u: return kErrorInvalidHandle;
    case 0xC000000Fu:
    case 0xC0000034u: return kErrorFileNotFound;
    case 0xC000003Au: return kErrorPathNotFound;
    default:          return 317; // ERROR_MR_MID_NOT_FOUND
  }
}

URN_MS_ABI int32_t ntdll_wine_dbg_header(int32_t, void*, const char*, const char*) {
  return -1;
}
URN_MS_ABI const char* ntdll_wine_dbg_strdup(const char*) {
  return "";
}
URN_MS_ABI int32_t ntdll_NtQuerySystemTime(int64_t* sys_time) {
  if (!sys_time) return static_cast<int32_t>(0xC0000005u);
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  *sys_time = static_cast<int64_t>(ts.tv_sec) * 10000000LL +
              static_cast<int64_t>(ts.tv_nsec) / 100LL +
              116444736000000000LL;
  return 0;
}

void register_ntdll_fs_apis(Runtime& rt) {
  rt.register_api("ntdll.dll", "NtCreateFile",               &ntdll_NtCreateFile);
  rt.register_api("ntdll.dll", "ZwCreateFile",               &ntdll_NtCreateFile);
  rt.register_api("ntdll.dll", "NtOpenFile",                 &ntdll_NtOpenFile);
  rt.register_api("ntdll.dll", "ZwOpenFile",                 &ntdll_NtOpenFile);
  rt.register_api("ntdll.dll", "NtReadFile",                 &ntdll_NtReadFile);
  rt.register_api("ntdll.dll", "ZwReadFile",                 &ntdll_NtReadFile);
  rt.register_api("ntdll.dll", "NtWriteFile",                &ntdll_NtWriteFile);
  rt.register_api("ntdll.dll", "ZwWriteFile",                &ntdll_NtWriteFile);
  rt.register_api("ntdll.dll", "NtQueryDirectoryFile",       &ntdll_NtQueryDirectoryFile);
  rt.register_api("ntdll.dll", "ZwQueryDirectoryFile",       &ntdll_NtQueryDirectoryFile);
  rt.register_api("ntdll.dll", "NtQueryInformationFile",     &ntdll_NtQueryInformationFile);
  rt.register_api("ntdll.dll", "ZwQueryInformationFile",     &ntdll_NtQueryInformationFile);
  rt.register_api("ntdll.dll", "NtSetInformationFile",       &ntdll_NtSetInformationFile);
  rt.register_api("ntdll.dll", "ZwSetInformationFile",       &ntdll_NtSetInformationFile);
  rt.register_api("ntdll.dll", "NtProtectVirtualMemory",     &ntdll_NtProtectVirtualMemory);
  rt.register_api("ntdll.dll", "ZwProtectVirtualMemory",     &ntdll_NtProtectVirtualMemory);
  rt.register_api("ntdll.dll", "NtClose",                    &ntdll_NtClose);
  rt.register_api("ntdll.dll", "ZwClose",                    &ntdll_NtClose);
  rt.register_api("ntdll.dll", "RtlNtStatusToDosError",      &ntdll_RtlNtStatusToDosError);
  rt.register_api("ntdll.dll", "RtlInitUnicodeString",       &ntdll_RtlInitUnicodeString);
  rt.register_api("ntdll.dll", "RtlFreeUnicodeString",       &ntdll_RtlFreeUnicodeString);
  rt.register_api("ntdll.dll", "RtlDosPathNameToNtPathName_U",&ntdll_RtlDosPathNameToNtPathName_U);
  rt.register_api("ntdll.dll", "NtQuerySystemTime",          &ntdll_NtQuerySystemTime);
  rt.register_api("ntdll.dll", "ZwQuerySystemTime",          &ntdll_NtQuerySystemTime);
  rt.register_api("ntdll.dll", "__wine_dbg_header",          &ntdll_wine_dbg_header);
  rt.register_api("ntdll.dll", "__wine_dbg_strdup",          &ntdll_wine_dbg_strdup);
  rt.register_soft_stub("ntdll.dll", "__wine_dbg_get_channel_flags", StubBehavior::ReturnZero);
  rt.register_soft_stub("ntdll.dll", "__wine_dbg_output",            StubBehavior::ReturnZero);
  rt.register_soft_stub("ntdll.dll", "_vsnprintf",                   StubBehavior::ReturnZero);
}

} // namespace urn::win32
