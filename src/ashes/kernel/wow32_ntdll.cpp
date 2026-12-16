#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

int get_fd_for_file_handle(HANDLE h);

namespace {

struct UNICODE_STRING32 { uint16_t Length, MaximumLength; uint32_t Buffer; };
struct OBJECT_ATTRIBUTES32 {
  uint32_t Length, RootDirectory, ObjectName, Attributes, SecurityDescriptor, SecurityQualityOfService;
};
struct IO_STATUS_BLOCK32 { uint32_t Status; uint32_t Information; };

uint32_t w32_NtCreateFile(const uint32_t* a, cpu::Guest32Regs*) {
  auto* oa = static_cast<const OBJECT_ATTRIBUTES32*>(p32(a[2]));
  if (!a[0] || !oa || !oa->ObjectName) return 0xC000000Du;
  auto* us = static_cast<const UNICODE_STRING32*>(p32(oa->ObjectName));
  if (!us || !us->Buffer) return 0xC000000Du;
  std::u16string path(static_cast<const char16_t*>(p32(us->Buffer)), us->Length / 2);
  if (path.starts_with(u"\\??\\")) path.erase(0, 4);
  else if (path.starts_with(u"\\Device\\")) return 0xC0000034u;
  static const DWORD kDispMap[6] = {2, 3, 1, 4, 5, 2};
  DWORD disp = (a[7] < 6) ? kDispMap[a[7]] : 3u;
  using Fn = HANDLE (URN_MS_ABI*)(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CreateFileW"));
  HANDLE h = fn ? fn(path.c_str(), a[1], a[6], nullptr, disp, a[5], nullptr) : kInvalidHandle;
  if (h == kInvalidHandle) return 0xC0000034u;
  *static_cast<uint32_t*>(p32(a[0])) = wrap_h32(h);
  if (a[3]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[3])) = IO_STATUS_BLOCK32{0, 1};
  return 0;
}

uint32_t w32_NtOpenFile(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cf[11] = {a[0], a[1], a[2], a[3], 0, 0x80, a[4], 1, a[5], 0, 0};
  return w32_NtCreateFile(cf, nullptr);
}

uint32_t w32_NtReadFile(const uint32_t* a, cpu::Guest32Regs*) {
  int fd = get_fd_for_file_handle(unwrap_h32(a[0]));
  if (fd < 0 || !a[5]) return 0xC0000008u;
  ssize_t r = -1;
  if (a[7]) {
    int64_t off = *static_cast<const int64_t*>(p32(a[7]));
    r = (off >= 0) ? ::pread(fd, p32(a[5]), a[6], static_cast<off_t>(off))
                   : ::read(fd, p32(a[5]), a[6]);
  } else {
    r = ::read(fd, p32(a[5]), a[6]);
  }
  if (r < 0) return 0xC0000001u;
  if (r == 0 && a[6] > 0) {
    if (a[4]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[4])) = IO_STATUS_BLOCK32{0xC0000011u, 0};
    return 0xC0000011u; // STATUS_END_OF_FILE
  }
  if (a[4]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[4])) = IO_STATUS_BLOCK32{0, static_cast<uint32_t>(r)};
  return 0;
}

uint32_t w32_NtWriteFile(const uint32_t* a, cpu::Guest32Regs*) {
  int fd = get_fd_for_file_handle(unwrap_h32(a[0]));
  if (fd < 0 || !a[5]) return 0xC0000008u;
  ssize_t w = -1;
  if (a[7]) {
    int64_t off = *static_cast<const int64_t*>(p32(a[7]));
    w = (off >= 0) ? ::pwrite(fd, p32(a[5]), a[6], static_cast<off_t>(off))
                   : ::write(fd, p32(a[5]), a[6]);
  } else {
    w = ::write(fd, p32(a[5]), a[6]);
  }
  if (w < 0) return 0xC0000001u;
  if (a[4]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[4])) = IO_STATUS_BLOCK32{0, static_cast<uint32_t>(w)};
  return 0;
}

uint32_t w32_NtClose(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "CloseHandle"));
  return (fn && fn(unwrap_h32(a[0]))) ? 0u : 0xC0000008u;
}

uint32_t w32_NtQueryInformationFile(const uint32_t* a, cpu::Guest32Regs*) {
  int fd = get_fd_for_file_handle(unwrap_h32(a[0]));
  uint32_t cls = a[4], len = a[3];
  void* buf = a[2] ? p32(a[2]) : nullptr;
  if (fd >= 0 && buf) {
    struct stat st{};
    if (cls == 5 /*FileStandardInformation*/ && len >= 24 && ::fstat(fd, &st) == 0) {
      std::memset(buf, 0, 24);
      uint64_t sz = static_cast<uint64_t>(st.st_size);
      uint64_t alloc_sz = (sz + 4095u) & ~uint64_t(4095);
      uint32_t nlinks = 1;
      auto* b = static_cast<uint8_t*>(buf);
      std::memcpy(b + 0,  &alloc_sz, 8);
      std::memcpy(b + 8,  &sz,       8);
      std::memcpy(b + 16, &nlinks,   4);
      b[21] = S_ISDIR(st.st_mode) ? 1 : 0;
      if (a[1]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[1])) = IO_STATUS_BLOCK32{0, 24};
      return 0;
    }
    if (cls == 14 /*FilePositionInformation*/ && len >= 8) {
      off_t pos = ::lseek(fd, 0, SEEK_CUR);
      int64_t p64 = (pos >= 0) ? static_cast<int64_t>(pos) : 0;
      std::memcpy(buf, &p64, 8);
      if (a[1]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[1])) = IO_STATUS_BLOCK32{0, 8};
      return 0;
    }
  }
  if (a[1]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[1])) = IO_STATUS_BLOCK32{0, 0};
  return 0;
}

uint32_t w32_NtSetInformationFile(const uint32_t* a, cpu::Guest32Regs*) {
  int fd = get_fd_for_file_handle(unwrap_h32(a[0]));
  if (fd >= 0 && a[4] == 14 /*FilePositionInformation*/ && a[2] && a[3] >= 8) {
    int64_t pos = *static_cast<const int64_t*>(p32(a[2]));
    ::lseek(fd, static_cast<off_t>(pos), SEEK_SET);
  }
  if (a[1]) *static_cast<IO_STATUS_BLOCK32*>(p32(a[1])) = IO_STATUS_BLOCK32{0, 0};
  return 0;
}

uint32_t w32_NtQueryAttributesFile(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0xC000000Du;
  auto* oa = static_cast<const OBJECT_ATTRIBUTES32*>(p32(a[0]));
  if (!oa->ObjectName) return 0xC000000Du;
  auto* us = static_cast<const UNICODE_STRING32*>(p32(oa->ObjectName));
  if (!us || !us->Buffer) return 0xC000000Du;
  std::u16string wp(static_cast<const char16_t*>(p32(us->Buffer)), us->Length / 2);
  if (wp.starts_with(u"\\??\\")) wp.erase(0, 4);
  auto hp = Runtime::instance().vfs.to_host_path(utf::utf16_to_utf8(wp));
  struct stat st{};
  if (::stat(hp.c_str(), &st) != 0) return 0xC0000034u;
  auto* b = static_cast<uint8_t*>(p32(a[1]));
  std::memset(b, 0, 40);
  uint32_t attr = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
  std::memcpy(b + 32, &attr, 4);
  return 0;
}

uint32_t w32_NtQuerySystemInformation(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cls = a[0], buf = a[1], len = a[2], ret_len = a[3];
  if (buf && len > 0) std::memset(p32(buf), 0, len);
  if (cls == 0 && buf && len >= 44) {
    auto* b = static_cast<uint32_t*>(p32(buf));
    b[2] = 4096; b[6] = 65536; b[7] = 0x00010000u; b[8] = 0x7FFEFFFFu; b[9] = 0xFu;
    reinterpret_cast<uint8_t*>(b)[40] = 4;
    if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = 44;
    return 0;
  }
  if (cls == 35 && buf && len >= 2) {
    auto* b = static_cast<uint8_t*>(p32(buf));
    b[0] = 0; b[1] = 1;
    if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = 2;
    return 0;
  }
  if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = len;
  return 0;
}

uint32_t w32_NtQueryInformationProcess(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t cls = a[1], buf = a[2], len = a[3], ret_len = a[4];
  if (buf && len > 0) std::memset(p32(buf), 0, len);
  if (cls == 7 /*ProcessDebugPort*/ && buf && len >= 4) {
    *static_cast<uint32_t*>(p32(buf)) = 0;
    if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = 4;
    return 0;
  }
  if (cls == 31 /*ProcessDebugFlags*/ && buf && len >= 4) {
    *static_cast<uint32_t*>(p32(buf)) = 1; // NoDebugInherit = 1 (not debugged)
    if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = 4;
    return 0;
  }
  if (ret_len) *static_cast<uint32_t*>(p32(ret_len)) = len;
  return 0;
}

uint32_t w32_NtAllocateVirtualMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[3]) return 0xC000000Du;
  uint32_t base_io = *static_cast<uint32_t*>(p32(a[1]));
  uint32_t size_io = *static_cast<uint32_t*>(p32(a[3]));
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  int prot = PROT_READ | PROT_WRITE | ((a[5] & 0xF0u) ? PROT_EXEC : 0);
  if (base_io != 0 && !(a[4] & 0x2000u)) {
    uintptr_t lo = static_cast<uintptr_t>(base_io) & ~(ps - 1);
    size_t ln = ((static_cast<uintptr_t>(base_io) + size_io - lo) + ps - 1) & ~(ps - 1);
    mprotect(reinterpret_cast<void*>(lo), ln, prot);
    *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(ln);
    return 0;
  }
  size_t map_sz = ((size_io ? static_cast<size_t>(size_io) : ps) + ps - 1) & ~(ps - 1);
  void* mem = (base_io == 0) ? alloc_low32_aligned_64k(map_sz, 0, prot)
                             : alloc_low32_pages(map_sz, base_io, prot);
  if (!mem) return 0xC0000017u;
  *static_cast<uint32_t*>(p32(a[1])) = to32(mem);
  *static_cast<uint32_t*>(p32(a[3])) = static_cast<uint32_t>(map_sz);
  return 0;
}

uint32_t w32_NtFreeVirtualMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0xC000000Du;
  uint32_t addr = *static_cast<uint32_t*>(p32(a[1]));
  uint32_t sz   = *static_cast<uint32_t*>(p32(a[2]));
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  if ((a[3] & 0x8000u) && addr && sz) munmap(p32(addr), sz);
  else if ((a[3] & 0x4000u) && addr && sz) {
    uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
    size_t ln = ((static_cast<uintptr_t>(addr) + sz - lo) + ps - 1) & ~(ps - 1);
    madvise(reinterpret_cast<void*>(lo), ln, MADV_DONTNEED);
  }
  return 0;
}

uint32_t w32_NtMapViewOfSection(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || !a[6]) return 0xC000000Du;
  uint64_t off = a[5] ? *static_cast<const uint64_t*>(p32(a[5])) : 0;
  uint32_t sz  = *static_cast<uint32_t*>(p32(a[6]));
  DWORD acc = ((a[9] & 0xCCu) != 0) ? 0x02u : 0x04u;
  using Fn = void* (URN_MS_ABI *)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "MapViewOfFile"));
  void* v = fn ? fn(unwrap_h32(a[0]), acc, static_cast<DWORD>(off >> 32), static_cast<DWORD>(off), sz) : nullptr;
  if (!v) return 0xC0000008u;
  *static_cast<uint32_t*>(p32(a[2])) = to32(v);
  return 0;
}

uint32_t w32_NtUnmapViewOfSection(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(const void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "UnmapViewOfFile"));
  if (fn && a[1]) fn(p32(a[1]));
  return 0;
}

uint32_t w32_NtContinue(const uint32_t* a, cpu::Guest32Regs* regs) {
  if (!a[0] || !regs) return 0xC000000Du;
  const auto* c = static_cast<const uint8_t*>(p32(a[0]));
  uint32_t flags = *reinterpret_cast<const uint32_t*>(c);
  if (flags & 0x02u) {
    std::memcpy(&regs->edi, c + 0x9C, 4); std::memcpy(&regs->esi, c + 0xA0, 4);
    std::memcpy(&regs->ebx, c + 0xA4, 4); std::memcpy(&regs->edx, c + 0xA8, 4);
    std::memcpy(&regs->ecx, c + 0xAC, 4); std::memcpy(&regs->eax, c + 0xB0, 4);
  }
  if (flags & 0x01u) {
    std::memcpy(&regs->ebp, c + 0xB4, 4); std::memcpy(&regs->eip, c + 0xB8, 4);
    std::memcpy(&regs->eflags, c + 0xC0, 4); std::memcpy(&regs->esp, c + 0xC4, 4);
  }
  return regs->eax;
}

uint32_t w32_ZwProtectVirtualMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || !a[2]) return 0xC000000Du;
  uint32_t addr = *static_cast<uint32_t*>(p32(a[1]));
  uint32_t sz   = *static_cast<uint32_t*>(p32(a[2]));
  const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uintptr_t lo = static_cast<uintptr_t>(addr) & ~(ps - 1);
  size_t ln = ((static_cast<uintptr_t>(addr) + sz - lo) + ps - 1) & ~(ps - 1);
  int prot = PROT_READ | ((a[3] & 0xCCu) ? PROT_WRITE : 0) | ((a[3] & 0xF0u) ? PROT_EXEC : 0);
  mprotect(reinterpret_cast<void*>(lo), ln, prot);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0x40u;
  return 0;
}

uint32_t w32_RtlInitUnicodeString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  if (a[1]) {
    uint16_t b = static_cast<uint16_t>(w16len(static_cast<LPCWSTR>(p32(a[1]))) * 2);
    us->Length = b; us->MaximumLength = b + 2; us->Buffer = a[1];
  } else { us->Length = us->MaximumLength = 0; us->Buffer = 0; }
  return 0;
}
uint32_t w32_RtlInitString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  if (a[1]) {
    uint16_t b = static_cast<uint16_t>(std::strlen(static_cast<const char*>(p32(a[1]))));
    us->Length = b; us->MaximumLength = b + 1; us->Buffer = a[1];
  } else { us->Length = us->MaximumLength = 0; us->Buffer = 0; }
  return 0;
}
uint32_t w32_RtlFreeUnicodeString(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  if (us->Buffer && low32_msize(p32(us->Buffer)) > 0) low32_free(p32(us->Buffer));
  us->Length = us->MaximumLength = 0; us->Buffer = 0;
  return 0;
}
uint32_t w32_RtlDosPathNameToNtPathName_U(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  const auto* src = static_cast<LPCWSTR>(p32(a[0]));
  std::u16string s(src, w16len(src));
  for (auto& c : s) { if (c == u'/') c = u'\\'; }
  std::u16string nt = s.starts_with(u"\\??\\") ? s : (u"\\??\\" + s);
  auto* buf = static_cast<char16_t*>(low32_malloc((nt.size() + 1) * 2));
  if (!buf) return 0;
  std::memcpy(buf, nt.data(), (nt.size() + 1) * 2);
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[1]));
  us->Length = static_cast<uint16_t>(nt.size() * 2);
  us->MaximumLength = static_cast<uint16_t>((nt.size() + 1) * 2);
  us->Buffer = to32(buf);
  if (a[2]) {
    auto slash = nt.find_last_of(u'\\');
    *static_cast<uint32_t*>(p32(a[2])) = (slash != std::u16string::npos && slash + 1 < nt.size())
        ? (us->Buffer + static_cast<uint32_t>((slash + 1) * 2)) : 0u;
  }
  if (a[3]) std::memset(p32(a[3]), 0, 12);
  return 1;
}
uint32_t w32_RtlFormatCurrentUserKeyPath(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0xC000000Du;
  const char16_t kPath[] = u"\\Registry\\User\\S-1-5-21-0-0-0-1000";
  size_t len = w16len(kPath);
  auto* buf = static_cast<char16_t*>(low32_malloc((len + 1) * 2));
  if (!buf) return 0xC0000017u;
  std::memcpy(buf, kPath, (len + 1) * 2);
  auto* us = static_cast<UNICODE_STRING32*>(p32(a[0]));
  us->Length = static_cast<uint16_t>(len * 2);
  us->MaximumLength = static_cast<uint16_t>((len + 1) * 2);
  us->Buffer = to32(buf);
  return 0;
}
uint32_t w32_LdrGetProcedureAddress(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0xC000000Du;
  *static_cast<uint32_t*>(p32(a[3])) = 0;
  auto* mod = Runtime::instance().find_module_by_handle(p32(a[0]));
  if (!mod) return 0xC0000135u;
  bool by_ord = (a[1] == 0);
  std::string sym;
  if (!by_ord) {
    auto* as = static_cast<const UNICODE_STRING32*>(p32(a[1]));
    if (as->Buffer && as->Length > 0) sym.assign(static_cast<const char*>(p32(as->Buffer)), as->Length);
  }
  void* res = mod->is_synthetic
      ? resolve_wow32_import(mod->name_lower, sym, static_cast<uint16_t>(a[2]), by_ord, false)
      : Runtime::instance().get_proc_address(mod, sym, static_cast<uint16_t>(a[2]), by_ord, false);
  if (!res) {
    URN_INFO("proc32", "LdrGetProcedureAddress(%s, '%s') -> NOT_FOUND",
             mod->name.c_str(), by_ord ? ("ord_" + std::to_string(a[2])).c_str() : sym.c_str());
    return 0xC0000139u;
  }
  *static_cast<uint32_t*>(p32(a[3])) = to32(res);
  return 0;
}

uint32_t w32_NtNotFound(const uint32_t*, cpu::Guest32Regs*) { return 0xC0000034u; }
uint32_t w32_NtNoop0(const uint32_t*, cpu::Guest32Regs*)    { return 0; }

bool is_guest_detoured(uint32_t va) {
  if (!va) return false;
  const auto* b = static_cast<const uint8_t*>(p32(va));
  // Unhooked Urn 32-bit stubs begin with `8B FF` (`mov edi, edi`).
  return !(b[0] == 0x8B && b[1] == 0xFF);
}

} // namespace

bool try_read_guest_hooked_nt_file32(std::string_view win_path, std::vector<uint8_t>* out_bytes) {
  if (!out_bytes || win_path.empty()) return false;
  thread_local bool t_in_probe = false;
  if (t_in_probe) return false;

  uint32_t fn_open  = to32(resolve_wow32_import("ntdll.dll", "ZwOpenFile",  0, false, false));
  uint32_t fn_creat = to32(resolve_wow32_import("ntdll.dll", "ZwCreateFile",0, false, false));
  uint32_t fn_read  = to32(resolve_wow32_import("ntdll.dll", "ZwReadFile",  0, false, false));
  uint32_t fn_close = to32(resolve_wow32_import("ntdll.dll", "ZwClose",     0, false, false));
  if (!fn_read || !fn_close) return false;
  bool open_hooked  = is_guest_detoured(fn_open);
  bool creat_hooked = is_guest_detoured(fn_creat);
  if (!open_hooked && !creat_hooked) return false;

  t_in_probe = true;
  struct Guard { bool& f; ~Guard() { f = false; } } guard{t_in_probe};

  std::string norm(win_path);
  for (char& c : norm) { if (c == '/') c = '\\'; }
  std::u16string nt_path = utf::utf8_to_utf16(norm.starts_with("\\??\\") ? norm : ("\\??\\" + norm));

  constexpr uint32_t kChunkSz = 65536u;
  auto* scratch = static_cast<uint8_t*>(low32_calloc(1, 4096 + kChunkSz));
  if (!scratch) return false;
  uint32_t base = to32(scratch);

  uint32_t hfile_va  = base + 0x00;
  uint32_t iosb_va   = base + 0x10;
  uint32_t oa_va     = base + 0x20;
  uint32_t us_va     = base + 0x40;
  uint32_t off64_va  = base + 0x50;
  uint32_t str_va    = base + 0x80;
  uint32_t chunk_va  = base + 4096;

  std::memcpy(scratch + 0x80, nt_path.data(), (nt_path.size() + 1) * 2);
  auto* us = reinterpret_cast<UNICODE_STRING32*>(scratch + 0x40);
  us->Length        = static_cast<uint16_t>(nt_path.size() * 2);
  us->MaximumLength = static_cast<uint16_t>((nt_path.size() + 1) * 2);
  us->Buffer        = str_va;

  auto* oa = reinterpret_cast<OBJECT_ATTRIBUTES32*>(scratch + 0x20);
  oa->Length     = sizeof(OBJECT_ATTRIBUTES32);
  oa->ObjectName = us_va;
  oa->Attributes = 0x40u; // OBJ_CASE_INSENSITIVE

  uint32_t status = 0xC0000034u;
  if (open_hooked) {
    uint32_t oargs[6] = {hfile_va, 0x80100080u /*GENERIC_READ|SYNCHRONIZE|READ_ATTR*/, oa_va, iosb_va, 7u, 0x20u};
    status = cpu::call_guest32(fn_open, oargs, 6);
  }
  if ((static_cast<int32_t>(status) < 0 || *reinterpret_cast<uint32_t*>(scratch) == 0) && creat_hooked) {
    uint32_t cargs[11] = {hfile_va, 0x80100080u, oa_va, iosb_va, 0, 0x80u, 7u, 1u /*FILE_OPEN*/, 0x20u, 0, 0};
    status = cpu::call_guest32(fn_creat, cargs, 11);
  }

  uint32_t hfile = *reinterpret_cast<uint32_t*>(scratch);
  if (static_cast<int32_t>(status) < 0 || hfile == 0) {
    low32_free(scratch);
    return false;
  }

  out_bytes->clear();
  uint64_t offset = 0;
  for (int iter = 0; iter < 4096; ++iter) {
    std::memcpy(scratch + 0x50, &offset, 8);
    std::memset(scratch + 0x10, 0, 8);
    uint32_t rargs[9] = {hfile, 0, 0, 0, iosb_va, chunk_va, kChunkSz, off64_va, 0};
    uint32_t rstat = cpu::call_guest32(fn_read, rargs, 9);
    auto* iosb = reinterpret_cast<IO_STATUS_BLOCK32*>(scratch + 0x10);
    if (static_cast<int32_t>(rstat) < 0 || iosb->Information == 0) break;
    uint32_t got = std::min<uint32_t>(iosb->Information, kChunkSz);
    out_bytes->insert(out_bytes->end(), scratch + 4096, scratch + 4096 + got);
    offset += got;
    if (got < kChunkSz) break;
  }
  uint32_t clargs[1] = {hfile};
  cpu::call_guest32(fn_close, clargs, 1);
  low32_free(scratch);

  if (!out_bytes->empty()) {
    URN_INFO("loader", "Read virtualized file '%s' via guest-hooked ZwOpenFile (%zu bytes)",
             norm.c_str(), out_bytes->size());
    return true;
  }
  return false;
}

void register_wow32_ntdll() {
  auto reg_nt_zw = [](const char* base_nm, uint32_t nargs, Custom32Fn fn) {
    std::string nt = std::string("Nt") + base_nm;
    std::string zw = std::string("Zw") + base_nm;
    reg32_custom("ntdll.dll", nt, nargs, fn);
    reg32_custom("ntdll.dll", zw, nargs, fn);
  };
  reg_nt_zw("CreateFile",               11, w32_NtCreateFile);
  reg_nt_zw("OpenFile",                  6, w32_NtOpenFile);
  reg_nt_zw("ReadFile",                  9, w32_NtReadFile);
  reg_nt_zw("WriteFile",                 9, w32_NtWriteFile);
  reg_nt_zw("Close",                     1, w32_NtClose);
  reg_nt_zw("QueryInformationFile",      5, w32_NtQueryInformationFile);
  reg_nt_zw("SetInformationFile",        5, w32_NtSetInformationFile);
  reg_nt_zw("QueryAttributesFile",       2, w32_NtQueryAttributesFile);
  reg_nt_zw("QueryFullAttributesFile",   2, w32_NtQueryAttributesFile);
  reg_nt_zw("QueryDirectoryFile",       11, w32_NtNotFound);
  reg_nt_zw("QueryVolumeInformationFile",5, w32_NtNoop0);
  reg_nt_zw("FlushBuffersFile",          2, w32_NtNoop0);
  reg_nt_zw("DeleteFile",                1, w32_NtNotFound);
  reg_nt_zw("LockFile",                 10, w32_NtNoop0);
  reg_nt_zw("UnlockFile",                5, w32_NtNoop0);
  reg_nt_zw("QueryObject",               5, w32_NtNoop0);
  reg_nt_zw("DuplicateObject",           7, w32_NtNotFound);
  reg_nt_zw("QuerySystemInformation",    4, w32_NtQuerySystemInformation);
  reg_nt_zw("QueryInformationProcess",   5, w32_NtQueryInformationProcess);
  reg_nt_zw("SetInformationThread",      4, w32_NtNoop0);
  reg_nt_zw("AllocateVirtualMemory",     6, w32_NtAllocateVirtualMemory);
  reg_nt_zw("FreeVirtualMemory",         4, w32_NtFreeVirtualMemory);
  reg_nt_zw("ProtectVirtualMemory",      5, w32_ZwProtectVirtualMemory);
  reg_nt_zw("QueryVirtualMemory",        6, w32_NtNotFound);
  reg_nt_zw("CreateSection",             7, w32_NtNotFound);
  reg_nt_zw("OpenSection",               3, w32_NtNotFound);
  reg_nt_zw("QuerySection",              5, w32_NtNotFound);
  reg_nt_zw("MapViewOfSection",         10, w32_NtMapViewOfSection);
  reg_nt_zw("UnmapViewOfSection",        2, w32_NtUnmapViewOfSection);
  reg_nt_zw("Continue",                  2, w32_NtContinue);
  reg_nt_zw("RaiseException",            3, w32_NtNoop0);

  reg32_custom("ntdll.dll", "RtlInitUnicodeString",          2, w32_RtlInitUnicodeString);
  reg32_custom("ntdll.dll", "RtlInitString",                 2, w32_RtlInitString);
  reg32_custom("ntdll.dll", "RtlFreeUnicodeString",          1, w32_RtlFreeUnicodeString);
  reg32_custom("ntdll.dll", "RtlDosPathNameToNtPathName_U",  4, w32_RtlDosPathNameToNtPathName_U);
  reg32_custom("ntdll.dll", "RtlFormatCurrentUserKeyPath",   1, w32_RtlFormatCurrentUserKeyPath);
  reg32_custom("ntdll.dll", "LdrGetProcedureAddress",        4, w32_LdrGetProcedureAddress);
  reg32_custom("kernel32.dll", "DebugBreak",                 0, w32_NtNoop0);
}

} // namespace urn::win32
