#include "omg64/bridge.hpp"
#include "omg64/lowmem32.hpp"
#include "ashes/kernel/thread_mgr.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/x86_fast_stubs.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <mutex>
#include <string>
#include <strings.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

namespace {

// Exact 32-byte MSVCRT 32-bit `FILE` layout (`_iob[0..2]` = stdin, stdout, stderr)
struct MsvcrtFile32 {
  uint32_t ptr;
  int32_t  cnt;
  uint32_t base;
  int32_t  flag;
  int32_t  file;
  int32_t  charbuf;
  int32_t  bufsiz;
  uint32_t tmpfname;
};
static_assert(sizeof(MsvcrtFile32) == 32);

uint32_t get_msvcrt_iob32() {
  static uint32_t s_iob32 = 0;
  if (!s_iob32) {
    auto* arr = static_cast<MsvcrtFile32*>(low32_calloc(3, sizeof(MsvcrtFile32)));
    if (arr) {
      arr[0].file = 0; arr[0].flag = 1; // _IOREAD
      arr[1].file = 1; arr[1].flag = 2; // _IOWRT
      arr[2].file = 2; arr[2].flag = 2; // _IOWRT
      s_iob32 = to32(arr);
    }
  }
  return s_iob32;
}

uint32_t crt_acrt_iob_func32(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t idx = a[0] < 3u ? a[0] : 1u;
  return get_msvcrt_iob32() + idx * sizeof(MsvcrtFile32);
}

uint32_t get_msvcrt_errno32() {
  static uint32_t s_err32 = 0;
  if (!s_err32) s_err32 = to32(low32_calloc(1, sizeof(int32_t)));
  *static_cast<int32_t*>(p32(s_err32)) = errno;
  return s_err32;
}

// --- Heap (< 2 GB lowmem32) ---
uint32_t crt_malloc(const uint32_t* a, cpu::Guest32Regs*)  { return to32(low32_malloc(a[0])); }
uint32_t crt_calloc(const uint32_t* a, cpu::Guest32Regs*)  { return to32(low32_calloc(a[0], a[1])); }
uint32_t crt_realloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_realloc(p32(a[0]), a[1])); }
uint32_t crt_free(const uint32_t* a, cpu::Guest32Regs*)    { low32_free(p32(a[0])); return 0; }
uint32_t crt_aligned_malloc(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t sz = a[0] ? a[0] : 1u;
  uint32_t align = std::max<uint32_t>(a[1], 16u);
  void* raw = low32_malloc(sz + align + sizeof(uint32_t));
  if (!raw) return 0;
  uintptr_t up = (reinterpret_cast<uintptr_t>(raw) + sizeof(uint32_t) + align - 1) & ~(static_cast<uintptr_t>(align) - 1);
  reinterpret_cast<uint32_t*>(up)[-1] = to32(raw);
  return static_cast<uint32_t>(up);
}
uint32_t crt_aligned_free(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) {
    uint32_t raw32 = reinterpret_cast<const uint32_t*>(p32(a[0]))[-1];
    if (raw32) low32_free(p32(raw32));
  }
  return 0;
}

// --- Memory & Strings (size_t = 32-bit dword on PE32) ---
uint32_t crt_memcpy(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2]) std::memcpy(p32(a[0]), p32(a[1]), a[2]);
  return a[0];
}
uint32_t crt_memmove(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2]) std::memmove(p32(a[0]), p32(a[1]), a[2]);
  return a[0];
}
uint32_t crt_memset(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[2]) std::memset(p32(a[0]), static_cast<int>(a[1] & 0xFFu), a[2]);
  return a[0];
}
uint32_t crt_memcmp(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0;
  return static_cast<uint32_t>(std::memcmp(p32(a[0]), p32(a[1]), a[2]));
}
uint32_t crt_memchr(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[2] == 0) return 0;
  const void* p = std::memchr(p32(a[0]), static_cast<int>(a[1] & 0xFFu), a[2]);
  return p ? to32(p) : 0u;
}
uint32_t crt_strlen(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(std::strlen(static_cast<const char*>(p32(a[0])))) : 0;
}
uint32_t crt_strncmp(const uint32_t* a, cpu::Guest32Regs*) {
  const char* s1 = a[0] ? static_cast<const char*>(p32(a[0])) : "";
  const char* s2 = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  return static_cast<uint32_t>(std::strncmp(s1, s2, a[2]));
}
uint32_t crt_strncpy(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2]) std::strncpy(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])), a[2]);
  return a[0];
}
uint32_t crt_strncat(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2]) std::strncat(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])), a[2]);
  return a[0];
}
uint32_t crt_strdup(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* s = static_cast<const char*>(p32(a[0]));
  size_t n = std::strlen(s) + 1;
  char* cp = static_cast<char*>(low32_malloc(n));
  if (cp) std::memcpy(cp, s, n);
  return to32(cp);
}
uint32_t crt_strnicmp(const uint32_t* a, cpu::Guest32Regs*) {
  const char* s1 = a[0] ? static_cast<const char*>(p32(a[0])) : "";
  const char* s2 = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  return static_cast<uint32_t>(::strncasecmp(s1, s2, a[2]));
}
uint32_t crt_strxfrm(const uint32_t* a, cpu::Guest32Regs*) {
  const char* s = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  return static_cast<uint32_t>(std::strxfrm(a[0] ? static_cast<char*>(p32(a[0])) : nullptr, s, a[2]));
}
uint32_t crt_strcpy_s(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || a[1] == 0 || !a[2]) return EINVAL;
  auto* d = static_cast<char*>(p32(a[0]));
  const auto* s = static_cast<const char*>(p32(a[2]));
  size_t len = std::strlen(s) + 1;
  if (len > a[1]) { d[0] = '\0'; return ERANGE; }
  std::memcpy(d, s, len);
  return 0;
}
uint32_t crt_strcat_s(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0 || !a[2]) return EINVAL;
  auto* d = static_cast<char*>(p32(a[0]));
  const auto* s = static_cast<const char*>(p32(a[2]));
  size_t dl = std::strlen(d), sl = std::strlen(s);
  if (dl + sl + 1 > a[1]) { d[0] = '\0'; return ERANGE; }
  std::memcpy(d + dl, s, sl + 1);
  return 0;
}
uint32_t crt_itoa_s(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return EINVAL;
  int val = static_cast<int32_t>(a[0]);
  int rad = static_cast<int32_t>(a[3]);
  if (rad < 2 || rad > 36) return EINVAL;
  char tmp[64]{};
  uint32_t u = (rad == 10 && val < 0) ? static_cast<uint32_t>(-static_cast<int64_t>(val)) : static_cast<uint32_t>(val);
  size_t pos = 0;
  do {
    uint32_t d = u % static_cast<uint32_t>(rad);
    tmp[pos++] = static_cast<char>(d < 10 ? ('0' + d) : ('a' + d - 10));
    u /= static_cast<uint32_t>(rad);
  } while (u != 0);
  if (rad == 10 && val < 0) tmp[pos++] = '-';
  if (pos + 1 > a[2]) { *static_cast<char*>(p32(a[1])) = '\0'; return ERANGE; }
  auto* dst = static_cast<char*>(p32(a[1]));
  for (size_t i = 0; i < pos; ++i) dst[i] = tmp[pos - 1 - i];
  dst[pos] = '\0';
  return 0;
}

// --- Wide strings ---
uint32_t crt_wcslen(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(w16len(static_cast<LPCWSTR>(p32(a[0])))) : 0u;
}
uint32_t crt_wcscpy_s(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0 || !a[2]) return EINVAL;
  auto* d = static_cast<char16_t*>(p32(a[0]));
  const auto* s = static_cast<LPCWSTR>(p32(a[2]));
  size_t n = w16len(s) + 1;
  if (n > a[1]) { d[0] = 0; return ERANGE; }
  std::memcpy(d, s, n * 2);
  return 0;
}
uint32_t crt_wcsxfrm(const uint32_t* a, cpu::Guest32Regs*) {
  const auto* s = a[1] ? static_cast<LPCWSTR>(p32(a[1])) : u"";
  size_t n = w16len(s);
  if (a[0] && a[2] > 0) {
    size_t cp = std::min<size_t>(n, a[2] - 1);
    auto* d = static_cast<char16_t*>(p32(a[0]));
    std::memcpy(d, s, cp * 2);
    d[cp] = 0;
  }
  return static_cast<uint32_t>(n);
}
uint32_t crt_mbstowcs(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0xFFFFFFFFu;
  std::u16string w = utf::ansi_to_utf16(static_cast<const char*>(p32(a[1])));
  if (!a[0]) return static_cast<uint32_t>(w.size());
  size_t n = std::min<size_t>(w.size(), a[2]);
  auto* dst = static_cast<char16_t*>(p32(a[0]));
  if (n > 0) std::memcpy(dst, w.data(), n * 2);
  if (n < a[2]) dst[n] = 0;
  return static_cast<uint32_t>(n);
}
uint32_t crt_wcstombs(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0xFFFFFFFFu;
  std::string u = utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(a[1])));
  if (!a[0]) return static_cast<uint32_t>(u.size());
  size_t n = std::min<size_t>(u.size(), a[2]);
  auto* dst = static_cast<char*>(p32(a[0]));
  if (n > 0) std::memcpy(dst, u.data(), n);
  if (n < a[2]) dst[n] = '\0';
  return static_cast<uint32_t>(n);
}
uint32_t crt_mbrtowc(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] == 0) return 0;
  const auto* s = static_cast<const char*>(p32(a[1]));
  if (s[0] == '\0') {
    if (a[0]) *static_cast<char16_t*>(p32(a[0])) = 0;
    return 0;
  }
  thread_local std::mbstate_t st{};
  wchar_t wc = 0;
  size_t r = std::mbrtowc(&wc, s, a[2], &st);
  if (a[0] && r != static_cast<size_t>(-1) && r != static_cast<size_t>(-2)) {
    *static_cast<char16_t*>(p32(a[0])) = static_cast<char16_t>(wc & 0xFFFFu);
  }
  return static_cast<uint32_t>(r);
}

uint32_t crt_errno(const uint32_t*, cpu::Guest32Regs*) { return get_msvcrt_errno32(); }
uint32_t crt_iob_func(const uint32_t*, cpu::Guest32Regs*) { return get_msvcrt_iob32(); }

// --- 32-bit VFS-backed MsvcrtFile32* stdio ---
std::mutex g_crt_file_mtx;
std::unordered_map<uint32_t, FILE*> g_crt_files;

uint32_t wrap_crt_file(FILE* f) {
  if (!f) return 0;
  auto* mf = static_cast<MsvcrtFile32*>(low32_calloc(1, sizeof(MsvcrtFile32)));
  if (!mf) { std::fclose(f); return 0; }
  mf->file = fileno(f);
  uint32_t va = to32(mf);
  std::lock_guard<std::mutex> lk(g_crt_file_mtx);
  g_crt_files[va] = f;
  return va;
}
FILE* lookup_crt_file(uint32_t va) {
  if (!va) return nullptr;
  uint32_t iob = get_msvcrt_iob32();
  if (va == iob) return stdin;
  if (va == iob + sizeof(MsvcrtFile32)) return stdout;
  if (va == iob + 2 * sizeof(MsvcrtFile32)) return stderr;
  std::lock_guard<std::mutex> lk(g_crt_file_mtx);
  auto it = g_crt_files.find(va);
  return (it != g_crt_files.end()) ? it->second : nullptr;
}

FILE* open_vfs_file32(const std::string& path, const char* mode) {
  bool for_write = mode && (std::strchr(mode, 'w') || std::strchr(mode, 'a') || std::strchr(mode, '+'));
  auto hp = Runtime::instance().vfs.to_host_path(path, for_write);
  std::string pmode;
  if (mode) for (const char* p = mode; *p; ++p) if (*p != 'b' && *p != 't') pmode.push_back(*p);
  if (pmode.empty()) pmode = "r";
  return std::fopen(hp.c_str(), pmode.c_str());
}

uint32_t crt_fopen(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::string path = utf::ansi_to_utf8(static_cast<const char*>(p32(a[0])));
  return wrap_crt_file(open_vfs_file32(path, static_cast<const char*>(p32(a[1]))));
}
uint32_t crt_fopen_s(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return EINVAL;
  uint32_t fa[2] = {a[1], a[2]};
  uint32_t f = crt_fopen(fa, r);
  *static_cast<uint32_t*>(p32(a[0])) = f;
  return f ? 0u : static_cast<uint32_t>(errno ? errno : ENOENT);
}
uint32_t crt_wfopen(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::string path = utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(a[0])));
  std::string mode = utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(a[1])));
  return wrap_crt_file(open_vfs_file32(path, mode.c_str()));
}
uint32_t crt_wfopen_s(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return EINVAL;
  uint32_t fa[2] = {a[1], a[2]};
  uint32_t f = crt_wfopen(fa, r);
  *static_cast<uint32_t*>(p32(a[0])) = f;
  return f ? 0u : static_cast<uint32_t>(errno ? errno : ENOENT);
}
uint32_t crt_freopen_s(const uint32_t* a, cpu::Guest32Regs* r) {
  if (!a[0]) return EINVAL;
  if (a[3]) {
    uint32_t ca[1] = {a[3]};
    (void)ca;
  }
  uint32_t fa[2] = {a[1], a[2]};
  uint32_t f = crt_fopen(fa, r);
  *static_cast<uint32_t*>(p32(a[0])) = f;
  return f ? 0u : static_cast<uint32_t>(errno ? errno : ENOENT);
}
uint32_t crt_fdopen(const uint32_t* a, cpu::Guest32Regs*) {
  const char* mode = a[1] ? static_cast<const char*>(p32(a[1])) : "r";
  std::string pmode;
  for (const char* p = mode; *p; ++p) if (*p != 'b' && *p != 't') pmode.push_back(*p);
  if (pmode.empty()) pmode = "r";
  return wrap_crt_file(::fdopen(static_cast<int>(a[0]), pmode.c_str()));
}
uint32_t crt_fileno(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(::fileno(f)) : 0xFFFFFFFFu;
}
uint32_t crt_tmpfile(const uint32_t*, cpu::Guest32Regs*) { return wrap_crt_file(std::tmpfile()); }
uint32_t crt_fclose(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_crt_file_mtx);
    auto it = g_crt_files.find(a[0]);
    if (it != g_crt_files.end()) { f = it->second; g_crt_files.erase(it); }
  }
  if (!f) return 0xFFFFFFFFu;
  int rc = std::fclose(f);
  low32_free(p32(a[0]));
  return static_cast<uint32_t>(rc);
}
uint32_t crt_fflush(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) { std::fflush(nullptr); return 0; }
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::fflush(f)) : 0u;
}
uint32_t crt_fread(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[3]);
  if (!f || !a[0] || a[1] == 0 || a[2] == 0) return 0;
  return static_cast<uint32_t>(std::fread(p32(a[0]), a[1], a[2], f));
}
uint32_t crt_fwrite(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[3]);
  if (!f || !a[0] || a[1] == 0 || a[2] == 0) return 0;
  return static_cast<uint32_t>(std::fwrite(p32(a[0]), a[1], a[2], f));
}
uint32_t crt_fputc(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[1]);
  return f ? static_cast<uint32_t>(std::fputc(static_cast<int>(a[0]), f)) : 0xFFFFFFFFu;
}
uint32_t crt_fputs(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[1]);
  return (f && a[0]) ? static_cast<uint32_t>(std::fputs(static_cast<const char*>(p32(a[0])), f)) : 0xFFFFFFFFu;
}
uint32_t crt_fgets(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[2]);
  if (!f || !a[0] || static_cast<int32_t>(a[1]) <= 0) return 0;
  return std::fgets(static_cast<char*>(p32(a[0])), static_cast<int>(a[1]), f) ? a[0] : 0u;
}
uint32_t crt_getc(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::fgetc(f)) : 0xFFFFFFFFu;
}
uint32_t crt_ungetc(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[1]);
  return f ? static_cast<uint32_t>(std::ungetc(static_cast<int>(a[0]), f)) : 0xFFFFFFFFu;
}
uint32_t crt_putwc(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[1]);
  if (!f) return 0xFFFFu;
  wint_t r = std::fputwc(static_cast<wchar_t>(a[0] & 0xFFFFu), f);
  return (r == WEOF) ? 0xFFFFu : (a[0] & 0xFFFFu);
}
uint32_t crt_getwc(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  if (!f) return 0xFFFFu;
  wint_t r = std::fgetwc(f);
  return (r == WEOF) ? 0xFFFFu : static_cast<uint32_t>(r & 0xFFFFu);
}
uint32_t crt_ungetwc(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[1]);
  if (!f) return 0xFFFFu;
  wint_t r = std::ungetwc(static_cast<wchar_t>(a[0] & 0xFFFFu), f);
  return (r == WEOF) ? 0xFFFFu : (a[0] & 0xFFFFu);
}
uint32_t crt_feof(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::feof(f)) : 1u;
}
uint32_t crt_ferror(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::ferror(f)) : 0u;
}
uint32_t crt_fseek(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::fseek(f, static_cast<int32_t>(a[1]), static_cast<int>(a[2]))) : 0xFFFFFFFFu;
}
uint32_t crt_ftell(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::ftell(f)) : 0xFFFFFFFFu;
}
uint32_t crt_fgetpos(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  if (!f || !a[1]) return 0xFFFFFFFFu;
  int64_t pos = static_cast<int64_t>(::ftello(f));
  if (pos < 0) return 0xFFFFFFFFu;
  std::memcpy(p32(a[1]), &pos, 8);
  return 0;
}
uint32_t crt_fsetpos(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  if (!f || !a[1]) return 0xFFFFFFFFu;
  int64_t pos = 0;
  std::memcpy(&pos, p32(a[1]), 8);
  return ::fseeko(f, static_cast<off_t>(pos), SEEK_SET) == 0 ? 0u : 0xFFFFFFFFu;
}
uint32_t crt_setbuf(const uint32_t* a, cpu::Guest32Regs*) {
  if (FILE* f = lookup_crt_file(a[0]); f && !a[1]) std::setbuf(f, nullptr);
  return 0;
}
uint32_t crt_setvbuf(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  if (!f) return 0xFFFFFFFFu;
  if (a[2] == 4 /*_IONBF*/) std::setvbuf(f, nullptr, _IONBF, 0);
  return 0;
}

uint32_t crt_getcwd(const uint32_t* a, cpu::Guest32Regs*) {
  const char kCwd[] = "C:\\Game";
  uint32_t len = static_cast<uint32_t>(sizeof(kCwd));
  char* dst = a[0] ? static_cast<char*>(p32(a[0])) : static_cast<char*>(low32_malloc(std::max<uint32_t>(a[1], len)));
  if (!dst) return 0;
  if (a[0] && a[1] < len) return 0;
  std::memcpy(dst, kCwd, len);
  return to32(dst);
}

uint32_t crt_qsort(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t base = a[0], num = a[1], width = a[2], cmp_fn = a[3];
  if (!base || num <= 1 || width == 0 || !cmp_fn) return 0;
  auto* raw = static_cast<uint8_t*>(p32(base));
  std::vector<uint32_t> idx(num);
  for (uint32_t i = 0; i < num; ++i) idx[i] = i;
  std::stable_sort(idx.begin(), idx.end(), [&](uint32_t i, uint32_t j) {
    uint32_t ca[2] = {base + i * width, base + j * width};
    int32_t r = static_cast<int32_t>(cpu::backend().call_guest32(cmp_fn, ca, 2));
    return r < 0;
  });
  std::vector<uint8_t> tmp(static_cast<size_t>(num) * width);
  for (uint32_t i = 0; i < num; ++i) {
    std::memcpy(tmp.data() + static_cast<size_t>(i) * width, raw + static_cast<size_t>(idx[i]) * width, width);
  }
  std::memcpy(raw, tmp.data(), tmp.size());
  return 0;
}

// --- Shared 32-bit printf / va_list formatter ---
std::string format_va32(const char* fmt, const uint32_t* va) {
  if (!fmt) return {};
  size_t vi = 0;
  std::string out;
  for (size_t i = 0; fmt[i]; ) {
    if (fmt[i] != '%') { out.push_back(fmt[i++]); continue; }
    if (fmt[i + 1] == '%') { out.push_back('%'); i += 2; continue; }
    size_t start = i++;
    while (fmt[i] && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#' || fmt[i] == '0')) ++i;
    if (fmt[i] == '*') { ++i; ++vi; }
    else while (fmt[i] && std::isdigit(static_cast<unsigned char>(fmt[i]))) ++i;
    if (fmt[i] == '.') {
      ++i;
      if (fmt[i] == '*') { ++i; ++vi; }
      else while (fmt[i] && std::isdigit(static_cast<unsigned char>(fmt[i]))) ++i;
    }
    bool is_ll = false;
    if (fmt[i] == 'h') { ++i; if (fmt[i] == 'h') ++i; }
    else if (fmt[i] == 'l') { ++i; if (fmt[i] == 'l') { is_ll = true; ++i; } }
    else if (fmt[i] == 'z' || fmt[i] == 't') { ++i; }
    else if (fmt[i] == 'I' && fmt[i + 1] == '6' && fmt[i + 2] == '4') { is_ll = true; i += 3; }
    else if (fmt[i] == 'I') { ++i; }
    if (!fmt[i]) break;
    char sp = fmt[i++];
    std::string spec(fmt + start, i - start);
    char buf[256]{};
    if (sp == 's') {
      const char* s = (va && va[vi]) ? static_cast<const char*>(p32(va[vi])) : "(null)";
      ++vi;
      std::snprintf(buf, sizeof(buf), "%s", s);
    } else if (sp == 'S') {
      std::string u = (va && va[vi]) ? utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(va[vi]))) : "(null)";
      ++vi;
      std::snprintf(buf, sizeof(buf), "%s", u.c_str());
    } else if (sp == 'f' || sp == 'F' || sp == 'e' || sp == 'E' || sp == 'g' || sp == 'G') {
      uint64_t bits = va ? (static_cast<uint64_t>(va[vi]) | (static_cast<uint64_t>(va[vi + 1]) << 32)) : 0;
      vi += 2;
      double d = std::bit_cast<double>(bits);
      std::snprintf(buf, sizeof(buf), spec.c_str(), d);
    } else if (is_ll) {
      uint64_t v = va ? (static_cast<uint64_t>(va[vi]) | (static_cast<uint64_t>(va[vi + 1]) << 32)) : 0;
      vi += 2;
      std::snprintf(buf, sizeof(buf), (sp == 'd' || sp == 'i') ? "%lld" : (sp == 'x' ? "%llx" : (sp == 'X' ? "%llX" : "%llu")),
                    static_cast<unsigned long long>(v));
    } else {
      uint32_t v = va ? va[vi++] : 0;
      std::snprintf(buf, sizeof(buf), spec.c_str(), v);
    }
    out.append(buf);
  }
  return out;
}

uint32_t crt_sprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::string out = format_va32(static_cast<const char*>(p32(a[1])), &a[2]);
  auto* dst = static_cast<char*>(p32(a[0]));
  std::memcpy(dst, out.data(), out.size() + 1);
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_snprintf(const uint32_t* a, cpu::Guest32Regs*) {
  std::string out = a[2] ? format_va32(static_cast<const char*>(p32(a[2])), &a[3]) : std::string{};
  if (a[0] && a[1] > 0) {
    size_t n = std::min<size_t>(out.size(), a[1] - 1);
    auto* dst = static_cast<char*>(p32(a[0]));
    std::memcpy(dst, out.data(), n);
    dst[n] = '\0';
  }
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_vsprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::string out = format_va32(static_cast<const char*>(p32(a[1])), a[2] ? static_cast<const uint32_t*>(p32(a[2])) : nullptr);
  auto* dst = static_cast<char*>(p32(a[0]));
  std::memcpy(dst, out.data(), out.size() + 1);
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_vsnprintf(const uint32_t* a, cpu::Guest32Regs*) {
  std::string out = a[2] ? format_va32(static_cast<const char*>(p32(a[2])), a[3] ? static_cast<const uint32_t*>(p32(a[3])) : nullptr) : std::string{};
  if (a[0] && a[1] > 0) {
    size_t n = std::min<size_t>(out.size(), a[1] - 1);
    auto* dst = static_cast<char*>(p32(a[0]));
    std::memcpy(dst, out.data(), n);
    dst[n] = '\0';
  }
  return static_cast<uint32_t>(out.size());
}
uint32_t crt__vsnprintf(const uint32_t* a, cpu::Guest32Regs*) {
  std::string out = a[2] ? format_va32(static_cast<const char*>(p32(a[2])), a[3] ? static_cast<const uint32_t*>(p32(a[3])) : nullptr) : std::string{};
  if (!a[0] || a[1] == 0) return static_cast<uint32_t>(out.size());
  auto* dst = static_cast<char*>(p32(a[0]));
  if (out.size() < a[1]) {
    std::memcpy(dst, out.data(), out.size() + 1);
    return static_cast<uint32_t>(out.size());
  }
  std::memcpy(dst, out.data(), a[1]);
  return (out.size() == a[1]) ? static_cast<uint32_t>(a[1]) : 0xFFFFFFFFu;
}
uint32_t crt__vsnprintf_s(const uint32_t* a, cpu::Guest32Regs*) {
  // int _vsnprintf_s(char* buf, size_t sz, size_t count, const char* fmt, va_list ap)
  if (!a[0] || a[1] == 0 || !a[3]) return 0xFFFFFFFFu;
  std::string out = format_va32(static_cast<const char*>(p32(a[3])), a[4] ? static_cast<const uint32_t*>(p32(a[4])) : nullptr);
  size_t lim = (a[2] == 0xFFFFFFFFu /*_TRUNCATE*/) ? (a[1] - 1) : std::min<size_t>(a[1] - 1, a[2]);
  size_t n = std::min<size_t>(out.size(), lim);
  auto* dst = static_cast<char*>(p32(a[0]));
  std::memcpy(dst, out.data(), n);
  dst[n] = '\0';
  return static_cast<uint32_t>(n);
}
uint32_t crt__vscprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0xFFFFFFFFu;
  std::string out = format_va32(static_cast<const char*>(p32(a[0])), a[1] ? static_cast<const uint32_t*>(p32(a[1])) : nullptr);
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_printf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::string out = format_va32(static_cast<const char*>(p32(a[0])), &a[1]);
  URN_INFO("msvcrt", "%s", out.c_str());
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_fprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  std::string out = format_va32(static_cast<const char*>(p32(a[1])), &a[2]);
  if (FILE* f = lookup_crt_file(a[0]); f && f != stdout && f != stderr) {
    std::fwrite(out.data(), 1, out.size(), f);
  } else {
    URN_INFO("msvcrt", "%s", out.c_str());
  }
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_vfprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  std::string out = format_va32(static_cast<const char*>(p32(a[1])), a[2] ? static_cast<const uint32_t*>(p32(a[2])) : nullptr);
  if (FILE* f = lookup_crt_file(a[0]); f && f != stdout && f != stderr) {
    std::fwrite(out.data(), 1, out.size(), f);
  } else {
    URN_INFO("msvcrt", "%s", out.c_str());
  }
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_fwprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1]) return 0;
  std::string fmt = utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(a[1])));
  std::string out = format_va32(fmt.c_str(), &a[2]);
  URN_INFO("msvcrt", "%s", out.c_str());
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_stdio_common_vsprintf(const uint32_t* a, cpu::Guest32Regs*) {
  // int __stdio_common_vsprintf(uint64_t opts [a0,a1], char* buf [a2], size_t sz [a3], const char* fmt [a4], locale [a5], va_list [a6])
  std::string out = a[4] ? format_va32(static_cast<const char*>(p32(a[4])), a[6] ? static_cast<const uint32_t*>(p32(a[6])) : nullptr) : std::string{};
  if (a[2] && a[3] > 0) {
    size_t n = std::min<size_t>(out.size(), a[3] - 1);
    auto* dst = static_cast<char*>(p32(a[2]));
    std::memcpy(dst, out.data(), n);
    dst[n] = '\0';
  }
  return static_cast<uint32_t>(out.size());
}
uint32_t crt_stdio_common_vfprintf(const uint32_t* a, cpu::Guest32Regs*) {
  // (opts[a0,a1], FILE*[a2], fmt[a3], loc[a4], ap[a5])
  uint32_t va[3] = {a[2], a[3], a[5]};
  return crt_vfprintf(va, nullptr);
}
uint32_t crt_stdio_common_vfwprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  std::string fmt = utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(a[3])));
  std::string out = format_va32(fmt.c_str(), a[5] ? static_cast<const uint32_t*>(p32(a[5])) : nullptr);
  URN_INFO("msvcrt", "%s", out.c_str());
  return static_cast<uint32_t>(out.size());
}

// --- 32-bit Lifecycle / Threads / Argv / Env / Locale / Time ---
uint32_t crt_dllonexit(const uint32_t* a, cpu::Guest32Regs*) { return a[0] ? a[0] : 1u; }
uint32_t crt_atexit32(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t crt_register_onexit32(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t crt_execute_onexit32(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t crt_initterm(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || a[0] >= a[1]) return 0;
  for (uint32_t cur = a[0]; cur < a[1]; cur += 4u) {
    uint32_t fn = *static_cast<const uint32_t*>(p32(cur));
    if (fn) cpu::backend().call_guest32(fn, nullptr, 0);
  }
  return 0;
}
uint32_t crt_initterm_e(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || a[0] >= a[1]) return 0;
  for (uint32_t cur = a[0]; cur < a[1]; cur += 4u) {
    uint32_t fn = *static_cast<const uint32_t*>(p32(cur));
    if (fn) {
      uint32_t rc = cpu::backend().call_guest32(fn, nullptr, 0);
      if (rc != 0) return rc;
    }
  }
  return 0;
}

uint32_t crt_beginthreadex(const uint32_t* a, cpu::Guest32Regs*) {
  // uintptr_t _beginthreadex(void* sec, unsigned stack_sz, fn, void* arg, unsigned initflag, unsigned* thrdaddr)
  kernel::GuestThreadSpec spec{};
  spec.is_32bit = true;
  spec.start_va = a[2];
  spec.param    = a[3];
  spec.create_suspended = (a[4] & 0x04u) != 0;
  uint32_t tid = 0;
  void* h = kernel::create_guest_thread(spec, &tid);
  if (!h) return 0;
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = tid;
  return wrap_h32(h);
}

uint32_t get_argv_env_block32(int kind /*0=argc, 1=argv, 2=wargv, 3=env, 4=wenv, 5=acmdln*/) {
  static uint32_t s_blk[6]{};
  if (!s_blk[0]) {
    auto* mem = static_cast<uint8_t*>(low32_calloc(1, 512));
    // [0..3]: argc = 1
    *reinterpret_cast<int32_t*>(mem + 0) = 1;
    // [64..95]: "C:\\Game\\Game.exe"
    std::memcpy(mem + 64, "C:\\Game\\Game.exe", 17);
    // [16..23]: char* argv_arr[2] = {mem+64, 0}
    *reinterpret_cast<uint32_t*>(mem + 16) = to32(mem + 64);
    // [8..11]: char** argv_var = mem+16
    *reinterpret_cast<uint32_t*>(mem + 8) = to32(mem + 16);
    // [128..191]: u"C:\\Game\\Game.exe"
    const char16_t wexe[] = u"C:\\Game\\Game.exe";
    std::memcpy(mem + 128, wexe, sizeof(wexe));
    // [32..39]: wchar_t* wargv_arr[2] = {mem+128, 0}
    *reinterpret_cast<uint32_t*>(mem + 32) = to32(mem + 128);
    // [24..27]: wchar_t** wargv_var = mem+32
    *reinterpret_cast<uint32_t*>(mem + 24) = to32(mem + 32);
    // [40..47]: empty env_arr[1] = {0}, [48]: env_var = mem+40
    *reinterpret_cast<uint32_t*>(mem + 48) = to32(mem + 40);
    // [52..55]: wenv_var = mem+40
    *reinterpret_cast<uint32_t*>(mem + 52) = to32(mem + 40);
    // [56..59]: _acmdln = mem+64
    *reinterpret_cast<uint32_t*>(mem + 56) = to32(mem + 64);
    s_blk[0] = to32(mem + 0);
    s_blk[1] = to32(mem + 8);
    s_blk[2] = to32(mem + 24);
    s_blk[3] = to32(mem + 48);
    s_blk[4] = to32(mem + 52);
    s_blk[5] = to32(mem + 56);
  }
  return s_blk[kind];
}
uint32_t crt_p_argc32(const uint32_t*, cpu::Guest32Regs*)     { return get_argv_env_block32(0); }
uint32_t crt_p_argv32(const uint32_t*, cpu::Guest32Regs*)     { return get_argv_env_block32(1); }
uint32_t crt_p_wargv32(const uint32_t*, cpu::Guest32Regs*)    { return get_argv_env_block32(2); }
uint32_t crt_p_environ32(const uint32_t*, cpu::Guest32Regs*)  { return get_argv_env_block32(3); }
uint32_t crt_p_wenviron32(const uint32_t*, cpu::Guest32Regs*) { return get_argv_env_block32(4); }
uint32_t crt_getmainargs32(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) *static_cast<int32_t*>(p32(a[0])) = 1;
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = *static_cast<const uint32_t*>(p32(get_argv_env_block32(1)));
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = *static_cast<const uint32_t*>(p32(get_argv_env_block32(3)));
  return 0;
}

uint32_t crt_localeconv32(const uint32_t*, cpu::Guest32Regs*) {
  static uint32_t s_lc = 0;
  if (!s_lc) {
    auto* raw = static_cast<uint8_t*>(low32_calloc(1, 128));
    raw[96] = '.'; // "."
    raw[100] = '\0'; // ""
    uint32_t dot = to32(raw + 96), emp = to32(raw + 100);
    auto* ptrs = reinterpret_cast<uint32_t*>(raw);
    ptrs[0] = dot;
    for (int i = 1; i < 10; ++i) ptrs[i] = emp;
    std::memset(raw + 40, 0x7F, 14);
    s_lc = to32(raw);
  }
  return s_lc;
}
uint32_t crt_lc_codepage32(const uint32_t*, cpu::Guest32Regs*) { return 932u; }
uint32_t crt_mb_cur_max32(const uint32_t*, cpu::Guest32Regs*)  { return 2u; }

uint32_t crt_gmtime64_32(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  static uint32_t s_tm = 0;
  if (!s_tm) s_tm = to32(low32_calloc(1, 64));
  int64_t t64 = 0;
  std::memcpy(&t64, p32(a[0]), 8);
  std::time_t tt = static_cast<std::time_t>(t64);
  struct tm g{};
  gmtime_r(&tt, &g);
  auto* out = static_cast<int32_t*>(p32(s_tm));
  out[0] = g.tm_sec; out[1] = g.tm_min; out[2] = g.tm_hour;
  out[3] = g.tm_mday; out[4] = g.tm_mon; out[5] = g.tm_year;
  out[6] = g.tm_wday; out[7] = g.tm_yday; out[8] = g.tm_isdst;
  return s_tm;
}
uint32_t crt_strftime32(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0 || !a[2] || !a[3]) return 0;
  const auto* in = static_cast<const int32_t*>(p32(a[3]));
  struct tm g{};
  g.tm_sec = in[0]; g.tm_min = in[1]; g.tm_hour = in[2];
  g.tm_mday = in[3]; g.tm_mon = in[4]; g.tm_year = in[5];
  g.tm_wday = in[6]; g.tm_yday = in[7]; g.tm_isdst = in[8];
  return static_cast<uint32_t>(std::strftime(static_cast<char*>(p32(a[0])), a[1],
                                             static_cast<const char*>(p32(a[2])), &g));
}
uint32_t crt_wcsftime32(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[1] == 0 || !a[2] || !a[3]) return 0;
  const auto* in = static_cast<const int32_t*>(p32(a[3]));
  struct tm g{};
  g.tm_sec = in[0]; g.tm_min = in[1]; g.tm_hour = in[2];
  g.tm_mday = in[3]; g.tm_mon = in[4]; g.tm_year = in[5];
  g.tm_wday = in[6]; g.tm_yday = in[7]; g.tm_isdst = in[8];
  std::string fmt = utf::wstr_to_utf8(static_cast<LPCWSTR>(p32(a[2])));
  std::vector<char> tmp(a[1] * 4 + 64);
  size_t r = std::strftime(tmp.data(), tmp.size(), fmt.c_str(), &g);
  if (r == 0) return 0;
  std::u16string w = utf::utf8_to_utf16(std::string_view(tmp.data(), r));
  if (w.size() >= a[1]) return 0;
  auto* dst = static_cast<char16_t*>(p32(a[0]));
  std::memcpy(dst, w.data(), (w.size() + 1) * 2);
  return static_cast<uint32_t>(w.size());
}
uint32_t crt_signal32(const uint32_t*, cpu::Guest32Regs*) { return 0; }

uint32_t crt_ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t get_crt_zero_var32(int slot) {
  static uint32_t s_base = 0;
  if (!s_base) s_base = to32(low32_calloc(16, 4));
  return s_base + static_cast<uint32_t>(slot) * 4u;
}

// --- Thread-local <2 GB double return slot for x87 ST(0) math helpers ---
double unpack_d64(const uint32_t* a) {
  uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
  return std::bit_cast<double>(bits);
}
uint32_t store_tls_double32(double v) {
  thread_local uint32_t t_slot = 0;
  if (!t_slot) t_slot = to32(low32_calloc(1, sizeof(double)));
  std::memcpy(p32(t_slot), &v, sizeof(double));
  return t_slot;
}

#define DEF_CRT_MATH1(name, expr) \
  uint32_t crt_h_##name(const uint32_t* a, cpu::Guest32Regs*) { \
    double x = unpack_d64(a); \
    return store_tls_double32(expr); \
  }
#define DEF_CRT_MATH2(name, expr) \
  uint32_t crt_h_##name(const uint32_t* a, cpu::Guest32Regs*) { \
    double x = unpack_d64(a), y = unpack_d64(a + 2); \
    return store_tls_double32(expr); \
  }
#define DEF_CRT_MATH1F(name, expr) \
  uint32_t crt_h_##name(const uint32_t* a, cpu::Guest32Regs*) { \
    float x = std::bit_cast<float>(a[0]); \
    return store_tls_double32(static_cast<double>(expr)); \
  }
#define DEF_CRT_MATH2F(name, expr) \
  uint32_t crt_h_##name(const uint32_t* a, cpu::Guest32Regs*) { \
    float x = std::bit_cast<float>(a[0]), y = std::bit_cast<float>(a[1]); \
    return store_tls_double32(static_cast<double>(expr)); \
  }

DEF_CRT_MATH1(sin,   std::sin(x))
DEF_CRT_MATH1(cos,   std::cos(x))
DEF_CRT_MATH1(tan,   std::tan(x))
DEF_CRT_MATH1(asin,  std::asin(x))
DEF_CRT_MATH1(acos,  std::acos(x))
DEF_CRT_MATH1(atan,  std::atan(x))
DEF_CRT_MATH1(sinh,  std::sinh(x))
DEF_CRT_MATH1(cosh,  std::cosh(x))
DEF_CRT_MATH1(tanh,  std::tanh(x))
DEF_CRT_MATH1(exp,   std::exp(x))
DEF_CRT_MATH1(log,   std::log(x))
DEF_CRT_MATH1(log10, std::log10(x))
DEF_CRT_MATH1(sqrt,  std::sqrt(x))
DEF_CRT_MATH1(fabs,  std::fabs(x))

DEF_CRT_MATH2(pow,      std::pow(x, y))
DEF_CRT_MATH2(fmod,     std::fmod(x, y))
DEF_CRT_MATH2(atan2,    std::atan2(x, y))
DEF_CRT_MATH2(hypot,    std::hypot(x, y))
DEF_CRT_MATH2(copysign, std::copysign(x, y))

DEF_CRT_MATH1F(acosf, std::acos(x))
DEF_CRT_MATH1F(asinf, std::asin(x))
DEF_CRT_MATH1F(atanf, std::atan(x))
DEF_CRT_MATH1F(sinf,  std::sin(x))
DEF_CRT_MATH1F(sqrtf, std::sqrt(x))
DEF_CRT_MATH2F(atan2f, std::atan2(x, y))
DEF_CRT_MATH2F(fmodf,  std::fmod(x, y))

uint32_t crt_h_atof(const uint32_t* a, cpu::Guest32Regs*) {
  double v = a[0] ? std::atof(static_cast<const char*>(p32(a[0]))) : 0.0;
  return store_tls_double32(v);
}
uint32_t crt_h_frexp(const uint32_t* a, cpu::Guest32Regs*) {
  int exp = 0;
  double m = std::frexp(unpack_d64(a), &exp);
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = exp;
  return store_tls_double32(m);
}
uint32_t crt_h_ldexp(const uint32_t* a, cpu::Guest32Regs*) {
  return store_tls_double32(std::ldexp(unpack_d64(a), static_cast<int>(a[2])));
}
uint32_t crt_h_modf(const uint32_t* a, cpu::Guest32Regs*) {
  double ip = 0.0;
  double fr = std::modf(unpack_d64(a), &ip);
  if (a[2]) std::memcpy(p32(a[2]), &ip, 8);
  return store_tls_double32(fr);
}

uint32_t crt_setjmp3(const uint32_t* a, cpu::Guest32Regs* r) {
  if (a[0] && r) {
    auto* jb = static_cast<uint32_t*>(p32(a[0]));
    jb[0] = r->ebp; jb[1] = r->ebx; jb[2] = r->edi; jb[3] = r->esi;
    jb[4] = r->esp; jb[5] = r->eip;
  }
  return 0;
}
uint32_t crt_longjmp(const uint32_t* a, cpu::Guest32Regs* r) {
  if (a[0] && r) {
    const auto* jb = static_cast<const uint32_t*>(p32(a[0]));
    r->ebp = jb[0]; r->ebx = jb[1]; r->edi = jb[2]; r->esi = jb[3];
    r->esp = jb[4]; r->eip = jb[5];
  }
  return a[1] ? a[1] : 1u;
}

} // namespace

void register_wow32_msvcrt() {
  const char* M = "msvcrt.dll";
  reg32_data(M, "_iob",         get_msvcrt_iob32());
  reg32_data(M, "_adjust_fdiv", get_crt_zero_var32(0));
  reg32_data(M, "__initenv",    get_argv_env_block32(3));
  reg32_data(M, "_acmdln",      get_argv_env_block32(5));
  reg32_data(M, "_timezone",    get_crt_zero_var32(1));
  reg32_data(M, "__timezone",   get_crt_zero_var32(1));
  reg32_data(M, "_tzname",      get_crt_zero_var32(2));
  reg32_data(M, "__tzname",     get_crt_zero_var32(2));
  reg32_data(M, "_daylight",    get_crt_zero_var32(4));
  reg32_data(M, "__daylight",   get_crt_zero_var32(4));
  reg32_data(M, "_fmode",       get_crt_zero_var32(5));
  reg32_data(M, "_commode",     get_crt_zero_var32(6));

  reg32_custom(M, "__iob_func",       0, crt_iob_func);
  reg32_custom(M, "__acrt_iob_func",  0, crt_acrt_iob_func32);
  reg32_custom(M, "_errno",           0, crt_errno);

  // Heap + 32-bit mangled operator new/delete
  reg32_custom(M, "malloc",           0, crt_malloc);
  reg32_custom(M, "??2@YAPAXI@Z",     0, crt_malloc);
  reg32_custom(M, "??_U@YAPAXI@Z",    0, crt_malloc);
  reg32_custom(M, "calloc",           0, crt_calloc);
  reg32_custom(M, "realloc",          0, crt_realloc);
  reg32_custom(M, "free",             0, crt_free);
  reg32_custom(M, "??3@YAXPAX@Z",     0, crt_free);
  reg32_custom(M, "??_V@YAXPAX@Z",    0, crt_free);
  reg32_custom(M, "_aligned_malloc",  0, crt_aligned_malloc);
  reg32_custom(M, "_aligned_free",    0, crt_aligned_free);

  // Memory & strings
  reg32_custom(M, "memcpy",           0, crt_memcpy);
  reg32_custom(M, "memmove",          0, crt_memmove);
  reg32_custom(M, "memset",           0, crt_memset);
  reg32_custom(M, "memcmp",           0, crt_memcmp);
  reg32_custom(M, "memchr",           0, crt_memchr);
  reg32_custom(M, "strlen",           0, crt_strlen);
  reg32_custom(M, "strncmp",          0, crt_strncmp);
  reg32_custom(M, "strncpy",          0, crt_strncpy);
  reg32_custom(M, "strncat",          0, crt_strncat);
  reg32_custom(M, "_strdup",          0, crt_strdup);
  reg32_custom(M, "_strnicmp",        0, crt_strnicmp);
  reg32_custom(M, "strxfrm",          0, crt_strxfrm);
  reg32_custom(M, "strcpy_s",         0, crt_strcpy_s);
  reg32_custom(M, "strcat_s",         0, crt_strcat_s);
  reg32_custom(M, "_itoa_s",          0, crt_itoa_s);

  // Wide strings
  reg32_custom(M, "wcslen",           0, crt_wcslen);
  reg32_custom(M, "wcscpy_s",         0, crt_wcscpy_s);
  reg32_custom(M, "wcsxfrm",          0, crt_wcsxfrm);
  reg32_custom(M, "mbstowcs",         0, crt_mbstowcs);
  reg32_custom(M, "wcstombs",         0, crt_wcstombs);
  reg32_custom(M, "mbrtowc",          0, crt_mbrtowc);

  // Stdio
  reg32_custom(M, "fopen",            0, crt_fopen);
  reg32_custom(M, "fopen_s",          0, crt_fopen_s);
  reg32_custom(M, "_wfopen",          0, crt_wfopen);
  reg32_custom(M, "_wfopen_s",        0, crt_wfopen_s);
  reg32_custom(M, "_wfsopen",         0, crt_wfopen);
  reg32_custom(M, "freopen_s",        0, crt_freopen_s);
  reg32_custom(M, "_fdopen",          0, crt_fdopen);
  reg32_custom(M, "_fileno",          0, crt_fileno);
  reg32_custom(M, "tmpfile",          0, crt_tmpfile);
  reg32_custom(M, "fclose",           0, crt_fclose);
  reg32_custom(M, "fflush",           0, crt_fflush);
  reg32_custom(M, "fread",            0, crt_fread);
  reg32_custom(M, "fwrite",           0, crt_fwrite);
  reg32_custom(M, "fputc",            0, crt_fputc);
  reg32_custom(M, "putc",             0, crt_fputc);
  reg32_custom(M, "fputs",            0, crt_fputs);
  reg32_custom(M, "fgets",            0, crt_fgets);
  reg32_custom(M, "getc",             0, crt_getc);
  reg32_custom(M, "ungetc",           0, crt_ungetc);
  reg32_custom(M, "fputwc",           0, crt_putwc);
  reg32_custom(M, "putwc",            0, crt_putwc);
  reg32_custom(M, "getwc",            0, crt_getwc);
  reg32_custom(M, "ungetwc",          0, crt_ungetwc);
  reg32_custom(M, "feof",             0, crt_feof);
  reg32_custom(M, "ferror",           0, crt_ferror);
  reg32_custom(M, "fseek",            0, crt_fseek);
  reg32_custom(M, "ftell",            0, crt_ftell);
  reg32_custom(M, "fgetpos",          0, crt_fgetpos);
  reg32_custom(M, "fsetpos",          0, crt_fsetpos);
  reg32_custom(M, "setbuf",           0, crt_setbuf);
  reg32_custom(M, "setvbuf",          0, crt_setvbuf);
  reg32_custom(M, "_getcwd",          0, crt_getcwd);
  reg32_custom(M, "qsort",            0, crt_qsort);

  // Printf family
  reg32_custom(M, "printf",                  0, crt_printf);
  reg32_custom(M, "fprintf",                 0, crt_fprintf);
  reg32_custom(M, "sprintf",                 0, crt_sprintf);
  reg32_custom(M, "snprintf",                0, crt_snprintf);
  reg32_custom(M, "fwprintf",                0, crt_fwprintf);
  reg32_custom(M, "vfprintf",                0, crt_vfprintf);
  reg32_custom(M, "vsprintf",                0, crt_vsprintf);
  reg32_custom(M, "vsnprintf",               0, crt_vsnprintf);
  reg32_custom(M, "_vsnprintf",              0, crt__vsnprintf);
  reg32_custom(M, "_vsnprintf_s",            0, crt__vsnprintf_s);
  reg32_custom(M, "_vscprintf",              0, crt__vscprintf);
  reg32_custom(M, "__stdio_common_vsprintf", 0, crt_stdio_common_vsprintf);
  reg32_custom(M, "__stdio_common_vfprintf", 0, crt_stdio_common_vfprintf);
  reg32_custom(M, "__stdio_common_vfwprintf",0, crt_stdio_common_vfwprintf);

  // Lifecycle / threads / argv / env / locale / time / SEH
  reg32_custom(M, "_setjmp3",                  0, crt_setjmp3);
  reg32_custom(M, "longjmp",                   0, crt_longjmp);
  reg32_custom(M, "_except_handler3",          0, crt_ret1);
  reg32_custom(M, "__CxxFrameHandler",         0, crt_ret1);
  reg32_custom(M, "__dllonexit",               0, crt_dllonexit);
  reg32_custom(M, "_onexit",                   0, crt_dllonexit);
  reg32_custom(M, "atexit",                    0, crt_atexit32);
  reg32_custom(M, "_crt_atexit",               0, crt_atexit32);
  reg32_custom(M, "_crt_at_quick_exit",        0, crt_atexit32);
  reg32_custom(M, "_register_onexit_function", 0, crt_register_onexit32);
  reg32_custom(M, "_execute_onexit_table",     0, crt_execute_onexit32);
  reg32_custom(M, "_initterm",                 0, crt_initterm);
  reg32_custom(M, "_initterm_e",               0, crt_initterm_e);
  reg32_custom(M, "_beginthreadex",            0, crt_beginthreadex);
  reg32_custom(M, "__p___argc",                0, crt_p_argc32);
  reg32_custom(M, "__p___argv",                0, crt_p_argv32);
  reg32_custom(M, "__p___wargv",               0, crt_p_wargv32);
  reg32_custom(M, "__p__environ",              0, crt_p_environ32);
  reg32_custom(M, "__p__wenviron",             0, crt_p_wenviron32);
  reg32_custom(M, "__getmainargs",             0, crt_getmainargs32);
  reg32_custom(M, "localeconv",                0, crt_localeconv32);
  reg32_custom(M, "___lc_codepage_func",       0, crt_lc_codepage32);
  reg32_custom(M, "___mb_cur_max_func",        0, crt_mb_cur_max32);
  reg32_custom(M, "_gmtime64",                 0, crt_gmtime64_32);
  reg32_custom(M, "strftime",                  0, crt_strftime32);
  reg32_custom(M, "wcsftime",                  0, crt_wcsftime32);
  reg32_custom(M, "signal",                    0, crt_signal32);

  // Pure-guest x86-32 / x87 ST(0) math & EH stubs (portable on x86_64 + FEX ARM64!)
  reg32_data(M, "_EH_prolog", cpu::emit_x86_32_eh_prolog());
  reg32_data(M, "_ftol",      cpu::emit_x86_32_ftol());
  uint32_t floor_va = cpu::emit_x86_32_fpu_round(false);
  uint32_t ceil_va  = cpu::emit_x86_32_fpu_round(true);
  reg32_data(M, "floor",  floor_va);
  reg32_data(M, "_floor", floor_va);
  reg32_data(M, "ceil",   ceil_va);
  reg32_data(M, "_ceil",  ceil_va);

  auto reg_math_d = [&](const char* pub, const char* helper_nm, Custom32Fn fn, uint32_t ndwords, int ci_arity = 0, const char* ci_nm = nullptr) {
    reg32_custom(M, helper_nm, 0, fn);
    uint32_t h_va = to32(resolve_wow32_import(M, helper_nm, 0, false, true));
    reg32_data(M, pub, cpu::emit_x86_32_cdecl_ret_double(h_va, ndwords));
    if (ci_nm) {
      reg32_data(M, ci_nm, (ci_arity == 2) ? cpu::emit_x86_32_ci_binary(h_va) : cpu::emit_x86_32_ci_unary(h_va));
    }
  };

  reg_math_d("sin",       "__crt_sin_h",      crt_h_sin,      2, 1, "_CIsin");
  reg_math_d("cos",       "__crt_cos_h",      crt_h_cos,      2, 1, "_CIcos");
  reg_math_d("tan",       "__crt_tan_h",      crt_h_tan,      2, 1, "_CItan");
  reg_math_d("asin",      "__crt_asin_h",     crt_h_asin,     2, 1, "_CIasin");
  reg_math_d("acos",      "__crt_acos_h",     crt_h_acos,     2, 1, "_CIacos");
  reg_math_d("atan",      "__crt_atan_h",     crt_h_atan,     2, 1, "_CIatan");
  reg_math_d("sinh",      "__crt_sinh_h",     crt_h_sinh,     2, 1, "_CIsinh");
  reg_math_d("cosh",      "__crt_cosh_h",     crt_h_cosh,     2, 1, "_CIcosh");
  reg_math_d("tanh",      "__crt_tanh_h",     crt_h_tanh,     2, 1, "_CItanh");
  reg_math_d("exp",       "__crt_exp_h",      crt_h_exp,      2, 1, "_CIexp");
  reg_math_d("log",       "__crt_log_h",      crt_h_log,      2, 1, "_CIlog");
  reg_math_d("log10",     "__crt_log10_h",    crt_h_log10,    2, 1, "_CIlog10");
  reg_math_d("sqrt",      "__crt_sqrt_h",     crt_h_sqrt,     2, 1, "_CIsqrt");
  reg_math_d("fabs",      "__crt_fabs_h",     crt_h_fabs,     2);
  reg_math_d("pow",       "__crt_pow_h",      crt_h_pow,      4, 2, "_CIpow");
  reg_math_d("fmod",      "__crt_fmod_h",     crt_h_fmod,     4, 2, "_CIfmod");
  reg_math_d("atan2",     "__crt_atan2_h",    crt_h_atan2,    4, 2, "_CIatan2");
  reg_math_d("hypot",     "__crt_hypot_h",    crt_h_hypot,    4);
  reg32_data(M, "_hypot", to32(resolve_wow32_import(M, "hypot", 0, false, true)));
  reg_math_d("_copysign", "__crt_copysign_h", crt_h_copysign, 4);
  reg_math_d("atof",      "__crt_atof_h",     crt_h_atof,     1);
  reg_math_d("frexp",     "__crt_frexp_h",    crt_h_frexp,    3);
  reg_math_d("ldexp",     "__crt_ldexp_h",    crt_h_ldexp,    3);
  reg_math_d("modf",      "__crt_modf_h",     crt_h_modf,     3);

  reg_math_d("acosf",     "__crt_acosf_h",    crt_h_acosf,    1);
  reg_math_d("asinf",     "__crt_asinf_h",    crt_h_asinf,    1);
  reg_math_d("atanf",     "__crt_atanf_h",    crt_h_atanf,    1);
  reg_math_d("sinf",      "__crt_sinf_h",     crt_h_sinf,     1);
  reg_math_d("sqrtf",     "__crt_sqrtf_h",    crt_h_sqrtf,    1);
  reg_math_d("atan2f",    "__crt_atan2f_h",   crt_h_atan2f,   2);
  reg_math_d("fmodf",     "__crt_fmodf_h",    crt_h_fmodf,    2);
}

} // namespace urn::win32
