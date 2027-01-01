// Native 64-bit kernel32.dll & ntdll.dll completion layer for 100% PE64 <-> PE32 API parity:
// PE64 Resources, Toolhelp32, Global/Local/Heap helpers, Interlocked atomics, MulDiv,
// ANSI/Wide NLS/File/Dir/Console helpers, and NT Native Section/VM/File/Process APIs.
#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "ashes/kernel/object_table.hpp"
#include "cpu/exec_backend.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// 1. PE64 Resource Lookup (FindResource[Ex]W/A, Load/Lock/Sizeof/FreeResource)
// ---------------------------------------------------------------------------
struct Pe64RsrcHandle {
  const uint8_t* data = nullptr;
  uint32_t       size = 0;
};
std::mutex g_rsrc64_mtx;
std::vector<Pe64RsrcHandle*> g_rsrc64_pool;

bool pe64_find_rsrc(HMODULE hmod, const void* name_or_id, const void* type_or_id,
                    const uint8_t** out_data, uint32_t* out_size) {
  auto* mod = hmod ? Runtime::instance().find_module_by_handle(hmod) : Runtime::instance().main_module();
  if (!mod || !mod->base || mod->mapped_size < 0x100) return false;
  const uint8_t* base = mod->base;
  if (base[0] != 'M' || base[1] != 'Z') return false;
  uint32_t pe_off = 0;
  std::memcpy(&pe_off, base + 0x3C, 4);
  if (pe_off + 0x108 > mod->mapped_size) return false;
  uint16_t magic = 0;
  std::memcpy(&magic, base + pe_off + 24, 2);
  uint32_t dd_off = pe_off + 24 + ((magic == 0x20Bu) ? 112u : 96u);
  if (dd_off + 24 > mod->mapped_size) return false;
  uint32_t rsrc_rva = 0, rsrc_sz = 0;
  std::memcpy(&rsrc_rva, base + dd_off + 16, 4);
  std::memcpy(&rsrc_sz,  base + dd_off + 20, 4);
  if (!rsrc_rva || rsrc_rva + 16 > mod->mapped_size) return false;

  auto match_entry = [&](uint32_t dir_rva, const void* key, bool is_wide) -> uint32_t {
    if (dir_rva + 16 > mod->mapped_size) return 0;
    uint16_t n_named = 0, n_id = 0;
    std::memcpy(&n_named, base + dir_rva + 12, 2);
    std::memcpy(&n_id,    base + dir_rva + 14, 2);
    uintptr_t kv = reinterpret_cast<uintptr_t>(key);
    bool want_id = (kv < 0x10000ULL);
    std::u16string want_name;
    if (!want_id && key) {
      want_name = is_wide ? std::u16string(static_cast<LPCWSTR>(key), w16len(static_cast<LPCWSTR>(key)))
                          : utf::ansi_to_utf16(static_cast<LPCSTR>(key));
      for (auto& ch : want_name) if (ch >= u'a' && ch <= u'z') ch = static_cast<char16_t>(ch - 32);
    }
    uint32_t total = static_cast<uint32_t>(n_named) + n_id;
    for (uint32_t i = 0; i < total; ++i) {
      uint32_t eoff = dir_rva + 16 + i * 8;
      if (eoff + 8 > mod->mapped_size) break;
      uint32_t eid = 0, eptr = 0;
      std::memcpy(&eid,  base + eoff, 4);
      std::memcpy(&eptr, base + eoff + 4, 4);
      if (want_id) {
        if ((eid & 0x80000000u) == 0 && eid == static_cast<uint32_t>(kv)) return eptr;
      } else if (eid & 0x80000000u) {
        uint32_t noff = rsrc_rva + (eid & 0x7FFFFFFFu);
        if (noff + 2 > mod->mapped_size) continue;
        uint16_t nlen = 0;
        std::memcpy(&nlen, base + noff, 2);
        if (noff + 2 + static_cast<uint32_t>(nlen) * 2 > mod->mapped_size) continue;
        std::u16string en(reinterpret_cast<const char16_t*>(base + noff + 2), nlen);
        for (auto& ch : en) if (ch >= u'a' && ch <= u'z') ch = static_cast<char16_t>(ch - 32);
        if (en == want_name) return eptr;
      }
    }
    return 0;
  };
  auto first_entry = [&](uint32_t dir_rva) -> uint32_t {
    if (dir_rva + 24 > mod->mapped_size) return 0;
    uint16_t n_named = 0, n_id = 0;
    std::memcpy(&n_named, base + dir_rva + 12, 2);
    std::memcpy(&n_id,    base + dir_rva + 14, 2);
    if (n_named + n_id == 0) return 0;
    uint32_t eptr = 0;
    std::memcpy(&eptr, base + dir_rva + 20, 4);
    return eptr;
  };

  uint32_t l1 = match_entry(rsrc_rva, type_or_id, true);
  if (!(l1 & 0x80000000u)) return false;
  uint32_t l2 = match_entry(rsrc_rva + (l1 & 0x7FFFFFFFu), name_or_id, true);
  if (!(l2 & 0x80000000u)) return false;
  uint32_t l3 = first_entry(rsrc_rva + (l2 & 0x7FFFFFFFu));
  if (!l3 || (l3 & 0x80000000u)) return false;
  uint32_t doff = rsrc_rva + l3;
  if (doff + 16 > mod->mapped_size) return false;
  uint32_t data_rva = 0, data_sz = 0;
  std::memcpy(&data_rva, base + doff, 4);
  std::memcpy(&data_sz,  base + doff + 4, 4);
  if (!data_rva || data_rva + data_sz > mod->mapped_size) return false;
  *out_data = base + data_rva;
  *out_size = data_sz;
  return true;
}

URN_MS_ABI HANDLE k64_FindResourceExW(HMODULE hmod, LPCWSTR type, LPCWSTR name, WORD) {
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (!pe64_find_rsrc(hmod, name, type, &data, &sz)) {
    cpu::set_last_error(1813 /*ERROR_RESOURCE_TYPE_NOT_FOUND*/);
    return nullptr;
  }
  auto* h = new Pe64RsrcHandle{data, sz};
  std::lock_guard<std::mutex> lk(g_rsrc64_mtx);
  g_rsrc64_pool.push_back(h);
  return h;
}
URN_MS_ABI HANDLE k64_FindResourceW(HMODULE hmod, LPCWSTR name, LPCWSTR type) {
  return k64_FindResourceExW(hmod, type, name, 0);
}
URN_MS_ABI HANDLE k64_FindResourceExA(HMODULE hmod, LPCSTR type, LPCSTR name, WORD lang) {
  std::u16string wt, wn;
  LPCWSTR pt = (reinterpret_cast<uintptr_t>(type) < 0x10000ULL)
      ? reinterpret_cast<LPCWSTR>(type) : (wt = utf::ansi_to_utf16(type), wt.c_str());
  LPCWSTR pn = (reinterpret_cast<uintptr_t>(name) < 0x10000ULL)
      ? reinterpret_cast<LPCWSTR>(name) : (wn = utf::ansi_to_utf16(name), wn.c_str());
  return k64_FindResourceExW(hmod, pt, pn, lang);
}
URN_MS_ABI HANDLE k64_FindResourceA(HMODULE hmod, LPCSTR name, LPCSTR type) {
  return k64_FindResourceExA(hmod, type, name, 0);
}
URN_MS_ABI HANDLE k64_LoadResource(HMODULE, HANDLE hResInfo) { return hResInfo; }
URN_MS_ABI void*  k64_LockResource(HANDLE hResData) {
  return hResData ? const_cast<uint8_t*>(static_cast<Pe64RsrcHandle*>(hResData)->data) : nullptr;
}
URN_MS_ABI DWORD  k64_SizeofResource(HMODULE, HANDLE hResInfo) {
  return hResInfo ? static_cast<Pe64RsrcHandle*>(hResInfo)->size : 0u;
}
URN_MS_ABI BOOL   k64_FreeResource(HANDLE) { return 0; }

// ---------------------------------------------------------------------------
// 2. Toolhelp32 (Process32*, Module32*, Heap32*, Toolhelp32ReadProcessMemory)
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL k64_Process32FirstW(HANDLE, void* pe) {
  if (!pe) return 0;
  auto* b = static_cast<uint8_t*>(pe);
  DWORD sz = 0; std::memcpy(&sz, b, 4);
  if (sz < 568) return 0;
  std::memset(b + 4, 0, sz - 4);
  DWORD pid = static_cast<DWORD>(getpid());
  DWORD th = 1;
  std::memcpy(b + 8, &pid, 4);
  std::memcpy(b + 28, &th, 4);
  std::u16string nm = u"game.exe";
  if (auto* m = Runtime::instance().main_module()) nm = utf::utf8_to_utf16(m->name);
  size_t c = std::min<size_t>(nm.size(), 259);
  std::memcpy(b + 44, nm.data(), c * 2);
  return 1;
}
URN_MS_ABI BOOL k64_Process32FirstA(HANDLE, void* pe) {
  if (!pe) return 0;
  auto* b = static_cast<uint8_t*>(pe);
  DWORD sz = 0; std::memcpy(&sz, b, 4);
  if (sz < 304) return 0;
  std::memset(b + 4, 0, sz - 4);
  DWORD pid = static_cast<DWORD>(getpid());
  DWORD th = 1;
  std::memcpy(b + 8, &pid, 4);
  std::memcpy(b + 28, &th, 4);
  std::string nm = "game.exe";
  if (auto* m = Runtime::instance().main_module()) nm = m->name;
  std::strncpy(reinterpret_cast<char*>(b + 44), nm.c_str(), 259);
  return 1;
}
URN_MS_ABI BOOL k64_NoMore(HANDLE, void*) { cpu::set_last_error(18 /*ERROR_NO_MORE_FILES*/); return 0; }
URN_MS_ABI BOOL k64_Module32FirstW(HANDLE, void* me) {
  if (!me) return 0;
  auto* m = Runtime::instance().main_module();
  if (!m) return 0;
  auto* b = static_cast<uint8_t*>(me);
  DWORD sz = 0; std::memcpy(&sz, b, 4);
  if (sz < 1080) return 0;
  std::memset(b + 4, 0, sz - 4);
  DWORD pid = static_cast<DWORD>(getpid());
  DWORD img = static_cast<DWORD>(m->mapped_size);
  void* base = m->base;
  std::memcpy(b + 8, &pid, 4);
  std::memcpy(b + 24, &base, 8);
  std::memcpy(b + 32, &img, 4);
  std::memcpy(b + 40, &base, 8);
  std::u16string nm = utf::utf8_to_utf16(m->name);
  size_t c = std::min<size_t>(nm.size(), 255);
  std::memcpy(b + 48, nm.data(), c * 2);
  std::memcpy(b + 560, nm.data(), c * 2);
  return 1;
}
URN_MS_ABI BOOL k64_Module32FirstA(HANDLE, void* me) {
  if (!me) return 0;
  auto* m = Runtime::instance().main_module();
  if (!m) return 0;
  auto* b = static_cast<uint8_t*>(me);
  DWORD sz = 0; std::memcpy(&sz, b, 4);
  if (sz < 568) return 0;
  std::memset(b + 4, 0, sz - 4);
  DWORD pid = static_cast<DWORD>(getpid());
  DWORD img = static_cast<DWORD>(m->mapped_size);
  void* base = m->base;
  std::memcpy(b + 8, &pid, 4);
  std::memcpy(b + 24, &base, 8);
  std::memcpy(b + 32, &img, 4);
  std::memcpy(b + 40, &base, 8);
  std::strncpy(reinterpret_cast<char*>(b + 48), m->name.c_str(), 255);
  std::strncpy(reinterpret_cast<char*>(b + 304), m->name.c_str(), 259);
  return 1;
}
URN_MS_ABI BOOL k64_Heap32First(void*, DWORD, uintptr_t) { cpu::set_last_error(18); return 0; }
URN_MS_ABI BOOL k64_Heap32Next(void*) { cpu::set_last_error(18); return 0; }
URN_MS_ABI BOOL k64_Toolhelp32ReadProcessMemory(DWORD, const void* src, void* dst, SIZE_T sz, SIZE_T* rd) {
  if (!src || !dst) return 0;
  std::memcpy(dst, src, sz);
  if (rd) *rd = sz;
  return 1;
}

// ---------------------------------------------------------------------------
// 3. Global/Local/Heap/VirtualLock, Interlocked, MulDiv, Strings, NLS, Files
// ---------------------------------------------------------------------------
URN_MS_ABI SIZE_T k64_MemSize(HANDLE h) {
  using Fn = SIZE_T (URN_MS_ABI*)(HANDLE, DWORD, void*);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "HeapSize"));
  return (fn && h) ? fn(nullptr, 0, h) : 0;
}
URN_MS_ABI HANDLE k64_Identity1(HANDLE h) { return h; }
URN_MS_ABI BOOL   k64_Ret0_1(HANDLE) { return 0; }
URN_MS_ABI BOOL   k64_Ret1_2(HANDLE, SIZE_T) { return 1; }
URN_MS_ABI DWORD  k64_GetProcessHeaps(DWORD max_h, HANDLE* out) {
  if (max_h >= 1 && out) out[0] = reinterpret_cast<HANDLE>(0x00010000ULL);
  return 1;
}
URN_MS_ABI SIZE_T k64_HeapCompact(HANDLE, DWORD) { return 65536; }
URN_MS_ABI BOOL   k64_HeapValidate(HANDLE, DWORD, const void*) { return 1; }
URN_MS_ABI BOOL   k64_HeapWalk(HANDLE, void*) { cpu::set_last_error(259); return 0; }
URN_MS_ABI void   k64_GlobalMemoryStatus(void* ms) {
  if (!ms) return;
  struct MEMORYSTATUS64 { DWORD dwLength, dwMemoryLoad; SIZE_T a, b, c, d, e, f; };
  auto* m = static_cast<MEMORYSTATUS64*>(ms);
  struct sysinfo si{}; sysinfo(&si);
  SIZE_T tot = static_cast<SIZE_T>(si.totalram) * si.mem_unit;
  SIZE_T avail = static_cast<SIZE_T>(si.freeram) * si.mem_unit;
  m->dwLength = sizeof(MEMORYSTATUS64); m->dwMemoryLoad = 25;
  m->a = tot; m->b = avail; m->c = tot; m->d = avail; m->e = 0x7FFFFFFF000ULL; m->f = 0x7FFFFFFF000ULL;
}

URN_MS_ABI int32_t k64_InterlockedIncrement(volatile int32_t* p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
URN_MS_ABI int32_t k64_InterlockedDecrement(volatile int32_t* p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
URN_MS_ABI int32_t k64_InterlockedExchange(volatile int32_t* p, int32_t v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
URN_MS_ABI int32_t k64_InterlockedCompareExchange(volatile int32_t* p, int32_t exch, int32_t cmp) {
  int32_t expected = cmp;
  __atomic_compare_exchange_n(p, &expected, exch, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return expected;
}
URN_MS_ABI int32_t k64_MulDiv(int32_t n, int32_t num, int32_t den) {
  if (den == 0) return -1;
  int64_t p = static_cast<int64_t>(n) * static_cast<int64_t>(num);
  return static_cast<int32_t>((p >= 0) ? ((p + den / 2) / den) : ((p - den / 2) / den));
}

URN_MS_ABI int32_t k64_lstrcmpW(LPCWSTR a, LPCWSTR b) {
  if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
  while (*a && *a == *b) { ++a; ++b; }
  return static_cast<int32_t>(*a) - static_cast<int32_t>(*b);
}
URN_MS_ABI LPWSTR k64_lstrcpynW(LPWSTR dst, LPCWSTR src, int32_t max_c) {
  if (!dst || max_c <= 0) return dst;
  if (!src) { dst[0] = 0; return dst; }
  int32_t i = 0;
  for (; i < max_c - 1 && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
  return dst;
}
URN_MS_ABI LPSTR k64_lstrcpynA(LPSTR dst, LPCSTR src, int32_t max_c) {
  if (!dst || max_c <= 0) return dst;
  if (!src) { dst[0] = '\0'; return dst; }
  int32_t i = 0;
  for (; i < max_c - 1 && src[i]; ++i) dst[i] = src[i];
  dst[i] = '\0';
  return dst;
}

URN_MS_ABI BOOL k64_GetComputerNameA(LPSTR buf, DWORD* sz) {
  if (!sz) return 0;
  char host[64] = "URN-PC";
  ::gethostname(host, sizeof(host) - 1);
  DWORD len = static_cast<DWORD>(std::strlen(host));
  if (!buf || *sz <= len) { *sz = len + 1; cpu::set_last_error(111); return 0; }
  std::memcpy(buf, host, len + 1);
  *sz = len;
  return 1;
}
URN_MS_ABI BOOL k64_GetDiskFreeSpaceExA(LPCSTR dir, uint64_t* avail, uint64_t* tot, uint64_t* free_b) {
  auto hp = dir ? Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(dir), false) : Runtime::instance().vfs.save_root;
  struct statvfs sv{};
  if (::statvfs(hp.c_str(), &sv) != 0) ::statvfs("/", &sv);
  uint64_t t = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  uint64_t a = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
  if (avail) *avail = a;
  if (tot) *tot = t;
  if (free_b) *free_b = a;
  return 1;
}
URN_MS_ABI DWORD k64_GetTempFileNameA(LPCSTR path, LPCSTR pfx, uint32_t uniq, LPSTR out) {
  if (!out) return 0;
  static std::atomic<uint32_t> s_seq{1};
  uint32_t id = uniq ? uniq : s_seq.fetch_add(1);
  std::snprintf(out, 260, "%s\\%s%04X.tmp", path ? path : "C:\\Temp", pfx ? pfx : "urn", id & 0xFFFFu);
  return id;
}
URN_MS_ABI BOOL k64_GetVolumeInformationA(LPCSTR, LPSTR vn, DWORD vns, DWORD* ser, DWORD* mcl, DWORD* fl, LPSTR fsb, DWORD fss) {
  if (vn && vns >= 4) std::strcpy(vn, "URN");
  if (ser) *ser = 0x12345678u;
  if (mcl) *mcl = 255;
  if (fl)  *fl  = 0x0000000Fu;
  if (fsb && fss >= 5) std::strcpy(fsb, "NTFS");
  return 1;
}
URN_MS_ABI BOOL k64_RemoveDirectoryA(LPCSTR p) {
  if (!p) return 0;
  std::error_code ec;
  return fs::remove(Runtime::instance().vfs.to_host_path(utf::ansi_to_utf8(p), true), ec) ? 1 : 0;
}
URN_MS_ABI BOOL k64_SetCurrentDirectoryA(LPCSTR p) {
  if (!p) return 0;
  using Fn = BOOL (URN_MS_ABI*)(LPCWSTR);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetCurrentDirectoryW"));
  std::u16string w = utf::ansi_to_utf16(p);
  return fn ? fn(w.c_str()) : 1;
}
URN_MS_ABI BOOL k64_SetFileAttributesA(LPCSTR, DWORD) { return 1; }
URN_MS_ABI DWORD k64_SearchPathW(LPCWSTR, LPCWSTR name, LPCWSTR ext, DWORD buf_len, LPWSTR buf, LPWSTR* file_part) {
  if (!name) return 0;
  std::string n = utf::wstr_to_utf8(name);
  if (ext && n.find('.') == std::string::npos) n += utf::wstr_to_utf8(ext);
  auto hp = Runtime::instance().vfs.to_host_path(n, false);
  std::error_code ec;
  if (!fs::exists(hp, ec)) { cpu::set_last_error(2); return 0; }
  std::u16string w = utf::utf8_to_utf16(n);
  if (!buf || buf_len <= w.size()) return static_cast<DWORD>(w.size() + 1);
  std::memcpy(buf, w.data(), (w.size() + 1) * 2);
  if (file_part) *file_part = buf;
  return static_cast<DWORD>(w.size());
}
URN_MS_ABI DWORD k64_SearchPathA(LPCSTR p, LPCSTR name, LPCSTR ext, DWORD buf_len, LPSTR buf, LPSTR* fp) {
  if (!name) return 0;
  std::u16string wp = p ? utf::ansi_to_utf16(p) : std::u16string{};
  std::u16string wn = utf::ansi_to_utf16(name);
  std::u16string we = ext ? utf::ansi_to_utf16(ext) : std::u16string{};
  char16_t wbuf[260]{};
  DWORD r = k64_SearchPathW(p ? wp.c_str() : nullptr, wn.c_str(), ext ? we.c_str() : nullptr, 260, wbuf, nullptr);
  if (!r) return 0;
  std::string u = utf::wstr_to_utf8(wbuf);
  if (!buf || buf_len <= u.size()) return static_cast<DWORD>(u.size() + 1);
  std::memcpy(buf, u.c_str(), u.size() + 1);
  if (fp) *fp = buf;
  return static_cast<DWORD>(u.size());
}
URN_MS_ABI DWORD k64_QueryDosDeviceW(LPCWSTR, LPWSTR dst, DWORD max_c) {
  const char16_t kDev[] = u"\\Device\\HarddiskVolume1";
  size_t n = sizeof(kDev) / 2;
  if (!dst || max_c < n + 1) { cpu::set_last_error(122); return 0; }
  std::memcpy(dst, kDev, n * 2);
  dst[n] = 0;
  return static_cast<DWORD>(n + 1);
}
URN_MS_ABI BOOL k64_ReadConsoleA(HANDLE, void*, DWORD, DWORD* rd, void*) { if (rd) *rd = 0; return 0; }
URN_MS_ABI BOOL k64_GenerateConsoleCtrlEvent(DWORD, DWORD) { return 1; }
URN_MS_ABI void k64_FatalAppExitA(uint32_t, LPCSTR) { std::_Exit(1); }
URN_MS_ABI BOOL k64_GetDevicePowerState(HANDLE, BOOL* on) { if (on) *on = 1; return 1; }
URN_MS_ABI BOOL k64_VerifyVersionInfoA(const void*, DWORD, uint64_t) { return 1; }
URN_MS_ABI BOOL k64_TerminateThread(HANDLE, DWORD) { return 1; }
URN_MS_ABI BOOL k64_DeleteTimerQueue(HANDLE) { return 1; }
URN_MS_ABI BOOL k64_DeleteTimerQueueEx(HANDLE, HANDLE) { return 1; }
URN_MS_ABI BOOL k64_QueueUserWorkItem(void* fn, void* ctx, DWORD) {
  if (!fn) return 0;
  uintptr_t f = reinterpret_cast<uintptr_t>(fn), c = reinterpret_cast<uintptr_t>(ctx);
  std::thread([f, c]() {
    (void)cpu::backend().init_thread_teb64();
    cpu::backend().call_guest64(f, c, 0, 0, 0, 0, 0);
  }).detach();
  return 1;
}
URN_MS_ABI int32_t k64_GetDateFormatA(DWORD, DWORD, const void*, LPCSTR, LPSTR out, int32_t cch) {
  const char kDate[] = "2026/01/01";
  if (!out || cch == 0) return sizeof(kDate);
  size_t c = std::min<size_t>(sizeof(kDate) - 1, static_cast<size_t>(cch - 1));
  std::memcpy(out, kDate, c); out[c] = '\0';
  return static_cast<int32_t>(c + 1);
}
URN_MS_ABI int32_t k64_GetTimeFormatA(DWORD, DWORD, const void*, LPCSTR, LPSTR out, int32_t cch) {
  const char kTime[] = "12:00:00";
  if (!out || cch == 0) return sizeof(kTime);
  size_t c = std::min<size_t>(sizeof(kTime) - 1, static_cast<size_t>(cch - 1));
  std::memcpy(out, kTime, c); out[c] = '\0';
  return static_cast<int32_t>(c + 1);
}
URN_MS_ABI BOOL k64_GetStringTypeA(DWORD, DWORD, LPCSTR src, int32_t cnt, WORD* out) {
  if (!src || !out) return 0;
  int32_t n = (cnt < 0) ? static_cast<int32_t>(std::strlen(src)) : cnt;
  for (int32_t i = 0; i < n; ++i) {
    unsigned char ch = static_cast<unsigned char>(src[i]);
    WORD t = 0;
    if (std::isupper(ch)) t |= 0x0001; if (std::islower(ch)) t |= 0x0002;
    if (std::isdigit(ch)) t |= 0x0004; if (std::isspace(ch)) t |= 0x0008;
    if (std::ispunct(ch)) t |= 0x0010; if (std::iscntrl(ch)) t |= 0x0020;
    if (std::isxdigit(ch)) t |= 0x0080; if (std::isalpha(ch)) t |= 0x0100;
    out[i] = t;
  }
  return 1;
}
URN_MS_ABI BOOL k64_GetStringTypeExA(DWORD lcid, DWORD info, LPCSTR src, int32_t cnt, WORD* out) {
  return k64_GetStringTypeA(lcid, info, src, cnt, out);
}
URN_MS_ABI int32_t k64_LCMapStringA(DWORD, DWORD flags, LPCSTR src, int32_t scnt, LPSTR dst, int32_t dcnt) {
  if (!src) return 0;
  int32_t n = (scnt < 0) ? static_cast<int32_t>(std::strlen(src) + 1) : scnt;
  if (!dst || dcnt == 0) return n;
  int32_t c = std::min(n, dcnt);
  for (int32_t i = 0; i < c; ++i) {
    unsigned char ch = static_cast<unsigned char>(src[i]);
    if (flags & 0x00000100u) ch = static_cast<unsigned char>(std::tolower(ch));
    else if (flags & 0x00000200u) ch = static_cast<unsigned char>(std::toupper(ch));
    dst[i] = static_cast<char>(ch);
  }
  return c;
}
URN_MS_ABI BOOL k64_EnumCalendarInfoA(void*, DWORD, DWORD, DWORD) { return 1; }
URN_MS_ABI BOOL k64_EnumSystemLocalesA(void*, DWORD) { return 1; }

// ---------------------------------------------------------------------------
// 4. ntdll.dll native 64-bit completion (46 functions)
// ---------------------------------------------------------------------------
struct UNICODE_STRING64 { uint16_t Length, MaximumLength; uint32_t pad; char16_t* Buffer; };
struct ANSI_STRING64    { uint16_t Length, MaximumLength; uint32_t pad; char* Buffer; };
struct OBJECT_ATTRS64   { uint32_t Length, pad; HANDLE RootDir; UNICODE_STRING64* ObjectName; uint32_t Attrs, pad2; void* sd; void* sqos; };

URN_MS_ABI void nt64_RtlInitString(ANSI_STRING64* dst, LPCSTR src) {
  if (!dst) return;
  uint16_t len = src ? static_cast<uint16_t>(std::strlen(src)) : 0;
  dst->Length = len; dst->MaximumLength = src ? static_cast<uint16_t>(len + 1) : 0;
  dst->Buffer = const_cast<char*>(src);
}
URN_MS_ABI int32_t nt64_RtlFormatCurrentUserKeyPath(UNICODE_STRING64* dst) {
  if (!dst) return static_cast<int32_t>(0xC000000Du);
  static const char16_t kPath[] = u"\\REGISTRY\\USER\\S-1-5-21-1000";
  uint16_t bytes = static_cast<uint16_t>((sizeof(kPath) / 2 - 1) * 2);
  auto* b = static_cast<char16_t*>(std::malloc(sizeof(kPath)));
  std::memcpy(b, kPath, sizeof(kPath));
  dst->Length = bytes; dst->MaximumLength = sizeof(kPath); dst->Buffer = b;
  return 0;
}
URN_MS_ABI void nt64_RtlUnwind(void*, void*, void*, void*) {}
URN_MS_ABI int32_t nt64_LdrGetProcedureAddress(HMODULE hmod, const ANSI_STRING64* name, DWORD ord, void** out) {
  if (!out) return static_cast<int32_t>(0xC000000Du);
  auto* m = Runtime::instance().find_module_by_handle(hmod);
  if (!m) { *out = nullptr; return static_cast<int32_t>(0xC0000139u); }
  void* p = nullptr;
  if (name && name->Buffer && name->Length > 0) {
    std::string sym(name->Buffer, name->Length);
    p = Runtime::instance().get_proc_address(m, sym.c_str(), 0, false, false);
  } else {
    p = Runtime::instance().get_proc_address(m, "", static_cast<uint16_t>(ord), true, false);
  }
  *out = p;
  return p ? 0 : static_cast<int32_t>(0xC0000139u);
}
URN_MS_ABI int32_t nt64_AllocateVirtualMemory(HANDLE, void** base, ULONG_PTR, SIZE_T* sz, ULONG type, ULONG prot) {
  if (!base || !sz) return static_cast<int32_t>(0xC000000Du);
  using Fn = LPVOID (URN_MS_ABI*)(LPVOID, SIZE_T, DWORD, DWORD);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "VirtualAlloc"));
  void* p = fn ? fn(*base, *sz, type, prot) : nullptr;
  if (!p) return static_cast<int32_t>(0xC0000017u);
  *base = p;
  return 0;
}
URN_MS_ABI int32_t nt64_FreeVirtualMemory(HANDLE, void** base, SIZE_T* sz, ULONG type) {
  if (!base || !*base) return 0;
  using Fn = BOOL (URN_MS_ABI*)(LPVOID, SIZE_T, DWORD);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "VirtualFree"));
  return (fn && fn(*base, sz ? *sz : 0, type)) ? 0 : static_cast<int32_t>(0xC0000001u);
}
URN_MS_ABI int32_t nt64_QueryVirtualMemory(HANDLE, void* addr, DWORD cls, void* buf, SIZE_T len, SIZE_T* ret) {
  if (cls != 0) return static_cast<int32_t>(0xC0000003u);
  using Fn = SIZE_T (URN_MS_ABI*)(LPCVOID, void*, SIZE_T);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "VirtualQuery"));
  SIZE_T got = fn ? fn(addr, buf, len) : 0;
  if (ret) *ret = got;
  return got ? 0 : static_cast<int32_t>(0xC000000Du);
}
URN_MS_ABI int32_t nt64_CreateSection(HANDLE* out, DWORD, void*, const int64_t* max_sz, DWORD prot, DWORD, HANDLE hFile) {
  if (!out) return static_cast<int32_t>(0xC000000Du);
  using Fn = HANDLE (URN_MS_ABI*)(HANDLE, void*, DWORD, DWORD, DWORD, LPCWSTR);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "CreateFileMappingW"));
  uint64_t sz = max_sz ? static_cast<uint64_t>(*max_sz) : 0ULL;
  HANDLE h = fn ? fn(hFile ? hFile : kInvalidHandle, nullptr, prot,
                     static_cast<DWORD>(sz >> 32), static_cast<DWORD>(sz), nullptr) : nullptr;
  *out = h;
  return h ? 0 : static_cast<int32_t>(0xC0000001u);
}
URN_MS_ABI int32_t nt64_OpenSection(HANDLE* out, DWORD, void*) {
  if (out) *out = nullptr;
  return static_cast<int32_t>(0xC0000034u); // STATUS_OBJECT_NAME_NOT_FOUND
}
URN_MS_ABI int32_t nt64_MapViewOfSection(HANDLE sec, HANDLE, void** base, ULONG_PTR, SIZE_T,
                                         const int64_t* off, SIZE_T* view_sz, DWORD, ULONG, ULONG) {
  if (!base) return static_cast<int32_t>(0xC000000Du);
  using Fn = LPVOID (URN_MS_ABI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "MapViewOfFile"));
  uint64_t o = off ? static_cast<uint64_t>(*off) : 0ULL;
  void* p = fn ? fn(sec, 0x000F001Fu, static_cast<DWORD>(o >> 32), static_cast<DWORD>(o), view_sz ? *view_sz : 0) : nullptr;
  if (!p) return static_cast<int32_t>(0xC0000001u);
  *base = p;
  return 0;
}
URN_MS_ABI int32_t nt64_UnmapViewOfSection(HANDLE, void* base) {
  using Fn = BOOL (URN_MS_ABI*)(LPCVOID);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "UnmapViewOfFile"));
  return (fn && fn(base)) ? 0 : static_cast<int32_t>(0xC0000001u);
}
URN_MS_ABI int32_t nt64_FlushBuffersFile(HANDLE h, void*) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "FlushFileBuffers"));
  return (fn && fn(h)) ? 0 : static_cast<int32_t>(0xC0000008u);
}
URN_MS_ABI int32_t nt64_DuplicateObject(HANDLE sp, HANDLE sh, HANDLE tp, HANDLE* th, DWORD acc, ULONG, ULONG opts) {
  using Fn = BOOL (URN_MS_ABI*)(HANDLE, HANDLE, HANDLE, HANDLE*, DWORD, BOOL, DWORD);
  auto fn = reinterpret_cast<Fn>(Runtime::instance().get_host_proc_address("kernel32.dll", "DuplicateHandle"));
  return (fn && fn(sp, sh, tp, th, acc, 0, opts)) ? 0 : static_cast<int32_t>(0xC0000008u);
}
URN_MS_ABI int32_t nt64_DeleteFile(const OBJECT_ATTRS64* oa) {
  if (!oa || !oa->ObjectName || !oa->ObjectName->Buffer) return static_cast<int32_t>(0xC000000Du);
  std::u16string w(oa->ObjectName->Buffer, oa->ObjectName->Length / 2);
  if (w.starts_with(u"\\??\\")) w.erase(0, 4);
  std::error_code ec;
  return fs::remove(Runtime::instance().vfs.to_host_path(utf::utf16_to_utf8(w), true), ec) ? 0 : static_cast<int32_t>(0xC0000034u);
}
URN_MS_ABI int32_t nt64_QueryAttrsFile(const OBJECT_ATTRS64* oa, void* out) {
  if (!oa || !oa->ObjectName || !oa->ObjectName->Buffer || !out) return static_cast<int32_t>(0xC000000Du);
  std::u16string w(oa->ObjectName->Buffer, oa->ObjectName->Length / 2);
  if (w.starts_with(u"\\??\\")) w.erase(0, 4);
  auto hp = Runtime::instance().vfs.to_host_path(utf::utf16_to_utf8(w), false);
  std::error_code ec;
  if (!fs::exists(hp, ec)) return static_cast<int32_t>(0xC0000034u);
  std::memset(out, 0, 40);
  uint32_t attrs = fs::is_directory(hp, ec) ? 0x10u : 0x80u;
  std::memcpy(static_cast<uint8_t*>(out) + 32, &attrs, 4);
  return 0;
}
URN_MS_ABI int32_t nt64_QueryInfoProcess(HANDLE, DWORD cls, void* buf, DWORD len, DWORD* ret) {
  if (buf && len > 0) std::memset(buf, 0, len);
  if (cls == 0 /*ProcessBasicInformation*/ && buf && len >= 48) {
    uint64_t pid = static_cast<uint64_t>(getpid());
    std::memcpy(static_cast<uint8_t*>(buf) + 32, &pid, 8);
    if (ret) *ret = 48;
    return 0;
  }
  if (ret) *ret = len;
  return 0;
}
URN_MS_ABI int32_t nt64_Ok_2(void*, BOOL) { return 0; }
URN_MS_ABI int32_t nt64_Ok_3(void*, void*, BOOL) { return 0; }
URN_MS_ABI int32_t nt64_Ok_4(HANDLE, DWORD, void*, DWORD) { return 0; }
URN_MS_ABI int32_t nt64_Ok_5(HANDLE, DWORD, void* buf, DWORD len, DWORD* ret) {
  if (buf && len > 0) std::memset(buf, 0, len);
  if (ret) *ret = len;
  return 0;
}
URN_MS_ABI int32_t nt64_Ok_5u(HANDLE, void*, void*, void*, DWORD) { return 0; }
URN_MS_ABI int32_t nt64_Ok_10(HANDLE, HANDLE, void*, void*, void*, void*, void*, ULONG, BOOL, BOOL) { return 0; }

} // namespace

void register_k32_ntdll_dual_apis(Runtime& rt) {
  // kernel32.dll (66 functions)
  URN_REG_K32(rt, "FindResourceW",              k64_FindResourceW);
  URN_REG_K32(rt, "FindResourceA",              k64_FindResourceA);
  URN_REG_K32(rt, "FindResourceExW",            k64_FindResourceExW);
  URN_REG_K32(rt, "FindResourceExA",            k64_FindResourceExA);
  URN_REG_K32(rt, "LoadResource",               k64_LoadResource);
  URN_REG_K32(rt, "LockResource",               k64_LockResource);
  URN_REG_K32(rt, "SizeofResource",             k64_SizeofResource);
  URN_REG_K32(rt, "FreeResource",               k64_FreeResource);
  URN_REG_K32(rt, "Process32FirstW",            k64_Process32FirstW);
  URN_REG_K32(rt, "Process32First",             k64_Process32FirstA);
  URN_REG_K32(rt, "Process32NextW",             k64_NoMore);
  URN_REG_K32(rt, "Process32Next",              k64_NoMore);
  URN_REG_K32(rt, "Module32FirstW",             k64_Module32FirstW);
  URN_REG_K32(rt, "Module32First",              k64_Module32FirstA);
  URN_REG_K32(rt, "Module32NextW",              k64_NoMore);
  URN_REG_K32(rt, "Module32Next",               k64_NoMore);
  URN_REG_K32(rt, "Heap32ListFirst",            k64_NoMore);
  URN_REG_K32(rt, "Heap32ListNext",             k64_NoMore);
  URN_REG_K32(rt, "Heap32First",                k64_Heap32First);
  URN_REG_K32(rt, "Heap32Next",                 k64_Heap32Next);
  URN_REG_K32(rt, "Toolhelp32ReadProcessMemory",k64_Toolhelp32ReadProcessMemory);
  URN_REG_K32(rt, "GlobalSize",                 k64_MemSize);
  URN_REG_K32(rt, "GlobalHandle",               k64_Identity1);
  URN_REG_K32(rt, "GlobalMemoryStatus",         k64_GlobalMemoryStatus);
  URN_REG_K32(rt, "LocalSize",                  k64_MemSize);
  URN_REG_K32(rt, "LocalLock",                  k64_Identity1);
  URN_REG_K32(rt, "LocalUnlock",                k64_Ret0_1);
  URN_REG_K32(rt, "GetProcessHeaps",            k64_GetProcessHeaps);
  URN_REG_K32(rt, "HeapCompact",                k64_HeapCompact);
  URN_REG_K32(rt, "HeapValidate",               k64_HeapValidate);
  URN_REG_K32(rt, "HeapWalk",                   k64_HeapWalk);
  URN_REG_K32(rt, "VirtualLock",                k64_Ret1_2);
  URN_REG_K32(rt, "InterlockedIncrement",       k64_InterlockedIncrement);
  URN_REG_K32(rt, "InterlockedDecrement",       k64_InterlockedDecrement);
  URN_REG_K32(rt, "InterlockedExchange",        k64_InterlockedExchange);
  URN_REG_K32(rt, "InterlockedCompareExchange", k64_InterlockedCompareExchange);
  URN_REG_K32(rt, "MulDiv",                     k64_MulDiv);
  URN_REG_K32(rt, "lstrcmpW",                   k64_lstrcmpW);
  URN_REG_K32(rt, "lstrcpynW",                  k64_lstrcpynW);
  URN_REG_K32(rt, "lstrcpynA",                  k64_lstrcpynA);
  URN_REG_K32(rt, "GetComputerNameA",           k64_GetComputerNameA);
  URN_REG_K32(rt, "GetDiskFreeSpaceExA",        k64_GetDiskFreeSpaceExA);
  URN_REG_K32(rt, "GetTempFileNameA",           k64_GetTempFileNameA);
  URN_REG_K32(rt, "GetVolumeInformationA",      k64_GetVolumeInformationA);
  URN_REG_K32(rt, "RemoveDirectoryA",           k64_RemoveDirectoryA);
  URN_REG_K32(rt, "SetCurrentDirectoryA",       k64_SetCurrentDirectoryA);
  URN_REG_K32(rt, "SetFileAttributesA",         k64_SetFileAttributesA);
  URN_REG_K32(rt, "SearchPathW",                k64_SearchPathW);
  URN_REG_K32(rt, "SearchPathA",                k64_SearchPathA);
  URN_REG_K32(rt, "QueryDosDeviceW",            k64_QueryDosDeviceW);
  URN_REG_K32(rt, "ReadConsoleA",               k64_ReadConsoleA);
  URN_REG_K32(rt, "GenerateConsoleCtrlEvent",   k64_GenerateConsoleCtrlEvent);
  URN_REG_K32(rt, "FatalAppExitA",              k64_FatalAppExitA);
  URN_REG_K32(rt, "GetDevicePowerState",        k64_GetDevicePowerState);
  URN_REG_K32(rt, "VerifyVersionInfoA",         k64_VerifyVersionInfoA);
  URN_REG_K32(rt, "TerminateThread",            k64_TerminateThread);
  URN_REG_K32(rt, "DeleteTimerQueue",           k64_DeleteTimerQueue);
  URN_REG_K32(rt, "DeleteTimerQueueEx",         k64_DeleteTimerQueueEx);
  URN_REG_K32(rt, "QueueUserWorkItem",          k64_QueueUserWorkItem);
  URN_REG_K32(rt, "GetDateFormatA",             k64_GetDateFormatA);
  URN_REG_K32(rt, "GetTimeFormatA",             k64_GetTimeFormatA);
  URN_REG_K32(rt, "GetStringTypeA",             k64_GetStringTypeA);
  URN_REG_K32(rt, "GetStringTypeExA",           k64_GetStringTypeExA);
  URN_REG_K32(rt, "LCMapStringA",               k64_LCMapStringA);
  URN_REG_K32(rt, "EnumCalendarInfoA",          k64_EnumCalendarInfoA);
  URN_REG_K32(rt, "EnumSystemLocalesA",         k64_EnumSystemLocalesA);

  // ntdll.dll (46 functions)
  auto reg_nt = [&](const char* nt, const char* zw, auto fn) {
    rt.register_api("ntdll.dll", nt, fn);
    if (zw) rt.register_api("ntdll.dll", zw, fn);
  };
  reg_nt("LdrGetProcedureAddress",     nullptr,                     &nt64_LdrGetProcedureAddress);
  reg_nt("RtlFormatCurrentUserKeyPath",nullptr,                     &nt64_RtlFormatCurrentUserKeyPath);
  reg_nt("RtlInitString",              nullptr,                     &nt64_RtlInitString);
  reg_nt("RtlUnwind",                  nullptr,                     &nt64_RtlUnwind);
  reg_nt("NtAllocateVirtualMemory",    "ZwAllocateVirtualMemory",   &nt64_AllocateVirtualMemory);
  reg_nt("NtFreeVirtualMemory",        "ZwFreeVirtualMemory",       &nt64_FreeVirtualMemory);
  reg_nt("NtQueryVirtualMemory",       "ZwQueryVirtualMemory",      &nt64_QueryVirtualMemory);
  reg_nt("NtCreateSection",            "ZwCreateSection",           &nt64_CreateSection);
  reg_nt("NtOpenSection",              "ZwOpenSection",             &nt64_OpenSection);
  reg_nt("NtMapViewOfSection",         "ZwMapViewOfSection",        &nt64_MapViewOfSection);
  reg_nt("NtUnmapViewOfSection",       "ZwUnmapViewOfSection",      &nt64_UnmapViewOfSection);
  reg_nt("NtFlushBuffersFile",         "ZwFlushBuffersFile",        &nt64_FlushBuffersFile);
  reg_nt("NtDuplicateObject",          "ZwDuplicateObject",         &nt64_DuplicateObject);
  reg_nt("NtDeleteFile",               "ZwDeleteFile",              &nt64_DeleteFile);
  reg_nt("NtQueryAttributesFile",      "ZwQueryAttributesFile",     &nt64_QueryAttrsFile);
  reg_nt("NtQueryFullAttributesFile",  "ZwQueryFullAttributesFile", &nt64_QueryAttrsFile);
  reg_nt("NtQueryInformationProcess",  "ZwQueryInformationProcess", &nt64_QueryInfoProcess);
  reg_nt("NtQueryObject",              "ZwQueryObject",             &nt64_Ok_5);
  reg_nt("NtQuerySection",             "ZwQuerySection",            &nt64_Ok_5);
  reg_nt("NtQueryVolumeInformationFile","ZwQueryVolumeInformationFile",&nt64_Ok_5);
  reg_nt("NtSetInformationThread",     "ZwSetInformationThread",    &nt64_Ok_4);
  reg_nt("NtLockFile",                 "ZwLockFile",                &nt64_Ok_10);
  reg_nt("NtUnlockFile",               "ZwUnlockFile",              &nt64_Ok_5u);
  reg_nt("NtContinue",                 "ZwContinue",                &nt64_Ok_2);
  reg_nt("NtRaiseException",           "ZwRaiseException",          &nt64_Ok_3);
}

} // namespace urn::win32
