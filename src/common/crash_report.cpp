#include "common/crash_report.hpp"
#include "cpu/win64_ctx.hpp"
#include "cpu/win64_seh.hpp"
#include "runtime/runtime.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#ifndef __ANDROID__
#include <execinfo.h>
#endif

namespace urn::crash {

namespace {

constexpr size_t kRingCapacity = 80;
std::mutex g_ring_mtx;
std::string g_ring[kRingCapacity];
size_t g_ring_head = 0;
size_t g_ring_count = 0;

std::filesystem::path g_crash_dir;
std::string g_product_name = "(unknown)";
std::string g_engine_info  = "(unknown)";
std::string g_main_exe     = "(unknown)";

std::string timestamp_slug() {
  std::time_t now = std::time(nullptr);
  struct tm lt{};
  localtime_r(&now, &lt);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
                lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                lt.tm_hour, lt.tm_min, lt.tm_sec);
  return buf;
}

} // namespace

void configure(const std::filesystem::path& crash_dir,
               const std::string& product_name,
               const std::string& engine_info,
               const std::string& main_exe) {
  if (const char* env_dir = std::getenv("URN_CRASH_DIR"); env_dir && *env_dir) {
    g_crash_dir = env_dir;
  } else {
    g_crash_dir = crash_dir;
  }
  g_product_name = product_name;
  g_engine_info  = engine_info;
  g_main_exe     = main_exe;
  std::error_code ec;
  std::filesystem::create_directories(g_crash_dir, ec);
}

void record_log_line(const char* line) {
  if (!line) return;
  if (g_ring_mtx.try_lock()) {
    g_ring[g_ring_head] = line;
    g_ring_head = (g_ring_head + 1) % kRingCapacity;
    if (g_ring_count < kRingCapacity) ++g_ring_count;
    g_ring_mtx.unlock();
  }
}

std::filesystem::path write_crash_report(const CrashContext& ctx) {
  auto& rt = win32::Runtime::instance();
  std::ostringstream out;

  out << "====================================================================\n";
  out << "URN CRASH REPORT\n";
  out << "====================================================================\n";
  out << "Kind       : " << ctx.kind << "\n";
  out << "Summary    : " << ctx.summary << "\n";
  out << "Game       : " << g_product_name << " (" << g_main_exe << ")\n";
  out << "Engine     : " << g_engine_info << "\n";
#if defined(URN_HOST_X86_64)
  out << "Host Arch  : x86_64 (native Win64 PE backend)\n";
#elif defined(URN_HOST_ARM64)
  out << "Host Arch  : arm64 (JIT backend)\n";
#else
  out << "Host Arch  : unknown\n";
#endif
  out << "PID / TID  : " << getpid() << " / " << syscall(SYS_gettid) << "\n";
  auto* teb = cpu::try_current_teb();
  out << "LastError  : " << (teb ? teb->LastErrorValue : 0u) << (teb ? "" : " (host thread)") << "\n";

  if (ctx.regs.valid) {
    char line[1024];
    std::string loc = rt.format_guest_address(ctx.regs.rip);
    if (!rt.find_module_containing_address(ctx.regs.rip)) {
      Dl_info dli{};
      if (dladdr(reinterpret_cast<void*>(ctx.regs.rip), &dli)) {
        char hbuf[256];
        auto foff = ctx.regs.rip - reinterpret_cast<uintptr_t>(dli.dli_fbase);
        if (dli.dli_sname) {
          std::snprintf(hbuf, sizeof(hbuf), "%s+0x%llx (%s+0x%llx)",
                        dli.dli_sname,
                        static_cast<unsigned long long>(ctx.regs.rip - reinterpret_cast<uintptr_t>(dli.dli_saddr)),
                        dli.dli_fname ? dli.dli_fname : "host",
                        static_cast<unsigned long long>(foff));
        } else if (dli.dli_fname) {
          std::snprintf(hbuf, sizeof(hbuf), "%s+0x%llx",
                        dli.dli_fname, static_cast<unsigned long long>(foff));
        }
        if (dli.dli_sname || dli.dli_fname) loc = hbuf;
      }
    }
    std::snprintf(line, sizeof(line),
                  "\n--- CPU Registers ---\n"
                  "RIP = 0x%016llx (%s)\n"
                  "RSP = 0x%016llx   RBP = 0x%016llx   EFLAGS = 0x%08llx\n"
                  "RAX = 0x%016llx   RBX = 0x%016llx   RCX = 0x%016llx   RDX = 0x%016llx\n"
                  "RSI = 0x%016llx   RDI = 0x%016llx   R8  = 0x%016llx   R9  = 0x%016llx\n"
                  "R10 = 0x%016llx   R11 = 0x%016llx   R12 = 0x%016llx   R13 = 0x%016llx\n"
                  "R14 = 0x%016llx   R15 = 0x%016llx\n"
                  "FaultAddr = 0x%016llx (si_code=%d)\n",
                  static_cast<unsigned long long>(ctx.regs.rip), loc.c_str(),
                  static_cast<unsigned long long>(ctx.regs.rsp),
                  static_cast<unsigned long long>(ctx.regs.rbp),
                  static_cast<unsigned long long>(ctx.regs.eflags),
                  static_cast<unsigned long long>(ctx.regs.rax),
                  static_cast<unsigned long long>(ctx.regs.rbx),
                  static_cast<unsigned long long>(ctx.regs.rcx),
                  static_cast<unsigned long long>(ctx.regs.rdx),
                  static_cast<unsigned long long>(ctx.regs.rsi),
                  static_cast<unsigned long long>(ctx.regs.rdi),
                  static_cast<unsigned long long>(ctx.regs.r8),
                  static_cast<unsigned long long>(ctx.regs.r9),
                  static_cast<unsigned long long>(ctx.regs.r10),
                  static_cast<unsigned long long>(ctx.regs.r11),
                  static_cast<unsigned long long>(ctx.regs.r12),
                  static_cast<unsigned long long>(ctx.regs.r13),
                  static_cast<unsigned long long>(ctx.regs.r14),
                  static_cast<unsigned long long>(ctx.regs.r15),
                  static_cast<unsigned long long>(ctx.regs.fault_addr),
                  ctx.regs.si_code);
    out << line;

    // Dump 16 bytes at RIP if inside a loaded PE module or < 2 GB lowmem32 heap
    if (rt.find_module_containing_address(ctx.regs.rip) ||
        (ctx.regs.rip >= 0x100000ULL && ctx.regs.rip < 0x7FFF0000ULL)) {
      out << "Code @ RIP :";
      const auto* code = reinterpret_cast<const uint8_t*>(ctx.regs.rip);
      for (int i = 0; i < 16; ++i) {
        char hx[8];
        std::snprintf(hx, sizeof(hx), " %02x", code[i]);
        out << hx;
      }
      out << "\n";
    }

    // Unwound Win64 .pdata/.xdata stack trace
    auto frames = cpu::capture_guest_stack_frames(ctx.regs.rip, ctx.regs.rsp, 32);
    if (!frames.empty()) {
      out << "\n--- Unwound Win64 Call Stack (" << frames.size() << " frames) ---\n";
      for (size_t i = 0; i < frames.size(); ++i) {
        char fl[256];
        std::snprintf(fl, sizeof(fl), "  #%02zu  0x%016llx  %s\n",
                      i, static_cast<unsigned long long>(frames[i]),
                      rt.format_guest_address(frames[i]).c_str());
        out << fl;
      }
    }
#ifndef __ANDROID__
    if (frames.size() <= 2) {
      void* hbt[24]{};
      int hn = ::backtrace(hbt, 24);
      if (hn > 0) {
        out << "\n--- Host ELF Backtrace (" << hn << " frames) ---\n";
        char** syms = ::backtrace_symbols(hbt, hn);
        for (int i = 0; i < hn; ++i) {
          out << "  #" << (i < 10 ? "0" : "") << i << "  "
              << (syms ? syms[i] : "?") << "\n";
        }
        std::free(syms);
      }
    }
#endif

    // Raw stack scan fallback (helpful if RSP crossed a host thunk)
    if (ctx.regs.rsp > 0x10000 && (ctx.regs.rsp & 7) == 0) {
      out << "\n--- Stack Return Candidates ---\n";
      if (ctx.regs.rip < 0x100000000ULL) {
        auto safe_read_u32 = [](uintptr_t addr, uint32_t* dst) -> bool {
          if (addr < 0x10000u || (addr & 3u) != 0) return false;
          struct iovec loc{dst, sizeof(uint32_t)};
          struct iovec rem{reinterpret_cast<void*>(addr), sizeof(uint32_t)};
          return process_vm_readv(getpid(), &loc, 1, &rem, 1, 0) == static_cast<ssize_t>(sizeof(uint32_t));
        };
        uint32_t bp = static_cast<uint32_t>(ctx.regs.rbp);
        for (int f = 0; f < 16 && bp >= 0x10000u && bp < 0x7FFF0000u; ++f) {
          uint32_t next_bp = 0, ret_ip = 0;
          if (!safe_read_u32(bp, &next_bp) || !safe_read_u32(bp + 4, &ret_ip)) break;
          char fl[256];
          std::snprintf(fl, sizeof(fl), "  [EBP#%02d] ebp=0x%08x ret=0x%08x %s\n",
                        f, bp, ret_ip, rt.format_guest_address(ret_ip).c_str());
          out << fl;
          if (next_bp <= bp || next_bp - bp > 0x100000u) break;
          bp = next_bp;
        }
        int printed = 0;
        for (int i = 0; i < 384 && printed < 20; ++i) {
          uint32_t cand = 0;
          if (!safe_read_u32(static_cast<uintptr_t>(ctx.regs.rsp) + static_cast<size_t>(i) * 4, &cand)) break;
          if (cand >= 0x400000u && rt.find_module_containing_address(cand)) {
            char sl[256];
            std::snprintf(sl, sizeof(sl), "  [ESP+0x%03x]  0x%08x  %s\n",
                          i * 4, cand, rt.format_guest_address(cand).c_str());
            out << sl;
            ++printed;
          }
        }
      } else {
        const auto* sp = reinterpret_cast<const uint64_t*>(ctx.regs.rsp);
        int printed = 0;
        for (int i = 0; i < 96 && printed < 12; ++i) {
          uint64_t cand = sp[i];
          if (rt.find_module_containing_address(cand)) {
            char sl[256];
            std::snprintf(sl, sizeof(sl), "  [RSP+0x%03x]  0x%016llx  %s\n",
                          i * 8, static_cast<unsigned long long>(cand),
                          rt.format_guest_address(cand).c_str());
            out << sl;
            ++printed;
          }
        }
      }
    }
  }

  // Loaded PE module memory map
  out << "\n--- Loaded PE Modules ---\n";
  for (const auto& line : rt.format_loaded_modules()) {
    out << "  " << line << "\n";
  }

  // Recent log ring buffer
  out << "\n--- Recent Runtime Log (last " << g_ring_count << " lines) ---\n";
  if (g_ring_mtx.try_lock()) {
    size_t start = (g_ring_head + kRingCapacity - g_ring_count) % kRingCapacity;
    for (size_t i = 0; i < g_ring_count; ++i) {
      out << "  " << g_ring[(start + i) % kRingCapacity] << "\n";
    }
    g_ring_mtx.unlock();
  }
  out << "====================================================================\n";

  std::string report = out.str();
  std::fwrite(report.data(), 1, report.size(), stderr);
  std::fflush(stderr);

  std::filesystem::path saved_path;
  if (!g_crash_dir.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(g_crash_dir, ec);
    saved_path = g_crash_dir / ("crash_" + timestamp_slug() + "_" + std::to_string(getpid()) + ".txt");
    std::ofstream f(saved_path, std::ios::out | std::ios::trunc);
    if (f) {
      f << report;
      f.flush();
      std::fprintf(stderr, "[URN] Full crash report written to: %s\n", saved_path.string().c_str());
    }
  }
  return saved_path;
}

} // namespace urn::crash
