#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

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

} // namespace

uint32_t vcomp_nop(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t vcomp_one(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t vcomp_for_static_simple_init(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = a[0];
  if (a[5]) *static_cast<uint32_t*>(p32(a[5])) = a[1];
  return 0;
}
uint32_t vcomp_fork(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t nargs = a[1];
  uint32_t fn = a[2];
  if (fn && nargs <= 64) {
    cpu::call_guest32(fn, nargs > 0 ? &a[3] : nullptr, nargs);
  }
  return 0;
}

void register_wow32_msvcrt() {
  for (const char* vc : {"vcomp90.dll", "vcomp100.dll", "vcomp110.dll", "vcomp120.dll", "vcomp140.dll"}) {
    reg32_custom(vc, "_vcomp_fork",                   0, vcomp_fork);
    reg32_custom(vc, "_vcomp_for_static_simple_init", 0, vcomp_for_static_simple_init);
    reg32_custom(vc, "_vcomp_for_static_end",         0, vcomp_nop);
    reg32_custom(vc, "_vcomp_barrier",                0, vcomp_nop);
    reg32_custom(vc, "omp_get_thread_num",            0, vcomp_nop);
    reg32_custom(vc, "omp_get_num_threads",           0, vcomp_one);
    reg32_custom(vc, "omp_get_max_threads",           0, vcomp_one);
    reg32_custom(vc, "omp_get_num_procs",             0, vcomp_one);
  }
  reg32_data("msvcrt.dll",   "_iob",          get_msvcrt_iob32());
  reg32_custom("msvcrt.dll", "__iob_func",    0, crt_iob_func);
  reg32_custom("msvcrt.dll", "_errno",        0, crt_errno);
  reg32_custom("msvcrt.dll", "malloc",        0, crt_malloc);
  reg32_custom("msvcrt.dll", "calloc",        0, crt_calloc);
  reg32_custom("msvcrt.dll", "realloc",       0, crt_realloc);
  reg32_custom("msvcrt.dll", "free",          0, crt_free);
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
