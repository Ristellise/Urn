#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"
#include "ashes/kernel/thread_mgr.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace urn::win32 {

namespace {

// ---------------------------------------------------------------------------
// 1. Job Objects (CreateJobObjectW/A, AssignProcess, Set/QueryInformation, Terminate)
// ---------------------------------------------------------------------------
std::mutex g_job_mtx;
std::unordered_set<uintptr_t> g_job_handles;
std::atomic<uintptr_t> g_next_job_h{0x004B0001u};

URN_MS_ABI HANDLE k32_CreateJobObjectW(void* /*sa*/, LPCWSTR /*name*/) {
  uintptr_t id = g_next_job_h.fetch_add(4);
  std::lock_guard<std::mutex> lk(g_job_mtx);
  g_job_handles.insert(id);
  return reinterpret_cast<HANDLE>(id);
}

URN_MS_ABI HANDLE k32_CreateJobObjectA(void* sa, LPCSTR /*name*/) {
  return k32_CreateJobObjectW(sa, nullptr);
}

URN_MS_ABI BOOL k32_AssignProcessToJobObject(HANDLE hJob, HANDLE /*hProc*/) {
  if (!hJob) { cpu::set_last_error(6u /*ERROR_INVALID_HANDLE*/); return 0; }
  std::lock_guard<std::mutex> lk(g_job_mtx);
  if (!g_job_handles.contains(reinterpret_cast<uintptr_t>(hJob))) {
    cpu::set_last_error(6u /*ERROR_INVALID_HANDLE*/);
    return 0;
  }
  return 1;
}

URN_MS_ABI BOOL k32_SetInformationJobObject(HANDLE /*hJob*/, DWORD /*info_cls*/, void* /*info*/, DWORD /*len*/) {
  return 1;
}

URN_MS_ABI BOOL k32_QueryInformationJobObject(HANDLE /*hJob*/, DWORD /*info_cls*/, void* info, DWORD len, DWORD* ret_len) {
  if (info && len > 0) std::memset(info, 0, len);
  if (ret_len) *ret_len = len;
  return 1;
}

URN_MS_ABI BOOL k32_TerminateJobObject(HANDLE hJob, DWORD /*exit_code*/) {
  std::lock_guard<std::mutex> lk(g_job_mtx);
  g_job_handles.erase(reinterpret_cast<uintptr_t>(hJob));
  return 1;
}

// ---------------------------------------------------------------------------
// 2. Real Cooperative Win32 Fibers (ConvertThreadToFiber, Create/Delete/Switch)
// ---------------------------------------------------------------------------
struct FiberObj {
  void*           param = nullptr; // MUST stay at offset 0 for Win32 GetFiberData()!
  uint64_t        start_va = 0;
  bool            is_thread_fiber = false;
  bool            is_32bit = false;
  void*           stack_mem = nullptr;
  size_t          stack_size = 0;
  uint32_t        stack_base32 = 0;
  uint32_t        stack_limit32 = 0;
  uint32_t        seh_list32 = 0xFFFFFFFFu;
  cpu::Guest32Regs regs32{};
};

void set_current_fiber_slot(void* fib) {
  if (Runtime::instance().is_32bit_process()) {
    if (auto* t32 = cpu::current_teb32()) {
      t32->FiberData = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fib));
    }
  }
  if (auto* t64 = cpu::current_teb()) {
    t64->FiberData = reinterpret_cast<uint64_t>(fib);
  }
}

void* get_current_fiber_slot() {
  if (Runtime::instance().is_32bit_process()) {
    if (auto* t32 = cpu::current_teb32()) {
      return reinterpret_cast<void*>(static_cast<uintptr_t>(t32->FiberData));
    }
  }
  if (auto* t64 = cpu::current_teb()) {
    return reinterpret_cast<void*>(t64->FiberData);
  }
  return nullptr;
}

URN_MS_ABI void* k32_ConvertThreadToFiberEx(void* param, DWORD /*flags*/) {
  if (void* cur = get_current_fiber_slot()) return cur;
  const bool is32 = Runtime::instance().is_32bit_process();
  auto* f = is32 ? static_cast<FiberObj*>(low32_calloc(1, sizeof(FiberObj)))
                 : new FiberObj{};
  if (!f) return nullptr;
  f->param = param;
  f->is_thread_fiber = true;
  f->is_32bit = is32;
  if (is32) {
    if (auto* t32 = cpu::current_teb32()) {
      f->stack_base32  = t32->StackBase;
      f->stack_limit32 = t32->StackLimit;
      f->seh_list32    = t32->ExceptionList;
    }
  }
  set_current_fiber_slot(f);
  return f;
}

URN_MS_ABI void* k32_ConvertThreadToFiber(void* param) {
  return k32_ConvertThreadToFiberEx(param, 0);
}

URN_MS_ABI BOOL k32_ConvertFiberToThread() {
  auto* f = static_cast<FiberObj*>(get_current_fiber_slot());
  set_current_fiber_slot(nullptr);
  if (f && f->is_thread_fiber) {
    if (f->is_32bit) low32_free(f);
    else delete f;
  }
  return 1;
}

URN_MS_ABI void* k32_CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD /*flags*/,
                                   void* start_fn, void* param) {
  const bool is32 = Runtime::instance().is_32bit_process();
  auto* f = is32 ? static_cast<FiberObj*>(low32_calloc(1, sizeof(FiberObj)))
                 : new FiberObj{};
  if (!f) return nullptr;
  f->param = param;
  f->start_va = reinterpret_cast<uint64_t>(start_fn);
  f->is_thread_fiber = false;
  f->is_32bit = is32;
  if (is32) {
    size_t want = std::max<size_t>(commit, reserve);
    if (want < 512 * 1024) want = 512 * 1024;
    if (want > 4 * 1024 * 1024) want = 4 * 1024 * 1024;
    want = (want + 65535u) & ~size_t(65535u);
    void* sm = alloc_low32_pages(want, 0, PROT_READ | PROT_WRITE);
    if (!sm) { low32_free(f); return nullptr; }
    f->stack_mem = sm;
    f->stack_size = want;
    uint32_t limit = to32(sm);
    uint32_t base  = limit + static_cast<uint32_t>(want);
    uint32_t sp    = base - 16u;
    // Initial stdcall frame for `VOID WINAPI FiberStart(LPVOID lpParameter)`:
    // [sp + 0] = return address, [sp + 4] = lpParameter
    *static_cast<uint32_t*>(p32(sp + 0)) = 0x77000200u;
    *static_cast<uint32_t*>(p32(sp + 4)) = to32(param);
    f->stack_base32  = base;
    f->stack_limit32 = limit;
    f->seh_list32    = 0xFFFFFFFFu;
    f->regs32.esp    = sp;
    f->regs32.eip    = static_cast<uint32_t>(f->start_va);
    f->regs32.ebp    = 0;
    f->regs32.eflags = 0x202u;
  }
  return f;
}

URN_MS_ABI void* k32_CreateFiber(SIZE_T stack_sz, void* start_fn, void* param) {
  return k32_CreateFiberEx(stack_sz, stack_sz, 0, start_fn, param);
}

URN_MS_ABI void k32_DeleteFiber(void* fib) {
  if (!fib) return;
  auto* f = static_cast<FiberObj*>(fib);
  if (get_current_fiber_slot() == fib) set_current_fiber_slot(nullptr);
  if (f->stack_mem && f->stack_size) munmap(f->stack_mem, f->stack_size);
  if (f->is_32bit) low32_free(f);
  else delete f;
}

URN_MS_ABI void k32_SwitchToFiber(void* fib) {
  if (!fib) return;
  auto* target = static_cast<FiberObj*>(fib);
  void* prev = get_current_fiber_slot();
  set_current_fiber_slot(target);
  if (target->start_va != 0 && !target->is_thread_fiber) {
    uint64_t fn = target->start_va;
    target->start_va = 0;
    cpu::backend().call_guest64(fn, reinterpret_cast<uint64_t>(target->param));
    set_current_fiber_slot(prev);
  }
}

uint32_t w32_SwitchToFiber(const uint32_t* a, cpu::Guest32Regs* regs) {
  if (!a[0] || !regs) return 0;
  auto* target = static_cast<FiberObj*>(p32(a[0]));
  auto* cur = static_cast<FiberObj*>(get_current_fiber_slot());
  if (target == cur) return regs->eax;
  auto* t32 = cpu::current_teb32();
  if (cur) {
    cur->regs32 = *regs;
    if (t32) {
      cur->seh_list32    = t32->ExceptionList;
      cur->stack_base32  = t32->StackBase;
      cur->stack_limit32 = t32->StackLimit;
    }
  }
  set_current_fiber_slot(target);
  if (t32) {
    t32->ExceptionList = target->seh_list32;
    t32->StackBase     = target->stack_base32;
    t32->StackLimit    = target->stack_limit32;
  }
  *regs = target->regs32;
  return regs->eax;
}

// ---------------------------------------------------------------------------
// 3. Process Memory, Remote Thread, System & Session Queries
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL k32_WriteProcessMemory(HANDLE /*hProc*/, LPVOID base, LPCVOID buf, SIZE_T sz, SIZE_T* written) {
  if (!base || !buf) {
    if (written) *written = 0;
    return 0;
  }
  if (sz > 0) {
    std::memcpy(base, buf, sz);
    cpu::backend().flush_code_range(reinterpret_cast<uintptr_t>(base), sz);
  }
  if (written) *written = sz;
  return 1;
}

URN_MS_ABI HANDLE k32_CreateRemoteThread(HANDLE /*hProc*/, void* /*sa*/, SIZE_T stack_sz,
                                         void* start_fn, void* param, DWORD flags, DWORD* tid_out) {
  kernel::GuestThreadSpec spec{};
  spec.is_32bit = Runtime::instance().is_32bit_process();
  spec.start_va = reinterpret_cast<uint64_t>(start_fn);
  spec.param    = reinterpret_cast<uint64_t>(param);
  spec.create_suspended = (flags & 0x04u) != 0;
  uint32_t tid = 0;
  void* h = kernel::create_guest_thread(spec, &tid);
  if (tid_out) *tid_out = tid;
  return h;
}

URN_MS_ABI BOOL k32_ProcessIdToSessionId(DWORD /*pid*/, DWORD* sess_id) {
  if (!sess_id) return 0;
  *sess_id = 1;
  return 1;
}

URN_MS_ABI BOOL k32_GetProductInfo(DWORD /*maj*/, DWORD /*min*/, DWORD /*sp_maj*/, DWORD /*sp_min*/, DWORD* prod_type) {
  if (!prod_type) return 0;
  *prod_type = 0x00000030u; // PRODUCT_PROFESSIONAL
  return 1;
}

URN_MS_ABI BOOL k32_GetProcessHandleCount(HANDLE /*hProc*/, DWORD* count_out) {
  if (!count_out) return 0;
  *count_out = 64;
  return 1;
}

struct WinIoCounters {
  uint64_t ReadOperationCount;
  uint64_t WriteOperationCount;
  uint64_t OtherOperationCount;
  uint64_t ReadTransferCount;
  uint64_t WriteTransferCount;
  uint64_t OtherTransferCount;
};
static_assert(sizeof(WinIoCounters) == 48);

URN_MS_ABI BOOL k32_GetProcessIoCounters(HANDLE /*hProc*/, WinIoCounters* out) {
  if (!out) return 0;
  std::memset(out, 0, sizeof(*out));
  std::ifstream f("/proc/self/io");
  std::string key;
  uint64_t val = 0;
  while (f >> key >> val) {
    if (key == "syscr:")       out->ReadOperationCount = val;
    else if (key == "syscw:")  out->WriteOperationCount = val;
    else if (key == "rchar:")  out->ReadTransferCount = val;
    else if (key == "wchar:")  out->WriteTransferCount = val;
  }
  return 1;
}

URN_MS_ABI BOOL k32_GetComputerNameExW(DWORD /*fmt*/, LPWSTR buf, DWORD* size) {
  if (!size) return 0;
  const char16_t kHost[] = u"URN-DEVICE";
  constexpr DWORD kLen = 10;
  if (!buf || *size <= kLen) {
    *size = kLen + 1;
    cpu::set_last_error(234 /*ERROR_MORE_DATA*/);
    return 0;
  }
  std::memcpy(buf, kHost, (kLen + 1) * sizeof(char16_t));
  *size = kLen;
  return 1;
}

URN_MS_ABI BOOL k32_GetComputerNameExA(DWORD /*fmt*/, LPSTR buf, DWORD* size) {
  if (!size) return 0;
  const char kHost[] = "URN-DEVICE";
  constexpr DWORD kLen = 10;
  if (!buf || *size <= kLen) {
    *size = kLen + 1;
    cpu::set_last_error(234);
    return 0;
  }
  std::memcpy(buf, kHost, kLen + 1);
  *size = kLen;
  return 1;
}

URN_MS_ABI BOOL k32_SetProcessDEPPolicy(DWORD /*flags*/) { return 1; }
URN_MS_ABI BOOL k32_SetProcessShutdownParameters(DWORD /*level*/, DWORD /*flags*/) { return 1; }

URN_MS_ABI DWORD k32_ExpandEnvironmentStringsA(LPCSTR src, LPSTR dst, DWORD size) {
  if (!src) return 0;
  std::u16string wsrc = utf::ansi_to_utf16(src);
  using ExpWFn = DWORD (URN_MS_ABI *)(LPCWSTR, LPWSTR, DWORD);
  auto fn = reinterpret_cast<ExpWFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "ExpandEnvironmentStringsW"));
  std::string out_str;
  if (fn) {
    DWORD need = fn(wsrc.c_str(), nullptr, 0);
    if (need > 0) {
      std::u16string wbuf(need + 1, 0);
      DWORD got = fn(wsrc.c_str(), wbuf.data(), need + 1);
      if (got > 0) {
        size_t len = (got > 0 && wbuf[got - 1] == 0) ? (got - 1) : got;
        out_str = utf::utf16_to_utf8(std::u16string_view(wbuf.data(), len));
      }
    }
  } else {
    out_str = src;
  }
  DWORD need_a = static_cast<DWORD>(out_str.size() + 1);
  if (!dst || size < need_a) return need_a;
  std::memcpy(dst, out_str.data(), need_a);
  return need_a;
}

// ---------------------------------------------------------------------------
// 4. PSAPI / K32 Memory & Performance Info
// ---------------------------------------------------------------------------
URN_MS_ABI BOOL k32_EmptyWorkingSet(HANDLE /*hProc*/) { return 1; }

URN_MS_ABI DWORD k32_GetMappedFileNameW(HANDLE /*hProc*/, void* addr, LPWSTR buf, DWORD size) {
  if (!buf || size == 0) return 0;
  if (auto* m = Runtime::instance().find_module_containing_address(reinterpret_cast<uint64_t>(addr))) {
    std::string p = "\\Device\\HarddiskVolume1\\Game\\" + m->name;
    std::u16string w = utf::utf8_to_utf16(p);
    DWORD copy = static_cast<DWORD>(std::min<size_t>(w.size(), size - 1));
    std::memcpy(buf, w.data(), copy * sizeof(char16_t));
    buf[copy] = 0;
    return copy;
  }
  buf[0] = 0;
  return 0;
}

URN_MS_ABI BOOL k32_GetPerformanceInfo(void* info_raw, DWORD cb) {
  if (!info_raw || cb < 56) return 0;
  std::memset(info_raw, 0, cb);
  uint64_t total_kb = 8ULL * 1024ULL * 1024ULL;
  uint64_t avail_kb = 4ULL * 1024ULL * 1024ULL;
  std::ifstream f("/proc/meminfo");
  std::string k, u;
  uint64_t v = 0;
  while (f >> k >> v >> u) {
    if (k == "MemTotal:") total_kb = v;
    else if (k == "MemAvailable:") avail_kb = v;
  }
  const size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t total_pages = static_cast<size_t>((total_kb * 1024ULL) / page_sz);
  const size_t avail_pages = static_cast<size_t>((avail_kb * 1024ULL) / page_sz);

  if (Runtime::instance().is_32bit_process() || cb == 56) {
    // 32-bit PERFORMANCE_INFORMATION (14 * 4 = 56 bytes)
    auto* d = static_cast<uint32_t*>(info_raw);
    d[0] = cb;
    d[1] = static_cast<uint32_t>(total_pages - avail_pages); // CommitTotal
    d[2] = static_cast<uint32_t>(total_pages);               // CommitLimit
    d[3] = d[1];                                             // CommitPeak
    d[4] = static_cast<uint32_t>(total_pages);               // PhysicalTotal
    d[5] = static_cast<uint32_t>(avail_pages);               // PhysicalAvailable
    d[6] = 0;                                                // SystemCache
    d[7] = 0; d[8] = 0; d[9] = 0;                            // KernelTotal/Paged/Nonpaged
    d[10] = static_cast<uint32_t>(page_sz);                  // PageSize
    d[11] = 256; d[12] = 1; d[13] = 8;                       // Handle/Process/ThreadCount
  } else if (cb >= 104) {
    // 64-bit PERFORMANCE_INFORMATION (104 bytes)
    *static_cast<DWORD*>(info_raw) = cb;
    auto* s = reinterpret_cast<size_t*>(static_cast<uint8_t*>(info_raw) + 8);
    s[0] = total_pages - avail_pages;
    s[1] = total_pages;
    s[2] = s[0];
    s[3] = total_pages;
    s[4] = avail_pages;
    s[8] = page_sz;
    auto* tail = reinterpret_cast<DWORD*>(s + 9);
    tail[0] = 256; tail[1] = 1; tail[2] = 8;
  }
  return 1;
}

URN_MS_ABI BOOL k32_QueryWorkingSetEx(HANDLE /*hProc*/, void* pv, DWORD cb) {
  if (pv && cb > 0) std::memset(pv, 0, cb);
  return 1;
}

// ---------------------------------------------------------------------------
// 5. Thin 32-bit adapters for pointer-sized out-params & 32-bit structs
// ---------------------------------------------------------------------------
uint32_t w32_ReadProcessMemory(const uint32_t* a, cpu::Guest32Regs*) {
  void* src = p32(a[1]);
  void* dst = p32(a[2]);
  uint32_t sz = a[3];
  if (!src || !dst) {
    if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
    return 0;
  }
  if (sz > 0) std::memcpy(dst, src, sz);
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = sz;
  return 1;
}

uint32_t w32_WriteProcessMemory(const uint32_t* a, cpu::Guest32Regs*) {
  void* dst = p32(a[1]);
  void* src = p32(a[2]);
  uint32_t sz = a[3];
  if (!dst || !src) {
    if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 0;
    return 0;
  }
  if (sz > 0) {
    std::memcpy(dst, src, sz);
    cpu::backend().flush_code_range(reinterpret_cast<uintptr_t>(dst), sz);
  }
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = sz;
  return 1;
}

uint32_t w32_CreateRemoteThread(const uint32_t* a, cpu::Guest32Regs*) {
  kernel::GuestThreadSpec spec{};
  spec.is_32bit = true;
  spec.start_va = a[3];
  spec.param    = a[4];
  spec.create_suspended = (a[5] & 0x04u) != 0;
  uint32_t tid = 0;
  void* h = kernel::create_guest_thread(spec, &tid);
  if (h && a[6]) *static_cast<uint32_t*>(p32(a[6])) = tid;
  return wrap_h32(h);
}

uint32_t w32_VirtualAllocEx(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t va_args[4] = {a[1], a[2], a[3], a[4]};
  return cpu::backend().call_guest32(
      to32(resolve_wow32_import("kernel32.dll", "VirtualAlloc", 0, false, true)), va_args, 4);
}

uint32_t w32_VirtualFreeEx(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vf_args[3] = {a[1], a[2], a[3]};
  return cpu::backend().call_guest32(
      to32(resolve_wow32_import("kernel32.dll", "VirtualFree", 0, false, true)), vf_args, 3);
}

uint32_t w32_VirtualProtectEx(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vp_args[4] = {a[1], a[2], a[3], a[4]};
  return cpu::backend().call_guest32(
      to32(resolve_wow32_import("kernel32.dll", "VirtualProtect", 0, false, true)), vp_args, 4);
}

uint32_t w32_VirtualQueryEx(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t vq_args[3] = {a[1], a[2], a[3]};
  return cpu::backend().call_guest32(
      to32(resolve_wow32_import("kernel32.dll", "VirtualQuery", 0, false, true)), vq_args, 3);
}

uint32_t w32_K32EnumProcessModules(const uint32_t* a, cpu::Guest32Regs*) {
  auto mods = Runtime::instance().list_loaded_modules();
  uint32_t need = static_cast<uint32_t>(mods.size() * 4);
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = need;
  if (a[1] && a[2] >= 4) {
    auto* out = static_cast<uint32_t*>(p32(a[1]));
    uint32_t cap = a[2] / 4;
    for (uint32_t i = 0; i < cap && i < mods.size(); ++i) {
      out[i] = to32(mods[i]->base);
    }
  }
  return 1;
}

uint32_t w32_K32GetModuleInformation(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2] || a[3] < 12) return 0;
  auto* m = Runtime::instance().find_module_by_handle(p32(a[1]));
  if (!m) return 0;
  auto* out = static_cast<uint32_t*>(p32(a[2]));
  out[0] = to32(m->base);
  out[1] = static_cast<uint32_t>(m->mapped_size);
  out[2] = m->entry_rva ? (to32(m->base) + m->entry_rva) : 0u;
  return 1;
}

uint32_t w32_K32GetProcessMemoryInfo(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[1] || a[2] < 40) return 0;
  std::memset(p32(a[1]), 0, a[2]);
  auto* d = static_cast<uint32_t*>(p32(a[1]));
  d[0] = a[2];
  uint64_t rss_bytes = 64ULL * 1024ULL * 1024ULL;
  std::ifstream f("/proc/self/statm");
  uint64_t sz_pg = 0, rss_pg = 0;
  if (f >> sz_pg >> rss_pg) rss_bytes = rss_pg * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(rss_bytes, 0x70000000ULL));
  d[2] = clamped; d[3] = clamped; d[8] = clamped; d[9] = clamped;
  return 1;
}

uint32_t w32_AddVectoredExceptionHandler(const uint32_t* a, cpu::Guest32Regs*) {
  return a[1] ? (0x007E0000u | (a[1] & 0xFFFFu)) : 0u;
}
uint32_t w32_RemoveVectoredExceptionHandler(const uint32_t*, cpu::Guest32Regs*) { return 1; }

uint32_t w32_GetThreadContext(const uint32_t* a, cpu::Guest32Regs* regs) {
  if (!a[1]) return 0;
  auto* ctx = static_cast<uint32_t*>(p32(a[1]));
  uint32_t flags = ctx[0];
  std::memset(ctx, 0, 716);
  ctx[0] = flags ? flags : 0x00010007u;
  if (regs) {
    ctx[39] = regs->edi; ctx[40] = regs->esi; ctx[41] = regs->ebx;
    ctx[42] = regs->edx; ctx[43] = regs->ecx; ctx[44] = regs->eax;
    ctx[45] = regs->ebp; ctx[46] = regs->eip; ctx[47] = 0x23u;
    ctx[48] = regs->eflags; ctx[49] = regs->esp; ctx[50] = 0x2Bu;
  }
  return 1;
}

uint32_t w32_RtlCaptureStackBackTrace(const uint32_t* a, cpu::Guest32Regs* regs) {
  if (!a[2] || a[1] == 0) {
    if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = 0;
    return 0;
  }
  auto* out = static_cast<uint32_t*>(p32(a[2]));
  uint32_t skip = a[0], cap = std::min<uint32_t>(a[1], 64u);
  uint32_t ebp = regs ? regs->ebp : 0;
  uint32_t count = 0, seen = 0, hash = 0;
  for (int guard = 0; guard < 128 && count < cap && ebp >= 0x10000u && ebp < 0x7FFF0000u && (ebp & 3u) == 0; ++guard) {
    auto* frame = static_cast<const uint32_t*>(p32(ebp));
    uint32_t next_ebp = frame[0];
    uint32_t ret_eip  = frame[1];
    if (ret_eip < 0x10000u || ret_eip >= 0x80000000u) break;
    if (seen >= skip) {
      out[count++] = ret_eip;
      hash = (hash * 33u) ^ ret_eip;
    }
    ++seen;
    if (next_ebp <= ebp || next_ebp - ebp > 0x100000u) break;
    ebp = next_ebp;
  }
  if (a[3]) *static_cast<uint32_t*>(p32(a[3])) = hash;
  return count;
}

uint32_t w32_InitProcThreadAttrList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  auto* sz = static_cast<uint32_t*>(p32(a[3]));
  if (!a[0] || *sz < 64) {
    *sz = 64;
    cpu::set_last_error(122 /*ERROR_INSUFFICIENT_BUFFER*/);
    return 0;
  }
  std::memset(p32(a[0]), 0, 64);
  return 1;
}
uint32_t w32_UpdateProcThreadAttr(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_DeleteProcThreadAttrList(const uint32_t*, cpu::Guest32Regs*) { return 0; }

} // namespace

void register_k32_jobs_fibers(Runtime& rt) {
  // Job Objects
  URN_REG_K32_BOTH(rt, "CreateJobObjectW",          k32_CreateJobObjectW);
  URN_REG_K32_BOTH(rt, "CreateJobObjectA",          k32_CreateJobObjectA);
  URN_REG_K32_BOTH(rt, "AssignProcessToJobObject",  k32_AssignProcessToJobObject);
  URN_REG_K32_BOTH(rt, "SetInformationJobObject",   k32_SetInformationJobObject);
  URN_REG_K32_BOTH(rt, "QueryInformationJobObject", k32_QueryInformationJobObject);
  URN_REG_K32_BOTH(rt, "TerminateJobObject",        k32_TerminateJobObject);

  // Fibers
  URN_REG_K32_BOTH(rt, "ConvertThreadToFiber",      k32_ConvertThreadToFiber);
  URN_REG_K32_BOTH(rt, "ConvertThreadToFiberEx",    k32_ConvertThreadToFiberEx);
  URN_REG_K32_BOTH(rt, "ConvertFiberToThread",      k32_ConvertFiberToThread);
  URN_REG_K32(rt,      "CreateFiber",               k32_CreateFiber);
  URN_REG_K32(rt,      "CreateFiberEx",             k32_CreateFiberEx);
  reg32_fwd("kernel32.dll", "CreateFiber",          3);
  reg32_fwd("kernel32.dll", "CreateFiberEx",        5);
  URN_REG_K32_BOTH(rt, "DeleteFiber",               k32_DeleteFiber);
  rt.register_api_with_32("kernel32.dll", "SwitchToFiber", &k32_SwitchToFiber, 1, w32_SwitchToFiber);

  // Process / Memory / System Info
  URN_REG_K32(rt,      "WriteProcessMemory",        k32_WriteProcessMemory);
  URN_REG_K32(rt,      "CreateRemoteThread",        k32_CreateRemoteThread);
  URN_REG_K32_BOTH(rt, "ProcessIdToSessionId",      k32_ProcessIdToSessionId);
  URN_REG_K32_BOTH(rt, "GetProductInfo",            k32_GetProductInfo);
  URN_REG_K32_BOTH(rt, "GetProcessHandleCount",     k32_GetProcessHandleCount);
  URN_REG_K32_BOTH(rt, "GetProcessIoCounters",      k32_GetProcessIoCounters);
  URN_REG_K32_BOTH(rt, "GetComputerNameExW",        k32_GetComputerNameExW);
  URN_REG_K32_BOTH(rt, "GetComputerNameExA",        k32_GetComputerNameExA);
  URN_REG_K32_BOTH(rt, "SetProcessDEPPolicy",       k32_SetProcessDEPPolicy);
  URN_REG_K32_BOTH(rt, "SetProcessShutdownParameters", k32_SetProcessShutdownParameters);
  URN_REG_K32_BOTH(rt, "ExpandEnvironmentStringsA", k32_ExpandEnvironmentStringsA);

  // PSAPI / K32
  URN_REG_K32_BOTH(rt, "K32EmptyWorkingSet",        k32_EmptyWorkingSet);
  URN_REG_K32_BOTH(rt, "K32GetMappedFileNameW",     k32_GetMappedFileNameW);
  URN_REG_K32_BOTH(rt, "K32GetPerformanceInfo",     k32_GetPerformanceInfo);
  URN_REG_K32_BOTH(rt, "K32QueryWorkingSetEx",      k32_QueryWorkingSetEx);
  rt.register_api_both("psapi.dll", "EmptyWorkingSet",      &k32_EmptyWorkingSet);
  rt.register_api_both("psapi.dll", "GetMappedFileNameW",   &k32_GetMappedFileNameW);
  rt.register_api_both("psapi.dll", "GetPerformanceInfo",   &k32_GetPerformanceInfo);
  rt.register_api_both("psapi.dll", "QueryWorkingSetEx",    &k32_QueryWorkingSetEx);

  // 32-bit custom wrappers for pointer-sized/32-bit-struct kernel32 APIs
  reg32_custom("kernel32.dll", "ReadProcessMemory",                5, w32_ReadProcessMemory);
  reg32_custom("kernel32.dll", "WriteProcessMemory",               5, w32_WriteProcessMemory);
  reg32_custom("kernel32.dll", "CreateRemoteThread",               7, w32_CreateRemoteThread);
  reg32_custom("kernel32.dll", "VirtualAllocEx",                   5, w32_VirtualAllocEx);
  reg32_custom("kernel32.dll", "VirtualFreeEx",                    4, w32_VirtualFreeEx);
  reg32_custom("kernel32.dll", "VirtualProtectEx",                 5, w32_VirtualProtectEx);
  reg32_custom("kernel32.dll", "VirtualQueryEx",                   4, w32_VirtualQueryEx);
  reg32_custom("kernel32.dll", "K32EnumProcessModules",            4, w32_K32EnumProcessModules);
  reg32_custom("kernel32.dll", "K32EnumProcessModulesEx",          5, w32_K32EnumProcessModules);
  reg32_fwd("kernel32.dll",    "K32GetModuleFileNameExW",          4);
  reg32_custom("kernel32.dll", "K32GetModuleInformation",          4, w32_K32GetModuleInformation);
  reg32_custom("kernel32.dll", "K32GetProcessMemoryInfo",          3, w32_K32GetProcessMemoryInfo);
  reg32_custom("psapi.dll",    "EnumProcessModules",               4, w32_K32EnumProcessModules);
  reg32_custom("psapi.dll",    "EnumProcessModulesEx",             5, w32_K32EnumProcessModules);
  reg32_fwd("psapi.dll",       "GetModuleFileNameExW",             4);
  reg32_custom("psapi.dll",    "GetModuleInformation",             4, w32_K32GetModuleInformation);
  reg32_custom("psapi.dll",    "GetProcessMemoryInfo",             3, w32_K32GetProcessMemoryInfo);
  reg32_custom("kernel32.dll", "AddVectoredExceptionHandler",      2, w32_AddVectoredExceptionHandler);
  reg32_custom("kernel32.dll", "RemoveVectoredExceptionHandler",   1, w32_RemoveVectoredExceptionHandler);
  reg32_custom("ntdll.dll",    "RtlAddVectoredExceptionHandler",   2, w32_AddVectoredExceptionHandler);
  reg32_custom("ntdll.dll",    "RtlRemoveVectoredExceptionHandler",1, w32_RemoveVectoredExceptionHandler);
  reg32_custom("kernel32.dll", "GetThreadContext",                 2, w32_GetThreadContext);
  reg32_custom("kernel32.dll", "RtlCaptureStackBackTrace",         4, w32_RtlCaptureStackBackTrace);
  reg32_custom("ntdll.dll",    "RtlCaptureStackBackTrace",         4, w32_RtlCaptureStackBackTrace);
  reg32_custom("kernel32.dll", "InitializeProcThreadAttributeList",4, w32_InitProcThreadAttrList);
  reg32_custom("kernel32.dll", "UpdateProcThreadAttribute",        7, w32_UpdateProcThreadAttr);
  reg32_custom("kernel32.dll", "DeleteProcThreadAttributeList",    1, w32_DeleteProcThreadAttrList);
  reg32_fwd("kernel32.dll",    "CancelSynchronousIo",              1);
}

} // namespace urn::win32
