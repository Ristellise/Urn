#include "runtime/wow32_bridge.hpp"
#include "ashes/kernel/object_table.hpp"
#include "ashes/kernel/thread_mgr.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/sysinfo.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace urn::win32 {

uint32_t create_timer_queue_timer_32(uint32_t cb32, uint32_t param32, uint32_t due_ms, uint32_t period_ms, uint32_t flags);
bool     change_timer_queue_timer_32(uint32_t htimer32, uint32_t due_ms, uint32_t period_ms);
bool     delete_timer_queue_timer_32(uint32_t htimer32, uint32_t comp_ev32);
uint32_t register_wait_32(uint32_t hobj32, uint32_t cb32, uint32_t ctx32, uint32_t timeout_ms, uint32_t flags);
bool     unregister_wait_32(uint32_t hwait32, uint32_t comp_ev32);
bool     queue_user_work_item_32(uint32_t fn32, uint32_t ctx32);

void register_wow32_k32_fs();
void register_wow32_k32_proc_env();
void register_wow32_k32_str_nls();

namespace {

struct RsrcEntryInfo {
  uint8_t* data = nullptr;
  uint32_t size = 0;
};

std::mutex g_rsrc_mtx;
std::vector<RsrcEntryInfo> g_rsrc_handles;

bool match_rsrc_id_or_name(const uint8_t* rsrc_base, size_t rsrc_sz, uint32_t name_field, uint32_t query) {
  bool is_str_entry = (name_field & 0x80000000u) != 0;
  bool is_str_query = (query >= 0x10000u);
  if (is_str_entry != is_str_query) return false;
  if (!is_str_entry) return (name_field & 0xFFFFu) == (query & 0xFFFFu);

  uint32_t str_off = name_field & 0x7FFFFFFFu;
  if (str_off + 2 > rsrc_sz) return false;
  uint16_t len = 0;
  std::memcpy(&len, rsrc_base + str_off, 2);
  if (str_off + 2 + static_cast<size_t>(len) * 2 > rsrc_sz) return false;

  const auto* q = static_cast<const char16_t*>(p32(query));
  if (w16len(q) != len) return false;
  const auto* e = reinterpret_cast<const char16_t*>(rsrc_base + str_off + 2);
  for (uint16_t i = 0; i < len; ++i) {
    char16_t a = e[i], b = q[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char16_t>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char16_t>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

uint32_t find_rsrc_dir_child(const uint8_t* rsrc_base, size_t rsrc_sz, uint32_t dir_off,
                             uint32_t query, bool any_first) {
  if (dir_off + 16 > rsrc_sz) return 0xFFFFFFFFu;
  uint16_t n_named = 0, n_id = 0;
  std::memcpy(&n_named, rsrc_base + dir_off + 12, 2);
  std::memcpy(&n_id,    rsrc_base + dir_off + 14, 2);
  uint32_t total = static_cast<uint32_t>(n_named) + n_id;
  for (uint32_t i = 0; i < total; ++i) {
    size_t eoff = dir_off + 16 + static_cast<size_t>(i) * 8;
    if (eoff + 8 > rsrc_sz) break;
    uint32_t name_f = 0, off_f = 0;
    std::memcpy(&name_f, rsrc_base + eoff, 4);
    std::memcpy(&off_f,  rsrc_base + eoff + 4, 4);
    if (any_first || match_rsrc_id_or_name(rsrc_base, rsrc_sz, name_f, query)) return off_f;
  }
  return 0xFFFFFFFFu;
}

uint32_t w32_FindResourceW(const uint32_t* a, cpu::Guest32Regs*) {
  const uint8_t* data = nullptr;
  uint32_t sz = 0;
  if (!find_pe_rsrc_data(a[0], a[2], a[1], &data, &sz)) {
    cpu::set_last_error(1813);
    return 0;
  }
  std::lock_guard<std::mutex> lock(g_rsrc_mtx);
  uint32_t idx = static_cast<uint32_t>(g_rsrc_handles.size());
  g_rsrc_handles.push_back(RsrcEntryInfo{const_cast<uint8_t*>(data), sz});
  return 0x20000u + idx * 4u;
}
uint32_t w32_FindResourceA(const uint32_t* a, cpu::Guest32Regs* r) {
  auto to_w = [](uint32_t v) -> uint32_t {
    if (v < 0x10000u) return v;
    std::u16string ws = utf::utf8_to_utf16(static_cast<const char*>(p32(v)));
    void* m = low32_malloc((ws.size() + 1) * 2);
    if (m) std::memcpy(m, ws.data(), (ws.size() + 1) * 2);
    return to32(m);
  };
  uint32_t nw = to_w(a[1]), tw = to_w(a[2]);
  uint32_t wa[3] = {a[0], nw, tw};
  uint32_t res = w32_FindResourceW(wa, r);
  if (nw >= 0x10000u) low32_free(p32(nw));
  if (tw >= 0x10000u) low32_free(p32(tw));
  return res;
}
uint32_t w32_FindResourceExW(const uint32_t* a, cpu::Guest32Regs* r) {
  // FindResourceExW(hModule, lpType, lpName, wLanguage) -> note Type/Name swapped vs FindResourceW
  uint32_t fa[3] = {a[0], a[2], a[1]};
  return w32_FindResourceW(fa, r);
}
uint32_t w32_FindResourceExA(const uint32_t* a, cpu::Guest32Regs* r) {
  // FindResourceExA(hModule, lpType, lpName, wLanguage) -> note Type/Name swapped vs FindResourceA
  uint32_t fa[3] = {a[0], a[2], a[1]};
  return w32_FindResourceA(fa, r);
}
uint32_t w32_SizeofResource(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t h = a[1];
  if (h < 0x20000u) return 0;
  uint32_t idx = (h - 0x20000u) / 4u;
  std::lock_guard<std::mutex> lock(g_rsrc_mtx);
  return (idx < g_rsrc_handles.size()) ? g_rsrc_handles[idx].size : 0;
}
uint32_t w32_LoadResource(const uint32_t* a, cpu::Guest32Regs*) { return a[1]; }
uint32_t w32_LockResource(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t h = a[0];
  if (h < 0x20000u) return 0;
  uint32_t idx = (h - 0x20000u) / 4u;
  std::lock_guard<std::mutex> lock(g_rsrc_mtx);
  return (idx < g_rsrc_handles.size()) ? to32(g_rsrc_handles[idx].data) : 0;
}

// Unified 32-bit Threads & Sync backed directly by `src/kernel/`!
uint32_t w32_CreateThread(const uint32_t* a, cpu::Guest32Regs*) {
  kernel::GuestThreadSpec spec{};
  spec.is_32bit = true;
  spec.start_va = a[2];
  spec.param    = a[3];
  spec.create_suspended = (a[4] & 0x04u) != 0;
  uint32_t tid = 0;
  void* h = kernel::create_guest_thread(spec, &tid);
  if (h && a[5]) *static_cast<uint32_t*>(p32(a[5])) = tid;
  return wrap_h32(h);
}
uint32_t w32_ResumeThread(const uint32_t* a, cpu::Guest32Regs*) {
  DWORD gc_prev = 0;
  HANDLE h = unwrap_h32(a[0]);
  if (gc_resume_thread_handle(h, &gc_prev)) return gc_prev;
  return kernel::resume_guest_thread(h);
}
uint32_t w32_SuspendThread(const uint32_t* a, cpu::Guest32Regs*) {
  return gc_suspend_thread_handle(unwrap_h32(a[0]));
}
uint32_t w32_ExitThread(const uint32_t* a, cpu::Guest32Regs*) {
  kernel::exit_current_guest_thread(a[0]);
}
uint32_t w32_GetThreadTimes(const uint32_t* a, cpu::Guest32Regs*) {
  using Fn = BOOL (URN_MS_ABI *)(HANDLE, void*, void*, void*, void*);
  auto fn = reinterpret_cast<Fn>(dll_host64("kernel32.dll", "GetThreadTimes"));
  return fn ? static_cast<uint32_t>(fn(unwrap_h32(a[0]), p32(a[1]), p32(a[2]), p32(a[3]), p32(a[4]))) : 1;
}
uint32_t w32_OpenProcess(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2] == static_cast<uint32_t>(getpid())) return 0xFFFFFFFFu;
  cpu::set_last_error(5);
  return 0;
}
uint32_t w32_GetProcessAffinityMask(const uint32_t* a, cpu::Guest32Regs*) {
  unsigned cores = std::max(1u, std::thread::hardware_concurrency());
  if (const char* env = std::getenv("URN_CPU_CORES"); env && *env) {
    int n = std::atoi(env);
    if (n > 0) cores = std::clamp<unsigned>(static_cast<unsigned>(n), 1u, 32u);
  } else if (cpu::backend().is_emulated()) {
    cores = std::min<unsigned>(cores, 4u);
  }
  uint32_t mask = (cores >= 32) ? 0xFFFFFFFFu : ((1u << cores) - 1u);
  if (a[1]) *static_cast<uint32_t*>(p32(a[1])) = mask;
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = mask;
  return 1;
}
uint32_t w32_SetThreadAffinityMask(const uint32_t* a, cpu::Guest32Regs*) { return a[1] ? a[1] : 1u; }
uint32_t w32_DuplicateHandle(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[3]) return 0;
  if (a[1] == 0xFFFFFFFEu) {
    *static_cast<uint32_t*>(p32(a[3])) = wrap_h32(kernel::duplicate_current_thread_handle());
    return 1;
  }
  if (void* nh = kernel::duplicate_object_handle_new(unwrap_h32(a[1]))) {
    *static_cast<uint32_t*>(p32(a[3])) = wrap_h32(nh);
    return 1;
  }
  *static_cast<uint32_t*>(p32(a[3])) = a[1];
  return 1;
}
uint32_t w32_GetPriorityClass(const uint32_t*, cpu::Guest32Regs*) { return 0x20u; }
uint32_t w32_SetPriorityClass(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_ReleaseMutex(const uint32_t* a, cpu::Guest32Regs*) {
  return kernel::set_event(unwrap_h32(a[0])) ? 1u : 0u;
}
uint32_t w32_ReleaseSemaphore(const uint32_t* a, cpu::Guest32Regs*) {
  int32_t prev = 0;
  bool ok = kernel::release_semaphore(unwrap_h32(a[0]), static_cast<int32_t>(a[1]), &prev);
  if (ok && a[2]) *static_cast<int32_t*>(p32(a[2])) = prev;
  return ok ? 1u : 0u;
}
uint32_t w32_WaitForMultipleObjects(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] == 0 || a[0] > 64 || !a[1]) return 0xFFFFFFFFu;
  void* h64[64]{};
  const auto* h32 = static_cast<const uint32_t*>(p32(a[1]));
  for (uint32_t i = 0; i < a[0]; ++i) h64[i] = unwrap_h32(h32[i]);
  return kernel::wait_multiple(a[0], h64, a[2] != 0, a[3]);
}

uint32_t w32_GlobalMemoryStatus(const uint32_t* a, cpu::Guest32Regs*) {
  struct MEMORYSTATUS32 {
    uint32_t dwLength, dwMemoryLoad, dwTotalPhys, dwAvailPhys, dwTotalPageFile, dwAvailPageFile, dwTotalVirtual, dwAvailVirtual;
  };
  auto* ms = static_cast<MEMORYSTATUS32*>(p32(a[0]));
  if (!ms) return 0;
  struct sysinfo si{};
  sysinfo(&si);
  uint64_t tot = static_cast<uint64_t>(si.totalram) * si.mem_unit;
  uint64_t avl = static_cast<uint64_t>(si.freeram) * si.mem_unit;
  ms->dwLength = sizeof(MEMORYSTATUS32);
  ms->dwMemoryLoad = tot ? static_cast<uint32_t>(((tot - avl) * 100) / tot) : 25;
  ms->dwTotalPhys = static_cast<uint32_t>(std::min<uint64_t>(tot, 0x7FFFFFFFu));
  ms->dwAvailPhys = static_cast<uint32_t>(std::min<uint64_t>(avl, 0x7FFFFFFFu));
  ms->dwTotalPageFile = ms->dwTotalPhys;
  ms->dwAvailPageFile = ms->dwAvailPhys;
  ms->dwTotalVirtual = 0x7FFE0000u;
  ms->dwAvailVirtual = 0x60000000u;
  return 0;
}

std::mutex g_slist32_mtx;
uint32_t w32_InitializeSListHead(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0]) std::memset(p32(a[0]), 0, 8);
  return 0;
}
uint32_t w32_InterlockedPushEntrySList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1]) return 0;
  std::lock_guard<std::mutex> lock(g_slist32_mtx);
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  auto* ent = static_cast<uint32_t*>(p32(a[1]));
  uint32_t prev = hdr[0];
  ent[0] = prev;
  hdr[0] = a[1];
  uint16_t depth = static_cast<uint16_t>(hdr[1] & 0xFFFFu) + 1;
  uint16_t seq   = static_cast<uint16_t>(hdr[1] >> 16) + 1;
  hdr[1] = static_cast<uint32_t>(depth) | (static_cast<uint32_t>(seq) << 16);
  return prev;
}
uint32_t w32_InterlockedPopEntrySList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::lock_guard<std::mutex> lock(g_slist32_mtx);
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  uint32_t first = hdr[0];
  if (!first) return 0;
  hdr[0] = *static_cast<uint32_t*>(p32(first));
  uint16_t depth = static_cast<uint16_t>(hdr[1] & 0xFFFFu);
  if (depth > 0) --depth;
  uint16_t seq = static_cast<uint16_t>(hdr[1] >> 16) + 1;
  hdr[1] = static_cast<uint32_t>(depth) | (static_cast<uint32_t>(seq) << 16);
  return first;
}
uint32_t w32_InterlockedFlushSList(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0]) return 0;
  std::lock_guard<std::mutex> lock(g_slist32_mtx);
  auto* hdr = static_cast<uint32_t*>(p32(a[0]));
  uint32_t first = hdr[0];
  hdr[0] = 0;
  hdr[1] &= 0xFFFF0000u;
  return first;
}
uint32_t w32_QueryDepthSList(const uint32_t* a, cpu::Guest32Regs*) {
  return a[0] ? (static_cast<const uint32_t*>(p32(a[0]))[1] & 0xFFFFu) : 0u;
}

uint32_t w32_GetProcessHeaps(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] >= 1 && a[1]) *static_cast<uint32_t*>(p32(a[1])) = cpu::get_process_peb32()->ProcessHeap;
  return 1;
}
uint32_t w32_HeapValidate(const uint32_t*, cpu::Guest32Regs*) { return 1; }
uint32_t w32_HeapCompact(const uint32_t*, cpu::Guest32Regs*)  { return 65536; }
uint32_t w32_HeapQueryInformation(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[2] && a[3] >= 4) *static_cast<uint32_t*>(p32(a[2])) = 0;
  if (a[4]) *static_cast<uint32_t*>(p32(a[4])) = 4;
  return 1;
}
uint32_t w32_GetModuleHandleExW(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[0];
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  pe::LoadedModule* mod = nullptr;
  if (flags & 4u) mod = Runtime::instance().find_module_containing_address(a[1]);
  else if (!a[1]) mod = Runtime::instance().main_module();
  else {
    auto* ws = static_cast<LPCWSTR>(p32(a[1]));
    mod = Runtime::instance().find_loaded_module(utf::wstr_to_utf8(ws));
  }
  if (!mod) { cpu::set_last_error(kErrorModNotFound); return 0; }
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(mod->base);
  return 1;
}

uint32_t w32_GetModuleHandleExA(const uint32_t* a, cpu::Guest32Regs*) {
  uint32_t flags = a[0];
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = 0;
  pe::LoadedModule* mod = nullptr;
  if (flags & 4u) mod = Runtime::instance().find_module_containing_address(a[1]);
  else if (!a[1]) mod = Runtime::instance().main_module();
  else mod = Runtime::instance().find_loaded_module(utf::ansi_to_utf8(static_cast<const char*>(p32(a[1]))));
  if (!mod) { cpu::set_last_error(kErrorModNotFound); return 0; }
  if (a[2]) *static_cast<uint32_t*>(p32(a[2])) = to32(mod->base);
  return 1;
}

} // namespace

bool find_pe_rsrc_data(uint32_t hmod32, uint32_t type_id, uint32_t name_id,
                       const uint8_t** out_data, uint32_t* out_size) {
  auto* mod = Runtime::instance().find_module_by_handle(p32(hmod32));
  if (!mod || mod->is_synthetic || !mod->base) return false;
  uint32_t pe_off = 0;
  std::memcpy(&pe_off, mod->base + 0x3C, 4);
  size_t dd_off = pe_off + 24 + (mod->is_64bit ? 112u : 96u);
  uint32_t rsrc_rva = 0, rsrc_sz = 0;
  std::memcpy(&rsrc_rva, mod->base + dd_off + 16, 4);
  std::memcpy(&rsrc_sz,  mod->base + dd_off + 20, 4);
  if (!rsrc_rva || rsrc_rva + rsrc_sz > mod->mapped_size) return false;

  const uint8_t* rbase = mod->base + rsrc_rva;
  uint32_t t_off = find_rsrc_dir_child(rbase, rsrc_sz, 0, type_id, false);
  if (t_off == 0xFFFFFFFFu || !(t_off & 0x80000000u)) return false;
  uint32_t n_off = find_rsrc_dir_child(rbase, rsrc_sz, t_off & 0x7FFFFFFFu, name_id, false);
  if (n_off == 0xFFFFFFFFu || !(n_off & 0x80000000u)) return false;
  uint32_t l_off = find_rsrc_dir_child(rbase, rsrc_sz, n_off & 0x7FFFFFFFu, 0, true);
  if (l_off == 0xFFFFFFFFu || (l_off & 0x80000000u) || l_off + 16 > rsrc_sz) return false;

  uint32_t data_rva = 0, data_sz = 0;
  std::memcpy(&data_rva, rbase + l_off + 0, 4);
  std::memcpy(&data_sz,  rbase + l_off + 4, 4);
  if (data_rva + data_sz > mod->mapped_size) return false;
  if (out_data) *out_data = mod->base + data_rva;
  if (out_size) *out_size = data_sz;
  return true;
}

void register_wow32_k32_extra() {
  register_wow32_k32_fs();
  register_wow32_k32_proc_env();
  register_wow32_k32_str_nls();

  reg32_custom("kernel32.dll", "FindResourceW",            3, w32_FindResourceW);
  reg32_custom("kernel32.dll", "FindResourceA",            3, w32_FindResourceA);
  reg32_custom("kernel32.dll", "FindResourceExW",          4, w32_FindResourceExW);
  reg32_custom("kernel32.dll", "FindResourceExA",          4, w32_FindResourceExA);
  reg32_custom("kernel32.dll", "SizeofResource",           2, w32_SizeofResource);
  reg32_custom("kernel32.dll", "LoadResource",             2, w32_LoadResource);
  reg32_custom("kernel32.dll", "LockResource",             1, w32_LockResource);
  reg32_custom("kernel32.dll", "CreateThread",             6, w32_CreateThread);
  reg32_custom("kernel32.dll", "ResumeThread",             1, w32_ResumeThread);
  reg32_custom("kernel32.dll", "SuspendThread",            1, w32_SuspendThread);
  reg32_custom("kernel32.dll", "ExitThread",               1, w32_ExitThread);
  reg32_custom("kernel32.dll", "GetThreadTimes",           5, w32_GetThreadTimes);
  reg32_custom("kernel32.dll", "OpenProcess",              3, w32_OpenProcess);
  reg32_custom("kernel32.dll", "GetProcessAffinityMask",   3, w32_GetProcessAffinityMask);
  reg32_custom("kernel32.dll", "SetThreadAffinityMask",    2, w32_SetThreadAffinityMask);
  reg32_custom("kernel32.dll", "DuplicateHandle",          7, w32_DuplicateHandle);
  reg32_custom("kernel32.dll", "GetPriorityClass",         1, w32_GetPriorityClass);
  reg32_custom("kernel32.dll", "SetPriorityClass",         2, w32_SetPriorityClass);
  reg32_fwd("kernel32.dll",    "CreateEventA",             4);
  reg32_fwd("kernel32.dll",    "CreateEventExW",           4);
  reg32_fwd("kernel32.dll",    "CreateEventExA",           4);
  reg32_fwd("kernel32.dll",    "OpenEventW",               3);
  reg32_fwd("kernel32.dll",    "OpenEventA",               3);
  reg32_fwd("kernel32.dll",    "CreateMutexW",             3);
  reg32_fwd("kernel32.dll",    "CreateMutexA",             3);
  reg32_fwd("kernel32.dll",    "OpenMutexW",               3);
  reg32_fwd("kernel32.dll",    "OpenMutexA",               3);
  reg32_custom("kernel32.dll", "ReleaseMutex",             1, w32_ReleaseMutex);
  reg32_fwd("kernel32.dll",    "CreateSemaphoreW",         4);
  reg32_fwd("kernel32.dll",    "CreateSemaphoreA",         4);
  reg32_fwd("kernel32.dll",    "CreateSemaphoreExW",       6);
  reg32_fwd("kernel32.dll",    "OpenSemaphoreW",           3);
  reg32_fwd("kernel32.dll",    "OpenSemaphoreA",           3);
  reg32_custom("kernel32.dll", "ReleaseSemaphore",         3, w32_ReleaseSemaphore);
  reg32_custom("kernel32.dll", "WaitForMultipleObjects",   4, w32_WaitForMultipleObjects);
  reg32_custom("kernel32.dll", "GlobalMemoryStatus",       1, w32_GlobalMemoryStatus);
  reg32_custom("kernel32.dll", "InitializeSListHead",        1, w32_InitializeSListHead);
  reg32_custom("kernel32.dll", "InterlockedPushEntrySList",  2, w32_InterlockedPushEntrySList);
  reg32_custom("kernel32.dll", "InterlockedPopEntrySList",   1, w32_InterlockedPopEntrySList);
  reg32_custom("kernel32.dll", "InterlockedFlushSList",      1, w32_InterlockedFlushSList);
  reg32_custom("kernel32.dll", "QueryDepthSList",            1, w32_QueryDepthSList);
  reg32_custom("ntdll.dll",    "RtlInitializeSListHead",     1, w32_InitializeSListHead);
  reg32_custom("ntdll.dll",    "RtlInterlockedPushEntrySList",2, w32_InterlockedPushEntrySList);
  reg32_custom("ntdll.dll",    "RtlInterlockedPopEntrySList", 1, w32_InterlockedPopEntrySList);
  reg32_custom("ntdll.dll",    "RtlInterlockedFlushSList",    1, w32_InterlockedFlushSList);
  reg32_custom("ntdll.dll",    "RtlQueryDepthSList",          1, w32_QueryDepthSList);
  reg32_fwd("kernel32.dll",    "AddAtomA",                 1);
  reg32_fwd("kernel32.dll",    "AddAtomW",                 1);
  reg32_fwd("kernel32.dll",    "FindAtomA",                1);
  reg32_fwd("kernel32.dll",    "FindAtomW",                1);
  reg32_fwd("kernel32.dll",    "GetAtomNameA",             3);
  reg32_fwd("kernel32.dll",    "GetAtomNameW",             3);
  reg32_fwd("kernel32.dll",    "DeleteAtom",               1);
  reg32_fwd("kernel32.dll",    "GlobalAddAtomA",           1);
  reg32_fwd("kernel32.dll",    "GlobalAddAtomW",           1);
  reg32_fwd("kernel32.dll",    "GlobalFindAtomA",          1);
  reg32_fwd("kernel32.dll",    "GlobalFindAtomW",          1);
  reg32_fwd("kernel32.dll",    "GlobalGetAtomNameA",       3);
  reg32_fwd("kernel32.dll",    "GlobalGetAtomNameW",       3);
  reg32_fwd("kernel32.dll",    "GlobalDeleteAtom",         1);
  reg32_fwd("kernel32.dll",    "GetLogicalDrives",         0);
  reg32_fwd("kernel32.dll",    "SignalObjectAndWait",      4);
  reg32_fwd("kernel32.dll",    "GetSystemDefaultLangID",   0);
  reg32_fwd("kernel32.dll",    "GetUserDefaultLangID",     0);
  reg32_fwd("kernel32.dll",    "GetProfileStringA",        5);
  reg32_fwd("kernel32.dll",    "GetShortPathNameA",        3);
  reg32_fwd("kernel32.dll",    "GetLongPathNameA",         3);
  reg32_fwd("kernel32.dll",    "WinExec",                  2);
  reg32_custom("kernel32.dll", "GetProcessHeaps",          2, w32_GetProcessHeaps);
  reg32_custom("kernel32.dll", "HeapValidate",             3, w32_HeapValidate);
  reg32_custom("kernel32.dll", "HeapCompact",              2, w32_HeapCompact);
  reg32_custom("kernel32.dll", "HeapQueryInformation",     5, w32_HeapQueryInformation);
  reg32_custom("kernel32.dll", "GetModuleHandleExW",          3, w32_GetModuleHandleExW);
  reg32_custom("kernel32.dll", "GetModuleHandleExA",          3, w32_GetModuleHandleExA);
  reg32_custom("kernel32.dll", "CreateTimerQueue",            0, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 0x05DF0001u; });
  reg32_custom("kernel32.dll", "CreateTimerQueueTimer",       7, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    uint32_t id = create_timer_queue_timer_32(a[2], a[3], a[4], a[5], a[6]);
    if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = id;
    return id ? 1u : 0u;
  });
  reg32_custom("kernel32.dll", "ChangeTimerQueueTimer",       4, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return change_timer_queue_timer_32(a[1], a[2], a[3]) ? 1u : 0u;
  });
  reg32_custom("kernel32.dll", "DeleteTimerQueueTimer",       3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return delete_timer_queue_timer_32(a[1], a[2]) ? 1u : 0u;
  });
  reg32_custom("kernel32.dll", "DeleteTimerQueue",            1, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t {
    return 1u;
  });
  reg32_custom("kernel32.dll", "DeleteTimerQueueEx",          2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    if (a[1] && a[1] != 0xFFFFFFFFu) {
      using SetEvFn = BOOL (URN_MS_ABI*)(HANDLE);
      if (auto fn = reinterpret_cast<SetEvFn>(Runtime::instance().get_host_proc_address("kernel32.dll", "SetEvent"))) {
        fn(unwrap_h32(a[1]));
      }
    }
    return 1u;
  });
  reg32_custom("kernel32.dll", "RegisterWaitForSingleObject", 6, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    uint32_t id = register_wait_32(a[1], a[2], a[3], a[4], a[5]);
    if (a[0]) *static_cast<uint32_t*>(p32(a[0])) = id;
    return id ? 1u : 0u;
  });
  reg32_custom("kernel32.dll", "UnregisterWait",              1, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return unregister_wait_32(a[0], 0) ? 1u : 0u;
  });
  reg32_custom("kernel32.dll", "UnregisterWaitEx",            2, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return unregister_wait_32(a[0], a[1]) ? 1u : 0u;
  });
  reg32_custom("kernel32.dll", "QueueUserWorkItem",           3, [](const uint32_t* a, cpu::Guest32Regs*) -> uint32_t {
    return queue_user_work_item_32(a[0], a[1]) ? 1u : 0u;
  });
  reg32_fwd("kernel32.dll",    "CancelIo",                    1);
  reg32_fwd("kernel32.dll",    "CancelIoEx",                  2);
  reg32_fwd("kernel32.dll",    "SetThreadExecutionState",     1);
  reg32_fwd("kernel32.dll",    "GetOverlappedResult",         4);
  reg32_fwd("kernel32.dll",    "LocalFileTimeToFileTime",     2);
  reg32_fwd("kernel32.dll",    "MoveFileExA",                 3);
  reg32_fwd("kernel32.dll",    "GetDiskFreeSpaceW",           5);
  reg32_fwd("kernel32.dll",    "FlushViewOfFile",             2);
  reg32_fwd("kernel32.dll",    "DisableThreadLibraryCalls",   1);
  reg32_fwd("kernel32.dll",    "GetConsoleWindow",            0);
  reg32_fwd("kernel32.dll",    "GetSystemPowerStatus",        1);
  reg32_fwd("kernel32.dll",    "GetSystemTimes",              3);
  reg32_fwd("kernel32.dll",    "GetThreadId",                 1);
  reg32_fwd("kernel32.dll",    "SetThreadErrorMode",          2);
  reg32_fwd("kernel32.dll",    "Beep",                        2);
  reg32_fwd("kernel32.dll",    "SetDllDirectoryW",            1);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileSectionA",   4);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileSectionW",   4);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileSectionNamesA", 3);
  reg32_fwd("kernel32.dll",    "GetPrivateProfileSectionNamesW", 3);
  reg32_fwd("kernel32.dll",    "WaitForMultipleObjectsEx",    5);
  reg32_fwd("kernel32.dll",    "VerifyConsoleIoHandle",       1);
  reg32_fwd("kernel32.dll",    "CreateHardLinkW",             3);

  reg32_fwd("kernel32.dll", "FlsGetValue2",                1);
  reg32_fwd("kernel32.dll", "GlobalMemoryStatusEx",        1);
  reg32_fwd("kernel32.dll", "FlushProcessWriteBuffers",    0);
  reg32_fwd("kernel32.dll", "GetCurrentProcessorNumber",   0);
  reg32_fwd("kernel32.dll", "GetCurrentProcessorNumberEx", 1);
  reg32_fwd("kernel32.dll", "GetNumaHighestNodeNumber",    1);
  reg32_fwd("kernel32.dll", "GetActiveProcessorGroupCount",0);
  reg32_fwd("kernel32.dll", "GetMaximumProcessorGroupCount",0);
  reg32_fwd("kernel32.dll", "GetActiveProcessorCount",     1);
  reg32_fwd("kernel32.dll", "GetMaximumProcessorCount",    1);
  reg32_fwd("kernel32.dll", "GetProcessTimes",             5);
  reg32_fwd("kernel32.dll", "SwitchToThread",              0);
  reg32_fwd("ntdll.dll",    "RtlGetVersion",               1);
}

} // namespace urn::win32
