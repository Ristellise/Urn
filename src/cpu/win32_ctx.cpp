#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "common/log.hpp"

#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(URN_HOST_X86_64)
#include <asm/ldt.h>
#include <asm/prctl.h>
#include <cpuid.h>
#endif

namespace urn::cpu {

namespace {

constexpr size_t kGuest32StackSize = 4 * 1024 * 1024; // 4 MB 32-bit stack per thread
constexpr uint32_t kMaxLdtSlots = 512;

Win32PEB* g_peb32 = nullptr;
std::mutex g_ldt_mtx;
bool g_ldt_used[kMaxLdtSlots]{};

thread_local Win32TEB* t_teb32 = nullptr;
thread_local uint32_t  t_ldt_slot = 0xFFFFFFFFu;
thread_local void*     t_guest_stack = nullptr;

bool detect_fsgsbase_support() {
#if defined(URN_HOST_X86_64)
  static int s_cached = -1;
  if (s_cached < 0) {
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) && (ebx & (1u << 0))) {
      // Verify kernel actually enabled CR4.FSGSBASE by reading AT_HWCAP2 or testing rdfsbase
      // On Linux 5.9+ with fsgsbase in /proc/cpuinfo, rdfsbase succeeds in user mode.
      uint64_t dummy = 0;
      __asm__ volatile("rdfsbase %0" : "=r"(dummy));
      s_cached = 1;
    } else {
      s_cached = 0;
    }
  }
  return s_cached == 1;
#else
  return false;
#endif
}

uint32_t alloc_ldt_slot_for_teb32(Win32TEB* teb) {
#if defined(URN_HOST_X86_64)
  std::lock_guard<std::mutex> lock(g_ldt_mtx);
  uint32_t slot = 0xFFFFFFFFu;
  for (uint32_t i = 1; i < kMaxLdtSlots; ++i) {
    if (!g_ldt_used[i]) {
      g_ldt_used[i] = true;
      slot = i;
      break;
    }
  }
  if (slot == 0xFFFFFFFFu) {
    URN_ERROR("win32", "Exhausted LDT slots for TEB32!");
    return 0;
  }

  struct user_desc ud{};
  ud.entry_number    = slot;
  ud.base_addr       = static_cast<unsigned int>(reinterpret_cast<uintptr_t>(teb));
  ud.limit           = static_cast<unsigned int>(sizeof(Win32TEB) - 1); // full TEB32 segment
  ud.seg_32bit       = 1;
  ud.contents        = MODIFY_LDT_CONTENTS_DATA;
  ud.read_exec_only  = 0;
  ud.limit_in_pages  = 0;
  ud.seg_not_present = 0;
  ud.useable         = 1;

  long rc = syscall(SYS_modify_ldt, 1 /*write*/, &ud, sizeof(ud));
  if (rc != 0) {
    URN_ERROR("win32", "SYS_modify_ldt failed for slot %u (rc=%ld)!", slot, rc);
    g_ldt_used[slot] = false;
    return 0;
  }
  t_ldt_slot = slot;
  return (slot << 3) | 7u; // TI=1 (LDT), RPL=3 (ring 3)
#else
  (void)teb;
  return 0;
#endif
}

} // namespace

Win32PEB* init_process_peb32(uint32_t main_image_base) {
  if (!g_peb32) {
    g_peb32 = static_cast<Win32PEB*>(win32::low32_calloc(1, sizeof(Win32PEB)));
    g_peb32->BeingDebugged = 0;
    g_peb32->ProcessHeap = 0x00010000u; // synthetic default heap handle (< 2GB)
    void* params = win32::low32_calloc(1, 0x400);
    g_peb32->ProcessParameters = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(params));

    // Populate PEB_LDR_DATA32 with valid self-referential circular LIST_ENTRY32 heads
    auto* ldr = static_cast<uint8_t*>(win32::low32_calloc(1, 0x40));
    uint32_t ldr32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ldr));
    uint32_t len = 0x2Cu, init1 = 1u;
    std::memcpy(ldr + 0x00, &len,   4);
    std::memcpy(ldr + 0x04, &init1, 4);
    for (uint32_t off : {0x0Cu, 0x14u, 0x1Cu}) {
      uint32_t head = ldr32 + off;
      std::memcpy(ldr + off + 0, &head, 4);
      std::memcpy(ldr + off + 4, &head, 4);
    }
    g_peb32->Ldr = ldr32;

    // Populate standard x86 PEB OS version & CPU count fields (+0x64, +0xA4..+0xB0)
    auto* raw = reinterpret_cast<uint8_t*>(g_peb32);
    uint32_t ncpu = 4, maj = 6, min = 1, plat = 2;
    uint16_t bld = 7601;
    std::memcpy(raw + 0x64, &ncpu, 4);
    std::memcpy(raw + 0xA4, &maj,  4);
    std::memcpy(raw + 0xA8, &min,  4);
    std::memcpy(raw + 0xAC, &bld,  2);
    std::memcpy(raw + 0xB0, &plat, 4);
  }
  if (main_image_base != 0) {
    g_peb32->ImageBaseAddress = main_image_base;
  }
  return g_peb32;
}

Win32PEB* get_process_peb32() {
  if (!g_peb32) return init_process_peb32(0);
  return g_peb32;
}

Win32TEB* init_current_thread_teb32() {
  if (t_teb32) return t_teb32;

  auto* teb64 = init_current_thread_teb();
  auto* teb = static_cast<Win32TEB*>(win32::low32_calloc(1, sizeof(Win32TEB)));
  void* stack_mem = win32::alloc_low32_pages(kGuest32StackSize, 0, PROT_READ | PROT_WRITE);
  t_guest_stack = stack_mem;

  uint32_t stack_lo = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(stack_mem));
  uint32_t stack_hi = stack_lo + static_cast<uint32_t>(kGuest32StackSize);

  teb->ExceptionList = 0xFFFFFFFFu; // End of 32-bit SEH chain
  teb->StackBase     = stack_hi;
  teb->StackLimit    = stack_lo;
  teb->Self          = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(teb));
  teb->ClientIdUniqueProcess = static_cast<uint32_t>(getpid());
  teb->ClientIdUniqueThread  = static_cast<uint32_t>(syscall(SYS_gettid));
  teb->ProcessEnvironmentBlock = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(get_process_peb32()));
  void* tls_arr = win32::low32_calloc(256, sizeof(uint32_t));
  teb->ThreadLocalStoragePointer = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tls_arr));

  uint32_t fs_sel = alloc_ldt_slot_for_teb32(teb);

  uint64_t host_fs_base = 0;
#if defined(URN_HOST_X86_64)
  syscall(SYS_arch_prctl, ARCH_GET_FS, &host_fs_base);
#endif

  teb64->Wow32SavedEsp32  = (stack_hi - 0x100u) & ~0xFu;
  teb64->Wow32FsSel       = fs_sel;
  teb64->Wow32Teb32Ptr    = reinterpret_cast<uint64_t>(teb);
  teb64->Wow32HostFsBase  = host_fs_base;
  teb64->Wow32HasFsgsbase = detect_fsgsbase_support() ? 1u : 0u;

  t_teb32 = teb;
  win32::Runtime::instance().init_thread_static_tls(teb64);
  URN_INFO("win32", "Bound TEB32 @ 0x%08x (FS=0x%x, stack=0x%08x..0x%08x, fsgsbase=%u, tid=%u)",
           teb->Self, fs_sel, stack_lo, stack_hi, teb64->Wow32HasFsgsbase, teb->ClientIdUniqueThread);
  return teb;
}

Win32TEB* current_teb32() {
  return t_teb32;
}

void cleanup_current_thread_teb32() {
  if (t_ldt_slot != 0xFFFFFFFFu && t_ldt_slot < kMaxLdtSlots) {
    std::lock_guard<std::mutex> lock(g_ldt_mtx);
    g_ldt_used[t_ldt_slot] = false;
    t_ldt_slot = 0xFFFFFFFFu;
  }
  if (t_guest_stack) {
    munmap(t_guest_stack, kGuest32StackSize);
    t_guest_stack = nullptr;
  }
  if (t_teb32) {
    win32::low32_fast_slab_drain_thread(t_teb32->UrnSlabHeads, t_teb32->UrnSlabCounts);
    if (t_teb32->ThreadLocalStoragePointer) {
      win32::low32_free(reinterpret_cast<void*>(static_cast<uintptr_t>(t_teb32->ThreadLocalStoragePointer)));
    }
    win32::low32_free(t_teb32);
    t_teb32 = nullptr;
  }
}

} // namespace urn::cpu
