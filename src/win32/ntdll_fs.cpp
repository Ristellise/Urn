#include "win32/win32_types.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace fs = std::filesystem;

bool get_path_for_file_handle(HANDLE h, std::filesystem::path* out_path);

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
  auto* k32 = Runtime::instance().find_loaded_module("kernel32.dll");
  auto cf = reinterpret_cast<FnCreateFileW>(Runtime::instance().get_proc_address(k32, "CreateFileW"));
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
    for (const auto& e : fs::directory_iterator(dh->host_path, ec)) {
      dh->entries.push_back(e.path());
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

} // namespace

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

void register_ntdll_fs_apis(Runtime& rt) {
  rt.register_api("ntdll.dll", "NtCreateFile",         reinterpret_cast<void*>(&ntdll_NtCreateFile));
  rt.register_api("ntdll.dll", "NtQueryDirectoryFile", reinterpret_cast<void*>(&ntdll_NtQueryDirectoryFile));
  rt.register_api("ntdll.dll", "NtClose",              reinterpret_cast<void*>(&ntdll_NtClose));
  rt.register_api("ntdll.dll", "RtlNtStatusToDosError",reinterpret_cast<void*>(&ntdll_RtlNtStatusToDosError));
}

} // namespace urn::win32
