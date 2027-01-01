#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "runtime/wow32_bridge.hpp"
#include "pe/pe_image.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

URN_MS_ABI BOOL imagehlp_MakeSureDirectoryPathExists(LPCSTR dir_path) {
  if (!dir_path || !dir_path[0]) return 0;
  std::string s(dir_path);
  if (auto pos = s.find_last_of("\\/"); pos != std::string::npos) {
    s.resize(pos);
  }
  if (s.empty()) return 1;
  std::error_code ec;
  auto host = Runtime::instance().vfs.to_host_path(s, /*for_write=*/true);
  fs::create_directories(host, ec);
  return ec ? 0 : 1;
}

struct VerBlockA {
  DWORD sig; // 0xFEEF04BD (VS_FIXEDFILEINFO)
  DWORD struc_ver;
  DWORD file_ver_ms, file_ver_ls;
  DWORD prod_ver_ms, prod_ver_ls;
  DWORD file_flags_mask, file_flags, file_os, file_type, file_subtype, file_date_ms, file_date_ls;
};

bool read_pe_version_rsrc_from_disk(LPCSTR filename, std::vector<uint8_t>& out) {
  if (!filename) return false;
  fs::path hp = Runtime::instance().vfs.to_host_path(filename, false);
  std::error_code ec;
  if (!fs::is_regular_file(hp, ec)) return false;
  FILE* f = std::fopen(hp.c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  long fsz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (fsz < 256 || fsz > 128 * 1024 * 1024) { std::fclose(f); return false; }
  std::vector<uint8_t> img(static_cast<size_t>(fsz));
  if (std::fread(img.data(), 1, img.size(), f) != img.size()) { std::fclose(f); return false; }
  std::fclose(f);
  static const uint8_t kSig[4] = {0xBD, 0x04, 0xEF, 0xFE};
  for (size_t i = 40; i + 52 <= img.size(); i += 4) {
    if (std::memcmp(img.data() + i, kSig, 4) == 0) {
      size_t blk_start = i - 40;
      uint16_t wlen = 0;
      std::memcpy(&wlen, img.data() + blk_start, 2);
      if (wlen >= 92 && blk_start + wlen <= img.size()) {
        out.assign(img.data() + blk_start, img.data() + blk_start + wlen);
        return true;
      }
    }
  }
  return false;
}

URN_MS_ABI DWORD ver_GetFileVersionInfoSizeA(LPCSTR filename, DWORD* handle) {
  if (handle) *handle = 0;
  if (!filename) return 0;
  std::vector<uint8_t> rsrc;
  if (read_pe_version_rsrc_from_disk(filename, rsrc)) return static_cast<DWORD>(rsrc.size());
  return sizeof(VerBlockA);
}

URN_MS_ABI BOOL ver_GetFileVersionInfoA(LPCSTR filename, DWORD, DWORD len, LPVOID data) {
  if (!filename || !data) return 0;
  std::vector<uint8_t> rsrc;
  if (read_pe_version_rsrc_from_disk(filename, rsrc)) {
    if (len < rsrc.size()) return 0;
    std::memcpy(data, rsrc.data(), rsrc.size());
    return 1;
  }
  if (len < sizeof(VerBlockA)) return 0;
  auto* vb = static_cast<VerBlockA*>(data);
  std::memset(vb, 0, sizeof(*vb));
  vb->sig = 0xFEEF04BDu;
  vb->struc_ver = 0x00010000u;
  vb->file_ver_ms = 0x000A0000u; // 10.0.19041.1
  vb->file_ver_ls = 0x4A610001u;
  vb->prod_ver_ms = 0x000A0000u;
  vb->prod_ver_ls = 0x4A610001u;
  vb->file_os = 0x00040004u;
  vb->file_type = 1;
  return 1;
}

URN_MS_ABI BOOL ver_VerQueryValueA(LPCVOID block, LPCSTR sub, LPVOID* out_buf, uint32_t* out_len) {
  if (!block || !sub || !out_buf || !out_len) return 0;
  if (std::strcmp(sub, "\\") == 0) {
    const auto* b = static_cast<const uint8_t*>(block);
    for (size_t off = 0; off + 52 <= 96; off += 4) {
      uint32_t sig = 0;
      std::memcpy(&sig, b + off, 4);
      if (sig == 0xFEEF04BDu) {
        *out_buf = const_cast<uint8_t*>(b + off);
        *out_len = 52;
        return 1;
      }
    }
    return 0;
  }
  if (std::strcmp(sub, "\\VarFileInfo\\Translation") == 0) {
    static const uint16_t kTrans[2] = {0x0409, 0x04B0};
    *out_buf = const_cast<uint16_t*>(kTrans);
    *out_len = 4;
    return 1;
  }
  static const char kEmpty[] = "1.0.0.0";
  *out_buf = const_cast<char*>(kEmpty);
  *out_len = static_cast<uint32_t>(sizeof(kEmpty));
  return 1;
}

struct SYMBOL_INFO_A {
  ULONG   SizeOfStruct;
  ULONG   TypeIndex;
  uint64_t Reserved[2];
  ULONG   Index;
  ULONG   Size;
  uint64_t ModBase;
  ULONG   Flags;
  uint64_t Value;
  uint64_t Address;
  ULONG   Register;
  ULONG   Scope;
  ULONG   Tag;
  ULONG   NameLen;
  ULONG   MaxNameLen;
  char    Name[1];
};

URN_MS_ABI BOOL dbg_SymInitialize(HANDLE, LPCSTR, BOOL) { return 1; }

URN_MS_ABI BOOL dbg_SymFromAddr(HANDLE, uint64_t addr, uint64_t* disp, SYMBOL_INFO_A* sym) {
  if (!sym) return 0;
  std::string found_name;
  uint64_t sym_addr = addr;
  uint64_t mod_base = 0;

  if (auto* mod = Runtime::instance().find_module_containing_address(addr)) {
    mod_base = reinterpret_cast<uint64_t>(mod->base);
    uint64_t best = 0;
    for (const auto& ex : mod->meta.exports) {
      if (ex.rva == 0) continue;
      uint64_t a = mod_base + ex.rva;
      if (a <= addr && a > best) {
        best = a;
        found_name = mod->name + "!" + ex.name;
      }
    }
    if (best > 0) sym_addr = best;
    else found_name = mod->name;
  } else {
    Dl_info dli{};
    if (dladdr(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &dli) && dli.dli_sname) {
      found_name = dli.dli_sname;
      sym_addr = reinterpret_cast<uint64_t>(dli.dli_saddr);
      mod_base = reinterpret_cast<uint64_t>(dli.dli_fbase);
    }
  }
  if (found_name.empty()) return 0;
  sym->ModBase = mod_base;
  sym->Address = sym_addr;
  if (disp) *disp = addr - sym_addr;
  ULONG maxn = sym->MaxNameLen ? sym->MaxNameLen : 1;
  ULONG copy = static_cast<ULONG>(std::min<size_t>(found_name.size(), maxn - 1));
  std::memcpy(sym->Name, found_name.data(), copy);
  sym->Name[copy] = '\0';
  sym->NameLen = copy;
  return 1;
}

URN_MS_ABI BOOL dbg_MiniDumpWriteDump(HANDLE, DWORD, HANDLE hFile, int, void*, void*, void*) {
  int fd = get_host_fd(hFile);
  if (fd < 0) return 0;
  struct MdmpHeader {
    uint32_t signature; // 'MDMP'
    uint32_t version;
    uint32_t num_streams;
    uint32_t stream_dir_rva;
    uint32_t checksum;
    uint32_t timestamp;
    uint64_t flags;
  } hdr{0x504D444Du, 0x0000A793u, 0, sizeof(MdmpHeader), 0, static_cast<uint32_t>(std::time(nullptr)), 0};
  ssize_t w = ::write(fd, &hdr, sizeof(hdr));
  return (w == static_cast<ssize_t>(sizeof(hdr))) ? 1 : 0;
}

URN_MS_ABI DWORD ver_GetFileVersionInfoSizeW(LPCWSTR filename, DWORD* handle) {
  if (!filename) { if (handle) *handle = 0; return 0; }
  std::string f8 = utf::wstr_to_utf8(filename);
  return ver_GetFileVersionInfoSizeA(f8.c_str(), handle);
}

URN_MS_ABI BOOL ver_GetFileVersionInfoW(LPCWSTR filename, DWORD h, DWORD len, LPVOID data) {
  if (!filename) return 0;
  std::string f8 = utf::wstr_to_utf8(filename);
  return ver_GetFileVersionInfoA(f8.c_str(), h, len, data);
}

URN_MS_ABI BOOL ver_VerQueryValueW(LPCVOID block, LPCWSTR sub, LPVOID* out_buf, uint32_t* out_len) {
  if (!block || !sub || !out_buf || !out_len) return 0;
  std::string s8 = utf::wstr_to_utf8(sub);
  if (s8 == "\\" || s8 == "\\VarFileInfo\\Translation") {
    return ver_VerQueryValueA(block, s8.c_str(), out_buf, out_len);
  }
  static const char16_t kEmptyW[] = u"";
  *out_buf = const_cast<char16_t*>(kEmptyW);
  *out_len = 1;
  return 1;
}

URN_MS_ABI DWORD ver_GetFileVersionInfoSizeExW(DWORD, LPCWSTR filename, DWORD* handle) {
  return ver_GetFileVersionInfoSizeW(filename, handle);
}
URN_MS_ABI BOOL ver_GetFileVersionInfoExW(DWORD, LPCWSTR filename, DWORD h, DWORD len, LPVOID data) {
  return ver_GetFileVersionInfoW(filename, h, len, data);
}
URN_MS_ABI HANDLE avrt_SetMmThreadCharacteristicsA(LPCSTR, DWORD* task_idx) {
  if (task_idx && *task_idx == 0) *task_idx = 1;
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xA70001u));
}
URN_MS_ABI HANDLE avrt_SetMmThreadCharacteristicsW(LPCWSTR, DWORD* task_idx) {
  if (task_idx && *task_idx == 0) *task_idx = 1;
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xA70001u));
}
URN_MS_ABI BOOL avrt_RevertMmThreadCharacteristics(HANDLE) { return 1; }
URN_MS_ABI BOOL avrt_SetMmThreadPriority(HANDLE, int32_t) { return 1; }

DWORD g_sym_options = 0x00000012u; // SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS

URN_MS_ABI BOOL  dbg_SymCleanup(HANDLE) { return 1; }
URN_MS_ABI DWORD dbg_SymSetOptions(DWORD opts) { g_sym_options = opts; return g_sym_options; }
URN_MS_ABI DWORD dbg_SymGetOptions() { return g_sym_options; }
URN_MS_ABI BOOL  dbg_SymGetSearchPathW(HANDLE, LPWSTR buf, DWORD len) {
  if (!buf || len == 0) return 0;
  buf[0] = u'.'; if (len > 1) buf[1] = 0;
  return 1;
}
URN_MS_ABI BOOL  dbg_SymSetSearchPathW(HANDLE, LPCWSTR) { return 1; }
URN_MS_ABI DWORD dbg_UnDecorateSymbolName(LPCSTR name, LPSTR out, DWORD max_len, DWORD) {
  if (!name || !out || max_len == 0) return 0;
  DWORD copy = static_cast<DWORD>(std::min<size_t>(std::strlen(name), max_len - 1));
  std::memcpy(out, name, copy);
  out[copy] = '\0';
  return copy;
}
URN_MS_ABI BOOL  dbg_StackWalk64(DWORD, HANDLE, HANDLE, void*, void*, void*, void*, void*, void*) { return 0; }
URN_MS_ABI void* dbg_SymFunctionTableAccess64(HANDLE, uint64_t) { return nullptr; }
URN_MS_ABI uint64_t dbg_SymGetModuleBase64(HANDLE, uint64_t addr) {
  auto* m = Runtime::instance().find_module_containing_address(addr);
  return m ? reinterpret_cast<uint64_t>(m->base) : 0ULL;
}
URN_MS_ABI BOOL dbg_SymGetLineFromAddr64(HANDLE, uint64_t, DWORD* disp, void*) {
  if (disp) *disp = 0;
  cpu::set_last_error(487 /*ERROR_INVALID_ADDRESS*/);
  return 0;
}

uint32_t w32_MiniDumpWriteDump(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(dbg_MiniDumpWriteDump(
      unwrap_h32(a[0]), a[1], unwrap_h32(a[2]), static_cast<int>(a[3]), p32(a[4]), p32(a[5]), p32(a[6])));
}
uint32_t w32_SymFromAddr(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t addr = (static_cast<uint64_t>(a[2]) << 32) | a[1];
  return static_cast<uint32_t>(dbg_SymFromAddr(
      unwrap_h32(a[0]), addr, static_cast<uint64_t*>(p32(a[3])), static_cast<SYMBOL_INFO_A*>(p32(a[4]))));
}
uint32_t w32_SymFunctionTableAccess64(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t w32_SymGetModuleBase64(const uint32_t* a, cpu::Guest32Regs* regs) {
  uint64_t addr = (static_cast<uint64_t>(a[2]) << 32) | a[1];
  uint64_t base = dbg_SymGetModuleBase64(unwrap_h32(a[0]), addr);
  if (regs) regs->edx = static_cast<uint32_t>(base >> 32);
  return static_cast<uint32_t>(base & 0xFFFFFFFFu);
}
uint32_t w32_SymGetLineFromAddr64(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
  cpu::set_last_error(487);
  return 0;
}

} // namespace

void register_version_dbghelp_apis(Runtime& rt) {
  rt.register_api("imagehlp.dll", "MakeSureDirectoryPathExists", &imagehlp_MakeSureDirectoryPathExists);
  rt.register_api("version.dll",  "GetFileVersionInfoSizeA",     &ver_GetFileVersionInfoSizeA);
  rt.register_api("version.dll",  "GetFileVersionInfoA",         &ver_GetFileVersionInfoA);
  rt.register_api("version.dll",  "VerQueryValueA",              &ver_VerQueryValueA);
  rt.register_api("version.dll",  "GetFileVersionInfoSizeW",     &ver_GetFileVersionInfoSizeW);
  rt.register_api("version.dll",  "GetFileVersionInfoW",         &ver_GetFileVersionInfoW);
  rt.register_api_both("version.dll", "GetFileVersionInfoSizeExW",      &ver_GetFileVersionInfoSizeExW);
  rt.register_api_both("version.dll", "GetFileVersionInfoExW",          &ver_GetFileVersionInfoExW);
  rt.register_api("version.dll",      "VerQueryValueW",                 &ver_VerQueryValueW);
  rt.register_api_both("avrt.dll",    "AvSetMmThreadCharacteristicsA",  &avrt_SetMmThreadCharacteristicsA);
  rt.register_api_both("avrt.dll",    "AvSetMmThreadCharacteristicsW",  &avrt_SetMmThreadCharacteristicsW);
  rt.register_api_both("avrt.dll",    "AvRevertMmThreadCharacteristics",&avrt_RevertMmThreadCharacteristics);
  rt.register_api_both("avrt.dll", "AvSetMmThreadPriority",          &avrt_SetMmThreadPriority);
  rt.register_api_both("dbghelp.dll", "SymInitialize",            &dbg_SymInitialize);
  rt.register_api_both("dbghelp.dll", "SymCleanup",               &dbg_SymCleanup);
  rt.register_api_both("dbghelp.dll", "SymSetOptions",            &dbg_SymSetOptions);
  rt.register_api_both("dbghelp.dll", "SymGetOptions",            &dbg_SymGetOptions);
  rt.register_api_both("dbghelp.dll", "SymGetSearchPathW",        &dbg_SymGetSearchPathW);
  rt.register_api_both("dbghelp.dll", "SymSetSearchPathW",        &dbg_SymSetSearchPathW);
  rt.register_api_both("dbghelp.dll", "UnDecorateSymbolName",     &dbg_UnDecorateSymbolName);
  rt.register_api_both("dbghelp.dll", "StackWalk64",              &dbg_StackWalk64);
  rt.register_api("dbghelp.dll",      "SymFromAddr",              &dbg_SymFromAddr);
  rt.register_api("dbghelp.dll",      "SymFunctionTableAccess64", &dbg_SymFunctionTableAccess64);
  rt.register_api("dbghelp.dll",      "SymGetModuleBase64",       &dbg_SymGetModuleBase64);
  rt.register_api("dbghelp.dll",      "SymGetLineFromAddr64",     &dbg_SymGetLineFromAddr64);
  rt.register_api("dbghelp.dll",      "MiniDumpWriteDump",        &dbg_MiniDumpWriteDump);
}

void register_wow32_version_dbghelp() {
  reg32_custom("dbghelp.dll", "MiniDumpWriteDump",        7, w32_MiniDumpWriteDump);
  reg32_custom("dbghelp.dll", "SymFromAddr",              5, w32_SymFromAddr);
  reg32_custom("dbghelp.dll", "SymFunctionTableAccess64", 3, w32_SymFunctionTableAccess64);
  reg32_custom("dbghelp.dll", "SymGetModuleBase64",       3, w32_SymGetModuleBase64);
  reg32_custom("dbghelp.dll", "SymGetLineFromAddr64",     5, w32_SymGetLineFromAddr64);
}

} // namespace urn::win32
