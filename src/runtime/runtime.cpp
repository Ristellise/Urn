#include "runtime/runtime.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/wow32_bridge.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "redist/redist_manager.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace urn::win32 {

bool try_read_guest_hooked_nt_file(std::string_view win_path, std::vector<uint8_t>* out_bytes);

namespace {

#if defined(URN_HOST_X86_64)
// Called by the 10-byte per-stub trampoline with stub_id in RAX!
// Notice how Win64 caller passed:
//   RCX = arg1, RDX = arg2, R8 = arg3, R9 = arg4, [RSP] = return RIP!
// Because our assembly bridge uses SysV C++ helper, it shuffles registers cleanly
// and preserves Win64 non-volatile registers (RBX, RBP, RDI, RSI, R12-R15, XMM6-XMM15).
extern "C" uint64_t urn_win64_stub_dispatch_c(uint32_t stub_id,
                                              uint64_t ret_rip,
                                              uint64_t arg1_rcx,
                                              uint64_t arg2_rdx,
                                              uint64_t arg3_r8,
                                              uint64_t arg4_r9) {
  return Runtime::instance().handle_stub_call(stub_id, ret_rip, arg1_rcx, arg2_rdx, arg3_r8, arg4_r9);
}

extern "C" void urn_win64_stub_common_entry();
__asm__(
  ".text\n"
  ".global urn_win64_stub_common_entry\n"
  ".type urn_win64_stub_common_entry, @function\n"
  "urn_win64_stub_common_entry:\n"
  // At entry from per-stub `mov eax, imm32; jmp rel32`:
  //   EAX   = stub_id
  //   [RSP] = guest return RIP (RSP is 16-byte misaligned by 8, just like any x86_64 call)
  //   RCX, RDX, R8, R9 = Win64 integer args 1..4
  // Save Win64 callee-saved GPRs that SysV considers volatile (RDI, RSI) + align stack!
  "  pushq %rbp\n"
  "  movq  %rsp, %rbp\n"
  "  pushq %rdi\n"
  "  pushq %rsi\n"
  "  subq  $176, %rsp\n" // 160 bytes for XMM6..XMM15 + 16 alignment
  "  movdqu %xmm6,   0(%rsp)\n"
  "  movdqu %xmm7,  16(%rsp)\n"
  "  movdqu %xmm8,  32(%rsp)\n"
  "  movdqu %xmm9,  48(%rsp)\n"
  "  movdqu %xmm10, 64(%rsp)\n"
  "  movdqu %xmm11, 80(%rsp)\n"
  "  movdqu %xmm12, 96(%rsp)\n"
  "  movdqu %xmm13, 112(%rsp)\n"
  "  movdqu %xmm14, 128(%rsp)\n"
  "  movdqu %xmm15, 144(%rsp)\n"
  // Shuffle into SysV ABI (RDI, RSI, RDX, RCX, R8, R9):
  //   arg1 (RDI) = EAX (stub_id)
  //   arg2 (RSI) = 8(%rbp) (guest return RIP)
  //   arg3 (RDX) = Win64 RCX
  //   arg4 (RCX) = Win64 RDX
  //   arg5 (R8)  = Win64 R8 (already in R8!)
  //   arg6 (R9)  = Win64 R9 (already in R9!)
  "  movq  %rcx, %r10\n"
  "  movq  %rdx, %rcx\n"
  "  movq  %r10, %rdx\n"
  "  movl  %eax, %edi\n"
  "  movq  8(%rbp), %rsi\n"
  "  call  urn_win64_stub_dispatch_c\n"
  "  movdqu   0(%rsp), %xmm6\n"
  "  movdqu  16(%rsp), %xmm7\n"
  "  movdqu  32(%rsp), %xmm8\n"
  "  movdqu  48(%rsp), %xmm9\n"
  "  movdqu  64(%rsp), %xmm10\n"
  "  movdqu  80(%rsp), %xmm11\n"
  "  movdqu  96(%rsp), %xmm12\n"
  "  movdqu 112(%rsp), %xmm13\n"
  "  movdqu 128(%rsp), %xmm14\n"
  "  movdqu 144(%rsp), %xmm15\n"
  "  addq  $176, %rsp\n"
  "  popq  %rsi\n"
  "  popq  %rdi\n"
  "  popq  %rbp\n"
  "  retq\n"
);
#endif

using Win64DllMainFn  = int32_t (URN_MS_ABI *)(void* hinstDLL, uint32_t fdwReason, void* lpvReserved);
using Win64TlsCbFn    = void    (URN_MS_ABI *)(void* DllHandle, uint32_t Reason, void* Reserved);

constexpr uint32_t kDllProcessAttach = 1;
constexpr uint32_t kDllThreadAttach  = 2;
constexpr uint32_t kDllThreadDetach  = 3;

} // namespace

Runtime& Runtime::instance() {
  static Runtime rt;
  return rt;
}

void Runtime::init(const std::filesystem::path& game_dir,
                   const std::filesystem::path& save_dir,
                   const std::string& company,
                   const std::string& product,
                   const std::filesystem::path& main_exe_path,
                   bool is_32bit) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  is_32bit_process_ = is_32bit;
  vfs.init(game_dir, save_dir, company, product);

  std::string exe_win = vfs.to_win_path(main_exe_path);
  cmdline_utf8_ = "\"" + exe_win + "\"";
  cmdline_utf16_ = utf::utf8_to_utf16(cmdline_utf8_);

  // Allocate executable trampoline slab near low 32-bit/RIP-reachable space if needed,
  // or use 16-byte absolute indirect jump so distance to `urn_win64_stub_common_entry` never matters!
  if (!stub_exec_page_) {
    stub_exec_capacity_ = 256 * 1024; // room for 16,384 unique Win32 stub trampolines
    void* p = mmap(nullptr, stub_exec_capacity_,
                   PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      URN_ERROR("win32", "Failed to allocate RWX stub trampoline arena!");
      std::abort();
    }
    stub_exec_page_ = static_cast<uint8_t*>(p);
  }

  register_kernel32_apis(*this);
  register_misc_apis(*this);

  // Core OS DLLs are always loaded in every Win32 process (so GetModuleHandleW works immediately)
  for (const char* core_dll : {"ntdll.dll", "kernel32.dll", "kernelbase.dll",
                               "user32.dll", "gdi32.dll", "advapi32.dll",
                               "ole32.dll", "shell32.dll", "ws2_32.dll"}) {
    ensure_synthetic_dll(normalize_dll_key(core_dll));
  }
  if (is_32bit_process_) {
    init_wow32_bridge(*this);
  }
}

void Runtime::init_for_audit() {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  if (api_table_.empty()) {
    register_kernel32_apis(*this);
    register_misc_apis(*this);
  }
}

ApiStatus Runtime::query_api_status(std::string_view dll_name, std::string_view func_name) const {
  std::string key = normalize_dll_key(dll_name);
  std::string sym(func_name);
  if (auto dit = api_table_.find(key); dit != api_table_.end()) {
    if (dit->second.find(sym) != dit->second.end()) {
      return ApiStatus::Implemented;
    }
  }
  if (auto sit = soft_stubs_.find(key); sit != soft_stubs_.end()) {
    if (sit->second.find(sym) != sit->second.end()) {
      return ApiStatus::SoftStub;
    }
  }
  return ApiStatus::Missing;
}

bool Runtime::has_dll_handler(std::string_view dll_name) const {
  std::string key = normalize_dll_key(dll_name);
  return api_table_.contains(key) || soft_stubs_.contains(key);
}

std::vector<std::pair<std::string, std::string>> Runtime::list_registered_apis() const {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& [dll, funcs] : api_table_) {
    for (const auto& [fn, _] : funcs) {
      out.emplace_back(dll, fn);
    }
  }
  return out;
}

std::string Runtime::normalize_dll_key(std::string_view raw_name) const {
  std::string s(raw_name);
  for (char& c : s) {
    if (c == '/') c = '\\';
  }
  auto pos = s.find_last_of('\\');
  if (pos != std::string::npos) {
    s = s.substr(pos + 1);
  }
  s = utf::ascii_lower(s);
  if (!s.ends_with(".dll") && !s.ends_with(".exe") && !s.ends_with(".drv")) {
    s += ".dll";
  }
  // Route Windows API-set forwarder contracts (`api-ms-win-core-synch-l1-2-0.dll`, etc.) cleanly to kernel32/ucrtbase
  if (s.starts_with("api-ms-win-core-winrt") || s.starts_with("api-ms-win-core-com")) {
    return "combase.dll";
  }
  if (s.starts_with("api-ms-win-shcore-")) {
    return "shcore.dll";
  }
  if (s.starts_with("api-ms-win-downlevel-shell32-")) return "shell32.dll";
  if (s.starts_with("api-ms-win-downlevel-shlwapi-")) return "shlwapi.dll";
  if (s.starts_with("api-ms-win-downlevel-advapi32-")) return "advapi32.dll";
  if (s.starts_with("api-ms-win-downlevel-user32-")) return "user32.dll";
  if (s.starts_with("api-ms-win-downlevel-ole32-")) return "ole32.dll";
  if (s.starts_with("api-ms-win-downlevel-version-")) return "version.dll";
  if (s.starts_with("api-ms-win-core-")) {
    return "kernel32.dll";
  }
  if (s.starts_with("api-ms-win-crt-")) {
    return "ucrtbase.dll";
  }
  if (s == "kernelbase.dll") {
    return "kernel32.dll";
  }
  if (s == "wsock32.dll") {
    return "ws2_32.dll";
  }
  if (s == "shfolder.dll") {
    return "shell32.dll";
  }
  return s;
}

void Runtime::register_api(std::string_view dll_name, std::string_view func_name, void* fn_ptr) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  api_table_[key][std::string(func_name)] = fn_ptr;
  host_api_table_[key][std::string(func_name)] = fn_ptr;
}

void Runtime::register_api_marshaled(std::string_view dll_name,
                                     std::string_view func_name,
                                     void* fn_ptr,
                                     cpu::Win64MarshalFn marshaler) {
  static const auto is_leaf_no_seh_api = [](std::string_view fn) -> bool {
    return fn == "EnterCriticalSection" || fn == "LeaveCriticalSection" || fn == "TryEnterCriticalSection" ||
           fn == "RtlEnterCriticalSection" || fn == "RtlLeaveCriticalSection" || fn == "RtlTryEnterCriticalSection" ||
           fn == "AcquireSRWLockExclusive" || fn == "ReleaseSRWLockExclusive" ||
           fn == "AcquireSRWLockShared" || fn == "ReleaseSRWLockShared" ||
           fn == "TlsGetValue" || fn == "TlsSetValue" || fn == "FlsGetValue" || fn == "FlsSetValue" ||
           fn == "GetLastError" || fn == "SetLastError" || fn == "GetCurrentThreadId" || fn == "GetCurrentProcessId" ||
           fn == "QueryPerformanceCounter" || fn == "QueryPerformanceFrequency" ||
           fn == "GetTickCount" || fn == "GetTickCount64" || fn == "GetSystemTimeAsFileTime" || fn == "timeGetTime" ||
           fn == "HeapAlloc" || fn == "HeapFree" || fn == "HeapReAlloc" || fn == "HeapSize" ||
           fn == "RtlAllocateHeap" || fn == "RtlFreeHeap" || fn == "RtlReAllocateHeap" ||
           fn == "WaitForSingleObject" || fn == "WaitForSingleObjectEx" || fn == "WaitForMultipleObjects" ||
           fn == "WaitOnAddress" || fn == "WakeByAddressSingle" || fn == "WakeByAddressAll" ||
           fn == "SetEvent" || fn == "ResetEvent" || fn == "ReleaseSemaphore" || fn == "Sleep" || fn == "SwitchToThread" ||
           fn == "SleepConditionVariableCS" || fn == "SleepConditionVariableSRW" ||
           fn == "WakeConditionVariable" || fn == "WakeAllConditionVariable" ||
           fn == "ReadFile" || fn == "WriteFile" || fn == "SetFilePointer" || fn == "SetFilePointerEx" || fn == "CloseHandle" ||
           fn == "EncodePointer" || fn == "DecodePointer" || fn == "GetAsyncKeyState" || fn == "GetKeyState";
  };
  std::string dll_s(dll_name);
  std::string fn_s(func_name);
  void* guest_callable = cpu::backend().alloc_host64_thunk(
      fn_ptr, marshaler, !is_leaf_no_seh_api(func_name), dll_s.c_str(), fn_s.c_str());
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  api_table_[key][std::string(func_name)] = guest_callable ? guest_callable : fn_ptr;
  host_api_table_[key][std::string(func_name)] = fn_ptr;
}

void* Runtime::get_host_proc_address(std::string_view dll_name, std::string_view func_name) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  if (auto dit = host_api_table_.find(key); dit != host_api_table_.end()) {
    if (auto fit = dit->second.find(std::string(func_name)); fit != dit->second.end()) {
      return fit->second;
    }
  }
  return nullptr;
}

void* Runtime::get_guest_proc_address(std::string_view dll_name, std::string_view func_name) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  if (auto dit = api_table_.find(key); dit != api_table_.end()) {
    if (auto fit = dit->second.find(std::string(func_name)); fit != dit->second.end()) {
      return fit->second;
    }
  }
  return nullptr;
}

void Runtime::register_soft_stub(std::string_view dll_name,
                                 std::string_view func_name,
                                 StubBehavior behavior) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  soft_stubs_[key][std::string(func_name)] = behavior;
}

void Runtime::register_data_api(std::string_view dll_name,
                                std::string_view func_name,
                                void* storage) {
  if (!storage) return;
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  api_table_[key][std::string(func_name)] = storage;
}

void Runtime::register_forced_builtin_dll(std::string_view dll_name) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  forced_builtin_dlls_.insert(normalize_dll_key(dll_name));
}

void Runtime::set_synthetic_dll_image(std::string_view dll_name, uint8_t* base, size_t size) {
  if (!base || size == 0) return;
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::string key = normalize_dll_key(dll_name);
  pe::LoadedModule* mod = ensure_synthetic_dll(key);
  if (mod->base && mod->base != base) {
    modules_by_base_.erase(mod->base);
  }
  mod->base = base;
  mod->mapped_size = size;
  modules_by_base_[base] = mod;
}

pe::LoadedModule* Runtime::ensure_synthetic_dll(const std::string& dll_lower) {
  if (auto it = modules_by_name_.find(dll_lower); it != modules_by_name_.end()) {
    return it->second;
  }
  auto mod = std::make_unique<pe::LoadedModule>();
  mod->is_synthetic = true;
  mod->is_dll = true;
  mod->dll_main_called = true;
  mod->name = dll_lower;
  mod->name_lower = dll_lower;
  mod->win_path = "C:\\Windows\\System32\\" + dll_lower;
  // Give each synthetic DLL a distinct non-null fake HMODULE page so GetModuleHandleW != NULL
  void* fake_base = is_32bit_process_
      ? alloc_low32_pages(4096, 0, PROT_READ | PROT_WRITE)
      : mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  mod->base = static_cast<uint8_t*>(fake_base);
  mod->mapped_size = 4096;
  // Write MZ signature at base just in case guest checks *(uint16_t*)hModule == 'MZ'
  mod->base[0] = 'M';
  mod->base[1] = 'Z';

  pe::LoadedModule* raw = mod.get();
  modules_by_name_[dll_lower] = raw;
  modules_by_base_[raw->base] = raw;
  modules_.push_back(std::move(mod));
  return raw;
}

void* Runtime::create_stub_trampoline(const std::string& dll_lower,
                                      const std::string& func_name,
                                      StubBehavior behavior) {
  std::string cache_key = dll_lower + "!" + func_name;
  if (auto it = stub_cache_.find(cache_key); it != stub_cache_.end()) {
    return it->second;
  }

#if defined(URN_HOST_X86_64)
  if (stub_exec_used_ + 24 > stub_exec_capacity_) {
    URN_ERROR("win32", "Exhausted stub trampoline arena!");
    std::abort();
  }
  uint32_t id = static_cast<uint32_t>(stub_records_.size());
  stub_records_.push_back(StubRecord{dll_lower, func_name, behavior, 0});

  // 16-byte position-independent x86_64 stub:
  //   B8 <id32>                 mov eax, id32        (5 bytes)
  //   FF 25 02 00 00 00         jmp qword [rip + 2]  (6 bytes)
  //   90 90                     nop; nop             (2 bytes -> 8-byte align target)
  //   <64-bit addr of urn_win64_stub_common_entry>   (8 bytes)
  uint8_t* code = stub_exec_page_ + stub_exec_used_;
  stub_exec_used_ += 24;

  code[0] = 0xB8;
  std::memcpy(code + 1, &id, 4);
  code[5] = 0xFF;
  code[6] = 0x25;
  uint32_t disp = 1; // rip is at code+11, target qword at code+12 -> disp = 1
  std::memcpy(code + 7, &disp, 4);
  code[11] = 0x90;
  uint64_t target = reinterpret_cast<uint64_t>(&urn_win64_stub_common_entry);
  std::memcpy(code + 12, &target, 8);

  stub_cache_[cache_key] = code;
  return code;
#else
  uint32_t id = static_cast<uint32_t>(stub_records_.size());
  stub_records_.push_back(StubRecord{dll_lower, func_name, behavior, 0});
  void* thunk = cpu::backend().alloc_host64_thunk(
      reinterpret_cast<void*>(static_cast<uintptr_t>(id)),
      [](void* tag, const cpu::Win64CallFrame& in, cpu::Win64CallRet& out) {
        uint32_t sid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tag));
        uint64_t ret_rip = in.stack ? *(in.stack - 5) : 0;
        out.rax = Runtime::instance().handle_stub_call(sid, ret_rip, in.gpr[0], in.gpr[1], in.gpr[2], in.gpr[3]);
      });
  stub_cache_[cache_key] = thunk;
  return thunk;
#endif
}

uint64_t Runtime::handle_stub_call(uint32_t stub_id,
                                   uint64_t ret_rip,
                                   uint64_t rcx,
                                   uint64_t rdx,
                                   uint64_t r8,
                                   uint64_t r9) {
  StubRecord rec;
  uint32_t count = 0;
  {
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    if (stub_id >= stub_records_.size()) {
      URN_ERROR("stub", "Invalid stub_id %u from RIP=0x%llx",
                stub_id, static_cast<unsigned long long>(ret_rip));
      std::_Exit(2);
    }
    auto& r = stub_records_[stub_id];
    count = ++r.call_count;
    rec = r;
  }

  std::string caller = format_guest_address(ret_rip);
  if (rec.behavior == StubBehavior::ReturnZero || rec.behavior == StubBehavior::ReturnOne) {
    uint64_t ret_val = (rec.behavior == StubBehavior::ReturnOne) ? 1ULL : 0ULL;
    if (count <= 3) {
      URN_WARN("stub", "%s!%s -> %llu (called from %s, rcx=0x%llx, rdx=0x%llx)",
               rec.dll_name.c_str(), rec.func_name.c_str(),
               static_cast<unsigned long long>(ret_val),
               caller.c_str(),
               static_cast<unsigned long long>(rcx),
               static_cast<unsigned long long>(rdx));
    }
    return ret_val;
  }

  URN_ERROR("UNIMPL",
            "%s!%s called from %s (RIP=0x%llx)\n"
            "         Args: RCX=0x%llx  RDX=0x%llx  R8=0x%llx  R9=0x%llx",
            rec.dll_name.c_str(), rec.func_name.c_str(),
            caller.c_str(), static_cast<unsigned long long>(ret_rip),
            static_cast<unsigned long long>(rcx),
            static_cast<unsigned long long>(rdx),
            static_cast<unsigned long long>(r8),
            static_cast<unsigned long long>(r9));
  crash::CrashContext cctx;
  cctx.kind = "UNIMPLEMENTED_API";
  cctx.summary = rec.dll_name + "!" + rec.func_name + " called from " + caller;
  cctx.regs.valid = true;
  cctx.regs.rip = ret_rip;
  cctx.regs.rcx = rcx; cctx.regs.rdx = rdx; cctx.regs.r8 = r8; cctx.regs.r9 = r9;
  crash::write_crash_report(cctx);
  std::_Exit(42);
}

pe::LoadedModule* Runtime::find_loaded_module(std::string_view name_or_path) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  if (name_or_path.empty()) {
    return main_module_;
  }
  std::string key = normalize_dll_key(name_or_path);
  if (auto it = modules_by_name_.find(key); it != modules_by_name_.end()) {
    return it->second;
  }
  return nullptr;
}

pe::LoadedModule* Runtime::find_module_by_handle(void* hmodule) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  if (!hmodule) {
    return main_module_;
  }
  if (auto it = modules_by_base_.find(hmodule); it != modules_by_base_.end()) {
    return it->second;
  }
  return nullptr;
}

std::vector<pe::LoadedModule*> Runtime::list_loaded_modules() {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  std::vector<pe::LoadedModule*> out;
  out.reserve(modules_.size());
  for (const auto& m : modules_) {
    if (m && m->base) out.push_back(m.get());
  }
  return out;
}

pe::LoadedModule* Runtime::find_module_containing_address(uint64_t addr) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  for (const auto& m : modules_) {
    uint64_t lo = reinterpret_cast<uint64_t>(m->base);
    uint64_t hi = lo + m->mapped_size;
    if (addr >= lo && addr < hi) {
      return m.get();
    }
  }
  return nullptr;
}

std::string Runtime::format_guest_address(uint64_t addr) {
  auto* m = find_module_containing_address(addr);
  if (!m) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(addr));
    return buf;
  }
  uint64_t rva = addr - reinterpret_cast<uint64_t>(m->base);
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s+0x%llx", m->name.c_str(), static_cast<unsigned long long>(rva));
  return buf;
}

std::vector<std::string> Runtime::format_loaded_modules() {
  std::vector<std::string> out;
  if (!mtx_.try_lock()) return out;
  for (const auto& m : modules_) {
    if (m->is_synthetic) continue;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "0x%016llx .. 0x%016llx  (%6.2f MB, pdata=%6zu)  %s",
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(m->base)),
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(m->base) + m->mapped_size),
                  static_cast<double>(m->mapped_size) / (1024.0 * 1024.0),
                  m->pdata.size(),
                  m->name.c_str());
    out.emplace_back(buf);
  }
  mtx_.unlock();
  return out;
}

void* Runtime::get_proc_address(pe::LoadedModule* mod,
                                std::string_view func_name,
                                uint16_t ordinal,
                                bool by_ordinal,
                                bool allow_stub) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  if (!mod) return nullptr;

  std::string sym_name = by_ordinal ? ("ord_" + std::to_string(ordinal)) : std::string(func_name);

  // 1. Check host Win32 shim override table first (even for real DLLs if we ever hook an export)
  if (auto dit = api_table_.find(mod->name_lower); dit != api_table_.end()) {
    if (auto fit = dit->second.find(sym_name); fit != dit->second.end()) {
      return fit->second;
    }
  }

  // 2. If real PE module, check its PE Export Directory
  if (!mod->is_synthetic) {
    if (by_ordinal) {
      if (auto it = mod->exports_by_ordinal.find(ordinal); it != mod->exports_by_ordinal.end()) {
        return it->second;
      }
    } else {
      if (auto it = mod->exports_by_name.find(sym_name); it != mod->exports_by_name.end()) {
        return it->second;
      }
      // Check forwarded exports (e.g. "NTDLL.RtlEnterCriticalSection")
      for (const auto& exp : mod->meta.exports) {
        if (exp.name == sym_name && !exp.forwarder.empty()) {
          auto dot = exp.forwarder.find('.');
          if (dot != std::string::npos) {
            std::string fwd_dll = exp.forwarder.substr(0, dot) + ".dll";
            std::string fwd_fn  = exp.forwarder.substr(dot + 1);
            auto* target_mod = load_module(fwd_dll, true);
            return get_proc_address(target_mod, fwd_fn, 0, false, allow_stub);
          }
        }
      }
    }
  }

  // 3. Check soft-stub policies
  StubBehavior behavior = StubBehavior::AbortOnCall;
  bool has_soft = false;
  if (auto sit = soft_stubs_.find(mod->name_lower); sit != soft_stubs_.end()) {
    if (auto fit = sit->second.find(sym_name); fit != sit->second.end()) {
      behavior = fit->second;
      has_soft = true;
    }
  }

  if (allow_stub || has_soft) {
    return create_stub_trampoline(mod->name_lower, sym_name, behavior);
  }

  return nullptr;
}

void Runtime::init_thread_static_tls(cpu::Win64TEB* teb) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  if (!teb || !teb->ThreadLocalStoragePointer) return;

  auto* teb32 = is_32bit_process_ ? cpu::current_teb32() : nullptr;
  uint32_t* tls32_arr = (teb32 && teb32->ThreadLocalStoragePointer)
      ? reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(teb32->ThreadLocalStoragePointer))
      : nullptr;

  for (const auto& m : modules_) {
    if (!m->tls.present) continue;
    uint32_t slot = m->tls.slot_index;
    if (slot >= 256) continue;
    if (!is_32bit_process_ && teb->ThreadLocalStoragePointer[slot] != nullptr) continue;
    if (is_32bit_process_ && tls32_arr && tls32_arr[slot] != 0) continue;

    size_t raw_sz = 0;
    if (m->tls.raw_data_end_va > m->tls.raw_data_start_va) {
      raw_sz = static_cast<size_t>(m->tls.raw_data_end_va - m->tls.raw_data_start_va);
    }
    size_t total_sz = raw_sz + m->tls.zero_fill_size;
    if (total_sz == 0) total_sz = 16;

    uint8_t* block = is_32bit_process_
        ? static_cast<uint8_t*>(low32_calloc(1, total_sz))
        : new uint8_t[total_sz]();
    if (raw_sz > 0 && m->tls.raw_data_start_va != 0) {
      std::memcpy(block, reinterpret_cast<const void*>(m->tls.raw_data_start_va), raw_sz);
    }
    teb->ThreadLocalStoragePointer[slot] = block;
    if (tls32_arr) {
      tls32_arr[slot] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(block));
    }
  }
}

void Runtime::notify_thread_attach() {
  std::vector<pe::LoadedModule*> mods;
  {
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    mods.reserve(modules_.size());
    for (const auto& m : modules_) {
      if (!m->is_synthetic && m->dll_main_called) mods.push_back(m.get());
    }
  }
  for (pe::LoadedModule* mod : mods) {
    if (!mod->is_64bit) {
      if (!cpu::current_teb32()) continue;
      uint32_t b32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mod->base));
      if (mod->tls.present && mod->tls.callbacks_va != 0) {
        auto* cbs = reinterpret_cast<uint32_t*>(mod->tls.callbacks_va);
        for (size_t i = 0; cbs[i] != 0 && i < 64; ++i) {
          uint32_t args[3] = {b32, kDllThreadAttach, 0};
          cpu::call_guest32(cbs[i], args, 3);
        }
      }
      if (mod->is_dll && !mod->disable_thread_calls && mod->entry_rva != 0) {
        uint32_t args[3] = {b32, kDllThreadAttach, 0};
        cpu::call_guest32(b32 + mod->entry_rva, args, 3);
      }
      continue;
    }
    if (mod->tls.present && mod->tls.callbacks_va != 0) {
      auto* cb_list = reinterpret_cast<uint64_t*>(mod->tls.callbacks_va);
      for (size_t i = 0; cb_list[i] != 0 && i < 64; ++i) {
        cpu::backend().call_guest64(cb_list[i], reinterpret_cast<uint64_t>(mod->base), kDllThreadAttach, 0);
      }
    }
    if (mod->is_dll && !mod->disable_thread_calls && mod->entry_rva != 0) {
      cpu::backend().call_guest64(reinterpret_cast<uint64_t>(mod->base + mod->entry_rva),
                                  reinterpret_cast<uint64_t>(mod->base), kDllThreadAttach, 0);
    }
  }
}

void Runtime::notify_thread_detach() {
  std::vector<pe::LoadedModule*> mods;
  {
    std::lock_guard<std::recursive_mutex> lock(mtx_);
    mods.reserve(modules_.size());
    for (const auto& m : modules_) {
      if (!m->is_synthetic && m->dll_main_called) mods.push_back(m.get());
    }
  }
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) {
    pe::LoadedModule* mod = *it;
    if (!mod->is_64bit) {
      if (!cpu::current_teb32()) continue;
      uint32_t b32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mod->base));
      if (mod->tls.present && mod->tls.callbacks_va != 0) {
        auto* cbs = reinterpret_cast<uint32_t*>(mod->tls.callbacks_va);
        for (size_t i = 0; cbs[i] != 0 && i < 64; ++i) {
          uint32_t args[3] = {b32, kDllThreadDetach, 0};
          cpu::call_guest32(cbs[i], args, 3);
        }
      }
      if (mod->is_dll && !mod->disable_thread_calls && mod->entry_rva != 0) {
        uint32_t args[3] = {b32, kDllThreadDetach, 0};
        cpu::call_guest32(b32 + mod->entry_rva, args, 3);
      }
      continue;
    }
    if (mod->tls.present && mod->tls.callbacks_va != 0) {
      auto* cb_list = reinterpret_cast<uint64_t*>(mod->tls.callbacks_va);
      for (size_t i = 0; cb_list[i] != 0 && i < 64; ++i) {
        cpu::backend().call_guest64(cb_list[i], reinterpret_cast<uint64_t>(mod->base), kDllThreadDetach, 0);
      }
    }
    if (mod->is_dll && !mod->disable_thread_calls && mod->entry_rva != 0) {
      cpu::backend().call_guest64(reinterpret_cast<uint64_t>(mod->base + mod->entry_rva),
                                  reinterpret_cast<uint64_t>(mod->base), kDllThreadDetach, 0);
    }
  }
}

bool Runtime::initialize_module_tls_and_entry(pe::LoadedModule* mod) {
  if (!mod || mod->is_synthetic || mod->dll_main_called) {
    return true;
  }
  mod->dll_main_called = true;

  // Ensure static TLS block is ready on current thread before running TLS callbacks or DllMain
  auto* teb = cpu::current_teb();
  init_thread_static_tls(teb);

  if (!mod->is_64bit) {
    bool ok = run_pe32_module_entry(mod->base, mod->is_dll, mod->entry_rva,
                                    mod->tls.present ? static_cast<uint32_t>(mod->tls.callbacks_va) : 0u);
    // Flush JIT code cache in case DllMain modified executable pages during initialization.
    cpu::backend().flush_code_range(reinterpret_cast<uintptr_t>(mod->base), mod->mapped_size);
    return ok;
  }

  // Run static TLS callbacks if present
  if (mod->tls.present && mod->tls.callbacks_va != 0) {
    auto* cb_list = reinterpret_cast<uint64_t*>(mod->tls.callbacks_va);
    for (size_t i = 0; cb_list[i] != 0 && i < 64; ++i) {
      URN_INFO("loader", "Running TLS callback #%zu for %s", i, mod->name.c_str());
      cpu::backend().call_guest64(cb_list[i], reinterpret_cast<uint64_t>(mod->base), kDllProcessAttach, 0);
    }
  }

  // Run DllMain(hinstDLL, DLL_PROCESS_ATTACH, NULL) for DLLs
  if (mod->is_dll && mod->entry_rva != 0) {
    uint64_t entry_va = reinterpret_cast<uint64_t>(mod->base + mod->entry_rva);
    URN_INFO("loader", "Calling DllMain(DLL_PROCESS_ATTACH) for %s @ 0x%llx",
             mod->name.c_str(), static_cast<unsigned long long>(entry_va));
    int32_t ok = static_cast<int32_t>(cpu::backend().call_guest64(
        entry_va, reinterpret_cast<uint64_t>(mod->base), kDllProcessAttach, 0));
    URN_INFO("loader", "DllMain(%s) returned %d", mod->name.c_str(), ok);
    return ok != 0;
  }
  return true;
}

void Runtime::set_host_argv(int argc, char** argv) {
  host_argv_.clear();
  for (int i = 0; i < argc; ++i) host_argv_.emplace_back(argv[i]);
}

void Runtime::append_guest_args(const std::vector<std::string>& args) {
  if (args.empty()) return;
  for (const auto& a : args) {
    cmdline_utf8_.push_back(' ');
    bool need_quote = a.empty() || a.find_first_of(" \t\"") != std::string::npos;
    if (need_quote) cmdline_utf8_.push_back('"');
    for (char c : a) {
      if (c == '"') cmdline_utf8_.push_back('\\');
      cmdline_utf8_.push_back(c);
    }
    if (need_quote) cmdline_utf8_.push_back('"');
  }
  cmdline_utf16_ = utf::utf8_to_utf16(cmdline_utf8_);
}

void Runtime::set_dll_directory(const std::filesystem::path& dir) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  dll_dir_ = dir;
}

void Runtime::add_dll_directory(const std::filesystem::path& dir) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  if (!dir.empty()) extra_dll_dirs_.push_back(dir);
}

void Runtime::set_main_exe_override(const std::filesystem::path& host_exe, std::string_view win_name) {
  main_exe_override_ = host_exe;
  main_exe_override_win_name_ = std::string(win_name);
}

void Runtime::queue_chain_launch(const std::filesystem::path& host_exe, std::string_view win_name) {
  std::lock_guard<std::recursive_mutex> lock(mtx_);
  pending_chain_exe_ = host_exe;
  pending_chain_win_name_ = std::string(win_name);
}

[[noreturn]] void Runtime::exit_or_chain_launch(int code) {
#ifndef __ANDROID__
  const char* depth_s = std::getenv("URN_CHAIN_DEPTH");
  int depth = depth_s ? std::atoi(depth_s) : 0;
  if (!pending_chain_exe_.empty() && !host_argv_.empty() && depth < 4) {
    URN_INFO("run", "Chaining to child executable '%s' (%s, depth=%d)...",
             pending_chain_win_name_.c_str(), pending_chain_exe_.string().c_str(), depth + 1);
    setenv("URN_CHAIN_EXE", pending_chain_exe_.c_str(), 1);
    setenv("URN_CHAIN_NAME", pending_chain_win_name_.c_str(), 1);
    std::string nd = std::to_string(depth + 1);
    setenv("URN_CHAIN_DEPTH", nd.c_str(), 1);
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(host_argv_.size() + 1);
    for (auto& s : host_argv_) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);
    ::execv("/proc/self/exe", argv_ptrs.data());
  }
#endif
  std::_Exit(code);
}

pe::LoadedModule* Runtime::load_module(std::string_view name_or_path, bool run_dll_main) {
  std::unique_lock<std::recursive_mutex> lock(mtx_);

  std::string key = normalize_dll_key(name_or_path);
  if (auto it = modules_by_name_.find(key); it != modules_by_name_.end()) {
    pe::LoadedModule* existing = it->second;
    if (run_dll_main && !existing->dll_main_called) {
      lock.unlock();
      initialize_module_tls_and_entry(existing);
    }
    return existing;
  }

  // If this DLL is explicitly forced to use Urn's built-in implementation (e.g. Steam Condenser),
  // bypass any game-local DLL on disk.
  if (forced_builtin_dlls_.contains(key)) {
    URN_INFO("loader", "Intercepting '%s' -> Urn built-in condenser", key.c_str());
    return ensure_synthetic_dll(key);
  }

  // If we have registered host Win32 APIs for this DLL name (e.g. kernel32.dll, user32.dll, advapi32.dll),
  // prefer our synthetic Win32 OS module unless a real game-local DLL exists in the game folder!
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path candidate_host;

  // If the game folder ships a BepInEx Doorstop `winhttp.dll` proxy (`doorstop_config.ini`),
  // prefer Urn's built-in `winhttp.dll` unless URN_ENABLE_DOORSTOP=1 is explicitly set so
  // vanilla Unity games don't try to boot Desktop .NET CoreCLR (`coreclr.dll`) on Android/Linux.
  const char* env_ds = std::getenv("URN_ENABLE_DOORSTOP");
  if (key == "winhttp.dll" && !(env_ds && env_ds[0] == '1')) {
    fs::path ds_ini = vfs.to_host_path("C:\\Game\\doorstop_config.ini");
    if (fs::is_regular_file(ds_ini, ec)) {
      URN_INFO("loader", "Skipping Doorstop winhttp.dll proxy (set URN_ENABLE_DOORSTOP=1 to enable)");
      return ensure_synthetic_dll(key);
    }
  }

  // Search order:
  //   0. Chained main executable override (`URN_CHAIN_EXE`)
  //   1. Exact VFS path if path separators or drive letters were supplied
  //   2. Game root directory (<Game>/)
  //   3. Unity Plugins directory (<Game>/<Game>_Data/Plugins/x86_64/ and Plugins/)
  std::string win_path_override;
  if (!main_module_ && !main_exe_override_.empty() && fs::is_regular_file(main_exe_override_, ec)) {
    candidate_host = main_exe_override_;
    win_path_override = "C:\\Game\\" + (main_exe_override_win_name_.empty()
        ? main_exe_override_.filename().string() : main_exe_override_win_name_);
    main_exe_override_.clear();
  }
  if (candidate_host.empty() &&
      (name_or_path.find('\\') != std::string_view::npos ||
       name_or_path.find('/') != std::string_view::npos ||
       name_or_path.find(':') != std::string_view::npos)) {
    fs::path p = vfs.to_host_path(name_or_path);
    if (fs::is_regular_file(p, ec)) {
      candidate_host = p;
    } else {
      size_t last_sep = name_or_path.find_last_of("\\/:");
      std::string_view leaf = (last_sep == std::string_view::npos) ? name_or_path : name_or_path.substr(last_sep + 1);
      if (!leaf.empty() && leaf.find('.') == std::string_view::npos) {
        fs::path pdll = vfs.to_host_path(std::string(name_or_path) + ".dll");
        if (fs::is_regular_file(pdll, ec)) candidate_host = pdll;
      }
    }
  }

  if (candidate_host.empty()) {
    fs::path p1 = vfs.to_host_path("C:\\Game\\" + std::string(name_or_path));
    if (!fs::is_regular_file(p1, ec) && !std::string(name_or_path).ends_with(".dll")) {
      p1 = vfs.to_host_path("C:\\Game\\" + key);
    }
    if (fs::is_regular_file(p1, ec)) {
      candidate_host = p1;
    } else if (key.starts_with("lib") && key.size() > 7) {
      fs::path pl = vfs.to_host_path("C:\\Game\\" + key.substr(3));
      if (fs::is_regular_file(pl, ec)) candidate_host = pl;
    }
    if (candidate_host.empty() && !dll_dir_.empty()) {
      fs::path pd = dll_dir_ / key;
      if (fs::is_regular_file(pd, ec)) {
        candidate_host = pd;
      } else {
        fs::path pd2 = dll_dir_ / std::string(name_or_path);
        if (fs::is_regular_file(pd2, ec)) candidate_host = pd2;
      }
    }
    if (candidate_host.empty()) {
      for (const auto& ed : extra_dll_dirs_) {
        fs::path pd = ed / key;
        if (fs::is_regular_file(pd, ec)) { candidate_host = pd; break; }
      }
    }
    if (candidate_host.empty()) {
      if (fs::path pp = vfs.to_host_path("C:\\Game\\plugin\\" + key); fs::is_regular_file(pp, ec)) {
        candidate_host = pp;
      } else if (fs::path pd = vfs.to_host_path("C:\\Game\\DLL\\" + key); fs::is_regular_file(pd, ec)) {
        candidate_host = pd;
      } else if (!vfs.product_name.empty()) {
        fs::path p2 = vfs.to_host_path("C:\\Game\\" + vfs.product_name + "_Data\\Plugins\\x86_64\\" + key);
        if (fs::is_regular_file(p2, ec)) {
          candidate_host = p2;
        } else {
          fs::path p3 = vfs.to_host_path("C:\\Game\\" + vfs.product_name + "_Data\\Plugins\\" + key);
          if (fs::is_regular_file(p3, ec)) {
            candidate_host = p3;
          }
        }
      }
    }
  }

  // If not a game-supplied file on disk, treat as an OS / system DLL!
  if (candidate_host.empty()) {
    // Prefer bootstrapped VC++/UCRT redistributables (`ucrtbase.dll`, `vcruntime*`, `msvcp*`, `concrt*`)
    // when cached via urn-bootstrap, falling back to synthetic CRT shims when absent (e.g. Android).
    const bool prefer_redist = (key == "ucrtbase.dll" || key.starts_with("vcruntime") ||
                                key.starts_with("msvcp") || key.starts_with("concrt") ||
                                key.starts_with("vccorlib"));
    if (prefer_redist) {
      if (fs::path sys32_dll = urn::redist::resolve_sys32_dll(key, is_32bit_process_); !sys32_dll.empty()) {
        candidate_host = sys32_dll;
      }
    }
    if (candidate_host.empty() &&
        (api_table_.contains(key) || soft_stubs_.contains(key) ||
         (is_32bit_process_ && has_wow32_dll(key)))) {
      return ensure_synthetic_dll(key);
    }
    if (candidate_host.empty()) {
      if (fs::path sys32_dll = urn::redist::resolve_sys32_dll(key, is_32bit_process_); !sys32_dll.empty()) {
        candidate_host = sys32_dll;
      }
    }
  }

  if (candidate_host.empty()) {
    // Check if an in-process VFS bundler (PE64 or PE32) hooked `ntdll!ZwOpenFile`/`ZwCreateFile`.
    // Release Runtime::mtx_ before entering guest code!
    std::string probe_win = (name_or_path.find(':') != std::string_view::npos)
        ? std::string(name_or_path)
        : ("C:\\Game\\" + key);
    std::vector<uint8_t> vbytes;
    lock.unlock();
    bool got_vfile = try_read_guest_hooked_nt_file(probe_win, &vbytes);
    lock.lock();
    if (auto it = modules_by_name_.find(key); it != modules_by_name_.end()) {
      return it->second;
    }
    if (got_vfile && !vbytes.empty()) {
      fs::path vdir = vfs.save_root / "_temp" / "vdll";
      fs::create_directories(vdir, ec);
      fs::path vtmp = vdir / key;
      if (std::ofstream ofs(vtmp, std::ios::binary | std::ios::trunc); ofs.is_open()) {
        ofs.write(reinterpret_cast<const char*>(vbytes.data()), static_cast<std::streamsize>(vbytes.size()));
        ofs.close();
        candidate_host = vtmp;
      }
    }
  }

  if (candidate_host.empty()) {
    static std::unordered_map<std::string, bool> s_logged_missing_dlls;
    if (!s_logged_missing_dlls[key]) {
      s_logged_missing_dlls[key] = true;
      URN_INFO("loader", "LoadLibrary('%.*s') -> not found (returning NULL)",
               static_cast<int>(name_or_path.size()), name_or_path.data());
    }
    cpu::set_last_error(126); // ERROR_MOD_NOT_FOUND
    return nullptr;
  }

  std::string win_path = !win_path_override.empty() ? win_path_override : vfs.to_win_path(candidate_host);
  std::string err;
  auto mapped = pe::map_pe64_image(candidate_host, win_path, &err);
  if (!mapped) {
    URN_ERROR("loader", "Failed to map '%s': %s", candidate_host.string().c_str(), err.c_str());
    cpu::set_last_error(193); // ERROR_BAD_EXE_FORMAT
    return nullptr;
  }

  // Assign static TLS slot index and write it into guest module's `_tls_index` global BEFORE binding/running!
  if (mapped->tls.present) {
    uint32_t slot = next_tls_slot_++;
    mapped->tls.slot_index = slot;
    if (mapped->tls.index_va != 0) {
      std::memcpy(reinterpret_cast<void*>(mapped->tls.index_va), &slot, sizeof(uint32_t));
    }
  }

  pe::LoadedModule* raw = mapped.get();
  if (!raw->is_dll && !main_module_) {
    main_module_ = raw;
    cpu::init_process_peb(reinterpret_cast<uint64_t>(raw->base));
    if (!raw->is_64bit) {
      cpu::init_process_peb32(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(raw->base)));
    }
  }

  // Register in module table BEFORE resolving imports to break any circular DLL dependencies cleanly!
  modules_by_name_[raw->name_lower] = raw;
  modules_by_base_[raw->base] = raw;
  if (raw->name_lower.starts_with("mono")) {
    cpu::backend().notify_mono_loaded();
  }
  modules_.push_back(std::move(mapped));

  // Pure managed AnyCPU .NET assemblies carry PE32 (0x10B) headers with a dummy mscoree.dll import;
  // when mapped into a 64-bit CoreCLR process, skip native IAT binding & DllMain cleanly!
  if (!raw->is_64bit && main_module_ && !is_32bit_process_) {
    raw->dll_main_called = true;
    return raw;
  }

  // Load dependent PE modules first so pending_dll_init_ records them in post-order (dependencies before dependents)
  for (const auto& imp_mod : raw->meta.imports) {
    std::string dep_key = normalize_dll_key(imp_mod.dll_name_lower);
    pe::LoadedModule* dep = load_module(imp_mod.dll_name, false);
    if (!dep) {
      // Static import of an OS DLL we haven't added explicit entries for yet -> create synthetic OS container
      dep = ensure_synthetic_dll(dep_key);
    }
  }

  auto resolver = [&](const std::string& /*caller_mod*/,
                      const std::string& dll_lower,
                      const std::string& func_name,
                      uint16_t ordinal,
                      bool by_ordinal) -> void* {
    std::string dep_key = normalize_dll_key(dll_lower);
    pe::LoadedModule* dep = find_loaded_module(dep_key);
    if (!dep) dep = ensure_synthetic_dll(dep_key);
    if (!raw->is_64bit && dep->is_synthetic) {
      return resolve_wow32_import(dep_key, func_name, ordinal, by_ordinal, /*allow_stub=*/true);
    }
    return get_proc_address(dep, func_name, ordinal, by_ordinal, /*allow_stub=*/true);
  };

  if (!pe::bind_and_protect_pe64(*raw, resolver, &err)) {
    URN_ERROR("loader", "Failed to bind imports for '%s': %s", raw->name.c_str(), err.c_str());
    return nullptr;
  }

  if (raw->is_dll) {
    pending_dll_init_.push_back(raw);
  }

  if (run_dll_main) {
    // Drain all pending DLLs in topological post-order (deepest dependencies first).
    std::vector<pe::LoadedModule*> to_init;
    to_init.swap(pending_dll_init_);
    // Release loader mutex BEFORE executing guest DllMain / TLS callbacks so threads
    // spawned inside DllMain never deadlock on Runtime::mtx_ (e.g. init_thread_static_tls).
    lock.unlock();
    for (auto* dep : to_init) {
      if (dep && !dep->dll_main_called) {
        initialize_module_tls_and_entry(dep);
      }
    }
    if (!raw->is_dll) {
      init_thread_static_tls(cpu::current_teb());
    }
  }

  return raw;
}

namespace {

bool is_non_game_helper_exe(std::string_view lower_name) {
  return lower_name.find("unitycrashhandler") != std::string_view::npos ||
         lower_name.find("unins") != std::string_view::npos ||
         lower_name.find("modlauncher") != std::string_view::npos ||
         lower_name.find("vc_redist") != std::string_view::npos ||
         lower_name.find("vcredist") != std::string_view::npos ||
         lower_name.find("dxsetup") != std::string_view::npos ||
         lower_name.find("crashreport") != std::string_view::npos;
}

std::string normalize_alnum_lower(std::string_view s) {
  std::string out;
  for (unsigned char c : s) {
    if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c + 32));
    else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) out.push_back(static_cast<char>(c));
  }
  return out;
}

bool is_utility_stem(std::string_view low_stem) {
  return low_stem == "config" || low_stem == "syscfg" || low_stem == "settings" ||
         low_stem == "setting" || low_stem == "setup" || low_stem == "bhvc" ||
         low_stem == "ihs" || low_stem == "update" || low_stem == "updater" ||
         low_stem == "patch" || low_stem == "manual" || low_stem == "support" ||
         low_stem == "check" || low_stem.ends_with("_config") || low_stem.ends_with("config");
}

int score_candidate_exe(const std::filesystem::path& root_dir, const std::filesystem::path& exe) {
  std::error_code ec;
  std::string stem_low = utf::ascii_lower(exe.stem().string());
  int score = 0;
  if (std::filesystem::is_directory(root_dir / (exe.stem().string() + "_Data"), ec)) score += 50000;
  if (is_utility_stem(stem_low)) score -= 10000;
  if (stem_low == "tvpwin32") score -= 50;
  std::string norm_dir = normalize_alnum_lower(root_dir.filename().string());
  std::string norm_exe = normalize_alnum_lower(exe.stem().string());
  if (norm_dir.size() >= 3 && norm_exe.size() >= 3 &&
      (norm_dir.find(norm_exe) != std::string::npos || norm_exe.find(norm_dir) != std::string::npos)) {
    score += 500;
  }
  auto sz = std::filesystem::file_size(exe, ec);
  if (!ec) score += static_cast<int>(std::min<uintmax_t>(sz / 32768, 400));
  return score;
}

std::string trim_line_cr(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
  return s;
}

} // namespace

namespace {

bool is_generic_exe_stem(const std::string& stem) {
  std::string l = utf::ascii_lower(stem);
  static const char* const kGeneric[] = {
    "game", "start", "main", "launcher", "play", "app", "nw", "client", "player",
    "siglusengine", "system40", "system4", "krkr", "tvp", "bgi", "exhibit",
    "advhd", "ethornell", "malie", "majiro", "yuris", "cmvs", "cs2",
    "nscripter", "onscripter", "reallive", "real_live", "rgss", "win32", "run",
  };
  for (const char* g : kGeneric) {
    if (l == g) return true;
  }
  return false;
}

std::string sanitize_save_slug(std::string_view raw) {
  std::string out;
  out.reserve(std::min<size_t>(raw.size(), 64));
  bool prev_space = false;
  for (unsigned char c : raw) {
    if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':' ||
        c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
      if (!out.empty() && !prev_space) { out.push_back('_'); prev_space = true; }
      continue;
    }
    if (c == ' ' || c == '\t') {
      if (!out.empty() && !prev_space) { out.push_back(' '); prev_space = true; }
      continue;
    }
    out.push_back(static_cast<char>(c));
    prev_space = false;
    if (out.size() >= 56 && (c & 0xC0u) != 0x80u) break;
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '.' || out.back() == '_')) out.pop_back();
  while (!out.empty() && (out.front() == ' ' || out.front() == '.' || out.front() == '_')) out.erase(out.begin());
  // Ensure we never split a trailing multi-byte UTF-8 sequence
  while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0u) == 0x80u) out.pop_back();
  if (!out.empty()) {
    unsigned char b = static_cast<unsigned char>(out.back());
    if ((b & 0x80u) != 0 && (b & 0xC0u) == 0xC0u) out.pop_back();
  }
  return out.empty() ? "game" : out;
}

std::string read_ini_title(const std::filesystem::path& ini_path) {
  std::ifstream f(ini_path, std::ios::binary);
  if (!f) return {};
  std::string line;
  while (std::getline(f, line)) {
    line = trim_line_cr(line);
    if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
        static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
      line.erase(0, 3);
    }
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = line.substr(0, eq);
    while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
    while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) key.erase(key.begin());
    if (utf::ascii_lower(key) == "title") {
      std::string val = line.substr(eq + 1);
      while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
      if (!val.empty()) return utf::ansi_to_utf8(val);
    }
  }
  return {};
}

std::string read_package_json_name(const std::filesystem::path& pkg_path) {
  std::ifstream f(pkg_path, std::ios::binary);
  if (!f) return {};
  std::string txt((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  auto extract = [&](const char* key) -> std::string {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = txt.find(needle);
    if (pos == std::string::npos) return {};
    pos = txt.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    size_t q1 = txt.find('"', pos + 1);
    if (q1 == std::string::npos) return {};
    size_t q2 = txt.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 <= q1 + 1) return {};
    return txt.substr(q1 + 1, q2 - q1 - 1);
  };
  if (std::string t = extract("title"); !t.empty()) return t;
  return extract("name");
}

void fnv1a_update(uint64_t& h, const void* data, size_t len) {
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<uint64_t>(p[i]);
    h *= 1099511628211ULL;
  }
}

void fnv1a_update_file_head(uint64_t& h, const std::filesystem::path& p, size_t max_bytes) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) return;
  uint64_t sz = std::filesystem::file_size(p, ec);
  if (!ec) fnv1a_update(h, &sz, sizeof(sz));
  std::ifstream f(p, std::ios::binary);
  if (!f) return;
  std::vector<char> buf(max_bytes);
  f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
  auto got = static_cast<size_t>(f.gcount());
  if (got > 0) fnv1a_update(h, buf.data(), got);
}

std::string json_escape_meta(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
    else out.push_back(static_cast<char>(c));
  }
  return out;
}

} // namespace

std::string compute_save_id(const std::filesystem::path& root_dir,
                            const std::filesystem::path& main_exe,
                            const std::string& product_name) {
  namespace fs = std::filesystem;
  // Optional user override via .urn-save-id inside the game directory
  if (std::ifstream ov(root_dir / ".urn-save-id"); ov) {
    std::string custom;
    if (std::getline(ov, custom)) {
      custom = sanitize_save_slug(trim_line_cr(custom));
      if (!custom.empty() && custom != "game") return custom;
    }
  }

  std::string title;
  if (!product_name.empty() && !is_generic_exe_stem(product_name)) {
    title = product_name;
  }
  if (title.empty()) {
    title = read_ini_title(root_dir / "Game.ini");
    if (title.empty()) title = read_ini_title(root_dir / "game.ini");
  }
  if (title.empty()) {
    title = read_package_json_name(root_dir / "package.json");
  }
  if (title.empty() && !root_dir.filename().empty()) {
    title = root_dir.filename().string();
  }
  if (title.empty()) {
    title = main_exe.stem().string();
  }
  std::string slug = sanitize_save_slug(title);

  // Deterministic, move-resilient 32-bit fingerprint from binary + metadata + folder name
  uint64_t h = 14695981039346656037ULL;
  std::string exe_lc = utf::ascii_lower(main_exe.filename().string());
  fnv1a_update(h, exe_lc.data(), exe_lc.size());
  fnv1a_update_file_head(h, main_exe, 4096);
  std::string dir_name = root_dir.filename().string();
  fnv1a_update(h, dir_name.data(), dir_name.size());
  fnv1a_update_file_head(h, root_dir / "Game.ini", 2048);
  fnv1a_update_file_head(h, root_dir / "package.json", 2048);
  fnv1a_update_file_head(h, root_dir / (main_exe.stem().string() + "_Data") / "app.info", 1024);

  uint32_t tag = static_cast<uint32_t>(h ^ (h >> 32));
  char hex[16];
  std::snprintf(hex, sizeof(hex), "-%08x", tag);
  return slug + hex;
}

void write_save_metadata(const std::filesystem::path& save_dir, const LaunchTarget& tgt) {
  std::error_code ec;
  std::filesystem::create_directories(save_dir, ec);
  std::ofstream out(save_dir / "urn_meta.json", std::ios::binary | std::ios::trunc);
  if (!out) return;
  const char* arch = (tgt.arch == pe::Arch::X86_64) ? "x86_64"
                   : (tgt.arch == pe::Arch::X86)    ? "x86" : "unknown";
  out << "{\n"
      << "  \"save_id\": \"" << json_escape_meta(tgt.save_id) << "\",\n"
      << "  \"product\": \"" << json_escape_meta(tgt.product_name) << "\",\n"
      << "  \"company\": \"" << json_escape_meta(tgt.company_name) << "\",\n"
      << "  \"exe\": \"" << json_escape_meta(tgt.main_exe.filename().string()) << "\",\n"
      << "  \"root_dir\": \"" << json_escape_meta(tgt.root_dir.string()) << "\",\n"
      << "  \"arch\": \"" << arch << "\"\n"
      << "}\n";
}

unsigned effective_guest_cores(unsigned max_cap) {
  if (const char* env = std::getenv("URN_CPU_CORES"); env && *env) {
    int n = std::atoi(env);
    if (n > 0) return std::clamp<unsigned>(static_cast<unsigned>(n), 1u, max_cap);
  }
  unsigned host = std::clamp<unsigned>(std::thread::hardware_concurrency(), 1u, max_cap);
  return cpu::backend().is_emulated() ? std::min<unsigned>(host, 4u) : host;
}

std::optional<LaunchTarget> resolve_launch_target(const std::filesystem::path& folder_or_exe,
                                                  std::string* err_out) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::exists(folder_or_exe, ec)) {
    if (err_out) *err_out = "path does not exist";
    return std::nullopt;
  }

  LaunchTarget tgt;
  if (fs::is_regular_file(folder_or_exe, ec)) {
    tgt.main_exe = fs::canonical(folder_or_exe, ec);
    if (ec) tgt.main_exe = folder_or_exe;
    tgt.root_dir = tgt.main_exe.parent_path();
  } else if (fs::is_directory(folder_or_exe, ec)) {
    tgt.root_dir = fs::canonical(folder_or_exe, ec);
    if (ec) tgt.root_dir = folder_or_exe;

    auto collect_exes = [&](const fs::path& dir, std::vector<fs::path>& out) {
      for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string lower = utf::ascii_lower(entry.path().filename().string());
        if (lower.ends_with(".exe") && !is_non_game_helper_exe(lower)) {
          out.push_back(entry.path());
        }
      }
    };
    std::vector<fs::path> exes;
    collect_exes(tgt.root_dir, exes);
    if (exes.empty()) {
      // Unwrap up to 2 nested wrapper directories (e.g. extracted archive root -> game title -> en/).
      fs::path cur = tgt.root_dir;
      for (int depth = 0; depth < 2 && exes.empty(); ++depth) {
        std::vector<fs::path> subdirs;
        for (const auto& entry : fs::directory_iterator(cur, ec)) {
          if (entry.is_directory(ec)) subdirs.push_back(entry.path());
        }
        std::sort(subdirs.begin(), subdirs.end());
        for (const auto& sub : subdirs) {
          collect_exes(sub, exes);
          if (!exes.empty()) {
            tgt.root_dir = sub;
            break;
          }
        }
        if (exes.empty() && subdirs.size() == 1) cur = subdirs[0];
        else break;
      }
    }
    std::sort(exes.begin(), exes.end(), [&](const fs::path& a, const fs::path& b) {
      int sa = score_candidate_exe(tgt.root_dir, a);
      int sb = score_candidate_exe(tgt.root_dir, b);
      if (sa != sb) return sa > sb;
      return a.filename().string() < b.filename().string();
    });
    if (!exes.empty()) {
      tgt.main_exe = exes.front();
    }
    if (tgt.main_exe.empty()) {
      if (err_out) *err_out = "no candidate .exe found in directory";
      return std::nullopt;
    }
  } else {
    if (err_out) *err_out = "path is neither a directory nor a regular file";
    return std::nullopt;
  }

  auto meta = pe::parse_metadata(tgt.main_exe, err_out);
  if (!meta) return std::nullopt;
  tgt.arch = meta->arch;
  tgt.product_name = tgt.main_exe.stem().string();

  fs::path app_info_path = tgt.root_dir / (tgt.main_exe.stem().string() + "_Data") / "app.info";
  if (std::ifstream app_info(app_info_path); app_info) {
    std::string line1, line2;
    if (std::getline(app_info, line1)) tgt.company_name = trim_line_cr(line1);
    if (std::getline(app_info, line2)) {
      std::string prod = trim_line_cr(line2);
      if (!prod.empty()) tgt.product_name = prod;
    }
  }
  tgt.save_id = compute_save_id(tgt.root_dir, tgt.main_exe, tgt.product_name);
  return tgt;
}

} // namespace urn::win32
