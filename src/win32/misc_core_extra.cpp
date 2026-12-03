#include "win32/win32_types.hpp"
#include "win32/runtime.hpp"
#include "pe/pe_image.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

// advapi32.dll!GetSidSubAuthority
URN_MS_ABI DWORD* adv_GetSidSubAuthority(void* pSid, DWORD nSubAuthority) {
  if (!pSid) return nullptr;
  // SID layout: Revision(1), SubAuthorityCount(1), IdentifierAuthority(6), SubAuthority[...](4 each)
  return reinterpret_cast<DWORD*>(static_cast<uint8_t*>(pSid) + 8 + nSubAuthority * 4);
}

// shlwapi.dll!PathCanonicalizeW
URN_MS_ABI BOOL shlw_PathCanonicalizeW(LPWSTR dst, LPCWSTR src) {
  if (!dst || !src) return 0;
  std::string s = utf::utf16_to_utf8(std::u16string_view(src, w16len(src)));
  std::string prefix;
  size_t i = 0;
  if (s.size() >= 2 && s[1] == ':') {
    prefix = s.substr(0, 2);
    i = 2;
    if (i < s.size() && (s[i] == '\\' || s[i] == '/')) { prefix.push_back('\\'); ++i; }
  } else if (!s.empty() && (s[0] == '\\' || s[0] == '/')) {
    prefix = "\\";
    i = 1;
  }
  std::vector<std::string> parts;
  while (i < s.size()) {
    size_t j = s.find_first_of("\\/", i);
    std::string seg = (j == std::string::npos) ? s.substr(i) : s.substr(i, j - i);
    if (seg == "..") {
      if (!parts.empty()) parts.pop_back();
    } else if (!seg.empty() && seg != ".") {
      parts.push_back(std::move(seg));
    }
    if (j == std::string::npos) break;
    i = j + 1;
  }
  std::string out = prefix;
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k > 0) out.push_back('\\');
    out += parts[k];
  }
  if (out.empty()) out = "\\";
  std::u16string w = utf::utf8_to_utf16(out);
  size_t copy = std::min<size_t>(w.size(), 259);
  std::memcpy(dst, w.data(), copy * sizeof(char16_t));
  dst[copy] = 0;
  return 1;
}

// shlwapi.dll!SHDeleteKeyW
URN_MS_ABI LONG shlw_SHDeleteKeyW(HANDLE hkey, LPCWSTR subkey) {
  using Fn = LONG (URN_MS_ABI*)(HANDLE, LPCWSTR);
  auto* m = Runtime::instance().find_loaded_module("advapi32.dll");
  auto fn = m ? reinterpret_cast<Fn>(Runtime::instance().get_proc_address(m, "RegDeleteKeyW", 0, false, false)) : nullptr;
  return fn ? fn(hkey, subkey) : 0;
}

// version.dll ANSI wrappers forwarding to PE .rsrc RT_VERSION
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
  // Scan .rsrc / file for VS_VERSION_INFO signature (0xFEEF04BD at +40 from block start)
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
  vb->file_ver_ms = 0x00010000u;
  vb->prod_ver_ms = 0x00010000u;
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

// dbghelp.dll!SymInitialize / SymFromAddr / MiniDumpWriteDump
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

URN_MS_ABI BOOL dbg_SymInitialize(HANDLE /*proc*/, LPCSTR /*search*/, BOOL /*invade*/) {
  return 1;
}

URN_MS_ABI BOOL dbg_SymFromAddr(HANDLE /*proc*/, uint64_t addr, uint64_t* disp, SYMBOL_INFO_A* sym) {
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

URN_MS_ABI BOOL dbg_MiniDumpWriteDump(HANDLE /*proc*/, DWORD /*pid*/, HANDLE hFile,
                                      int /*type*/, void*, void*, void*) {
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

} // namespace

void register_misc_core_extra(Runtime& rt) {
  rt.register_api("advapi32.dll", "GetSidSubAuthority",       reinterpret_cast<void*>(&adv_GetSidSubAuthority));
  rt.register_api("shlwapi.dll",  "PathCanonicalizeW",        reinterpret_cast<void*>(&shlw_PathCanonicalizeW));
  rt.register_api("shlwapi.dll",  "SHDeleteKeyW",             reinterpret_cast<void*>(&shlw_SHDeleteKeyW));
  rt.register_api("version.dll",  "GetFileVersionInfoSizeA",  reinterpret_cast<void*>(&ver_GetFileVersionInfoSizeA));
  rt.register_api("version.dll",  "GetFileVersionInfoA",      reinterpret_cast<void*>(&ver_GetFileVersionInfoA));
  rt.register_api("version.dll",  "VerQueryValueA",           reinterpret_cast<void*>(&ver_VerQueryValueA));
  rt.register_api("dbghelp.dll",  "SymInitialize",            reinterpret_cast<void*>(&dbg_SymInitialize));
  rt.register_api("dbghelp.dll",  "SymFromAddr",              reinterpret_cast<void*>(&dbg_SymFromAddr));
  rt.register_api("dbghelp.dll",  "MiniDumpWriteDump",        reinterpret_cast<void*>(&dbg_MiniDumpWriteDump));
}

} // namespace urn::win32
