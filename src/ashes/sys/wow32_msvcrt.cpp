#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/x86_fast_stubs.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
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

uint32_t get_msvcrt_errno32() {
  static uint32_t s_err32 = 0;
  if (!s_err32) s_err32 = to32(low32_calloc(1, sizeof(int32_t)));
  return s_err32;
}

std::atomic<uint32_t> g_crt_rand_seed{1u};

// All msvcrt.dll functions use 32-bit `__cdecl` (`nargs = 0` so caller cleans up stack).
uint32_t crt_malloc(const uint32_t* a, cpu::Guest32Regs*)  { return to32(low32_malloc(a[0])); }
uint32_t crt_calloc(const uint32_t* a, cpu::Guest32Regs*)  { return to32(low32_calloc(a[0], a[1])); }
uint32_t crt_realloc(const uint32_t* a, cpu::Guest32Regs*) { return to32(low32_realloc(p32(a[0]), a[1])); }
uint32_t crt_free(const uint32_t* a, cpu::Guest32Regs*)    { low32_free(p32(a[0])); return 0; }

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

uint32_t crt_strlen(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(std::strlen(static_cast<const char*>(p32(a[0])))) : 0;
}
uint32_t crt_strcmp(const uint32_t* a, cpu::Guest32Regs*) {
  const char* s1 = a[0] ? static_cast<const char*>(p32(a[0])) : "";
  const char* s2 = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  return static_cast<uint32_t>(std::strcmp(s1, s2));
}
uint32_t crt_strncmp(const uint32_t* a, cpu::Guest32Regs*) {
  const char* s1 = a[0] ? static_cast<const char*>(p32(a[0])) : "";
  const char* s2 = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  return static_cast<uint32_t>(std::strncmp(s1, s2, a[2]));
}
uint32_t crt_strcpy(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1]) std::strcpy(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])));
  return a[0];
}
uint32_t crt_strncpy(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2]) std::strncpy(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])), a[2]);
  return a[0];
}
uint32_t crt_strcat(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1]) std::strcat(static_cast<char*>(p32(a[0])), static_cast<const char*>(p32(a[1])));
  return a[0];
}
uint32_t crt_strchr(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* p = std::strchr(static_cast<const char*>(p32(a[0])), static_cast<int>(a[1] & 0xFFu));
  return p ? to32(p) : 0u;
}
uint32_t crt_strrchr(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  const char* p = std::strrchr(static_cast<const char*>(p32(a[0])), static_cast<int>(a[1] & 0xFFu));
  return p ? to32(p) : 0u;
}
uint32_t crt_strstr(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  const char* p = std::strstr(static_cast<const char*>(p32(a[0])), static_cast<const char*>(p32(a[1])));
  return p ? to32(p) : 0u;
}

uint32_t crt_srand(const uint32_t* a, cpu::Guest32Regs*) {
  g_crt_rand_seed.store(a[0], std::memory_order_relaxed);
  return 0;
}
uint32_t crt_rand(const uint32_t*, cpu::Guest32Regs*) {
  uint32_t s = g_crt_rand_seed.load(std::memory_order_relaxed) * 214013u + 2531011u;
  g_crt_rand_seed.store(s, std::memory_order_relaxed);
  return (s >> 16) & 0x7FFFu;
}
uint32_t crt_atoi(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? static_cast<uint32_t>(std::atoi(static_cast<const char*>(p32(a[0])))) : 0u;
}

uint32_t crt_errno(const uint32_t*, cpu::Guest32Regs*) { return get_msvcrt_errno32(); }
uint32_t crt_iob_func(const uint32_t*, cpu::Guest32Regs*) { return get_msvcrt_iob32(); }

uint32_t crt_write(const uint32_t* a, cpu::Guest32Regs*) {
  int fd = static_cast<int>(a[0]);
  if (a[1] && a[2] > 0 && (fd == 1 || fd == 2)) {
    URN_INFO("msvcrt", "%.*s", static_cast<int>(std::min<uint32_t>(a[2], 512u)), static_cast<const char*>(p32(a[1])));
    return a[2];
  }
  if (fd >= 3 && a[1]) {
    ssize_t w = ::write(fd, p32(a[1]), a[2]);
    return (w >= 0) ? static_cast<uint32_t>(w) : 0xFFFFFFFFu;
  }
  return a[2];
}
uint32_t crt_fflush(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t crt_fprintf(const uint32_t* a, cpu::Guest32Regs*) {
  const char* fmt = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  URN_WARN("msvcrt", "fprintf: %s", fmt);
  return static_cast<uint32_t>(std::strlen(fmt));
}

uint32_t crt_assert(const uint32_t* a, cpu::Guest32Regs*) {
  const char* expr = a[0] ? static_cast<const char*>(p32(a[0])) : "";
  const char* file = a[1] ? static_cast<const char*>(p32(a[1])) : "";
  URN_ERROR("msvcrt", "_assert(%s) at %s:%u", expr, file, a[2]);
  return 0;
}
uint32_t crt_abort(const uint32_t*, cpu::Guest32Regs*) {
  URN_ERROR("msvcrt", "guest called msvcrt!abort()");
  std::_Exit(3);
}

uint32_t crt_dllonexit(const uint32_t* a, cpu::Guest32Regs*) {
  // Non-NULL return indicates success to MinGW / MSVCRT DllMain startup!
  return a[0] ? a[0] : 1u;
}
uint32_t crt_initterm(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || a[0] >= a[1]) return 0;
  for (uint32_t cur = a[0]; cur < a[1]; cur += 4u) {
    uint32_t fn = *static_cast<const uint32_t*>(p32(cur));
    if (fn) cpu::backend().call_guest32(fn, nullptr, 0);
  }
  return 0;
}
uint32_t crt_nop0(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t crt_ret1(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t crt_exit(const uint32_t* a, cpu::Guest32Regs*) { std::_Exit(static_cast<int>(a[0])); }

uint32_t get_adjust_fdiv32() {
  static uint32_t s_va = 0;
  if (!s_va) s_va = to32(low32_calloc(1, 4));
  return s_va;
}

// VFS-backed 32-bit MSVCRT FILE* table (guest receives a <2 GB MsvcrtFile32* handle)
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

uint32_t crt_fopen(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::string path = utf::ansi_to_utf8(static_cast<const char*>(p32(a[0])));
  const char* mode = static_cast<const char*>(p32(a[1]));
  bool for_write = (std::strchr(mode, 'w') || std::strchr(mode, 'a') || std::strchr(mode, '+'));
  auto hp = Runtime::instance().vfs.to_host_path(path, for_write);
  std::string pmode;
  for (const char* p = mode; *p; ++p) if (*p != 'b' && *p != 't') pmode.push_back(*p);
  if (pmode.empty()) pmode = "r";
  FILE* f = std::fopen(hp.c_str(), pmode.c_str());
  return wrap_crt_file(f);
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
uint32_t crt_fseek(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  if (!f) return 0xFFFFFFFFu;
  return static_cast<uint32_t>(std::fseek(f, static_cast<int32_t>(a[1]), static_cast<int>(a[2])));
}
uint32_t crt_ftell(const uint32_t* a, cpu::Guest32Regs*) {
  FILE* f = lookup_crt_file(a[0]);
  return f ? static_cast<uint32_t>(std::ftell(f)) : 0xFFFFFFFFu;
}
uint32_t crt_isdigit(const uint32_t* a, cpu::Guest32Regs*) {
  return std::isdigit(static_cast<unsigned char>(a[0] & 0xFFu)) ? 1u : 0u;
}
uint32_t crt_isspace(const uint32_t* a, cpu::Guest32Regs*) {
  return std::isspace(static_cast<unsigned char>(a[0] & 0xFFu)) ? 1u : 0u;
}
uint32_t crt_memchr(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || a[2] == 0) return 0;
  const void* p = std::memchr(p32(a[0]), static_cast<int>(a[1] & 0xFFu), a[2]);
  return p ? to32(p) : 0u;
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
uint32_t crt_finite(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
  double v = 0; std::memcpy(&v, &bits, 8);
  return std::isfinite(v) ? 1u : 0u;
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
uint32_t crt_sprintf(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  auto* dst = static_cast<char*>(p32(a[0]));
  const char* fmt = static_cast<const char*>(p32(a[1]));
  const uint32_t* va = &a[2];
  size_t vi = 0;
  std::string out;
  for (size_t i = 0; fmt[i]; ) {
    if (fmt[i] != '%') { out.push_back(fmt[i++]); continue; }
    if (fmt[i + 1] == '%') { out.push_back('%'); i += 2; continue; }
    size_t start = i++;
    while (fmt[i] && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#' || fmt[i] == '0')) ++i;
    while (fmt[i] && std::isdigit(static_cast<unsigned char>(fmt[i]))) ++i;
    if (fmt[i] == '.') { ++i; while (fmt[i] && std::isdigit(static_cast<unsigned char>(fmt[i]))) ++i; }
    bool is_ll = false;
    if (fmt[i] == 'h') ++i;
    else if (fmt[i] == 'l') { ++i; if (fmt[i] == 'l') { is_ll = true; ++i; } }
    else if (fmt[i] == 'I' && fmt[i + 1] == '6' && fmt[i + 2] == '4') { is_ll = true; i += 3; }
    if (!fmt[i]) break;
    char sp = fmt[i++];
    std::string spec(fmt + start, i - start);
    char buf[128]{};
    if (sp == 's') {
      const char* s = va[vi] ? static_cast<const char*>(p32(va[vi])) : "(null)";
      ++vi;
      std::snprintf(buf, sizeof(buf), spec.c_str(), s);
    } else if (sp == 'f' || sp == 'F' || sp == 'e' || sp == 'E' || sp == 'g' || sp == 'G') {
      uint64_t bits = static_cast<uint64_t>(va[vi]) | (static_cast<uint64_t>(va[vi + 1]) << 32);
      vi += 2;
      double d = 0; std::memcpy(&d, &bits, 8);
      std::snprintf(buf, sizeof(buf), spec.c_str(), d);
    } else if (is_ll) {
      uint64_t v = static_cast<uint64_t>(va[vi]) | (static_cast<uint64_t>(va[vi + 1]) << 32);
      vi += 2;
      std::snprintf(buf, sizeof(buf), (sp == 'd' || sp == 'i') ? "%lld" : (sp == 'x' ? "%llx" : "%llu"),
                    static_cast<unsigned long long>(v));
    } else {
      uint32_t v = va[vi++];
      std::snprintf(buf, sizeof(buf), spec.c_str(), v);
    }
    out.append(buf);
  }
  std::memcpy(dst, out.data(), out.size());
  dst[out.size()] = '\0';
  return static_cast<uint32_t>(out.size());
}

// Thread-local <2 GB double return slot for x87 ST(0) math helpers
uint32_t store_tls_double32(double v) {
  thread_local uint32_t t_slot = 0;
  if (!t_slot) t_slot = to32(low32_calloc(1, sizeof(double)));
  std::memcpy(p32(t_slot), &v, sizeof(double));
  return t_slot;
}
uint32_t crt_helper_acos(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
  double x = 0; std::memcpy(&x, &bits, 8);
  return store_tls_double32(std::acos(x));
}
uint32_t crt_helper_pow(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t b0 = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
  uint64_t b1 = static_cast<uint64_t>(a[2]) | (static_cast<uint64_t>(a[3]) << 32);
  double x = 0, y = 0; std::memcpy(&x, &b0, 8); std::memcpy(&y, &b1, 8);
  return store_tls_double32(std::pow(x, y));
}
uint32_t crt_helper_frexp(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
  double x = 0; std::memcpy(&x, &bits, 8);
  int exp = 0;
  double m = std::frexp(x, &exp);
  if (a[2]) *static_cast<int32_t*>(p32(a[2])) = exp;
  return store_tls_double32(m);
}
uint32_t crt_helper_ldexp(const uint32_t* a, cpu::Guest32Regs*) {
  uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
  double x = 0; std::memcpy(&x, &bits, 8);
  return store_tls_double32(std::ldexp(x, static_cast<int>(a[2])));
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
  reg32_data("msvcrt.dll",   "_iob",          get_msvcrt_iob32());
  reg32_data("msvcrt.dll",   "_adjust_fdiv",  get_adjust_fdiv32());
  reg32_custom("msvcrt.dll", "__iob_func",    0, crt_iob_func);
  reg32_custom("msvcrt.dll", "_errno",        0, crt_errno);
  reg32_custom("msvcrt.dll", "malloc",        0, crt_malloc);
  reg32_custom("msvcrt.dll", "??2@YAPAXI@Z",  0, crt_malloc);
  reg32_custom("msvcrt.dll", "??_U@YAPAXI@Z", 0, crt_malloc);
  reg32_custom("msvcrt.dll", "calloc",        0, crt_calloc);
  reg32_custom("msvcrt.dll", "realloc",       0, crt_realloc);
  reg32_custom("msvcrt.dll", "free",          0, crt_free);
  reg32_custom("msvcrt.dll", "??3@YAXPAX@Z",  0, crt_free);
  reg32_custom("msvcrt.dll", "??_V@YAXPAX@Z", 0, crt_free);
  reg32_custom("msvcrt.dll", "?terminate@@YAXXZ", 0, crt_abort);
  reg32_custom("msvcrt.dll", "_purecall",     0, crt_abort);
  reg32_custom("msvcrt.dll", "exit",          0, crt_exit);
  reg32_custom("msvcrt.dll", "fopen",         0, crt_fopen);
  reg32_custom("msvcrt.dll", "fclose",        0, crt_fclose);
  reg32_custom("msvcrt.dll", "fread",         0, crt_fread);
  reg32_custom("msvcrt.dll", "fwrite",        0, crt_fwrite);
  reg32_custom("msvcrt.dll", "fseek",         0, crt_fseek);
  reg32_custom("msvcrt.dll", "ftell",         0, crt_ftell);
  reg32_custom("msvcrt.dll", "tmpfile",       0, crt_tmpfile);
  reg32_custom("msvcrt.dll", "isdigit",       0, crt_isdigit);
  reg32_custom("msvcrt.dll", "isspace",       0, crt_isspace);
  reg32_custom("msvcrt.dll", "memchr",        0, crt_memchr);
  reg32_custom("msvcrt.dll", "qsort",         0, crt_qsort);
  reg32_custom("msvcrt.dll", "sprintf",       0, crt_sprintf);
  reg32_custom("msvcrt.dll", "_getcwd",       0, crt_getcwd);
  reg32_custom("msvcrt.dll", "_finite",       0, crt_finite);
  reg32_custom("msvcrt.dll", "_setjmp3",      0, crt_setjmp3);
  reg32_custom("msvcrt.dll", "longjmp",       0, crt_longjmp);
  reg32_custom("msvcrt.dll", "_except_handler3",  0, crt_ret1);
  reg32_custom("msvcrt.dll", "__CxxFrameHandler", 0, crt_ret1);

  // Pure-guest x86-32 MSVC FPU & SEH helpers (exact x87 ST(0) & FS:[0] ABI!)
  reg32_data("msvcrt.dll", "_EH_prolog", cpu::emit_x86_32_eh_prolog());
  reg32_data("msvcrt.dll", "_ftol",      cpu::emit_x86_32_ftol());
  reg32_data("msvcrt.dll", "floor",      cpu::emit_x86_32_fpu_round(false));
  reg32_data("msvcrt.dll", "ceil",       cpu::emit_x86_32_fpu_round(true));

  reg32_custom("msvcrt.dll", "__crt_acos_h",  0, crt_helper_acos);
  reg32_custom("msvcrt.dll", "__crt_pow_h",   0, crt_helper_pow);
  reg32_custom("msvcrt.dll", "__crt_frexp_h", 0, crt_helper_frexp);
  reg32_custom("msvcrt.dll", "__crt_ldexp_h", 0, crt_helper_ldexp);
  reg32_data("msvcrt.dll", "_CIacos", cpu::emit_x86_32_ci_unary(to32(resolve_wow32_import("msvcrt.dll", "__crt_acos_h", 0, false, true))));
  reg32_data("msvcrt.dll", "_CIpow",  cpu::emit_x86_32_ci_binary(to32(resolve_wow32_import("msvcrt.dll", "__crt_pow_h", 0, false, true))));
  reg32_data("msvcrt.dll", "frexp",   cpu::emit_x86_32_cdecl_ret_double(to32(resolve_wow32_import("msvcrt.dll", "__crt_frexp_h", 0, false, true)), 3));
  reg32_data("msvcrt.dll", "ldexp",   cpu::emit_x86_32_cdecl_ret_double(to32(resolve_wow32_import("msvcrt.dll", "__crt_ldexp_h", 0, false, true)), 3));
  reg32_custom("msvcrt.dll", "memcpy",        0, crt_memcpy);
  reg32_custom("msvcrt.dll", "memmove",       0, crt_memmove);
  reg32_custom("msvcrt.dll", "memset",        0, crt_memset);
  reg32_custom("msvcrt.dll", "memcmp",        0, crt_memcmp);
  reg32_custom("msvcrt.dll", "strlen",        0, crt_strlen);
  reg32_custom("msvcrt.dll", "strcmp",        0, crt_strcmp);
  reg32_custom("msvcrt.dll", "strncmp",       0, crt_strncmp);
  reg32_custom("msvcrt.dll", "strcpy",        0, crt_strcpy);
  reg32_custom("msvcrt.dll", "strncpy",       0, crt_strncpy);
  reg32_custom("msvcrt.dll", "strcat",        0, crt_strcat);
  reg32_custom("msvcrt.dll", "strchr",        0, crt_strchr);
  reg32_custom("msvcrt.dll", "strrchr",       0, crt_strrchr);
  reg32_custom("msvcrt.dll", "strstr",        0, crt_strstr);
  reg32_custom("msvcrt.dll", "srand",         0, crt_srand);
  reg32_custom("msvcrt.dll", "rand",          0, crt_rand);
  reg32_custom("msvcrt.dll", "atoi",          0, crt_atoi);
  reg32_custom("msvcrt.dll", "atol",          0, crt_atoi);
  reg32_custom("msvcrt.dll", "_write",        0, crt_write);
  reg32_custom("msvcrt.dll", "fflush",        0, crt_fflush);
  reg32_custom("msvcrt.dll", "fprintf",       0, crt_fprintf);
  reg32_custom("msvcrt.dll", "printf",        0, crt_fprintf);
  reg32_custom("msvcrt.dll", "_assert",       0, crt_assert);
  reg32_custom("msvcrt.dll", "abort",         0, crt_abort);
  reg32_custom("msvcrt.dll", "__dllonexit",   0, crt_dllonexit);
  reg32_custom("msvcrt.dll", "_onexit",       0, crt_dllonexit);
  reg32_custom("msvcrt.dll", "_initterm",     0, crt_initterm);
  reg32_custom("msvcrt.dll", "_amsg_exit",    0, crt_abort);
  reg32_custom("msvcrt.dll", "_lock",         0, crt_nop0);
  reg32_custom("msvcrt.dll", "_unlock",       0, crt_nop0);
}

} // namespace urn::win32
