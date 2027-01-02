// Synthetic PE64 CRT layer: msvcrt.dll (legacy MSVCRT) + the UCRT api-ms-win-crt-*
// forwarding DLLs, for 64-bit MSVC/MinGW-built games without bootstrapped UCRT DLLs.
//
// Semantics mirror src/ashes/sys/wow32_msvcrt.cpp (PE32), adapted to the Win64 ABI:
// every function below is a URN_MS_ABI host entry point registered through the
// typed Runtime::register_api overloads, so the backend marshals guest
// RCX/RDX/R8/R9+XMM+stack slots into ordinary C++ arguments (on native x86_64
// the ms_abi function is called directly).
//
// Guest pointers are host pointers (unified VA space on both backends, cf.
// version_dbghelp.cpp), so most of the CRT is a thin wrapper over host libc.
// Notable non-trivial pieces:
//   * CRT startup lifecycle: _initterm/_initterm_e execute *guest* function
//     pointer tables via cpu::backend().call_guest64(); atexit/_onexit/
//     _crt_atexit maintain a host-side vector of guest callbacks that are run
//     the same way from exit()/_execute_onexit_table().
//   * _beginthreadex spawns a real guest thread through
//     kernel::create_guest_thread (same machinery as kernel32!CreateThread);
//     _endthreadex exits through kernel::exit_current_guest_thread.
//   * FILE*: guest code may deref/index the __iob array returned by
//     __iob_func/__acrt_iob_func, so those return guest-visible 64-byte
//     _iobuf-shaped structs (flag/file fields at the MSVCRT x64 offsets);
//     all stdio entry points resolve them through a guest->host FILE* map.
//   * Wide strings: guest wchar_t is 16-bit, host wchar_t is 32-bit --
//     every wide API converts through UTF-16 <-> host-wchar_t / UTF-8.
//   * printf family: see the long comment above the formatter. In short,
//     variadic guest calls are captured as fixed-arity uint64 slot arrays
//     (the MS x64 vararg rule mirrors float slots into the GPR/stack slots,
//     so slot bits are unambiguous) and rendered by a small manual
//     formatter; %I64d-style specifiers are normalised to %lld semantics.
//
// Things that cannot be honoured across the host/guest ABI boundary and are
// therefore *soft stubs* (ReturnZero, logged once, never aborts startup):
//   * _setjmp / __intrinsic_setjmpex -- a host-side setjmp buffer cannot be
//     unwound into guest code; returning 0 makes the guest take the normal
//     "first return" path, which is correct for code that never longjmps.
//   * longjmp -- falling through is wrong in general, but there is no safe
//     way to longjmp into a guest frame; documented loud limitation.
//
// Data exports (_timezone, __initenv, _fmode, ...) are imported by MSVC code
// as variables, while Urn registers host functions; these are registered as
// accessor functions returning the address of our backing storage, following
// the UCRT __p__* convention. If guest code reads the variable directly it
// sees the accessor's address instead of the value -- only the CRTs
// themselves deref these, and our own implementations never do.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "ashes/kernel/thread_mgr.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <clocale>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cfenv>
#include <cwchar>
#include <cwctype>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <random>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern char** environ;

// glibc tz globals (declared in <time.h> under __USE_MISC; declared here at
// global scope so the symbols bind to ::daylight etc., not the anon ns).
extern int daylight;
extern long timezone;
extern char* tzname[2];

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------

void append_utf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

// Guest UTF-16 (char16_t*) -> UTF-8 std::string. Caps scans at 1 MiB chars.
std::string guest_wide_to_utf8(const char16_t* s) {
  std::string out;
  if (!s) return out;
  out.reserve(64);
  for (size_t i = 0; i < (1u << 20) && s[i] != 0; ++i) {
    uint32_t cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
      cp = 0x10000u + ((cp - 0xD800u) << 10) + (static_cast<uint32_t>(s[i + 1]) - 0xDC00u);
      ++i;
    }
    append_utf8(out, cp);
  }
  return out;
}

// UTF-8 / ASCII std::string -> guest UTF-16.
std::u16string utf8_to_guest_wide(const std::string& s) {
  std::u16string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    uint32_t cp = c;
    size_t extra = 0;
    if ((c & 0xE0u) == 0xC0u) { cp = c & 0x1Fu; extra = 1; }
    else if ((c & 0xF0u) == 0xE0u) { cp = c & 0x0Fu; extra = 2; }
    else if ((c & 0xF8u) == 0xF0u) { cp = c & 0x07u; extra = 3; }
    bool ok = extra > 0 && i + extra < s.size();
    if (ok) {
      for (size_t k = 1; k <= extra; ++k) {
        unsigned char cc = static_cast<unsigned char>(s[i + k]);
        if ((cc & 0xC0u) != 0x80u) { ok = false; break; }
        cp = (cp << 6) | (cc & 0x3Fu);
      }
    }
    if (!ok) { cp = c; extra = 0; }
    i += extra + 1;
    if (cp < 0x10000) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
    }
  }
  return out;
}

size_t guest_wcslen(const char16_t* s) {
  if (!s) return 0;
  size_t n = 0;
  while (s[n] != 0) ++n;
  return n;
}

// Guest wide string -> host 32-bit wchar_t string.
std::wstring guest_wide_to_host(const char16_t* s) {
  std::wstring out;
  if (!s) return out;
  for (size_t i = 0; s[i] != 0 && i < (1u << 20); ++i) {
    uint32_t cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
      cp = 0x10000u + ((cp - 0xD800u) << 10) + (static_cast<uint32_t>(s[i + 1]) - 0xDC00u);
      ++i;
    }
    out.push_back(static_cast<wchar_t>(cp));
  }
  return out;
}

// Host 32-bit wchar string -> guest UTF-16 written into dst (max_wchars
// capacity including NUL when max_wchars > 0). Returns guest chars written
// excluding NUL (a surrogate pair may be truncated to its high half at the
// boundary -- acceptable).
size_t host_to_guest_wide(char16_t* dst, size_t max_wchars, const std::wstring& src) {
  size_t o = 0;
  size_t cap = max_wchars ? max_wchars - 1 : static_cast<size_t>(-1);
  for (wchar_t wc : src) {
    uint32_t cp = static_cast<uint32_t>(wc);
    if (cp < 0x10000) {
      if (o >= cap) break;
      if (dst) dst[o] = static_cast<char16_t>(cp);
      ++o;
    } else {
      if (o + 1 >= cap) break;
      cp -= 0x10000;
      if (dst) {
        dst[o] = static_cast<char16_t>(0xD800u + (cp >> 10));
        dst[o + 1] = static_cast<char16_t>(0xDC00u + (cp & 0x3FFu));
      }
      o += 2;
    }
  }
  if (dst && max_wchars > 0) dst[o] = 0;
  return o;
}

// Translate a guest path for the host stdio functions. The guest CWD is
// tracked by the VFS, not by our process CWD, so relative CRT paths go
// through vfs.to_host_path (same approach as version_dbghelp.cpp).
std::string host_path_for_guest(const std::string& guest_path, bool for_write) {
  try {
    return Runtime::instance().vfs.to_host_path(guest_path, for_write).string();
  } catch (...) {
    return guest_path;
  }
}

// ---------------------------------------------------------------------------
// Guest FILE* <-> host FILE* map + guest __iob array
// ---------------------------------------------------------------------------

struct FileMap {
  std::mutex mtx;
  std::unordered_map<void*, FILE*> host_of;
};

FileMap& file_map() {
  static FileMap m;
  return m;
}

// 64-byte MSVCRT x64 _iobuf-shaped guest struct. Only the _flag (offset 24)
// and _file (offset 28) ints are populated; our own entry points never read
// guest FILE internals (they use the map below), these fields exist so guest
// code that peeks at them sees plausible values.
constexpr size_t kGuestFileSize = 64;

void* alloc_guest_file(FILE* host, int fd, int flag) {
  void* g = std::calloc(1, kGuestFileSize);
  if (!g) return nullptr;
  auto* bytes = static_cast<char*>(g);
  std::memcpy(bytes + 24, &flag, sizeof(flag));
  std::memcpy(bytes + 28, &fd, sizeof(fd));
  auto& m = file_map();
  std::lock_guard<std::mutex> lk(m.mtx);
  m.host_of[g] = host;
  return g;
}

// Lazily-created guest __iob[0..2] (stdin/stdout/stderr).
void* guest_iob_base() {
  static void* base = []() -> void* {
    FILE* hosts[3] = {stdin, stdout, stderr};
    const int flags[3] = {1 /*_IOREAD*/, 2 /*_IOWRT*/, 2 /*_IOWRT*/};
    void* arr = std::calloc(3, kGuestFileSize);
    if (!arr) return nullptr;
    auto& m = file_map();
    std::lock_guard<std::mutex> lk(m.mtx);
    for (int i = 0; i < 3; ++i) {
      void* g = static_cast<char*>(arr) + i * kGuestFileSize;
      auto* bytes = static_cast<char*>(g);
      std::memcpy(bytes + 24, &flags[i], sizeof(int));
      std::memcpy(bytes + 28, &i, sizeof(int));
      m.host_of[g] = hosts[i];
    }
    return arr;
  }();
  return base;
}

bool is_stdio_guest_file(void* g) {
  void* base = guest_iob_base();
  if (!base || !g) return false;
  uintptr_t off = static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(g)) -
                  static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(base));
  return off < 3 * kGuestFileSize;
}

int guest_iob_index(void* g) {
  void* base = guest_iob_base();
  if (!base || !g) return -1;
  uintptr_t off = static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(g)) -
                  static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(base));
  if (off >= 3 * kGuestFileSize) return -1;
  return static_cast<int>(off / kGuestFileSize);
}

// Resolve a guest FILE* to the host FILE*. Falls back to: exact stdin/out/err
// host pointers (in case guest code obtained one some other way), and the
// __iob range (covers the case where the guest strides the array with a
// sizeof(FILE) different from ours -- nearest entry, documented limitation).
FILE* resolve_host_file(void* g) {
  if (!g) return nullptr;
  {
    auto& m = file_map();
    std::lock_guard<std::mutex> lk(m.mtx);
    auto it = m.host_of.find(g);
    if (it != m.host_of.end()) return it->second;
  }
  if (g == static_cast<void*>(stdin)) return stdin;
  if (g == static_cast<void*>(stdout)) return stdout;
  if (g == static_cast<void*>(stderr)) return stderr;
  int idx = guest_iob_index(g);
  if (idx >= 0) {
    FILE* hosts[3] = {stdin, stdout, stderr};
    return hosts[idx];
  }
  return nullptr;
}

void forget_guest_file(void* g) {
  auto& m = file_map();
  std::lock_guard<std::mutex> lk(m.mtx);
  m.host_of.erase(g);
}

// ---------------------------------------------------------------------------
// CRT onexit tables / atexit. UCRT's per-module _onexit_table is a guest
// struct ({_table*, _first, _last}); we keep one host-side list of guest
// callbacks for all tables -- table identity is ignored, which is fine for
// startup: handlers still run exactly once, in registration order.
// ---------------------------------------------------------------------------

struct OnexitState {
  std::mutex mtx;
  std::vector<uint64_t> fns;
};

OnexitState& onexit_state() {
  static OnexitState s;
  return s;
}

void push_onexit(uint64_t fn) {
  if (!fn) return;
  auto& s = onexit_state();
  std::lock_guard<std::mutex> lk(s.mtx);
  s.fns.push_back(fn);
}

void run_onexit_handlers() {
  std::vector<uint64_t> fns;
  {
    auto& s = onexit_state();
    std::lock_guard<std::mutex> lk(s.mtx);
    fns.swap(s.fns);
  }
  for (uint64_t fn : fns) {
    if (!fn) continue;
    try {
      cpu::backend().call_guest64(fn);
    } catch (...) {
      // Guest atexit handlers are not expected to throw host exceptions;
      // swallow defensively so one bad handler cannot kill exit().
    }
  }
}

// ---------------------------------------------------------------------------
// _initterm family: tables of guest function pointers in [begin, end).
// ---------------------------------------------------------------------------

int run_initterm_table(uint64_t begin, uint64_t end) {
  if (!begin || !end || begin >= end) return 0;
  uint64_t count = (end - begin) / 8;
  if (count > (1u << 20)) return 0; // sanity guard against garbage bounds
  for (uint64_t p = begin; p < end; p += 8) {
    uint64_t fn = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(p));
    if (fn) {
      try {
        cpu::backend().call_guest64(fn);
      } catch (...) {
        return -1; // _initterm_e reports negated errno; no exception expected
      }
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// printf-family formatter (see header comment for the slot approach).
// ---------------------------------------------------------------------------

struct SlotSrc {
  const uint64_t* slots = nullptr;
  size_t count = 0;
  size_t pos = 0;
  uint64_t next() {
    if (!slots || pos >= count) { ++pos; return 0; }
    return slots[pos++];
  }
  int32_t next_int() { return static_cast<int32_t>(next()); }
};

enum class LenMod { None, HH, H, L, LL, I64, I32, I16, I8, J, Z, T, BigL };

template <typename T>
std::string render_one(const std::string& spec, T v) {
  int n = std::snprintf(nullptr, 0, spec.c_str(), v);
  if (n < 0) return std::string();
  std::string s(static_cast<size_t>(n) + 1, '\0');
  std::snprintf(s.data(), s.size(), spec.c_str(), v);
  s.resize(static_cast<size_t>(n));
  return s;
}

// Append a rendered conversion with space padding for '-' / width handling
// already encoded in the host spec (host snprintf does the padding), so this
// is just append of render_one results. Kept as a named step for clarity.
void append_str(std::string& out, const std::string& piece) { out += piece; }

// Core formatter. Consumes slots in order:
//   * width/precision '*' consume an int slot each (before the value slot)
//   * %s/%c conversions with 'l'/'L' length, %C, %S, %lc take UTF-16 guest
//     pointers/chars; in wide_mode (fwprintf) bare %s/%c are the wide forms
//     and %S is the narrow char* form, matching MSVC semantics.
//   * integer lengths: hh/I8 = 8-bit, h/I16 = 16-bit, none/l/I32 = 32-bit
//     (MSVC long is 32-bit), ll/I64/q/j/z/t = 64-bit. This is also where
//     %I64d & friends are normalised.
//   * float conversions read the slot bits as double (MS varargs promote
//     float->double and mirror the bits into the GPR/stack slot).
std::string vformat_ms(const char* fmt_in, SlotSrc& src, bool wide_mode) {
  std::string out;
  if (!fmt_in) return out;
  const std::string fmt(fmt_in);
  size_t i = 0;
  while (i < fmt.size()) {
    char c = fmt[i];
    if (c != '%') {
      out.push_back(c);
      ++i;
      continue;
    }
    size_t spec_start = i;
    ++i; // skip '%'
    if (i < fmt.size() && fmt[i] == '%') {
      out.push_back('%');
      ++i;
      continue;
    }
    std::string flags;
    while (i < fmt.size() && std::strchr("-+ #0'", fmt[i]) != nullptr) {
      flags.push_back(fmt[i]);
      ++i;
    }
    // Width: '*' (consume slot) or digits.
    bool width_star = false;
    std::string width;
    if (i < fmt.size() && fmt[i] == '*') {
      width_star = true;
      ++i;
    } else {
      while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') width.push_back(fmt[i++]);
    }
    // Precision.
    bool prec_star = false;
    bool has_prec = false;
    std::string prec;
    if (i < fmt.size() && fmt[i] == '.') {
      has_prec = true;
      ++i;
      if (i < fmt.size() && fmt[i] == '*') {
        prec_star = true;
        ++i;
      } else {
        while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') prec.push_back(fmt[i++]);
      }
    }
    // Length modifier (including the MSVC I64/I32/I16/I8 forms).
    LenMod len = LenMod::None;
    if (i + 1 < fmt.size() && fmt[i] == 'h' && fmt[i + 1] == 'h') { len = LenMod::HH; i += 2; }
    else if (i + 1 < fmt.size() && fmt[i] == 'l' && fmt[i + 1] == 'l') { len = LenMod::LL; i += 2; }
    else if (i < fmt.size() && fmt[i] == 'h') { len = LenMod::H; ++i; }
    else if (i < fmt.size() && fmt[i] == 'l') { len = LenMod::L; ++i; }
    else if (i < fmt.size() && fmt[i] == 'L') { len = LenMod::BigL; ++i; }
    else if (i < fmt.size() && fmt[i] == 'q') { len = LenMod::LL; ++i; }
    else if (i < fmt.size() && fmt[i] == 'j') { len = LenMod::J; ++i; }
    else if (i < fmt.size() && fmt[i] == 'z') { len = LenMod::Z; ++i; }
    else if (i < fmt.size() && fmt[i] == 't') { len = LenMod::T; ++i; }
    else if (i + 2 < fmt.size() && fmt[i] == 'I' && fmt[i + 1] >= '0' && fmt[i + 1] <= '9') {
      int code = (fmt[i + 1] - '0') * 10 + (fmt[i + 2] - '0');
      if (code == 64) len = LenMod::I64;
      else if (code == 32) len = LenMod::I32;
      else if (code == 16) len = LenMod::I16;
      else if (code == 8) len = LenMod::I8;
      if (len != LenMod::None) i += 3;
    }

    if (i >= fmt.size()) { // trailing '%' -- emit literally
      out.append(fmt, spec_start, fmt.size() - spec_start);
      break;
    }
    char conv = fmt[i++];

    // Consume '*' width/precision slots first (in format order).
    int star_width = 0, star_prec = 0;
    if (width_star) star_width = src.next_int();
    if (prec_star) star_prec = src.next_int();
    if (width_star) {
      width = std::to_string(star_width < 0 ? -star_width : star_width);
      if (star_width < 0 && flags.find('-') == std::string::npos) flags.push_back('-');
    }
    if (prec_star) {
      if (star_prec < 0) { has_prec = false; prec.clear(); }
      else prec = std::to_string(star_prec);
    }

    auto num_flags = [&]() {
      std::string f;
      for (char fc : flags) if (fc != '\'') f.push_back(fc);
      return f;
    };
    auto left_only = [&]() {
      return flags.find('-') != std::string::npos ? std::string("-") : std::string();
    };
    auto spec_for = [&](const std::string& fl, const std::string& hostlen, char cv) {
      std::string sp = "%";
      sp += fl;
      sp += width;
      if (has_prec) { sp.push_back('.'); sp += prec; }
      sp += hostlen;
      sp.push_back(cv);
      return sp;
    };

    const bool is64len = len == LenMod::LL || len == LenMod::I64 || len == LenMod::J ||
                         len == LenMod::Z || len == LenMod::T;
    const bool is32len = len == LenMod::None || len == LenMod::L || len == LenMod::I32;
    const bool wide_char_conv = wide_mode || len == LenMod::L || len == LenMod::BigL;
    const bool wide_str_conv = wide_mode || len == LenMod::L || len == LenMod::BigL;

    switch (conv) {
      case 'd':
      case 'i': {
        uint64_t raw = src.next();
        if (is64len) {
          append_str(out, render_one(spec_for(num_flags(), "ll", 'd'), static_cast<long long>(raw)));
        } else if (len == LenMod::HH || len == LenMod::I8) {
          append_str(out, render_one(spec_for(num_flags(), "hh", 'd'),
                                     static_cast<int>(static_cast<signed char>(raw))));
        } else if (len == LenMod::H || len == LenMod::I16) {
          append_str(out, render_one(spec_for(num_flags(), "h", 'd'),
                                     static_cast<int>(static_cast<short>(raw))));
        } else if (is32len) {
          append_str(out, render_one(spec_for(num_flags(), "", 'd'),
                                     static_cast<int>(static_cast<int32_t>(raw))));
        } else {
          append_str(out, render_one(spec_for(num_flags(), "ll", 'd'), static_cast<long long>(raw)));
        }
        break;
      }
      case 'u':
      case 'x':
      case 'X':
      case 'o': {
        uint64_t raw = src.next();
        char cv = conv;
        if (is64len) {
          append_str(out, render_one(spec_for(num_flags(), "ll", cv), static_cast<unsigned long long>(raw)));
        } else if (len == LenMod::HH || len == LenMod::I8) {
          append_str(out, render_one(spec_for(num_flags(), "hh", cv),
                                     static_cast<unsigned>(static_cast<unsigned char>(raw))));
        } else if (len == LenMod::H || len == LenMod::I16) {
          append_str(out, render_one(spec_for(num_flags(), "h", cv),
                                     static_cast<unsigned>(static_cast<unsigned short>(raw))));
        } else if (is32len) {
          append_str(out, render_one(spec_for(num_flags(), "", cv),
                                     static_cast<unsigned>(static_cast<uint32_t>(raw))));
        } else {
          append_str(out, render_one(spec_for(num_flags(), "ll", cv), static_cast<unsigned long long>(raw)));
        }
        break;
      }
      case 'f':
      case 'F':
      case 'e':
      case 'E':
      case 'g':
      case 'G':
      case 'a':
      case 'A': {
        uint64_t raw = src.next();
        double v = 0.0;
        std::memcpy(&v, &raw, sizeof(v));
        append_str(out, render_one(spec_for(num_flags(), "", conv), v));
        break;
      }
      case 's': {
        // Narrow %s in narrow mode; wide string when %ls / wide_mode.
        // %S is the inverse (narrow in wide mode, wide in narrow mode).
        bool want_wide = wide_str_conv;
        if (len == LenMod::None && !wide_mode) want_wide = false;
        uint64_t raw = src.next();
        std::string text;
        if (want_wide) {
          const char16_t* ws = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(raw));
          text = ws ? guest_wide_to_utf8(ws) : std::string("(null)");
        } else {
          const char* ns = reinterpret_cast<const char*>(static_cast<uintptr_t>(raw));
          text = ns ? ns : "(null)";
        }
        if (has_prec) {
          size_t maxb = 0;
          try { maxb = static_cast<size_t>(std::stoul(prec.empty() ? "0" : prec)); } catch (...) {}
          // Precision counts characters for wide, bytes for narrow; applying
          // it to the UTF-8 text is approximate for multibyte wide strings.
          if (text.size() > maxb) text.resize(maxb);
        }
        append_str(out, render_one(spec_for(left_only(), "", 's'), text.c_str()));
        break;
      }
      case 'S': {
        uint64_t raw = src.next();
        std::string text;
        if (wide_mode) {
          const char* ns = reinterpret_cast<const char*>(static_cast<uintptr_t>(raw));
          text = ns ? ns : "(null)";
        } else {
          const char16_t* ws = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(raw));
          text = ws ? guest_wide_to_utf8(ws) : std::string("(null)");
        }
        if (has_prec) {
          size_t maxb = 0;
          try { maxb = static_cast<size_t>(std::stoul(prec.empty() ? "0" : prec)); } catch (...) {}
          if (text.size() > maxb) text.resize(maxb);
        }
        append_str(out, render_one(spec_for(left_only(), "", 's'), text.c_str()));
        break;
      }
      case 'c': {
        uint64_t raw = src.next();
        if (wide_char_conv) {
          uint32_t cp = static_cast<uint32_t>(raw) & 0xFFFFu;
          std::string text;
          append_utf8(text, cp);
          // Render via %s (width padding handled by host); an embedded NUL
          // char renders as empty text (known minor deviation).
          append_str(out, render_one(spec_for(left_only(), "", 's'), text.c_str()));
        } else {
          append_str(out, render_one(spec_for(left_only(), "", 'c'),
                                     static_cast<int>(static_cast<unsigned char>(raw))));
        }
        break;
      }
      case 'C': { // wide char in narrow printf
        uint64_t raw = src.next();
        std::string text;
        append_utf8(text, static_cast<uint32_t>(raw) & 0xFFFFu);
        append_str(out, render_one(spec_for(left_only(), "", 's'), text.c_str()));
        break;
      }
      case 'p': {
        uint64_t raw = src.next();
        void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(raw));
        append_str(out, render_one(spec_for("", "", 'p'), p));
        break;
      }
      case 'n': {
        uint64_t raw = src.next();
        void* dst = reinterpret_cast<void*>(static_cast<uintptr_t>(raw));
        int64_t sofar = static_cast<int64_t>(out.size());
        if (dst) {
          if (is64len) *static_cast<int64_t*>(dst) = sofar;
          else if (len == LenMod::HH || len == LenMod::I8) *static_cast<signed char*>(dst) = static_cast<signed char>(sofar);
          else if (len == LenMod::H || len == LenMod::I16) *static_cast<short*>(dst) = static_cast<short>(sofar);
          else *static_cast<int*>(dst) = static_cast<int>(sofar);
        }
        break;
      }
      default: {
        // Unknown conversion: emit the spec literally, consume no slot.
        out.append(fmt, spec_start, i - spec_start);
        break;
      }
    }
  }
  return out;
}

// Emit a fully rendered string to a guest buffer with vsnprintf semantics.
// legacy_ms = old MSVC _vsnprintf behaviour (return -1 when truncated).
int emit_to_buffer(char* buf, size_t cap, const std::string& s, bool legacy_ms) {
  size_t len = s.size();
  if (buf && cap > 0) {
    size_t ncopy = std::min(len, cap - 1);
    std::memcpy(buf, s.data(), ncopy);
    buf[ncopy] = '\0';
  }
  if (legacy_ms && cap > 0 && len >= cap) return -1;
  if (legacy_ms && !buf) return -1;
  return static_cast<int>(len);
}

int emit_to_file(FILE* hf, const std::string& s) {
  if (!hf) return -1;
  if (!s.empty()) {
    size_t w = std::fwrite(s.data(), 1, s.size(), hf);
    if (w != s.size()) return -1;
  }
  return static_cast<int>(s.size());
}

// Wide-mode FILE emission: re-encode the (UTF-8) rendered text as guest
// UTF-16 units and write them to the host fd behind the FILE*.
int emit_wide_to_file(FILE* hf, const std::string& utf8) {
  if (!hf) return -1;
  std::u16string wide = utf8_to_guest_wide(utf8);
  int fd = ::fileno(hf);
  if (fd < 0) return -1;
  if (!wide.empty()) {
    ssize_t w = ::write(fd, wide.data(), wide.size() * sizeof(char16_t));
    if (w < 0) return -1;
  }
  return static_cast<int>(wide.size());
}

SlotSrc slots_from_array(const uint64_t* a, size_t n) { return SlotSrc{a, n, 0}; }
SlotSrc slots_from_va_list(const void* ap) {
  // Guest MSVC x64 va_list is a pointer into a contiguous array of 8-byte
  // argument slots (register-spill/home area + stack args). Walk it as such.
  return SlotSrc{reinterpret_cast<const uint64_t*>(ap), 64, 0};
}

// ---------------------------------------------------------------------------
// Heap
// ---------------------------------------------------------------------------

URN_MS_ABI void* crt_malloc(size_t n) { return std::malloc(n); }

// MSVC C++ operators (mangled names as exported by msvcrt.dll for /MD guests
// such as the real d3dcompiler_47.dll). operator new must not return null
// for reasonable sizes (MSVC semantics: throws bad_alloc instead; callers
// in practice check/treat null as fatal via their own EH).
URN_MS_ABI void* crt_operator_new(size_t n) { return std::malloc(n ? n : 1); }
URN_MS_ABI void crt_operator_delete(void* p) { std::free(p); }
URN_MS_ABI void crt_operator_delete_sized(void* p, size_t) { std::free(p); }
URN_MS_ABI void* crt_calloc(size_t n, size_t sz) { return std::calloc(n, sz); }
URN_MS_ABI void* crt_realloc(void* p, size_t n) { return std::realloc(p, n); }
URN_MS_ABI void crt_free(void* p) { std::free(p); }

URN_MS_ABI void* crt_aligned_malloc(size_t size, size_t alignment) {
  if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
    errno = EINVAL;
    return nullptr;
  }
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  size_t rounded = (size + alignment - 1) & ~(alignment - 1);
  if (rounded == 0) rounded = alignment;
  return std::aligned_alloc(alignment, rounded);
}
URN_MS_ABI void crt_aligned_free(void* p) { std::free(p); }

int& new_mode_storage() {
  static int v = 0;
  return v;
}
URN_MS_ABI int crt_set_new_mode(int mode) {
  int old = new_mode_storage();
  new_mode_storage() = mode;
  return old;
}

// ---------------------------------------------------------------------------
// Memory / string (narrow)
// ---------------------------------------------------------------------------

URN_MS_ABI void* crt_memcpy(void* d, const void* s, size_t n) { return n ? std::memcpy(d, s, n) : d; }
URN_MS_ABI void* crt_memmove(void* d, const void* s, size_t n) { return n ? std::memmove(d, s, n) : d; }
URN_MS_ABI void* crt_memset(void* d, int c, size_t n) { return n ? std::memset(d, c, n) : d; }
URN_MS_ABI int crt_memcmp(const void* a, const void* b, size_t n) { return n ? std::memcmp(a, b, n) : 0; }
URN_MS_ABI void* crt_memchr(const void* s, int c, size_t n) { return s ? const_cast<void*>(std::memchr(s, c, n)) : nullptr; }

URN_MS_ABI size_t crt_strlen(const char* s) { return s ? std::strlen(s) : 0; }
URN_MS_ABI int crt_strcmp(const char* a, const char* b) { return std::strcmp(a ? a : "", b ? b : ""); }
URN_MS_ABI int crt_strncmp(const char* a, const char* b, size_t n) { return std::strncmp(a ? a : "", b ? b : "", n); }
URN_MS_ABI char* crt_strcpy(char* d, const char* s) {
  if (d && s) std::strcpy(d, s);
  return d;
}
URN_MS_ABI char* crt_strncpy(char* d, const char* s, size_t n) {
  if (d && s && n) std::strncpy(d, s, n);
  return d;
}
URN_MS_ABI char* crt_strcat(char* d, const char* s) {
  if (d && s) std::strcat(d, s);
  return d;
}
URN_MS_ABI char* crt_strncat(char* d, const char* s, size_t n) {
  if (d && s) std::strncat(d, s, n);
  return d;
}
URN_MS_ABI char* crt_strchr(const char* s, int c) { return s ? const_cast<char*>(std::strchr(s, c)) : nullptr; }
URN_MS_ABI char* crt_strrchr(const char* s, int c) { return s ? const_cast<char*>(std::strrchr(s, c)) : nullptr; }
URN_MS_ABI char* crt_strstr(const char* h, const char* n) { return (h && n) ? const_cast<char*>(std::strstr(h, n)) : nullptr; }
URN_MS_ABI char* crt_strdup(const char* s) { return s ? ::strdup(s) : nullptr; }
URN_MS_ABI int crt_stricmp(const char* a, const char* b) { return ::strcasecmp(a ? a : "", b ? b : ""); }
URN_MS_ABI int crt_strnicmp(const char* a, const char* b, size_t n) {
  return ::strncasecmp(a ? a : "", b ? b : "", n);
}
URN_MS_ABI int crt_strcoll(const char* a, const char* b) { return std::strcoll(a ? a : "", b ? b : ""); }
URN_MS_ABI size_t crt_strxfrm(char* d, const char* s, size_t n) {
  return std::strxfrm(d, s ? s : "", n);
}

// Checked *_s variants: return 0 on success, errno code (EINVAL=22,
// ERANGE=34) and (MSVC-style) empty the destination on failure.
URN_MS_ABI int crt_strcpy_s(char* d, size_t dsz, const char* s) {
  if (!d || dsz == 0 || !s) { if (d && dsz) d[0] = '\0'; return EINVAL; }
  if (std::strlen(s) >= dsz) { d[0] = '\0'; return ERANGE; }
  std::strcpy(d, s);
  return 0;
}
URN_MS_ABI int crt_strcat_s(char* d, size_t dsz, const char* s) {
  if (!d || dsz == 0 || !s) { if (d && dsz) d[0] = '\0'; return EINVAL; }
  size_t dl = std::strlen(d), sl = std::strlen(s);
  if (dl + sl + 1 > dsz) { d[0] = '\0'; return ERANGE; }
  std::strcpy(d + dl, s);
  return 0;
}

// ---------------------------------------------------------------------------
// Wide strings (guest wchar_t = char16_t)
// ---------------------------------------------------------------------------

URN_MS_ABI size_t crt_wcslen(const char16_t* s) { return guest_wcslen(s); }

URN_MS_ABI int crt_wcscmp(const char16_t* a, const char16_t* b) {
  if (!a) a = reinterpret_cast<const char16_t*>(u"");
  if (!b) b = reinterpret_cast<const char16_t*>(u"");
  while (*a && *a == *b) { ++a; ++b; }
  return static_cast<int>(*a) - static_cast<int>(*b);
}

URN_MS_ABI char16_t* crt_wcscpy(char16_t* d, const char16_t* s) {
  if (d && s) {
    while ((*d = *s) != 0) { ++d; ++s; }
  }
  return d;
}

URN_MS_ABI int crt_wcscpy_s(char16_t* d, size_t dsz, const char16_t* s) {
  if (!d || dsz == 0 || !s) { if (d && dsz) d[0] = 0; return EINVAL; }
  if (guest_wcslen(s) + 1 > dsz) { d[0] = 0; return ERANGE; }
  crt_wcscpy(d, s);
  return 0;
}

URN_MS_ABI int crt_wcscoll(const char16_t* a, const char16_t* b) {
  // Host wcscoll on converted strings (BMP ordering matches UTF-16 order
  // for all but surrogate-pair edge cases).
  return std::wcscoll(guest_wide_to_host(a).c_str(), guest_wide_to_host(b).c_str());
}

URN_MS_ABI size_t crt_wcsxfrm(char16_t* d, const char16_t* s, size_t n) {
  std::wstring hs = guest_wide_to_host(s);
  size_t need = std::wcsxfrm(nullptr, hs.c_str(), 0);
  if (d && n > 0) {
    std::wstring tmp(need + 1, L'\0');
    std::wcsxfrm(tmp.data(), hs.c_str(), need + 1);
    host_to_guest_wide(d, n, tmp);
  }
  return need; // host wchar count; equals guest count outside surrogate pairs
}

URN_MS_ABI int32_t crt_wcstol(const char16_t* s, char16_t** end, int base) {
  if (!s) { if (end) *end = const_cast<char16_t*>(s); return 0; }
  std::wstring hs = guest_wide_to_host(s);
  wchar_t* hend = nullptr;
  long v = std::wcstol(hs.c_str(), &hend, base);
  if (end) {
    size_t idx = static_cast<size_t>(hend - hs.c_str());
    *end = const_cast<char16_t*>(s) + idx;
  }
  return static_cast<int32_t>(v);
}

URN_MS_ABI size_t crt_mbstowcs(char16_t* d, const char* s, size_t n) {
  if (!s) return static_cast<size_t>(-1);
  size_t cap = std::strlen(s) + 1;
  std::wstring tmp(cap, L'\0');
  size_t r = std::mbstowcs(tmp.data(), s, cap);
  if (r == static_cast<size_t>(-1)) return r;
  if (d) host_to_guest_wide(d, n, tmp);
  return r; // host chars; differs from guest count only for astral planes
}

URN_MS_ABI size_t crt_wcstombs(char* d, const char16_t* s, size_t n) {
  if (!s) return static_cast<size_t>(-1);
  std::wstring hs = guest_wide_to_host(s);
  return std::wcstombs(d, hs.c_str(), n);
}

// mbrtowc/wcrtomb: host mbstate is kept thread-locally; the guest _Mbstatet
// contents are ignored (guest code conventionally zero-initialises it and
// only relies on sequential conversion). Documented approximation.
thread_local std::mbstate_t tls_mbstate{};

URN_MS_ABI size_t crt_mbrtowc(char16_t* out, const char* s, size_t n, void*) {
  if (!s) return 0;
  wchar_t wc = 0;
  size_t r = std::mbrtowc(&wc, s, n, &tls_mbstate);
  if (out && r != static_cast<size_t>(-2)) *out = static_cast<char16_t>(wc & 0xFFFFu);
  return r;
}

URN_MS_ABI size_t crt_wcrtomb(char* out, uint32_t wc, void*) {
  return std::wcrtomb(out, static_cast<wchar_t>(wc), &tls_mbstate);
}

URN_MS_ABI int crt_towlower(uint32_t c) {
  return static_cast<int>(static_cast<uint16_t>(std::towlower(static_cast<wint_t>(c & 0xFFFFu))));
}
URN_MS_ABI int crt_towupper(uint32_t c) {
  return static_cast<int>(static_cast<uint16_t>(std::towupper(static_cast<wint_t>(c & 0xFFFFu))));
}

// MSVC wctype bit classes (ctype.h): iswctype tests the OR of the bits set.
URN_MS_ABI int crt_iswctype(uint32_t c, uint32_t type) {
  wint_t wc = static_cast<wint_t>(c & 0xFFFFu);
  bool r = false;
  if (type & 0x0001u) r = r || std::iswupper(wc) != 0;   // _UPPER
  if (type & 0x0002u) r = r || std::iswlower(wc) != 0;   // _LOWER
  if (type & 0x0004u) r = r || std::iswdigit(wc) != 0;   // _DIGIT
  if (type & 0x0008u) r = r || std::iswspace(wc) != 0;   // _SPACE
  if (type & 0x0010u) r = r || std::iswpunct(wc) != 0;   // _PUNCT
  if (type & 0x0020u) r = r || std::iswcntrl(wc) != 0;   // _CONTROL
  if (type & 0x0040u) r = r || std::iswblank(wc) != 0;   // _BLANK
  if (type & 0x0080u) r = r || std::iswalpha(wc) != 0;   // _ALPHA
  if (type & 0x0100u) r = r || (wc >= '0' && wc <= '9') || (wc >= 'a' && wc <= 'f') || (wc >= 'A' && wc <= 'F'); // _HEX-ish
  return r ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Conversions / ctype / math / misc scalar CRT
// ---------------------------------------------------------------------------

URN_MS_ABI int crt_isalpha(int c) { return std::isalpha(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_islower(int c) { return std::islower(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_isupper(int c) { return std::isupper(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_isspace(int c) { return std::isspace(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_isxdigit(int c) { return std::isxdigit(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_isdigit(int c) { return std::isdigit(static_cast<unsigned char>(c)); }

URN_MS_ABI int crt_finite(double x) { return std::isfinite(x) ? 1 : 0; }
URN_MS_ABI int crt_isnan(double x) { return std::isnan(x) ? 1 : 0; }
URN_MS_ABI double crt_copysign(double x, double y) { return std::copysign(x, y); }
URN_MS_ABI int crt_fpclass(double x) {
  // MSVC _FPCLASS_ bits: SNAN=0x01 QNAN=0x02 NINF=0x04 NN=0x08 ND=0x10
  // NZ=0x20 PZ=0x40 PD=0x80 PN=0x100 PINF=0x200
  if (std::isnan(x)) {
    uint64_t bits = 0;
    std::memcpy(&bits, &x, 8);
    return (bits & 0x0008000000000000ULL) ? 0x02 : 0x01; // QNAN vs SNAN quiet bit
  }
  if (std::isinf(x)) return std::signbit(x) ? 0x04 : 0x200;
  if (x == 0.0) return std::signbit(x) ? 0x20 : 0x40;
  if (std::fpclassify(x) == FP_SUBNORMAL) return std::signbit(x) ? 0x10 : 0x80;
  return std::signbit(x) ? 0x08 : 0x100;
}

URN_MS_ABI unsigned int crt_statusfp() {
  int ex = std::fetestexcept(FE_ALL_EXCEPT);
  unsigned int sw = 0;
  if (ex & FE_INEXACT) sw |= 0x01;
  if (ex & FE_UNDERFLOW) sw |= 0x02;
  if (ex & FE_OVERFLOW) sw |= 0x04;
  if (ex & FE_DIVBYZERO) sw |= 0x08;
  if (ex & FE_INVALID) sw |= 0x10;
  return sw;
}

URN_MS_ABI unsigned int crt_clearfp() {
  unsigned int prev = crt_statusfp();
  (void)std::feclearexcept(FE_ALL_EXCEPT);
  return prev;
}

URN_MS_ABI unsigned int crt_controlfp(unsigned int new_cw, unsigned int mask) {
  static unsigned int shadow = 0x8001F; // _CW_DEFAULT (x86_64 MXCSR-ish default)
  unsigned int prev = shadow;
  if (mask) {
    shadow = (shadow & ~mask) | (new_cw & mask);
    switch (shadow & 0x30000u) { // _MCW_RC
      case 0x00000u: std::fesetround(FE_TONEAREST); break;
      case 0x10000u: std::fesetround(FE_UPWARD); break;
      case 0x20000u: std::fesetround(FE_DOWNWARD); break;
      default: std::fesetround(FE_TOWARDZERO); break;
    }
    if (mask & 0x1F) (void)std::feclearexcept(FE_ALL_EXCEPT);
  }
  return prev;
}
URN_MS_ABI int crt_isalnum(int c) { return std::isalnum(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_iscntrl(int c) { return std::iscntrl(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_isgraph(int c) { return std::isgraph(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_isprint(int c) { return std::isprint(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_ispunct(int c) { return std::ispunct(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_tolower(int c) { return std::tolower(static_cast<unsigned char>(c)); }
URN_MS_ABI int crt_toupper(int c) { return std::toupper(static_cast<unsigned char>(c)); }

URN_MS_ABI int crt_atoi(const char* s) { return s ? std::atoi(s) : 0; }
URN_MS_ABI int32_t crt_atol(const char* s) { return s ? static_cast<int32_t>(std::atol(s)) : 0; }
URN_MS_ABI double crt_atof(const char* s) { return s ? std::atof(s) : 0.0; }
URN_MS_ABI int32_t crt_strtol(const char* s, char** end, int base) {
  return s ? static_cast<int32_t>(std::strtol(s, end, base)) : 0;
}
URN_MS_ABI uint32_t crt_strtoul(const char* s, char** end, int base) {
  return s ? static_cast<uint32_t>(std::strtoul(s, end, base)) : 0;
}

URN_MS_ABI int crt_rand_s(unsigned int* out) {
  if (!out) return EINVAL;
  static thread_local std::mt19937 rng{std::random_device{}()};
  *out = static_cast<unsigned int>(rng());
  return 0;
}

std::atomic<uint32_t>& crt_rand_seed() {
  static std::atomic<uint32_t> s{1u};
  return s;
}
URN_MS_ABI void crt_srand(unsigned int seed) { crt_rand_seed().store(seed, std::memory_order_relaxed); }
URN_MS_ABI int crt_rand() {
  uint32_t s = crt_rand_seed().load(std::memory_order_relaxed) * 214013u + 2531011u;
  crt_rand_seed().store(s, std::memory_order_relaxed);
  return static_cast<int>((s >> 16) & 0x7FFFu);
}

URN_MS_ABI int crt_itoa_s(int value, char* buf, size_t sz, int radix) {
  if (!buf || sz == 0 || radix < 2 || radix > 36) { if (buf && sz) buf[0] = '\0'; return EINVAL; }
  std::string digits;
  uint32_t mag = radix == 10 && value < 0 ? static_cast<uint32_t>(-(static_cast<int64_t>(value)))
                                          : static_cast<uint32_t>(value);
  if (mag == 0) digits = "0";
  while (mag) {
    unsigned d = mag % static_cast<unsigned>(radix);
    digits.push_back(static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10));
    mag /= static_cast<unsigned>(radix);
  }
  if (radix == 10 && value < 0) digits.push_back('-');
  std::reverse(digits.begin(), digits.end());
  if (digits.size() + 1 > sz) { buf[0] = '\0'; return ERANGE; }
  std::memcpy(buf, digits.c_str(), digits.size() + 1);
  return 0;
}

URN_MS_ABI char* crt_ultoa(uint32_t value, char* buf, int radix) {
  if (!buf) return nullptr;
  if (radix < 2 || radix > 36) { buf[0] = '\0'; return buf; }
  std::string digits;
  uint32_t mag = value;
  if (mag == 0) digits = "0";
  while (mag) {
    unsigned d = mag % static_cast<unsigned>(radix);
    digits.push_back(static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10));
    mag /= static_cast<unsigned>(radix);
  }
  std::reverse(digits.begin(), digits.end());
  std::memcpy(buf, digits.c_str(), digits.size() + 1);
  return buf;
}

// double math (return types ride XMM0 through the marshaler)
URN_MS_ABI double crt_acos(double x) { return std::acos(x); }
URN_MS_ABI double crt_asin(double x) { return std::asin(x); }
URN_MS_ABI double crt_atan(double x) { return std::atan(x); }
URN_MS_ABI double crt_atan2(double y, double x) { return std::atan2(y, x); }
URN_MS_ABI double crt_cosh(double x) { return std::cosh(x); }
URN_MS_ABI double crt_sinh(double x) { return std::sinh(x); }
URN_MS_ABI double crt_tan(double x) { return std::tan(x); }
URN_MS_ABI double crt_tanh(double x) { return std::tanh(x); }
URN_MS_ABI double crt_log10(double x) { return std::log10(x); }
URN_MS_ABI double crt_sqrt(double x) { return std::sqrt(x); }
URN_MS_ABI double crt_sin(double x) { return std::sin(x); }
URN_MS_ABI double crt_floor(double x) { return std::floor(x); }
URN_MS_ABI double crt_ceil(double x) { return std::ceil(x); }
URN_MS_ABI double crt_fabs(double x) { return std::fabs(x); }
URN_MS_ABI double crt_fmod(double x, double y) { return std::fmod(x, y); }
URN_MS_ABI double crt_pow(double x, double y) { return std::pow(x, y); }
URN_MS_ABI double crt_exp(double x) { return std::exp(x); }
URN_MS_ABI double crt_log(double x) { return std::log(x); }
URN_MS_ABI double crt_cos(double x) { return std::cos(x); }
URN_MS_ABI double crt_ldexp(double x, int e) { return std::ldexp(x, e); }
URN_MS_ABI double crt_modf(double x, double* ip) { return std::modf(x, ip); }
URN_MS_ABI double crt_hypot(double x, double y) { return std::hypot(x, y); }
URN_MS_ABI double crt_frexp(double x, int* e) { return ::frexp(x, e); }

URN_MS_ABI float crt_acosf(float x) { return std::acos(x); }
URN_MS_ABI float crt_asinf(float x) { return std::asin(x); }
URN_MS_ABI float crt_atanf(float x) { return std::atan(x); }
URN_MS_ABI float crt_atan2f(float y, float x) { return std::atan2(y, x); }
URN_MS_ABI float crt_sinf(float x) { return std::sin(x); }
URN_MS_ABI float crt_sqrtf(float x) { return std::sqrt(x); }
URN_MS_ABI float crt_fmodf(float x, float y) { return std::fmod(x, y); }

// qsort: host std::qsort with a comparator that calls back into guest code.
// The guest comparator address is kept thread-locally (save/restore around
// the call, so a comparator that itself calls qsort still works).
thread_local uint64_t tls_qsort_cmp = 0;
int qsort_guest_cmp(const void* a, const void* b) {
  uint64_t r = cpu::backend().call_guest64(tls_qsort_cmp,
                                           reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(a)),
                                           reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(b)));
  return static_cast<int>(static_cast<int32_t>(r));
}
URN_MS_ABI void crt_qsort(void* base, size_t num, size_t size, void* cmp_guest) {
  if (!base || !num || !size || !cmp_guest) return;
  uint64_t saved = tls_qsort_cmp;
  tls_qsort_cmp = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(cmp_guest));
  std::qsort(base, num, size, &qsort_guest_cmp);
  tls_qsort_cmp = saved;
}

// ---------------------------------------------------------------------------
// Environment / argv / errno storage accessors (__p__* functions)
// ---------------------------------------------------------------------------

struct EnvStorage {
  std::vector<std::string> owned;          // strdup'd copies backing `arr`
  std::vector<char*> arr;                  // nullptr-terminated char**
  char** environ_var = nullptr;            // &var handed out by __p__environ
  std::vector<std::u16string> wide_owned;
  std::vector<char16_t*> wide_arr;
  char16_t** wenviron_var = nullptr;
};

EnvStorage& env_storage() {
  static EnvStorage* st = []() {
    auto* e = new EnvStorage();
    for (char** p = environ; p && *p; ++p) {
      e->owned.emplace_back(*p);
      e->arr.push_back(e->owned.back().data());
    }
    e->arr.push_back(nullptr);
    e->environ_var = e->arr.data();
    for (const std::string& s : e->owned) {
      e->wide_owned.push_back(utf8_to_guest_wide(s));
      e->wide_arr.push_back(e->wide_owned.back().data());
    }
    e->wide_arr.push_back(nullptr);
    e->wenviron_var = e->wide_arr.data();
    return e;
  }();
  return *st;
}

URN_MS_ABI char*** crt_p_environ() { return &env_storage().environ_var; }
URN_MS_ABI char16_t*** crt_p_wenviron() { return &env_storage().wenviron_var; }
URN_MS_ABI char*** crt_initenv() { return &env_storage().environ_var; }

URN_MS_ABI int* crt_errno_p() {
  thread_local int guest_errno = 0;
  guest_errno = errno;
  return &guest_errno;
}

struct ArgvStorage {
  std::vector<std::string> owned;
  std::vector<char*> arr;
  char** argv_var = nullptr; // &argv_var is handed out by __p___argv
  int argc = 0;
  std::vector<std::u16string> wide_owned;
  std::vector<char16_t*> wide_arr;
  char16_t** wargv_var = nullptr;
};

ArgvStorage& argv_storage() {
  static ArgvStorage* st = []() {
    auto* a = new ArgvStorage();
    // Parse the guest cmdline built by Runtime (quote-aware, minimal).
    std::string cmd = Runtime::instance().cmdline_utf8();
    std::string cur;
    bool in_q = false, have = false;
    for (size_t i = 0; i <= cmd.size(); ++i) {
      char c = i < cmd.size() ? cmd[i] : ' ';
      if (c == '"') { in_q = !in_q; have = true; continue; }
      if (!in_q && (c == ' ' || c == '\t')) {
        if (have || !cur.empty()) { a->owned.push_back(cur); cur.clear(); have = false; }
        continue;
      }
      if (i < cmd.size()) { cur.push_back(c); have = true; }
    }
    if (a->owned.empty()) {
      std::string exe = "game.exe";
      if (auto* mm = Runtime::instance().main_module()) exe = mm->name;
      a->owned.push_back(exe);
    }
    for (std::string& s : a->owned) a->arr.push_back(s.data());
    a->arr.push_back(nullptr);
    a->argv_var = a->arr.data();
    a->argc = static_cast<int>(a->owned.size());
    for (const std::string& s : a->owned) {
      a->wide_owned.push_back(utf8_to_guest_wide(s));
      a->wide_arr.push_back(a->wide_owned.back().data());
    }
    a->wide_arr.push_back(nullptr);
    a->wargv_var = a->wide_arr.data();
    return a;
  }();
  return *st;
}

URN_MS_ABI int* crt_p_argc() { return &argv_storage().argc; }
URN_MS_ABI char*** crt_p_argv() { return &argv_storage().argv_var; }
URN_MS_ABI char16_t*** crt_p_wargv() { return &argv_storage().wargv_var; }

URN_MS_ABI int crt_getmainargs(int* argc, char*** argv, char*** env, int, void*) {
  auto& a = argv_storage();
  auto& e = env_storage();
  if (argc) *argc = a.argc;
  if (argv) *argv = a.arr.data();
  if (env) *env = e.arr.data();
  return 0;
}

URN_MS_ABI const char* crt_getenv(const char* name) {
  return name ? std::getenv(name) : nullptr;
}

URN_MS_ABI int crt_putenv_s(const char* name, const char* value) {
  if (!name || !name[0]) return EINVAL;
  if (!value) return ::unsetenv(name) ? errno : 0;
  return ::setenv(name, value, 1) ? errno : 0;
}

// ---------------------------------------------------------------------------
// Locale / codepage / time globals
// ---------------------------------------------------------------------------

unsigned int& lc_codepage_storage() {
  static unsigned int v = 0; // ANSI codepage until guest sets otherwise
  return v;
}
URN_MS_ABI unsigned int* crt_lc_codepage() { return &lc_codepage_storage(); }

int& mb_cur_max_storage() {
  static int v = 6; // MB_CUR_MAX (max bytes for one multibyte char)
  return v;
}
URN_MS_ABI int* crt_mb_cur_max() { return &mb_cur_max_storage(); }

// MSVC struct lconv layout (pointers, then char flags).
struct LConvMS {
  const char* decimal_point;
  const char* thousands_sep;
  const char* grouping;
  const char* int_curr_symbol;
  const char* currency_symbol;
  const char* mon_decimal_point;
  const char* mon_thousands_sep;
  const char* mon_grouping;
  const char* positive_sign;
  const char* negative_sign;
  char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space;
  char n_cs_precedes, n_sep_by_space, p_sign_posn, n_sign_posn;
  char int_p_cs_precedes, int_n_cs_precedes, int_p_sep_by_space;
  char int_n_sep_by_space, int_p_sign_posn, int_n_sign_posn;
};

URN_MS_ABI void* crt_localeconv() {
  static const LConvMS lc = []() {
    LConvMS c{};
    c.decimal_point = ".";
    c.thousands_sep = "";
    c.grouping = "";
    c.int_curr_symbol = "";
    c.currency_symbol = "";
    c.mon_decimal_point = "";
    c.mon_thousands_sep = "";
    c.mon_grouping = "";
    c.positive_sign = "";
    c.negative_sign = "";
    // "C" locale in MSVCRT: all digit/sign fields are CHAR_MAX (0x7F).
    c.int_frac_digits = c.frac_digits = c.p_cs_precedes = c.p_sep_by_space = 0x7F;
    c.n_cs_precedes = c.n_sep_by_space = c.p_sign_posn = c.n_sign_posn = 0x7F;
    c.int_p_cs_precedes = c.int_n_cs_precedes = c.int_p_sep_by_space = 0x7F;
    c.int_n_sep_by_space = c.int_p_sign_posn = c.int_n_sign_posn = 0x7F;
    return c;
  }();
  return const_cast<LConvMS*>(&lc);
}

URN_MS_ABI const char* crt_setlocale(int category, const char* locale) {
  // MSVC LC_* numbering -> glibc LC_* numbering.
  static const int kMap[6] = {6 /*LC_ALL*/, 3 /*LC_COLLATE*/, 0 /*LC_CTYPE*/,
                              4 /*LC_MONETARY*/, 1 /*LC_NUMERIC*/, 2 /*LC_TIME*/};
  int cat = (category >= 0 && category < 6) ? kMap[category] : 6;
  if (!locale) return std::setlocale(cat, nullptr);
  std::string loc(locale);
  std::string lower = loc;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const char* host_loc = loc.c_str();
  std::string mapped;
  if (lower.find("utf-8") != std::string::npos || lower.find("utf8") != std::string::npos) {
    mapped = "C.UTF-8";
    host_loc = mapped.c_str();
  } else if (lower.find("1252") != std::string::npos || lower.find("windows-") != std::string::npos) {
    return "C";
  }
  const char* r = std::setlocale(cat, host_loc);
  return r ? r : "C";
}

// (::daylight / ::timezone / ::tzname declared at global scope above.)

struct TzStorage {
  int daylight_v = 0;
  long timezone_v = 0;
  char* tzname_v[2] = {nullptr, nullptr};
};

TzStorage& tz_storage() {
  static TzStorage* st = []() {
    auto* t = new TzStorage();
    t->daylight_v = ::daylight;
    t->timezone_v = ::timezone;
    t->tzname_v[0] = ::tzname[0];
    t->tzname_v[1] = ::tzname[1];
    return t;
  }();
  return *st;
}

URN_MS_ABI long* crt_p_timezone() { return &tz_storage().timezone_v; }
URN_MS_ABI int* crt_p_daylight() { return &tz_storage().daylight_v; }
URN_MS_ABI char** crt_p_tzname() { return &tz_storage().tzname_v[0]; }

URN_MS_ABI void crt_tzset() {
  ::tzset();
  auto& t = tz_storage();
  t.daylight_v = ::daylight;
  t.timezone_v = ::timezone;
  t.tzname_v[0] = ::tzname[0];
  t.tzname_v[1] = ::tzname[1];
}

int& fmode_storage() { static int v = 0; return v; }
int& commode_storage() { static int v = 0; return v; } // 0=_commode? _O_BINARY
URN_MS_ABI int* crt_p_fmode() { return &fmode_storage(); }
URN_MS_ABI int* crt_p_commode() { return &commode_storage(); }

URN_MS_ABI int64_t crt_time64(int64_t* t) {
  int64_t v = static_cast<int64_t>(std::time(nullptr));
  if (t) *t = v;
  return v;
}

URN_MS_ABI void* crt_gmtime64(const int64_t* t) {
  if (!t) return nullptr;
  std::time_t tt = static_cast<std::time_t>(*t);
  // Host struct tm shares the first 9 int fields with MSVC's struct tm
  // (tm_isdst is the last of them); guest code reading those fields via
  // indices 0..8 works. Extra MSVC field tm_tzset is not populated.
  return static_cast<void*>(std::gmtime(&tt));
}

URN_MS_ABI int32_t crt_clock() { return static_cast<int32_t>(std::clock()); }

URN_MS_ABI size_t crt_strftime(char* buf, size_t max, const char* fmt, const void* tm_guest) {
  if (!buf || max == 0 || !fmt || !tm_guest) return 0;
  return std::strftime(buf, max, fmt, static_cast<const struct tm*>(tm_guest));
}

URN_MS_ABI size_t crt_wcsftime(char16_t* buf, size_t max, const char16_t* fmt, const void* tm_guest) {
  if (!buf || max == 0 || !fmt || !tm_guest) return 0;
  std::string nfmt = guest_wide_to_utf8(fmt);
  std::vector<char> tmp(max * 4 + 64);
  size_t r = std::strftime(tmp.data(), tmp.size(), nfmt.c_str(),
                           static_cast<const struct tm*>(tm_guest));
  if (r == 0) return 0;
  tmp[r] = '\0';
  std::u16string wide = utf8_to_guest_wide(std::string(tmp.data(), r));
  size_t ncopy = std::min(wide.size(), max - 1);
  if (wide.size() >= max) return 0; // doesn't fit: strftime returns 0
  std::memcpy(buf, wide.data(), ncopy * sizeof(char16_t));
  buf[ncopy] = 0;
  return ncopy;
}

// ---------------------------------------------------------------------------
// MSVC _stat64 layout (x64, pack(8)): _dev_t=uint32, _ino_t=uint16 per
// Wine/ReactOS ABI headers. mode@6, size@24, 56 bytes total. (An earlier
// wrong layout here (mode@12/size@56) made Mono's mono_file_map_size read
// st_size=0, rejecting every mapped image as IMAGE_INVALID.)
// ---------------------------------------------------------------------------

struct Stat64MS {
  uint32_t st_dev;    // 0
  uint16_t st_ino;    // 4
  uint16_t st_mode;   // 6
  int16_t  st_nlink;  // 8
  int16_t  st_uid;    // 10
  int16_t  st_gid;    // 12
  uint16_t _pad0;     // 14
  uint32_t st_rdev;   // 16
  uint32_t _pad1;     // 20
  int64_t  st_size;   // 24
  int64_t  atime_;    // 32
  int64_t  mtime_;    // 40
  int64_t  ctime_;    // 48
};
static_assert(sizeof(Stat64MS) == 56);
static_assert(offsetof(Stat64MS, st_mode) == 6);
static_assert(offsetof(Stat64MS, st_size) == 24);

void fill_stat64(const struct stat& hs, Stat64MS* out) {
  std::memset(out, 0, sizeof(*out));
  out->st_dev = static_cast<uint32_t>(hs.st_dev);
  out->st_ino = static_cast<uint16_t>(hs.st_ino);
  out->st_nlink = static_cast<int16_t>(hs.st_nlink);
  out->st_mode = static_cast<uint16_t>(hs.st_mode);
  out->st_uid = static_cast<int16_t>(hs.st_uid);
  out->st_gid = static_cast<int16_t>(hs.st_gid);
  out->st_rdev = static_cast<uint32_t>(hs.st_rdev);
  out->atime_ = static_cast<int64_t>(hs.st_atime);
  out->mtime_ = static_cast<int64_t>(hs.st_mtime);
  out->ctime_ = static_cast<int64_t>(hs.st_ctime);
  out->st_size = static_cast<int64_t>(hs.st_size);
}

URN_MS_ABI int crt_fstat64(int fd, Stat64MS* out) {
  if (!out) { errno = EINVAL; return -1; }
  struct stat hs {};
  if (::fstat(fd, &hs) != 0) return -1;
  fill_stat64(hs, out);
  URN_TRACE("file", "_fstat64(fd=%d) -> size=%lld mode=%o", fd,
            static_cast<long long>(hs.st_size), hs.st_mode);
  return 0;
}

// ---------------------------------------------------------------------------
// Low-level fd IO (_read/_write/_close/...). CRT fds for files opened via
// our fopen/_fdopen are host fds, so direct host syscalls are correct.
// ---------------------------------------------------------------------------

URN_MS_ABI int32_t crt_read(int fd, void* buf, uint32_t n) {
  if (!buf && n) { errno = EBADF; return -1; }
  return static_cast<int32_t>(::read(fd, buf, n));
}
URN_MS_ABI int32_t crt_write(int fd, const void* buf, uint32_t n) {
  if (!buf && n) { errno = EBADF; return -1; }
  if ((fd == 1 || fd == 2) && buf && n > 0) {
    URN_INFO("msvcrt", "%.*s", static_cast<int>(std::min<uint32_t>(n, 512u)), static_cast<const char*>(buf));
    return static_cast<int32_t>(n);
  }
  return static_cast<int32_t>(::write(fd, buf, n));
}
URN_MS_ABI int crt_close(int fd) { return ::close(fd); }
URN_MS_ABI int64_t crt_lseeki64(int fd, int64_t off, int whence) {
  int64_t r = static_cast<int64_t>(::lseek(fd, static_cast<off_t>(off), whence));
  URN_TRACE("file", "_lseeki64(fd=%d off=%lld whence=%d) -> %lld", fd,
            static_cast<long long>(off), whence, static_cast<long long>(r));
  return r;
}
URN_MS_ABI int crt_chsize(int fd, int64_t size) {
  return ::ftruncate(fd, static_cast<off_t>(size));
}
URN_MS_ABI int64_t crt_filelengthi64(int fd) {
  struct stat st {};
  if (::fstat(fd, &st) != 0) return -1;
  URN_TRACE("file", "_filelengthi64(fd=%d) -> %lld", fd, static_cast<long long>(st.st_size));
  return static_cast<int64_t>(st.st_size);
}
URN_MS_ABI int crt_getpid() { return static_cast<int>(::getpid()); }
URN_MS_ABI void* crt_get_osfhandle(int fd) {
  if (fd < 0 || ::fcntl(fd, F_GETFD) < 0) return reinterpret_cast<void*>(static_cast<intptr_t>(-1));
  // Kernel32 handles in Urn wrap host fds, so the fd itself is the handle.
  return reinterpret_cast<void*>(static_cast<intptr_t>(fd));
}

int& maxstdio_storage() { static int v = 512; return v; }
URN_MS_ABI int crt_getmaxstdio() { return maxstdio_storage(); }
URN_MS_ABI int crt_setmaxstdio(int n) {
  int old = maxstdio_storage();
  if (n < 32 || n > 2048) return -1;
  maxstdio_storage() = n;
  return old;
}

// ---------------------------------------------------------------------------
// stdio FILE* operations
// ---------------------------------------------------------------------------

int flag_for_mode(const char* mode) {
  int f = 1;
  if (mode && (std::strchr(mode, 'w') || std::strchr(mode, 'a'))) f = 2;
  if (mode && std::strchr(mode, '+')) f = 3;
  return f;
}

FILE* open_host_file(const std::string& guest_path, const char* mode) {
  bool wr = mode && (std::strchr(mode, 'w') || std::strchr(mode, 'a') || std::strchr(mode, '+'));
  std::string hp = host_path_for_guest(guest_path, wr);
  return std::fopen(hp.c_str(), mode ? mode : "r");
}

URN_MS_ABI void* crt_fopen(const char* path, const char* mode) {
  if (!path || !mode) return nullptr;
  FILE* hf = open_host_file(path, mode);
  if (!hf) return nullptr;
  return alloc_guest_file(hf, ::fileno(hf), flag_for_mode(mode));
}

URN_MS_ABI void* crt_tmpfile() {
  FILE* hf = std::tmpfile();
  if (!hf) return nullptr;
  return alloc_guest_file(hf, ::fileno(hf), 3);
}

URN_MS_ABI char* crt_getcwd64(char* dst, int maxlen) {
  const char kCwd[] = "C:\\Game";
  int len = static_cast<int>(sizeof(kCwd));
  if (dst && maxlen < len) { errno = ERANGE; return nullptr; }
  char* out = dst ? dst : static_cast<char*>(std::malloc(std::max(maxlen, len)));
  if (!out) return nullptr;
  std::memcpy(out, kCwd, static_cast<size_t>(len));
  return out;
}

URN_MS_ABI int crt_fopen_s(FILE** out, const char* path, const char* mode) {
  if (!out) return EINVAL;
  void* g = crt_fopen(path, mode);
  *out = static_cast<FILE*>(g);
  return g ? 0 : (errno ? errno : ENOENT);
}

URN_MS_ABI void* crt_wfopen(const char16_t* path, const char16_t* mode) {
  if (!path || !mode) return nullptr;
  std::string p = guest_wide_to_utf8(path);
  std::string m = guest_wide_to_utf8(mode);
  return crt_fopen(p.c_str(), m.c_str());
}

URN_MS_ABI int crt_wfopen_s(FILE** out, const char16_t* path, const char16_t* mode) {
  if (!out) return EINVAL;
  void* g = crt_wfopen(path, mode);
  *out = static_cast<FILE*>(g);
  return g ? 0 : (errno ? errno : ENOENT);
}

URN_MS_ABI void* crt_fdopen(int fd, const char* mode) {
  if (fd < 0 || !mode) return nullptr;
  FILE* hf = ::fdopen(fd, mode);
  if (!hf) return nullptr;
  return alloc_guest_file(hf, fd, flag_for_mode(mode));
}

URN_MS_ABI int crt_fclose(void* gf) {
  if (!gf) { errno = EBADF; return EOF; }
  if (is_stdio_guest_file(gf)) {
    FILE* hf = resolve_host_file(gf);
    if (hf) std::fflush(hf);
    return 0; // never close host stdio
  }
  FILE* hf = resolve_host_file(gf);
  if (!hf) { errno = EBADF; return EOF; }
  if (hf == stdin || hf == stdout || hf == stderr) {
    // Guest handed us a raw host stdio pointer (not one of our guest FILE
    // structs): flush only, never fclose/free host stdio.
    std::fflush(hf);
    return 0;
  }
  int r = std::fclose(hf);
  forget_guest_file(gf);
  std::free(gf); // only structs from alloc_guest_file reach here
  return r;
}

URN_MS_ABI int crt_fflush(void* gf) {
  if (!gf) return std::fflush(nullptr);
  FILE* hf = resolve_host_file(gf);
  return hf ? std::fflush(hf) : EOF;
}

URN_MS_ABI size_t crt_fread(void* buf, size_t size, size_t n, void* gf) {
  FILE* hf = resolve_host_file(gf);
  if (!hf || !buf) return 0;
  return std::fread(buf, size, n, hf);
}
URN_MS_ABI size_t crt_fwrite(const void* buf, size_t size, size_t n, void* gf) {
  FILE* hf = resolve_host_file(gf);
  if (!hf || !buf) return 0;
  return std::fwrite(buf, size, n, hf);
}
URN_MS_ABI int crt_fputc(int c, void* gf) {
  FILE* hf = resolve_host_file(gf);
  return hf ? std::fputc(c, hf) : EOF;
}
URN_MS_ABI int crt_fputs(const char* s, void* gf) {
  FILE* hf = resolve_host_file(gf);
  return (hf && s) ? std::fputs(s, hf) : EOF;
}
URN_MS_ABI char* crt_fgets(char* buf, int n, void* gf) {
  FILE* hf = resolve_host_file(gf);
  return (hf && buf && n > 0) ? std::fgets(buf, n, hf) : nullptr;
}
URN_MS_ABI int crt_getc(void* gf) {
  FILE* hf = resolve_host_file(gf);
  return hf ? std::fgetc(hf) : EOF;
}
URN_MS_ABI int crt_ungetc(int c, void* gf) {
  FILE* hf = resolve_host_file(gf);
  return hf ? std::ungetc(c, hf) : EOF;
}
URN_MS_ABI int crt_feof(void* gf) {
  FILE* hf = resolve_host_file(gf);
  return hf ? std::feof(hf) : 0;
}
URN_MS_ABI int crt_ferror(void* gf) {
  FILE* hf = resolve_host_file(gf);
  return hf ? std::ferror(hf) : 0;
}
URN_MS_ABI int crt_fileno(void* gf) {
  FILE* hf = resolve_host_file(gf);
  if (hf) return ::fileno(hf);
  int idx = guest_iob_index(gf);
  return idx; // -1 when unknown
}
URN_MS_ABI int crt_fseek(void* gf, int64_t off, int whence) {
  FILE* hf = resolve_host_file(gf);
  return hf ? ::fseeko(hf, static_cast<off_t>(off), whence) : -1;
}
URN_MS_ABI int64_t crt_ftell(void* gf) {
  FILE* hf = resolve_host_file(gf);
  return hf ? static_cast<int64_t>(::ftello(hf)) : -1;
}
URN_MS_ABI int crt_fgetpos(void* gf, int64_t* pos) {
  FILE* hf = resolve_host_file(gf);
  if (!hf || !pos) { errno = EINVAL; return -1; }
  off_t t = ::ftello(hf);
  if (t < 0) return -1;
  *pos = static_cast<int64_t>(t);
  return 0;
}
URN_MS_ABI int crt_fsetpos(void* gf, const int64_t* pos) {
  FILE* hf = resolve_host_file(gf);
  if (!hf || !pos) { errno = EINVAL; return -1; }
  return ::fseeko(hf, static_cast<off_t>(*pos), SEEK_SET);
}
URN_MS_ABI int crt_setvbuf(void* gf, char* buf, int mode, size_t size) {
  FILE* hf = resolve_host_file(gf);
  return hf ? std::setvbuf(hf, buf, mode, size) : -1;
}
URN_MS_ABI void crt_setbuf(void* gf, char* buf) {
  FILE* hf = resolve_host_file(gf);
  if (hf) std::setbuf(hf, buf);
}
URN_MS_ABI int crt_remove(const char* path) {
  if (!path) { errno = EINVAL; return -1; }
  return std::remove(host_path_for_guest(path, true).c_str());
}

// Wide stdio single-char ops (guest wchar_t is 16-bit).
URN_MS_ABI uint32_t crt_putwc(uint32_t wc, void* gf) {
  FILE* hf = resolve_host_file(gf);
  if (!hf) return 0xFFFFu;
  wint_t r = std::fputwc(static_cast<wchar_t>(wc & 0xFFFFu), hf);
  return r == WEOF ? 0xFFFFu : static_cast<uint32_t>(static_cast<uint16_t>(r));
}
URN_MS_ABI uint32_t crt_getwc(void* gf) {
  FILE* hf = resolve_host_file(gf);
  if (!hf) return 0xFFFFu;
  wint_t r = std::fgetwc(hf);
  return r == WEOF ? 0xFFFFu : static_cast<uint32_t>(static_cast<uint16_t>(r));
}
URN_MS_ABI uint32_t crt_ungetwc(uint32_t wc, void* gf) {
  FILE* hf = resolve_host_file(gf);
  if (!hf) return 0xFFFFu;
  wint_t r = std::ungetwc(static_cast<wchar_t>(wc & 0xFFFFu), hf);
  return r == WEOF ? 0xFFFFu : static_cast<uint32_t>(static_cast<uint16_t>(r));
}

URN_MS_ABI int crt_freopen_s(FILE** out, const char* path, const char* mode, void* gf) {
  if (!out) return EINVAL;
  FILE* hf = resolve_host_file(gf);
  if (!hf) {
    void* g = crt_fopen(path, mode);
    *out = static_cast<FILE*>(g);
    return g ? 0 : (errno ? errno : ENOENT);
  }
  bool wr = mode && (std::strchr(mode, 'w') || std::strchr(mode, 'a') || std::strchr(mode, '+'));
  std::string hp = host_path_for_guest(path ? path : "", wr);
  FILE* r = std::freopen(hp.c_str(), mode ? mode : "r", hf);
  *out = r ? static_cast<FILE*>(gf) : nullptr;
  return r ? 0 : (errno ? errno : ENOENT);
}

// __iob_func (msvcrt, no args -> FILE* array) / __acrt_iob_func (UCRT,
// index -> FILE*). See header comment re: stride assumption.
URN_MS_ABI void* crt_iob_func() { return guest_iob_base(); }
URN_MS_ABI void* crt_acrt_iob_func(unsigned idx) {
  void* base = guest_iob_base();
  if (!base) return nullptr;
  if (idx > 2) {
    URN_WARN("msvcrt64", "__acrt_iob_func(%u) out of range, returning stdout", idx);
    idx = 1;
  }
  return static_cast<char*>(base) + idx * kGuestFileSize;
}

// ---------------------------------------------------------------------------
// _wchdir
// ---------------------------------------------------------------------------

URN_MS_ABI int crt_wchdir(const char16_t* path) {
  if (!path) { errno = EINVAL; return -1; }
  std::string p = guest_wide_to_utf8(path);
  if (Runtime::instance().vfs.set_current_win_dir(p)) return 0;
  errno = ENOENT;
  return -1;
}

// ---------------------------------------------------------------------------
// printf family -- fixed-arity slot wrappers.
//
// The guest calls these with the MS x64 ABI: RCX/RDX/R8/R9 (+XMM mirrors for
// float varargs) and stack slots. Declaring the host entry points as
// URN_MS_ABI with an explicit run of uint64_t parameters means:
//   * native x86_64: the guest call lands directly (ms_abi), reading both
//     the register slots and the home/stack slots -- correct by construction;
//   * ARM64/FEX: the marshaler extracts GPR slots for the uint64 params
//     (float varargs are mirrored into GPR slots by the MS vararg calling
//     convention, so this is also correct) and stack slots beyond the 4th.
// Up to 8 variadic slots after the format string are captured; formats
// consuming more conversions render the excess as 0 (documented limit --
// the common %s/%d/%f/%% forms are unaffected).
// The corresponding v-formats take a guest va_list, which on MS x64 is a
// pointer to a contiguous array of 8-byte slots; we walk it the same way.
// ---------------------------------------------------------------------------

URN_MS_ABI int crt_printf(const char* fmt, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
  uint64_t slots[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
  SlotSrc src = slots_from_array(slots, 8);
  std::string s = vformat_ms(fmt, src, false);
  int r = emit_to_file(stdout, s);
  std::fflush(stdout);
  return r;
}

URN_MS_ABI int crt_fprintf(void* gf, const char* fmt, uint64_t a0, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
  uint64_t slots[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
  SlotSrc src = slots_from_array(slots, 8);
  std::string s = vformat_ms(fmt, src, false);
  FILE* hf = gf ? resolve_host_file(gf) : stdout;
  return emit_to_file(hf, s);
}

URN_MS_ABI int crt_sprintf(char* buf, const char* fmt, uint64_t a0, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
  if (!buf) return -1;
  uint64_t slots[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
  SlotSrc src = slots_from_array(slots, 8);
  std::string s = vformat_ms(fmt, src, false);
  return emit_to_buffer(buf, static_cast<size_t>(-1), s, false);
}

URN_MS_ABI int crt_snprintf(char* buf, size_t n, const char* fmt, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                            uint64_t a7) {
  uint64_t slots[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
  SlotSrc src = slots_from_array(slots, 8);
  std::string s = vformat_ms(fmt, src, false);
  return emit_to_buffer(buf, n, s, false);
}

URN_MS_ABI int crt_fwprintf(void* gf, const char16_t* fmt, uint64_t a0, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
  std::string nfmt = fmt ? guest_wide_to_utf8(fmt) : std::string();
  uint64_t slots[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
  SlotSrc src = slots_from_array(slots, 8);
  std::string s = vformat_ms(nfmt.c_str(), src, true);
  FILE* hf = gf ? resolve_host_file(gf) : stdout;
  return emit_wide_to_file(hf, s);
}

URN_MS_ABI int crt_vfprintf(void* gf, const char* fmt, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  FILE* hf = gf ? resolve_host_file(gf) : stdout;
  return emit_to_file(hf, s);
}

URN_MS_ABI int crt_vsprintf(char* buf, const char* fmt, void* ap) {
  if (!buf) return -1;
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  return emit_to_buffer(buf, static_cast<size_t>(-1), s, false);
}

URN_MS_ABI int crt_vsnprintf(char* buf, size_t n, const char* fmt, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  return emit_to_buffer(buf, n, s, false);
}

// Legacy MSVC _vsnprintf: returns -1 (and truncates) on overflow.
URN_MS_ABI int crt__vsnprintf(char* buf, size_t n, const char* fmt, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  return emit_to_buffer(buf, n, s, true);
}

// _vsnprintf_s(buf, bufsz, count, fmt, ap); count == (size_t)-1 is
// _TRUNCATE. Approximation: _TRUNCATE truncates and returns the would-be
// length; bounded count truncates and returns -1 (MSVC returns -1 when the
// formatted string does not fit, after emptying the buffer -- we keep the
// truncated text, which guest code that checks the return won't read).
URN_MS_ABI int crt__vsnprintf_s(char* buf, size_t bufsz, size_t count, const char* fmt, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  size_t cap = bufsz;
  bool truncate_ok = count == static_cast<size_t>(-1);
  if (!truncate_ok) cap = std::min(bufsz, count + 1);
  if (s.size() >= cap && cap > 0 && !truncate_ok) {
    if (buf && bufsz > 0) { std::memcpy(buf, s.data(), std::min(s.size(), bufsz - 1)); buf[std::min(s.size(), bufsz - 1)] = '\0'; }
    return -1;
  }
  return emit_to_buffer(buf, cap, s, false);
}

URN_MS_ABI int crt__vscprintf(const char* fmt, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  return static_cast<int>(s.size());
}

// UCRT __stdio_common_* entry points (options + locale args ignored).
URN_MS_ABI int crt_stdio_common_vsprintf(uint64_t, char* buf, size_t size, const char* fmt,
                                         void*, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  if (!buf || size == 0) return static_cast<int>(s.size());
  return emit_to_buffer(buf, size, s, false);
}

URN_MS_ABI int crt_stdio_common_vfprintf(uint64_t, void* gf, const char* fmt, void*, void* ap) {
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(fmt, src, false);
  FILE* hf = gf ? resolve_host_file(gf) : stdout;
  return emit_to_file(hf, s);
}

URN_MS_ABI int crt_stdio_common_vfwprintf(uint64_t, void* gf, const char16_t* fmt, void*, void* ap) {
  std::string nfmt = fmt ? guest_wide_to_utf8(fmt) : std::string();
  SlotSrc src = slots_from_va_list(ap);
  std::string s = vformat_ms(nfmt.c_str(), src, true);
  FILE* hf = gf ? resolve_host_file(gf) : stdout;
  return emit_wide_to_file(hf, s);
}

// ---------------------------------------------------------------------------
// Signals
// ---------------------------------------------------------------------------

URN_MS_ABI void* crt_signal(int sig, void* handler_guest) {
  static std::unordered_map<int, uint64_t> prev_by_sig;
  static std::mutex m;
  std::lock_guard<std::mutex> lk(m);
  uint64_t prev = 0;
  auto it = prev_by_sig.find(sig);
  if (it != prev_by_sig.end()) prev = it->second;
  prev_by_sig[sig] = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(handler_guest));
  // Deliberately no host signal() install: the handler is a guest function
  // pointer and cannot be invoked from a host async signal context. The
  // registration/return-previous contract of signal() is honoured.
  return reinterpret_cast<void*>(static_cast<uintptr_t>(prev));
}

// ---------------------------------------------------------------------------
// CRT lifecycle: _initterm(_e), onexit tables, exit family, threads
// ---------------------------------------------------------------------------

URN_MS_ABI void crt_initterm(uint64_t begin, uint64_t end) {
  run_initterm_table(begin, end);
}

URN_MS_ABI int crt_initterm_e(uint64_t begin, uint64_t end) {
  return run_initterm_table(begin, end);
}

URN_MS_ABI int crt_initialize_onexit_table(void* table) {
  if (table) {
    // UCRT _onexit_table_t { void* _table; size_t _first; size_t _last; } (24 bytes)
    std::memset(table, 0, 24);
  }
  return 0;
}

URN_MS_ABI int crt_register_onexit_function(void*, void* fn) {
  push_onexit(reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn)));
  return 0;
}

URN_MS_ABI int crt_execute_onexit_table(void*) {
  run_onexit_handlers();
  return 0;
}

URN_MS_ABI int crt_crt_atexit(void* fn) {
  push_onexit(reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn)));
  return 0;
}

URN_MS_ABI int crt_atexit(void* fn) {
  push_onexit(reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn)));
  return 0;
}

// _onexit returns the previous handler value in the real CRT; the previous
// value cannot be expressed by ours (handlers are queued), so mirror the
// wow32 behaviour and return the just-registered pointer (non-NULL =
// success, which is what MinGW/MSVCRT DllMain startup checks).
URN_MS_ABI void* crt_onexit(void* fn) {
  push_onexit(reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn)));
  return fn ? fn : reinterpret_cast<void*>(static_cast<uintptr_t>(1));
}

URN_MS_ABI void crt_exit(int code) {
  run_onexit_handlers();
  Runtime::instance().exit_or_chain_launch(code);
}

URN_MS_ABI void crt__exit(int code) {
  Runtime::instance().exit_or_chain_launch(code);
}

URN_MS_ABI void crt_cexit() {
  run_onexit_handlers();
  Runtime::instance().exit_or_chain_launch(0);
}

URN_MS_ABI void crt_abort() {
  URN_ERROR("msvcrt64", "guest called CRT abort()");
  std::_Exit(3);
}

URN_MS_ABI void crt_amsg_exit(int code) {
  URN_ERROR("msvcrt64", "guest called _amsg_exit(%d)", code);
  Runtime::instance().exit_or_chain_launch(3);
}

// _beginthreadex(security, stack_size, start, arg, initflag, tid*):
// spawn a real guest thread through the kernel thread manager (the same
// path as kernel32!CreateThread). initflag bit 0 == CREATE_SUSPENDED.
// Stack size / security attributes are ignored (kernel manager allocates
// the stack); documented limitation.
URN_MS_ABI uintptr_t crt_beginthreadex(uint64_t, uint64_t, void* start, void* arg,
                                       uint32_t initflag, uint32_t* out_tid) {
  if (!start) return 0;
  kernel::GuestThreadSpec spec{};
  spec.is_32bit = false;
  spec.start_va = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(start));
  spec.param = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(arg));
  spec.create_suspended = (initflag & 1u) != 0;
  uint32_t tid = 0;
  void* h = kernel::create_guest_thread(spec, &tid);
  URN_TRACE("thread", "_beginthreadex(start=%p arg=%p flags=%u) -> h=%p tid=%u", start, arg, initflag, h, tid);
  if (!h) return 0;
  if (out_tid) *out_tid = tid;
  return reinterpret_cast<uintptr_t>(h);
}

URN_MS_ABI void crt_endthreadex(uint32_t code) {
  kernel::exit_current_guest_thread(code);
}

// No-op lifecycle hooks with real-CRT-compatible return values.
URN_MS_ABI int crt_configure_narrow_argv(int) { return 0; }
URN_MS_ABI int crt_configure_wide_argv(int) { return 0; }
URN_MS_ABI int crt_initialize_narrow_environment(void*) { return 0; }
URN_MS_ABI int crt_initialize_wide_environment(void*) { return 0; }
URN_MS_ABI void crt_set_app_type(int) {}
URN_MS_ABI void crt_setusermatherr(void*) {}
// _acmdln is a DATA export (char*), not a function: guests read it via the
// __imp_ pointer chain, so hand out the storage address itself.
char** crt_acmdln_storage() {
  static char* v = []() -> char* {
    std::string cmd = Runtime::instance().cmdline_utf8();
    if (cmd.empty()) {
      if (auto* mm = Runtime::instance().main_module()) cmd = mm->name;
    }
    char* copy = new char[cmd.size() + 1];
    std::memcpy(copy, cmd.c_str(), cmd.size() + 1);
    return copy;
  }();
  return &v;
}
URN_MS_ABI int crt_lconv_init() { return 0; }
URN_MS_ABI int crt_configthreadlocale(int) { return 0; }
URN_MS_ABI int crt_crt_set_report_mode(int, int) { return 0; }
URN_MS_ABI int crt_lock_file(void*) { return 0; }
URN_MS_ABI int crt_unlock_file(void*) { return 0; }
URN_MS_ABI void crt_lock(int) {}
URN_MS_ABI void crt_unlock(int) {}

URN_MS_ABI void crt_assert(const char* expr, const char* file, unsigned line) {
  URN_ERROR("msvcrt64", "_assert(%s) at %s:%u", expr ? expr : "", file ? file : "", line);
}

URN_MS_ABI const char* crt_strerror(int err) {
  const char* r = std::strerror(err);
  return r ? r : "Unknown error";
}

URN_MS_ABI int crt_setjmp64(void*) { return 0; }
URN_MS_ABI void crt_longjmp64(void*, int) {}

} // namespace

void register_msvcrt64_apis(Runtime& rt) {
  auto R = [&](const char* dll, const char* name, auto fn) { rt.register_api(dll, name, fn); };
  auto R2 = [&](const char* d1, const char* d2, const char* name, auto fn) {
    rt.register_api(d1, name, fn);
    rt.register_api(d2, name, fn);
  };
  auto RB = [&]<auto Fn>(const char* dll, const char* name) {
    rt.register_api_both_cdecl<Fn>(dll, name);
  };
  auto RB2 = [&]<auto Fn>(const char* d1, const char* d2, const char* name) {
    rt.register_api_both_cdecl<Fn>(d1, name);
    rt.register_api_both_cdecl<Fn>(d2, name);
  };

  const char* MSVCRT = "msvcrt.dll";
  const char* CRT_RT = "api-ms-win-crt-runtime-l1-1-0.dll";
  const char* CRT_HEAP = "api-ms-win-crt-heap-l1-1-0.dll";
  const char* CRT_STR = "api-ms-win-crt-string-l1-1-0.dll";
  const char* CRT_MATH = "api-ms-win-crt-math-l1-1-0.dll";
  const char* CRT_STDIO = "api-ms-win-crt-stdio-l1-1-0.dll";
  const char* CRT_CONV = "api-ms-win-crt-convert-l1-1-0.dll";
  const char* CRT_ENV = "api-ms-win-crt-environment-l1-1-0.dll";
  const char* CRT_FS = "api-ms-win-crt-filesystem-l1-1-0.dll";
  const char* CRT_LOC = "api-ms-win-crt-locale-l1-1-0.dll";
  const char* CRT_TIME = "api-ms-win-crt-time-l1-1-0.dll";
  const char* CRT_UTIL = "api-ms-win-crt-utility-l1-1-0.dll";
  const char* CRT_PRIV = "api-ms-win-crt-private-l1-1-0.dll";

  // --- heap ---------------------------------------------------------------
  R2(MSVCRT, CRT_HEAP, "malloc", &crt_malloc);
  // MSVC C++ operator new/delete (mangled export names, msvcrt.dll surface)
  R(MSVCRT, "??2@YAPEAX_K@Z", &crt_operator_new);
  R(MSVCRT, "??_U@YAPEAX_K@Z", &crt_operator_new);
  R(MSVCRT, "??2@YAPEBAX_K@Z", &crt_operator_new);
  R(MSVCRT, "??3@YAXPEAX@Z", &crt_operator_delete);
  R(MSVCRT, "??3@YAXPEAX_K@Z", &crt_operator_delete_sized);
  R(MSVCRT, "??_V@YAXPEAX@Z", &crt_operator_delete);
  R(MSVCRT, "??_V@YAXPEAX_K@Z", &crt_operator_delete_sized);
  R2(MSVCRT, CRT_HEAP, "calloc", &crt_calloc);
  R2(MSVCRT, CRT_HEAP, "realloc", &crt_realloc);
  R2(MSVCRT, CRT_HEAP, "free", &crt_free);
  R(MSVCRT, "_aligned_malloc", &crt_aligned_malloc);
  R(MSVCRT, "_aligned_free", &crt_aligned_free);
  RB.template operator()<&crt_set_new_mode>(CRT_HEAP, "_set_new_mode");

  // --- memory / narrow strings --------------------------------------------
  R2(MSVCRT, CRT_PRIV, "memcpy", &crt_memcpy);
  R2(MSVCRT, CRT_PRIV, "memmove", &crt_memmove);
  R2(MSVCRT, CRT_STR, "memset", &crt_memset);
  R2(MSVCRT, CRT_PRIV, "memcmp", &crt_memcmp);
  R(CRT_PRIV, "memchr", &crt_memchr);
  R(MSVCRT, "memchr", &crt_memchr);
  R2(MSVCRT, CRT_STR, "strlen", &crt_strlen);
  RB2.template operator()<&crt_strcmp>(MSVCRT, CRT_STR, "strcmp");
  R2(MSVCRT, CRT_STR, "strncmp", &crt_strncmp);
  RB.template operator()<&crt_strcpy>(MSVCRT, "strcpy");
  R(MSVCRT, "strncpy", &crt_strncpy);
  RB.template operator()<&crt_strcat>(MSVCRT, "strcat");
  R(MSVCRT, "strncat", &crt_strncat);
  RB2.template operator()<&crt_strchr>(MSVCRT, CRT_PRIV, "strchr");
  RB.template operator()<&crt_strrchr>(MSVCRT, "strrchr");
  RB.template operator()<&crt_strstr>(MSVCRT, "strstr");
  R2(MSVCRT, CRT_STR, "_strdup", &crt_strdup);
  RB.template operator()<&crt_stricmp>(MSVCRT, "_stricmp");
  R(MSVCRT, "_strnicmp", &crt_strnicmp);
  RB2.template operator()<&crt_strcoll>(MSVCRT, CRT_STR, "strcoll");
  R2(MSVCRT, CRT_STR, "strxfrm", &crt_strxfrm);
  R(MSVCRT, "strcpy_s", &crt_strcpy_s);
  R(MSVCRT, "strcat_s", &crt_strcat_s);
  RB2.template operator()<&crt_strerror>(MSVCRT, CRT_RT, "strerror");

  // --- wide strings ---------------------------------------------------------
  R2(MSVCRT, CRT_STR, "wcslen", &crt_wcslen);
  RB.template operator()<&crt_wcscmp>(MSVCRT, "wcscmp");
  RB.template operator()<&crt_wcscpy>(MSVCRT, "wcscpy");
  R(MSVCRT, "wcscpy_s", &crt_wcscpy_s);
  RB2.template operator()<&crt_wcscoll>(MSVCRT, CRT_STR, "wcscoll");
  R2(MSVCRT, CRT_STR, "wcsxfrm", &crt_wcsxfrm);
  RB.template operator()<&crt_wcstol>(MSVCRT, "wcstol");
  R(MSVCRT, "mbstowcs", &crt_mbstowcs);
  R(MSVCRT, "wcstombs", &crt_wcstombs);
  R(CRT_CONV, "mbrtowc", &crt_mbrtowc);
  RB.template operator()<&crt_wcrtomb>(CRT_CONV, "wcrtomb");
  RB2.template operator()<&crt_towlower>(MSVCRT, CRT_STR, "towlower");
  RB2.template operator()<&crt_towupper>(MSVCRT, CRT_STR, "towupper");
  RB2.template operator()<&crt_iswctype>(MSVCRT, CRT_STR, "iswctype");

  // --- conversions / ctype / rand -------------------------------------------
  RB.template operator()<&crt_atoi>(MSVCRT, "atoi");
  RB.template operator()<&crt_atol>(MSVCRT, "atol");
  R(MSVCRT, "atof", &crt_atof);
  RB.template operator()<&crt_strtol>(MSVCRT, "strtol");
  RB2.template operator()<&crt_strtoul>(MSVCRT, CRT_CONV, "strtoul");
  R(MSVCRT, "_itoa_s", &crt_itoa_s);
  RB.template operator()<&crt_ultoa>(MSVCRT, "_ultoa");
  RB.template operator()<&crt_isalpha>(MSVCRT, "isalpha");
  RB.template operator()<&crt_islower>(MSVCRT, "islower");
  RB.template operator()<&crt_isupper>(MSVCRT, "isupper");
  RB.template operator()<&crt_isspace>(MSVCRT, "isspace");
  RB.template operator()<&crt_isxdigit>(MSVCRT, "isxdigit");
  RB.template operator()<&crt_controlfp>(MSVCRT, "_controlfp");
  RB.template operator()<&crt_controlfp>(MSVCRT, "_control87");
  RB.template operator()<&crt_clearfp>(MSVCRT, "_clearfp");
  RB.template operator()<&crt_statusfp>(MSVCRT, "_statusfp");
  RB.template operator()<&crt_finite>(MSVCRT, "_finite");
  RB.template operator()<&crt_isnan>(MSVCRT, "_isnan");
  R(MSVCRT, "_copysign", &crt_copysign);
  RB.template operator()<&crt_fpclass>(MSVCRT, "_fpclass");
  RB.template operator()<&crt_isdigit>(MSVCRT, "isdigit");
  RB.template operator()<&crt_isalnum>(MSVCRT, "isalnum");
  RB.template operator()<&crt_iscntrl>(MSVCRT, "iscntrl");
  RB.template operator()<&crt_isgraph>(MSVCRT, "isgraph");
  RB.template operator()<&crt_isprint>(MSVCRT, "isprint");
  RB.template operator()<&crt_ispunct>(MSVCRT, "ispunct");
  RB.template operator()<&crt_tolower>(MSVCRT, "tolower");
  RB.template operator()<&crt_toupper>(MSVCRT, "toupper");
  RB.template operator()<&crt_rand>(MSVCRT, "rand");
  RB.template operator()<&crt_srand>(MSVCRT, "srand");
  RB.template operator()<&crt_rand_s>(CRT_UTIL, "rand_s");

  // --- math -------------------------------------------------------------------
  R2(MSVCRT, CRT_MATH, "asin", &crt_asin);
  R2(MSVCRT, CRT_MATH, "atan", &crt_atan);
  R2(MSVCRT, CRT_MATH, "log10", &crt_log10);
  R2(MSVCRT, CRT_MATH, "sin", &crt_sin);
  R2(MSVCRT, CRT_MATH, "tan", &crt_tan);
  R2(MSVCRT, CRT_MATH, "sqrt", &crt_sqrt);
  R2(MSVCRT, CRT_MATH, "acos", &crt_acos);
  R2(MSVCRT, CRT_MATH, "cosh", &crt_cosh);
  R2(MSVCRT, CRT_MATH, "sinh", &crt_sinh);
  R2(MSVCRT, CRT_MATH, "tanh", &crt_tanh);
  R2(MSVCRT, CRT_MATH, "cos", &crt_cos);
  R2(MSVCRT, CRT_MATH, "ceil", &crt_ceil);
  R2(MSVCRT, CRT_MATH, "fabs", &crt_fabs);
  R2(MSVCRT, CRT_MATH, "fmod", &crt_fmod);
  R2(MSVCRT, CRT_MATH, "pow", &crt_pow);
  R2(MSVCRT, CRT_MATH, "exp", &crt_exp);
  R2(MSVCRT, CRT_MATH, "log", &crt_log);
  R2(MSVCRT, CRT_MATH, "ldexp", &crt_ldexp);
  R2(MSVCRT, CRT_MATH, "modf", &crt_modf);
  R2(MSVCRT, CRT_MATH, "_ceil", &crt_ceil);
  R2(MSVCRT, CRT_MATH, "_floor", &crt_floor);
  R2(MSVCRT, CRT_MATH, "hypot", &crt_hypot);
  R(MSVCRT, "_hypot", &crt_hypot);
  R2(MSVCRT, CRT_MATH, "frexp", &crt_frexp);
  R2(MSVCRT, CRT_MATH, "acosf", &crt_acosf);
  R2(MSVCRT, CRT_MATH, "asinf", &crt_asinf);
  R2(MSVCRT, CRT_MATH, "atanf", &crt_atanf);
  R2(MSVCRT, CRT_MATH, "atan2", &crt_atan2);
  R2(MSVCRT, CRT_MATH, "atan2f", &crt_atan2f);
  R2(MSVCRT, CRT_MATH, "floor", &crt_floor);
  R2(MSVCRT, CRT_MATH, "fmodf", &crt_fmodf);
  R2(MSVCRT, CRT_MATH, "sinf", &crt_sinf);
  R2(MSVCRT, CRT_MATH, "sqrtf", &crt_sqrtf);
  R(MSVCRT, "qsort", &crt_qsort);

  // --- environment / argv / errno ----------------------------------------------
  RB2.template operator()<&crt_getenv>(MSVCRT, CRT_ENV, "getenv");
  RB.template operator()<&crt_putenv_s>(MSVCRT, "_putenv_s");
  R2(CRT_ENV, CRT_RT, "__p__environ", &crt_p_environ);
  R(CRT_ENV, "__p__wenviron", &crt_p_wenviron);
  rt.register_data_api(MSVCRT, "__initenv", crt_initenv());
  R2(MSVCRT, CRT_RT, "_errno", &crt_errno_p);
  R(CRT_RT, "__p___argc", &crt_p_argc);
  R(CRT_RT, "__p___argv", &crt_p_argv);
  R(CRT_RT, "__p___wargv", &crt_p_wargv);
  R(MSVCRT, "__getmainargs", &crt_getmainargs);
  RB.template operator()<&crt_configure_narrow_argv>(CRT_RT, "_configure_narrow_argv");
  RB.template operator()<&crt_configure_wide_argv>(CRT_RT, "_configure_wide_argv");
  RB.template operator()<&crt_initialize_narrow_environment>(CRT_RT, "_initialize_narrow_environment");
  RB.template operator()<&crt_initialize_wide_environment>(CRT_RT, "_initialize_wide_environment");

  // --- locale / codepage ----------------------------------------------------------
  R2(MSVCRT, CRT_LOC, "localeconv", &crt_localeconv);
  RB2.template operator()<&crt_setlocale>(MSVCRT, CRT_LOC, "setlocale");
  R2(MSVCRT, CRT_LOC, "___lc_codepage_func", &crt_lc_codepage);
  R2(MSVCRT, CRT_LOC, "___mb_cur_max_func", &crt_mb_cur_max);
  RB.template operator()<&crt_lconv_init>(MSVCRT, "__lconv_init");
  RB2.template operator()<&crt_configthreadlocale>(MSVCRT, CRT_RT, "_configthreadlocale");

  // --- time -------------------------------------------------------------------------
  RB2.template operator()<&crt_tzset>(MSVCRT, CRT_TIME, "_tzset");
  rt.register_data_api(MSVCRT, "_timezone", crt_p_timezone());
  rt.register_data_api(CRT_TIME, "__timezone", crt_p_timezone());
  rt.register_data_api(MSVCRT, "_tzname", crt_p_tzname());
  rt.register_data_api(CRT_TIME, "__tzname", crt_p_tzname());
  rt.register_data_api(CRT_TIME, "__daylight", crt_p_daylight());
  rt.register_data_api(MSVCRT, "_daylight", crt_p_daylight());
  RB.template operator()<&crt_time64>(MSVCRT, "_time64");
  R(MSVCRT, "_gmtime64", &crt_gmtime64);
  RB.template operator()<&crt_clock>(MSVCRT, "clock");
  R2(MSVCRT, CRT_TIME, "strftime", &crt_strftime);
  R2(MSVCRT, CRT_TIME, "wcsftime", &crt_wcsftime);

  // --- low-level fd IO ---------------------------------------------------------------
  RB2.template operator()<&crt_read>(MSVCRT, CRT_STDIO, "_read");
  RB.template operator()<&crt_write>(MSVCRT, "_write");
  RB.template operator()<&crt_close>(MSVCRT, "_close");
  RB.template operator()<&crt_lseeki64>(MSVCRT, "_lseeki64");
  RB.template operator()<&crt_chsize>(MSVCRT, "_chsize");
  RB.template operator()<&crt_filelengthi64>(MSVCRT, "_filelengthi64");
  RB.template operator()<&crt_getpid>(MSVCRT, "_getpid");
  RB.template operator()<&crt_get_osfhandle>(MSVCRT, "_get_osfhandle");
  RB.template operator()<&crt_getmaxstdio>(MSVCRT, "_getmaxstdio");
  RB.template operator()<&crt_setmaxstdio>(MSVCRT, "_setmaxstdio");
  RB.template operator()<&crt_fstat64>(MSVCRT, "_fstat64");
  R(MSVCRT, "_fdopen", &crt_fdopen);
  R(MSVCRT, "_fileno", &crt_fileno);
  rt.register_data_api(MSVCRT, "_fmode", crt_p_fmode());
  rt.register_data_api(MSVCRT, "_commode", crt_p_commode());
  R(MSVCRT, "_getcwd", &crt_getcwd64);
  RB.template operator()<&crt_wchdir>(MSVCRT, "_wchdir");
  RB.template operator()<&crt_lock_file>(CRT_FS, "_lock_file");
  RB.template operator()<&crt_unlock_file>(CRT_FS, "_unlock_file");
  RB.template operator()<&crt_lock>(MSVCRT, "_lock");
  RB.template operator()<&crt_unlock>(MSVCRT, "_unlock");

  // --- stdio FILE* ----------------------------------------------------------------------
  R(MSVCRT, "fopen", &crt_fopen);
  R(MSVCRT, "tmpfile", &crt_tmpfile);
  R(MSVCRT, "fclose", &crt_fclose);
  R2(MSVCRT, CRT_STDIO, "fflush", &crt_fflush);
  R(MSVCRT, "fread", &crt_fread);
  R2(MSVCRT, CRT_STDIO, "fwrite", &crt_fwrite);
  R2(MSVCRT, CRT_STDIO, "fputc", &crt_fputc);
  R(MSVCRT, "putc", &crt_fputc);
  R2(MSVCRT, CRT_STDIO, "fputs", &crt_fputs);
  R(MSVCRT, "fgets", &crt_fgets);
  R(MSVCRT, "getc", &crt_getc);
  R(MSVCRT, "feof", &crt_feof);
  R(MSVCRT, "ferror", &crt_ferror);
  R(MSVCRT, "fseek", &crt_fseek);
  R(MSVCRT, "ftell", &crt_ftell);
  R(MSVCRT, "fgetpos", &crt_fgetpos);
  R(MSVCRT, "fsetpos", &crt_fsetpos);
  R(MSVCRT, "setbuf", &crt_setbuf);
  R(MSVCRT, "setvbuf", &crt_setvbuf);
  RB.template operator()<&crt_remove>(MSVCRT, "remove");
  R(MSVCRT, "fopen_s", &crt_fopen_s);
  R(MSVCRT, "_wfopen", &crt_wfopen);
  R(MSVCRT, "_wfopen_s", &crt_wfopen_s);
  R(MSVCRT, "_wfsopen", &crt_wfopen); // sharing arg ignored
  R(MSVCRT, "freopen_s", &crt_freopen_s);
  R(MSVCRT, "fputwc", &crt_putwc);
  R(MSVCRT, "putwc", &crt_putwc);
  R(MSVCRT, "getwc", &crt_getwc);
  R(MSVCRT, "ungetc", &crt_ungetc);
  R(MSVCRT, "ungetwc", &crt_ungetwc);
  R(MSVCRT, "__iob_func", &crt_iob_func);
  R(CRT_STDIO, "__acrt_iob_func", &crt_acrt_iob_func);

  // --- printf family -----------------------------------------------------------------------
  R(MSVCRT, "printf", &crt_printf);
  R(MSVCRT, "fprintf", &crt_fprintf);
  R(MSVCRT, "sprintf", &crt_sprintf);
  R(MSVCRT, "snprintf", &crt_snprintf);
  R(MSVCRT, "fwprintf", &crt_fwprintf);
  R(MSVCRT, "vfprintf", &crt_vfprintf);
  R(MSVCRT, "vsprintf", &crt_vsprintf);
  R(MSVCRT, "vsnprintf", &crt_vsnprintf);
  R(MSVCRT, "_vsnprintf", &crt__vsnprintf);
  R(MSVCRT, "_vsnprintf_s", &crt__vsnprintf_s);
  R(MSVCRT, "_vscprintf", &crt__vscprintf);
  R(CRT_STDIO, "__stdio_common_vsprintf", &crt_stdio_common_vsprintf);
  R(CRT_STDIO, "__stdio_common_vfprintf", &crt_stdio_common_vfprintf);
  R(CRT_STDIO, "__stdio_common_vfwprintf", &crt_stdio_common_vfwprintf);

  // --- signals -----------------------------------------------------------------------------
  R2(MSVCRT, CRT_RT, "signal", &crt_signal);

  // --- CRT lifecycle --------------------------------------------------------------------------
  R2(MSVCRT, CRT_RT, "_initterm", &crt_initterm);
  R2(MSVCRT, CRT_RT, "_initterm_e", &crt_initterm_e);
  RB.template operator()<&crt_initialize_onexit_table>(CRT_RT, "_initialize_onexit_table");
  R(CRT_RT, "_register_onexit_function", &crt_register_onexit_function);
  R(CRT_RT, "_execute_onexit_table", &crt_execute_onexit_table);
  R(CRT_RT, "_crt_atexit", &crt_crt_atexit);
  R(CRT_RT, "_crt_at_quick_exit", &crt_crt_atexit);
  R2(MSVCRT, CRT_RT, "atexit", &crt_atexit);
  R(MSVCRT, "_onexit", &crt_onexit);
  R(MSVCRT, "__dllonexit", &crt_onexit);
  RB2.template operator()<&crt_exit>(MSVCRT, CRT_RT, "exit");
  RB2.template operator()<&crt__exit>(MSVCRT, CRT_RT, "_exit");
  RB.template operator()<&crt_cexit>(MSVCRT, "_cexit");
  RB2.template operator()<&crt_abort>(MSVCRT, CRT_RT, "abort");
  RB.template operator()<&crt_abort>(MSVCRT, "_purecall");
  RB.template operator()<&crt_abort>(MSVCRT, "?terminate@@YAXXZ");
  RB.template operator()<&crt_amsg_exit>(MSVCRT, "_amsg_exit");
  R2(MSVCRT, CRT_RT, "_beginthreadex", &crt_beginthreadex);
  RB2.template operator()<&crt_endthreadex>(MSVCRT, CRT_RT, "_endthreadex");
  RB2.template operator()<&crt_set_app_type>(MSVCRT, CRT_RT, "__set_app_type");
  RB.template operator()<&crt_set_app_type>(MSVCRT, "_set_app_type");
  RB.template operator()<&crt_setusermatherr>(MSVCRT, "__setusermatherr");
  rt.register_data_api(MSVCRT, "_acmdln", crt_acmdln_storage());
  RB.template operator()<&crt_crt_set_report_mode>(MSVCRT, "_crtSetReportMode");
  RB.template operator()<&crt_assert>(MSVCRT, "_assert");

  // --- setjmp / longjmp ---
  R(MSVCRT, "_setjmp", &crt_setjmp64);
  R(CRT_PRIV, "__intrinsic_setjmpex", &crt_setjmp64);
  R2(MSVCRT, CRT_PRIV, "longjmp", &crt_longjmp64);
}

} // namespace urn::win32
