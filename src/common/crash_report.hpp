#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace urn::crash {

struct RegisterSnapshot {
  bool valid = false;
  uint64_t rip = 0, rsp = 0, rbp = 0;
  uint64_t rax = 0, rbx = 0, rcx = 0, rdx = 0;
  uint64_t rsi = 0, rdi = 0;
  uint64_t r8 = 0, r9 = 0, r10 = 0, r11 = 0;
  uint64_t r12 = 0, r13 = 0, r14 = 0, r15 = 0;
  uint64_t eflags = 0;
  uint64_t fault_addr = 0;
  int32_t  si_code = 0;
};

struct CrashContext {
  std::string kind;    // e.g. "SIGNAL SIGSEGV", "UNIMPLEMENTED_API", "UNHANDLED_WIN64_EXCEPTION"
  std::string summary; // human-readable 1-line summary
  RegisterSnapshot regs;
};

// Sets metadata and crash output directory (<save_root>/crashes) once the game profile is loaded.
void configure(const std::filesystem::path& crash_dir,
               const std::string& product_name,
               const std::string& engine_info,
               const std::string& main_exe);

// Appends a formatted log line into the bounded in-memory ring buffer (called by urn::log).
void record_log_line(const char* line);

// Writes a full crash report to stderr AND `<crash_dir>/crash_<timestamp>.txt`, returning the file path.
std::filesystem::path write_crash_report(const CrashContext& ctx);

} // namespace urn::crash
