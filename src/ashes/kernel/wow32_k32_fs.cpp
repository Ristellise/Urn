#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sys/mman.h>
#include <unordered_map>

namespace urn::win32 {

namespace {

uint32_t fs_GetShortPathNameW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* src = static_cast<LPCWSTR>(p32(a[0]));
  uint32_t len = static_cast<uint32_t>(w16len(src));
  if (!a[1] || a[2] <= len) return len + 1;
  std::memcpy(p32(a[1]), src, (len + 1) * sizeof(char16_t));
  return len;
}
uint32_t fs_GetFullPathNameW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = DWORD (URN_MS_ABI*)(LPCWSTR, DWORD, LPWSTR, LPWSTR*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFullPathNameW"));
  LPWSTR file_part64 = nullptr;
  DWORD r = fn ? fn(static_cast<LPCWSTR>(p32(a[0])), a[1], static_cast<LPWSTR>(p32(a[2])),
                    a[3] ? &file_part64 : nullptr) : 0;
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = file_part64 ? to32(file_part64) : 0;
  return r;
}
uint32_t fs_GetSystemDirectoryW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t s[] = u"C:\\Windows\\System32";
  if (!a[0] || a[1] <= 19) return 20;
  std::memcpy(p32(a[0]), s, 20 * sizeof(char16_t));
  return 19;
}
uint32_t fs_GetWindowsDirectoryW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t s[] = u"C:\\Windows";
  if (!a[0] || a[1] <= 10) return 11;
  std::memcpy(p32(a[0]), s, 11 * sizeof(char16_t));
  return 10;
}
uint32_t fs_GetTempPathW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t tmp[] = u"C:\\Temp\\";
  if (a[1] && a[0] > 8) { std::memcpy(p32(a[1]), tmp, 9 * sizeof(char16_t)); return 8; }
  return 9;
}
uint32_t fs_GetTempPathA(const uint32_t* a, cpu::Guest32Regs*) {
  const char tmp[] = "C:\\Temp\\";
  if (a[1] && a[0] > 8) { std::memcpy(p32(a[1]), tmp, 9); return 8; }
  return 9;
}
uint32_t fs_GetTempFileNameW(const uint32_t* a, cpu::Guest32Regs*) {
  static std::atomic<uint32_t> s_seq{1};
  uint32_t id = a[2] ? a[2] : s_seq.fetch_add(1);
  std::string dir = a[0] ? wstr32_to_utf8(a[0]) : "C:\\Temp\\";
  std::string pfx = a[1] ? wstr32_to_utf8(a[1]) : "urn";
  if (!dir.empty() && dir.back() != '\\') dir.push_back('\\');
  char num[16];
  std::snprintf(num, sizeof(num), "%04X.tmp", id & 0xFFFFu);
  std::u16string full = utf::utf8_to_utf16(dir + pfx.substr(0, 3) + num);
  if (a[3]) std::memcpy(p32(a[3]), full.data(), (full.size() + 1) * sizeof(char16_t));
  return id;
}

uint32_t fs_GetDriveTypeW(const uint32_t*, cpu::Guest32Regs*) { return 3; }
uint32_t fs_GetDiskFreeSpaceExW(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t avail = 64ULL << 30, total = 256ULL << 30;
  if (a[1]) std::memcpy(p32(a[1]), &avail, 8);
  if (a[2]) std::memcpy(p32(a[2]), &total, 8);
  if (a[3]) std::memcpy(p32(a[3]), &avail, 8);
  return 1;
}
uint32_t fs_GetVolumeInformationW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1] && a[2] > 3) std::memcpy(p32(a[1]), u"URN", 8);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0x12345678u;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 255;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 0x00000003u;
  if (a[6] && a[7] > 4) std::memcpy(p32(a[6]), u"NTFS", 10);
  return 1;
}

uint32_t fs_FindFirstFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(LPCWSTR, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FindFirstFileW"));
  return wrap_h32(fn ? fn(static_cast<LPCWSTR>(p32(a[0])), p32(a[1])) : kInvalidHandle);
}
uint32_t fs_FindNextFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FindNextFileW"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]))) : 0;
}
uint32_t fs_FindClose(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FindClose"));
  HANDLE h = unwrap_h32(a[0]);
  release_h32(a[0]);
  return fn ? static_cast<uint32_t>(fn(h)) : 1;
}

uint32_t fs_CreateDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateDirectoryW"));
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  return fn ? static_cast<uint32_t>(fn(w.c_str(), p32(a[1]))) : 0;
}
uint32_t fs_RemoveDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "RemoveDirectoryW"));
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  return fn ? static_cast<uint32_t>(fn(w.c_str())) : 0;
}
uint32_t fs_MoveFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, LPCWSTR, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MoveFileExW"));
  std::u16string s = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  std::u16string d = utf::utf8_to_utf16(static_cast<const char*>(p32(a[1])));
  return fn ? static_cast<uint32_t>(fn(s.c_str(), d.c_str(), 1)) : 0;
}
uint32_t fs_MoveFileW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, LPCWSTR, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MoveFileExW"));
  return fn ? static_cast<uint32_t>(fn(static_cast<LPCWSTR>(p32(a[0])), static_cast<LPCWSTR>(p32(a[1])), 1)) : 0;
}
uint32_t fs_CopyFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, LPCWSTR, BOOL);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CopyFileW"));
  std::u16string s = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  std::u16string d = utf::utf8_to_utf16(static_cast<const char*>(p32(a[1])));
  return fn ? static_cast<uint32_t>(fn(s.c_str(), d.c_str(), static_cast<BOOL>(a[2]))) : 0;
}
uint32_t fs_DeleteFileA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::u16string w = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "DeleteFileW"));
  return fn ? static_cast<uint32_t>(fn(w.c_str())) : 0;
}

uint32_t fs_SetEndOfFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetEndOfFile"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 1;
}
uint32_t fs_FlushFileBuffers(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "FlushFileBuffers"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]))) : 1;
}
uint32_t fs_GetFileSizeEx(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, int64_t*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileSizeEx"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), static_cast<int64_t*>(p32(a[1])))) : 0;
}
uint32_t fs_SetFilePointerEx(const uint32_t* a, cpu::Guest32Regs*) {
  int64_t dist = static_cast<int64_t>((static_cast<uint64_t>(a[2]) << 32) | a[1]);
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, int64_t, int64_t*, DWORD);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetFilePointerEx"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), dist, static_cast<int64_t*>(p32(a[3])), a[4])) : 0;
}
uint32_t fs_GetFileInformationByHandle(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileInformationByHandle"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]))) : 0;
}
uint32_t fs_GetFileTime(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*, void*, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileTime"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), p32(a[2]), p32(a[3]))) : 0;
}
uint32_t fs_SetFileTime(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, const void*, const void*, const void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetFileTime"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), p32(a[2]), p32(a[3]))) : 1;
}

uint32_t fs_CreateFileMappingW(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(HANDLE, void*, DWORD, DWORD, DWORD, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateFileMappingW"));
  return wrap_h32(fn ? fn(unwrap_h32(a[0]), p32(a[1]), a[2], a[3], a[4], static_cast<LPCWSTR>(p32(a[5]))) : nullptr);
}
uint32_t fs_CreateFileMappingA(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = HANDLE (URN_MS_ABI *)(HANDLE, void*, DWORD, DWORD, DWORD, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateFileMappingW"));
  std::u16string wname = a[5] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[5]))) : std::u16string{};
  return wrap_h32(fn ? fn(unwrap_h32(a[0]), p32(a[1]), a[2], a[3], a[4], a[5] ? wname.c_str() : nullptr) : nullptr);
}

uint32_t fs_MapViewOfFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = void* (URN_MS_ABI *)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MapViewOfFile"));
  void* view = fn ? fn(unwrap_h32(a[0]), a[1], a[2], a[3], a[4]) : nullptr;
  return to32(view);
}
uint32_t fs_UnmapViewOfFile(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(const void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "UnmapViewOfFile"));
  return fn ? static_cast<uint32_t>(fn(p32(a[0]))) : 1u;
}
uint32_t fs_GetDiskFreeSpaceExA(const uint32_t* a, cpu::Guest32Regs* r) {
  std::u16string wp = a[0] ? utf::utf8_to_utf16(static_cast<const char*>(p32(a[0]))) : u"C:\\";
  void* tmp = low32_malloc((wp.size() + 1) * 2);
  if (tmp) std::memcpy(tmp, wp.data(), (wp.size() + 1) * 2);
  uint32_t wa[4] = {to32(tmp), a[1], a[2], a[3]};
  uint32_t rc = fs_GetDiskFreeSpaceExW(wa, r);
  low32_free(tmp);
  return rc;
}

uint32_t fs_PathFileExistsW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::error_code ec;
  return std::filesystem::exists(Runtime::instance().vfs.to_host_path(
      utf::wstr_to_utf8(ws)), ec) ? 1u : 0u;
}
uint32_t fs_PathFileExistsA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::error_code ec;
  return std::filesystem::exists(Runtime::instance().vfs.to_host_path(
      utf::ansi_to_utf8(static_cast<const char*>(p32(a[0])))), ec) ? 1u : 0u;
}
uint32_t fs_PathIsDirectoryW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::error_code ec;
  return std::filesystem::is_directory(Runtime::instance().vfs.to_host_path(
      utf::wstr_to_utf8(ws)), ec) ? 16u : 0u;
}
uint32_t fs_PathIsDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::error_code ec;
  return std::filesystem::is_directory(Runtime::instance().vfs.to_host_path(
      utf::ansi_to_utf8(static_cast<const char*>(p32(a[0])))), ec) ? 16u : 0u;
}
uint32_t fs_PathFindFileNameW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  size_t len = w16len(ws), pos = 0;
  for (size_t i = 0; i < len; ++i) {
    if (ws[i] == u'\\' || ws[i] == u'/') pos = i + 1;
  }
  return a[0] + static_cast<uint32_t>(pos * 2);
}
uint32_t fs_PathFindFileNameA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* s = static_cast<const char*>(p32(a[0]));
  size_t len = std::strlen(s), pos = 0;
  for (size_t i = 0; i < len; ++i) {
    if (s[i] == '\\' || s[i] == '/') pos = i + 1;
  }
  return a[0] + static_cast<uint32_t>(pos);
}

void write_win10_vs_version_info(uint8_t* dst, uint32_t cap) {
  uint8_t blk[92]{};
  uint16_t wlen = 92, wval = 52, wtype = 0;
  std::memcpy(blk + 0, &wlen, 2);
  std::memcpy(blk + 2, &wval, 2);
  std::memcpy(blk + 4, &wtype, 2);
  const char16_t key[] = u"VS_VERSION_INFO";
  std::memcpy(blk + 6, key, sizeof(key));
  uint32_t ffi[13] = {
    0xFEEF04BDu, 0x00010000u,
    0x000A0000u, 0x4A610001u, // 10.0.19041.1
    0x000A0000u, 0x4A610001u,
    0x3Fu, 0u, 0x00040004u, 2u, 0u, 0u, 0u
  };
  std::memcpy(blk + 40, ffi, sizeof(ffi));
  std::memcpy(dst, blk, std::min<uint32_t>(cap, 92u));
}

pe::LoadedModule* find_disk_ver_module(const std::string& u8_name) {
  if (u8_name.empty()) return nullptr;
  auto& rt = Runtime::instance();
  if (auto* m = rt.find_loaded_module(u8_name); m && m->base && !m->is_synthetic) return m;
  return nullptr;
}

uint32_t fs_GetFileVersionInfoSizeW(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  if (!a[0]) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string name = utf::wstr_to_utf8(ws);
  if (auto* mod = find_disk_ver_module(name)) {
    const uint8_t* data = nullptr;
    uint32_t sz = 0;
    if (find_pe_rsrc_data(to32(mod->base), 16, 1, &data, &sz)) return sz;
  }
  return 92u;
}
uint32_t fs_GetFileVersionInfoW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[3] || a[2] < 40) return 0;
  auto* ws = static_cast<LPCWSTR>(p32(a[0]));
  std::string name = utf::wstr_to_utf8(ws);
  if (auto* mod = find_disk_ver_module(name)) {
    const uint8_t* data = nullptr;
    uint32_t sz = 0;
    if (find_pe_rsrc_data(to32(mod->base), 16, 1, &data, &sz)) {
      std::memcpy(p32(a[3]), data, std::min<uint32_t>(a[2], sz));
      return 1;
    }
  }
  write_win10_vs_version_info(static_cast<uint8_t*>(p32(a[3])), a[2]);
  return 1;
}
uint32_t fs_GetFileVersionInfoSizeA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 0;
  if (!a[0]) return 0;
  std::string name = utf::ansi_to_utf8(static_cast<const char*>(p32(a[0])));
  if (auto* mod = find_disk_ver_module(name)) {
    const uint8_t* data = nullptr;
    uint32_t sz = 0;
    if (find_pe_rsrc_data(to32(mod->base), 16, 1, &data, &sz)) return sz;
  }
  return 92u;
}
uint32_t fs_GetFileVersionInfoA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[3] || a[2] < 40) return 0;
  std::string name = utf::ansi_to_utf8(static_cast<const char*>(p32(a[0])));
  if (auto* mod = find_disk_ver_module(name)) {
    const uint8_t* data = nullptr;
    uint32_t sz = 0;
    if (find_pe_rsrc_data(to32(mod->base), 16, 1, &data, &sz)) {
      std::memcpy(p32(a[3]), data, std::min<uint32_t>(a[2], sz));
      return 1;
    }
  }
  write_win10_vs_version_info(static_cast<uint8_t*>(p32(a[3])), a[2]);
  return 1;
}
uint32_t fs_VerQueryValueW(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || !a[2] || !a[3]) return 0;
  auto* sub = static_cast<LPCWSTR>(p32(a[1]));
  if (utf::wstr_to_utf8(sub) == "\\") {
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

uint32_t fs_SetHandleCount(const uint32_t* a, cpu::Guest32Regs*)   { return a[0]; }
uint32_t fs_Ret1(const uint32_t*, cpu::Guest32Regs*)               { return 1; }
uint32_t fs_WNetNoShare(const uint32_t*, cpu::Guest32Regs*)        { return 2250u; }

uint32_t fs_GetWindowsDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  const char kWin[] = "C:\\Windows";
  if (!a[0] || a[1] < sizeof(kWin)) return sizeof(kWin);
  std::memcpy(p32(a[0]), kWin, sizeof(kWin));
  return sizeof(kWin) - 1;
}
uint32_t fs_GetFullPathNameA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::string s(static_cast<const char*>(p32(a[0])));
  if (s.size() < 2 || s[1] != ':') {
    std::string cwd = Runtime::instance().vfs.current_win_dir();
    if (!cwd.empty() && cwd.back() != '\\') cwd.push_back('\\');
    s = cwd + s;
  }
  for (char& c : s) { if (c == '/') c = '\\'; }
  if (!a[2] || a[1] <= s.size()) return static_cast<uint32_t>(s.size() + 1);
  auto* dst = static_cast<char*>(p32(a[2]));
  std::memcpy(dst, s.data(), s.size() + 1);
  if (a[3]) {
    auto slash = s.find_last_of('\\');
    *static_cast<uint32_t*>(p32(a[3])) = a[2] + static_cast<uint32_t>(slash == std::string::npos ? 0 : slash + 1);
  }
  return static_cast<uint32_t>(s.size());
}
uint32_t fs_GetFileAttributesExA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[2]) return 0;
  std::u16string wp = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR, DWORD, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetFileAttributesExW"));
  return fn ? static_cast<uint32_t>(fn(wp.c_str(), a[1], p32(a[2]))) : 0u;
}
uint32_t fs_SetCurrentDirectoryA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::u16string wp = utf::utf8_to_utf16(static_cast<const char*>(p32(a[0])));
  using Fn = BOOL (URN_MS_ABI *)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "SetCurrentDirectoryW"));
  return fn ? static_cast<uint32_t>(fn(wp.c_str())) : 1u;
}
uint32_t fs_GetTempFileNameA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  static std::atomic<uint32_t> s_seq{1};
  uint32_t id = a[2] ? a[2] : s_seq.fetch_add(1);
  std::string dir = a[0] ? std::string(static_cast<const char*>(p32(a[0]))) : "C:\\Temp\\";
  if (!dir.empty() && dir.back() != '\\') dir.push_back('\\');
  std::string pfx = a[1] ? std::string(static_cast<const char*>(p32(a[1]))).substr(0, 3) : "tmp";
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%s%04X.TMP", pfx.c_str(), id & 0xFFFFu);
  std::string full = dir + buf;
  std::strncpy(static_cast<char*>(p32(a[3])), full.c_str(), 259);
  return id;
}
uint32_t fs_GetLogicalDriveStringsW(const uint32_t* a, cpu::Guest32Regs*) {
  const char16_t drv[] = u"C:\\\0";
  if (!a[1] || a[0] < 5) return 5;
  std::memcpy(p32(a[1]), drv, 10);
  return 4;
}
uint32_t fs_GetComputerNameA(const uint32_t* a, cpu::Guest32Regs*) {
  const char nm[] = "URN-PC";
  if (!a[1]) return 0;
  auto* sz = static_cast<uint32_t*>(p32(a[1]));
  if (!a[0] || *sz < sizeof(nm)) { *sz = sizeof(nm); return 0; }
  std::memcpy(p32(a[0]), nm, sizeof(nm));
  *sz = sizeof(nm) - 1;
  return 1;
}
uint32_t fs_MakeSureDirectoryPathExists(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::string p(static_cast<const char*>(p32(a[0])));
  auto hp = Runtime::instance().vfs.to_host_path(p, true);
  std::error_code ec;
  std::filesystem::create_directories(hp.parent_path(), ec);
  return 1;
}
uint32_t fs_PathMatchSpecW(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t fs_GetDriveTypeA(const uint32_t*, cpu::Guest32Regs*) { return 3u; /*DRIVE_FIXED*/ }
uint32_t fs_GetVolumeInformationA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1] && a[2] > 0) std::strncpy(static_cast<char*>(p32(a[1])), "System", a[2] - 1);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0x12345678u;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 255u;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = 0x000700FFu;
  if (a[6] && a[7] > 0) std::strncpy(static_cast<char*>(p32(a[6])), "NTFS", a[7] - 1);
  return 1;
}
uint32_t fs_GetDiskFreeSpaceA(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = 8u;       // SectorsPerCluster
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 512u;     // BytesPerSector
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 2000000u; // NumberOfFreeClusters
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 4000000u; // TotalNumberOfClusters
  return 1;
}
uint32_t fs_FileTimeToDosDateTime(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || !a[2]) return 0;
  uint64_t ft = 0;
  std::memcpy(&ft, p32(a[0]), 8);
  constexpr uint64_t kEpochDiff = 116444736000000000ULL;
  time_t sec = (ft > kEpochDiff) ? static_cast<time_t>((ft - kEpochDiff) / 10000000ULL) : 946684800;
  struct tm lt{};
  localtime_r(&sec, &lt);
  int yr = std::clamp(lt.tm_year + 1900 - 1980, 0, 127);
  uint16_t ddate = static_cast<uint16_t>((yr << 9) | ((lt.tm_mon + 1) << 5) | lt.tm_mday);
  uint16_t dtime = static_cast<uint16_t>((lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec / 2));
  *static_cast<uint16_t*>(p32(a[1])) = ddate;
  *static_cast<uint16_t*>(p32(a[2])) = dtime;
  return 1;
}
uint32_t fs_VerQueryValueA(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0] || !a[1] || !a[2] || !a[3]) return 0;
  std::u16string ws = utf::utf8_to_utf16(static_cast<const char*>(p32(a[1])));
  void* tmp = low32_malloc((ws.size() + 1) * 2);
  if (!tmp) return 0;
  std::memcpy(tmp, ws.data(), (ws.size() + 1) * 2);
  uint32_t wa[4] = {a[0], to32(tmp), a[2], a[3]};
  uint32_t rc = fs_VerQueryValueW(wa, r);
  low32_free(tmp);
  return rc;
}

} // namespace

void register_wow32_k32_fs() {
  reg32_custom("kernel32.dll", "GetShortPathNameW",          3, fs_GetShortPathNameW);
  reg32_custom("kernel32.dll", "GetLongPathNameW",           3, fs_GetShortPathNameW);
  reg32_custom("kernel32.dll", "GetFullPathNameW",           4, fs_GetFullPathNameW);
  reg32_custom("kernel32.dll", "GetSystemDirectoryW",        2, fs_GetSystemDirectoryW);
  reg32_custom("kernel32.dll", "GetWindowsDirectoryW",       2, fs_GetWindowsDirectoryW);
  reg32_custom("kernel32.dll", "GetSystemWindowsDirectoryW", 2, fs_GetWindowsDirectoryW);
  reg32_custom("kernel32.dll", "GetWindowsDirectoryA",       2, fs_GetWindowsDirectoryA);
  reg32_custom("kernel32.dll", "GetSystemWindowsDirectoryA", 2, fs_GetWindowsDirectoryA);
  reg32_fwd("kernel32.dll",    "GetSystemDirectoryA",        2);
  reg32_fwd("kernel32.dll",    "GetComputerNameW",           2);
  reg32_custom("kernel32.dll", "GetComputerNameA",           2, fs_GetComputerNameA);
  reg32_custom("kernel32.dll", "GetFullPathNameA",           4, fs_GetFullPathNameA);
  reg32_custom("kernel32.dll", "GetFileAttributesExA",       3, fs_GetFileAttributesExA);
  reg32_custom("kernel32.dll", "SetFileAttributesA",         2, fs_Ret1);
  reg32_custom("kernel32.dll", "SetCurrentDirectoryA",       1, fs_SetCurrentDirectoryA);
  reg32_custom("kernel32.dll", "GetTempFileNameA",           4, fs_GetTempFileNameA);
  reg32_custom("kernel32.dll", "GetLogicalDriveStringsW",    2, fs_GetLogicalDriveStringsW);
  reg32_custom("kernel32.dll", "QueryDosDeviceW",            3, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0; });
  reg32_custom("kernel32.dll", "GetDriveTypeA",              1, fs_GetDriveTypeA);
  reg32_custom("kernel32.dll", "GetVolumeInformationA",      8, fs_GetVolumeInformationA);
  reg32_custom("kernel32.dll", "GetDiskFreeSpaceA",          5, fs_GetDiskFreeSpaceA);
  reg32_custom("kernel32.dll", "FileTimeToDosDateTime",      3, fs_FileTimeToDosDateTime);
  reg32_custom("kernel32.dll", "EnumCalendarInfoA",          4, fs_Ret1);
  reg32_custom("kernel32.dll", "GlobalHandle",               1, fs_SetHandleCount);
  reg32_custom("kernel32.dll", "GetTempPathW",               2, fs_GetTempPathW);
  reg32_custom("kernel32.dll", "GetTempPath2W",              2, fs_GetTempPathW);
  reg32_custom("kernel32.dll", "GetTempPathA",               2, fs_GetTempPathA);
  reg32_custom("kernel32.dll", "GetTempFileNameW",           4, fs_GetTempFileNameW);
  reg32_custom("kernel32.dll", "GetDriveTypeW",              1, fs_GetDriveTypeW);
  reg32_custom("kernel32.dll", "GetDiskFreeSpaceExW",        4, fs_GetDiskFreeSpaceExW);
  reg32_custom("kernel32.dll", "GetDiskFreeSpaceExA",        4, fs_GetDiskFreeSpaceExA);
  reg32_custom("kernel32.dll", "GetVolumeInformationW",      8, fs_GetVolumeInformationW);
  reg32_custom("kernel32.dll", "FindFirstFileW",             2, fs_FindFirstFileW);
  reg32_custom("kernel32.dll", "FindNextFileW",              2, fs_FindNextFileW);
  reg32_custom("kernel32.dll", "FindClose",                  1, fs_FindClose);
  reg32_custom("kernel32.dll", "CreateDirectoryA",           2, fs_CreateDirectoryA);
  reg32_custom("kernel32.dll", "RemoveDirectoryA",           1, fs_RemoveDirectoryA);
  reg32_custom("kernel32.dll", "MoveFileA",                  2, fs_MoveFileA);
  reg32_custom("kernel32.dll", "MoveFileW",                  2, fs_MoveFileW);
  reg32_custom("kernel32.dll", "CopyFileA",                  3, fs_CopyFileA);
  reg32_custom("kernel32.dll", "DeleteFileA",                1, fs_DeleteFileA);
  reg32_custom("kernel32.dll", "SetEndOfFile",               1, fs_SetEndOfFile);
  reg32_custom("kernel32.dll", "FlushFileBuffers",           1, fs_FlushFileBuffers);
  reg32_custom("kernel32.dll", "GetFileSizeEx",              2, fs_GetFileSizeEx);
  reg32_custom("kernel32.dll", "SetFilePointerEx",           5, fs_SetFilePointerEx);
  reg32_custom("kernel32.dll", "GetFileInformationByHandle", 2, fs_GetFileInformationByHandle);
  reg32_custom("kernel32.dll", "GetFileTime",                4, fs_GetFileTime);
  reg32_custom("kernel32.dll", "SetFileTime",                4, fs_SetFileTime);
  reg32_custom("kernel32.dll", "CreateFileMappingW",         6, fs_CreateFileMappingW);
  reg32_custom("kernel32.dll", "CreateFileMappingA",         6, fs_CreateFileMappingA);
  reg32_custom("kernel32.dll", "MapViewOfFile",              5, fs_MapViewOfFile);
  reg32_custom("kernel32.dll", "UnmapViewOfFile",            1, fs_UnmapViewOfFile);
  reg32_custom("kernel32.dll", "SetHandleInformation",       3, fs_Ret1);
  reg32_custom("kernel32.dll", "SetHandleCount",             1, fs_SetHandleCount);
  reg32_custom("kernel32.dll", "SetStdHandle",               2, fs_Ret1);

  reg32_fwd("kernel32.dll", "CreateSymbolicLinkW",           3);
  reg32_fwd("kernel32.dll", "AreFileApisANSI",               0);
  reg32_fwd("kernel32.dll", "MoveFileExW",                   3);
  reg32_fwd("kernel32.dll", "CopyFileW",                     3);
  reg32_fwd("kernel32.dll", "RemoveDirectoryW",              1);
  reg32_fwd("kernel32.dll", "GetFileAttributesA",            1);
  reg32_fwd("kernel32.dll", "GetCurrentDirectoryA",          2);
  reg32_custom("kernel32.dll", "LockFile",                   5, fs_Ret1);
  reg32_custom("kernel32.dll", "UnlockFile",                 5, fs_Ret1);

  reg32_custom("shlwapi.dll", "PathFileExistsW",             1, fs_PathFileExistsW);
  reg32_custom("shlwapi.dll", "PathFileExistsA",             1, fs_PathFileExistsA);
  reg32_custom("shlwapi.dll", "PathIsDirectoryW",            1, fs_PathIsDirectoryW);
  reg32_custom("shlwapi.dll", "PathIsDirectoryA",            1, fs_PathIsDirectoryA);
  reg32_custom("shlwapi.dll", "PathFindFileNameW",           1, fs_PathFindFileNameW);
  reg32_custom("shlwapi.dll", "PathFindFileNameA",           1, fs_PathFindFileNameA);
  reg32_custom("shlwapi.dll", "PathMatchSpecW",              2, fs_PathMatchSpecW);
  reg32_custom("shlwapi.dll", "StrToIntExW",                 3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (!a[0] || !a[2]) return 0;
    std::string str = utf::utf16_to_utf8(static_cast<const char16_t*>(p32(a[0])));
    const char* p = str.c_str();
    while (*p == ' ' || *p == '	') ++p;
    int base = (a[1] & 1 /*STIF_SUPPORT_HEX*/) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') ? 16 : 10;
    char* end = nullptr;
    long v = std::strtol(p, &end, base);
    if (end == p) return 0;
    *static_cast<int32_t*>(p32(a[2])) = static_cast<int32_t>(v);
    return 1;
  });
  reg32_custom("imagehlp.dll","MakeSureDirectoryPathExists", 1, fs_MakeSureDirectoryPathExists);
  reg32_custom("mpr.dll",     "WNetGetUniversalNameW",       4, fs_WNetNoShare);
  reg32_custom("mpr.dll",     "WNetGetUniversalNameA",       4, fs_WNetNoShare);
  reg32_custom("mpr.dll",     "WNetOpenEnumA",               5, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1222u; /*ERROR_NO_NETWORK*/ });
  reg32_custom("mpr.dll",     "WNetEnumResourceA",           4, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 259u; /*ERROR_NO_MORE_ITEMS*/ });
  reg32_custom("mpr.dll",     "WNetCloseEnum",               1, fs_Ret1);
  reg32_custom("version.dll", "GetFileVersionInfoSizeW",     2, fs_GetFileVersionInfoSizeW);
  reg32_custom("version.dll", "GetFileVersionInfoW",        4, fs_GetFileVersionInfoW);
  reg32_custom("version.dll", "VerQueryValueW",             4, fs_VerQueryValueW);
  reg32_custom("version.dll", "GetFileVersionInfoSizeA",     2, fs_GetFileVersionInfoSizeA);
  reg32_custom("version.dll", "GetFileVersionInfoA",        4, fs_GetFileVersionInfoA);
  reg32_custom("version.dll", "VerQueryValueA",             4, fs_VerQueryValueA);
}

} // namespace urn::win32
