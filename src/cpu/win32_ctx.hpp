#pragma once

#include <cstddef>
#include <cstdint>

namespace urn::cpu {

// Exact 32-bit Windows PEB layout (mapped strictly < 2 GB).
struct alignas(16) Win32PEB {
  uint8_t  InheritedAddressSpace;      // 0x00
  uint8_t  ReadImageFileExecOptions;   // 0x01
  uint8_t  BeingDebugged;              // 0x02
  uint8_t  BitField;                   // 0x03
  uint32_t Mutant;                     // 0x04
  uint32_t ImageBaseAddress;           // 0x08
  uint32_t Ldr;                        // 0x0C
  uint32_t ProcessParameters;          // 0x10
  uint32_t SubSystemData;              // 0x14
  uint32_t ProcessHeap;                // 0x18
  uint8_t  ReservedRest[0x200];
};
static_assert(offsetof(Win32PEB, BeingDebugged) == 0x02);
static_assert(offsetof(Win32PEB, ImageBaseAddress) == 0x08);
static_assert(offsetof(Win32PEB, ProcessParameters) == 0x10);
static_assert(offsetof(Win32PEB, ProcessHeap) == 0x18);

// Exact 32-bit Windows NT_TIB + TEB layout (pointed to by FS:0 in 32-bit compat mode).
struct alignas(16) Win32TEB {
  uint32_t ExceptionList;              // 0x0000 (FS:[0x00] SEH chain, 0xFFFFFFFF = end)
  uint32_t StackBase;                  // 0x0004 (top of 32-bit stack)
  uint32_t StackLimit;                 // 0x0008 (bottom of 32-bit stack)
  uint32_t SubSystemTib;               // 0x000C
  uint32_t FiberData;                  // 0x0010
  uint32_t ArbitraryUserPointer;       // 0x0014
  uint32_t Self;                       // 0x0018 (linear 32-bit addr of this Win32TEB)
  uint32_t EnvironmentPointer;         // 0x001C
  uint32_t ClientIdUniqueProcess;      // 0x0020
  uint32_t ClientIdUniqueThread;       // 0x0024
  uint32_t ActiveRpcHandle;            // 0x0028
  uint32_t ThreadLocalStoragePointer;  // 0x002C (uint32_t* array of module .tls blocks)
  uint32_t ProcessEnvironmentBlock;    // 0x0030 (Win32PEB*)
  uint32_t LastErrorValue;             // 0x0034
  uint32_t CountOfOwnedCriticalSections; // 0x0038
  uint8_t  ReservedPad[0x0E10 - 0x003C];
  uint32_t TlsSlots[64];               // 0x0E10 .. 0x0F10
  uint8_t  ReservedTail[0x100];        // 0x0F10 .. 0x1010
  uint32_t UrnFlsSlots[128];           // 0x1010 .. 0x1210 (fast guest FLS slots)
  uint32_t UrnSlabHeads[4];            // 0x1210 .. 0x1220 (thread-local small-block freelists: 32,64,128,256B)
  uint32_t UrnSlabCounts[4];           // 0x1220 .. 0x1230 (cached block count per class)
};
static_assert(offsetof(Win32TEB, ExceptionList) == 0x00);
static_assert(offsetof(Win32TEB, StackBase) == 0x04);
static_assert(offsetof(Win32TEB, StackLimit) == 0x08);
static_assert(offsetof(Win32TEB, Self) == 0x18);
static_assert(offsetof(Win32TEB, ClientIdUniqueProcess) == 0x20);
static_assert(offsetof(Win32TEB, ClientIdUniqueThread) == 0x24);
static_assert(offsetof(Win32TEB, ThreadLocalStoragePointer) == 0x2C);
static_assert(offsetof(Win32TEB, ProcessEnvironmentBlock) == 0x30);
static_assert(offsetof(Win32TEB, LastErrorValue) == 0x34);
static_assert(offsetof(Win32TEB, TlsSlots) == 0x0E10);
static_assert(offsetof(Win32TEB, UrnFlsSlots) == 0x1010);
static_assert(offsetof(Win32TEB, UrnSlabHeads) == 0x1210);
static_assert(offsetof(Win32TEB, UrnSlabCounts) == 0x1220);

Win32PEB* init_process_peb32(uint32_t main_image_base);
Win32PEB* get_process_peb32();

// Initializes a Win32TEB, 4 MB low-4GB guest stack, and LDT FS: selector for the calling thread.
// Must be called after init_current_thread_teb() (Win64TEB).
Win32TEB* init_current_thread_teb32();
Win32TEB* current_teb32();
void      cleanup_current_thread_teb32();

// Async-signal-safe hardware exception dispatcher for 32-bit `FS:[0]` SEH frames
// (redirects guest 32-bit ucontext to `ntdll.dll!KiUserExceptionDispatcher` before rt_sigreturn).
bool try_dispatch_win32_seh_signal(int sig, void* siginfo_raw, void* uctx_raw);

} // namespace urn::cpu
