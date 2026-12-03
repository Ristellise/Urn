#pragma once

#include <cstddef>
#include <cstdint>

namespace urn::cpu {

#if defined(URN_HOST_X86_64)
#define URN_MS_ABI __attribute__((ms_abi))
#else
#define URN_MS_ABI
#endif

// Exact Win64 PEB layout for fields read directly by MSVC CRT, Unity, and BoehmGC.
struct alignas(16) Win64PEB {
  uint8_t  InheritedAddressSpace;      // 0x00
  uint8_t  ReadImageFileExecOptions;   // 0x01
  uint8_t  BeingDebugged;              // 0x02 (IsDebuggerPresent)
  uint8_t  BitField;                   // 0x03
  uint8_t  Padding0[4];                // 0x04
  uint64_t Mutant;                     // 0x08
  uint64_t ImageBaseAddress;           // 0x10 (main .exe base)
  uint64_t Ldr;                        // 0x18 (PEB_LDR_DATA*)
  uint64_t ProcessParameters;          // 0x20 (RTL_USER_PROCESS_PARAMETERS*)
  uint64_t SubSystemData;              // 0x28
  uint64_t ProcessHeap;                // 0x30 (GetProcessHeap)
  uint8_t  ReservedRest[0x200];
};
static_assert(offsetof(Win64PEB, BeingDebugged) == 0x02);
static_assert(offsetof(Win64PEB, ImageBaseAddress) == 0x10);
static_assert(offsetof(Win64PEB, ProcessHeap) == 0x30);

// Exact Win64 NT_TIB + TEB layout (pointed to by gs:0 on x86_64).
// Critical offsets verified against Windows x64 ABI:
//   gs:[0x00] ExceptionList
//   gs:[0x08] StackBase  (high address of stack, scanned by BoehmGC!)
//   gs:[0x10] StackLimit (low address of stack, scanned by BoehmGC!)
//   gs:[0x30] Self       (linear address of TEB itself: __readgsqword(0x30))
//   gs:[0x40] ProcessId
//   gs:[0x48] ThreadId
//   gs:[0x58] ThreadLocalStoragePointer (array of module static .tls blocks!)
//   gs:[0x60] ProcessEnvironmentBlock (PEB*)
//   gs:[0x68] LastErrorValue (GetLastError / SetLastError)
//   gs:[0x1480] TlsSlots[64] (TlsGetValue / TlsSetValue inline access!)
struct alignas(16) Win64TEB {
  uint64_t ExceptionList;              // 0x0000
  uint64_t StackBase;                  // 0x0008
  uint64_t StackLimit;                 // 0x0010
  uint64_t SubSystemTib;               // 0x0018
  uint64_t FiberData;                  // 0x0020
  uint64_t ArbitraryUserPointer;       // 0x0028
  Win64TEB* Self;                      // 0x0030
  uint64_t EnvironmentPointer;         // 0x0038
  uint64_t ClientIdUniqueProcess;      // 0x0040
  uint64_t ClientIdUniqueThread;       // 0x0048
  uint64_t ActiveRpcHandle;            // 0x0050
  void**   ThreadLocalStoragePointer;  // 0x0058
  Win64PEB* ProcessEnvironmentBlock;   // 0x0060
  uint32_t LastErrorValue;             // 0x0068
  uint32_t CountOfOwnedCriticalSections; // 0x006C
  uint8_t  ReservedPad[0x1480 - 0x0070];
  void*    TlsSlots[64];               // 0x1480 .. 0x1680
  // Urn WoW32 bridge scratch fields (accessed via %gs: in 64-bit mode, untouched by 32-bit FS:):
  uint64_t Wow32SavedRsp64;            // 0x1680
  uint32_t Wow32SavedEsp32;            // 0x1688
  uint32_t Wow32FsSel;                 // 0x168C (LDT selector for 32-bit FS: -> Win32TEB)
  uint64_t Wow32FarJump;               // 0x1690 (6-byte m16:32 far pointer { uint32_t eip; uint16_t cs=0x23; })
  uint64_t Wow32Teb32Ptr;              // 0x1698 (Win32TEB* in low-4GB)
  uint64_t Wow32HostFsBase;            // 0x16A0 (glibc 64-bit FS_BASE saved via ARCH_GET_FS)
  uint32_t Wow32HasFsgsbase;           // 0x16A8 (1 if wrfsbase instruction is usable)
  uint32_t Wow32Reserved;              // 0x16AC
  uint64_t Wow32CallChain;             // 0x16B0 (linked list of active call_guest32 frames for SEH unwind matching)
  uint8_t  ReservedTail[0x1C8];
};
static_assert(offsetof(Win64TEB, StackBase) == 0x08);
static_assert(offsetof(Win64TEB, StackLimit) == 0x10);
static_assert(offsetof(Win64TEB, Self) == 0x30);
static_assert(offsetof(Win64TEB, ClientIdUniqueProcess) == 0x40);
static_assert(offsetof(Win64TEB, ClientIdUniqueThread) == 0x48);
static_assert(offsetof(Win64TEB, ThreadLocalStoragePointer) == 0x58);
static_assert(offsetof(Win64TEB, ProcessEnvironmentBlock) == 0x60);
static_assert(offsetof(Win64TEB, LastErrorValue) == 0x68);
static_assert(offsetof(Win64TEB, TlsSlots) == 0x1480);
static_assert(offsetof(Win64TEB, Wow32SavedRsp64) == 0x1680);
static_assert(offsetof(Win64TEB, Wow32SavedEsp32) == 0x1688);
static_assert(offsetof(Win64TEB, Wow32FsSel) == 0x168C);
static_assert(offsetof(Win64TEB, Wow32FarJump) == 0x1690);
static_assert(offsetof(Win64TEB, Wow32Teb32Ptr) == 0x1698);
static_assert(offsetof(Win64TEB, Wow32HostFsBase) == 0x16A0);
static_assert(offsetof(Win64TEB, Wow32HasFsgsbase) == 0x16A8);
static_assert(offsetof(Win64TEB, Wow32CallChain) == 0x16B0);

// Initializes the singleton guest Win64PEB.
Win64PEB* init_process_peb(uint64_t main_image_base);
Win64PEB* get_process_peb();

// Initializes and binds a Win64TEB (including real pthread stack bounds + ARCH_SET_GS on Linux x86_64)
// for the calling thread. Safe to call multiple times on the same thread.
Win64TEB* init_current_thread_teb();
Win64TEB* current_teb();
Win64TEB* try_current_teb(); // Non-allocating, safe inside crash/signal handlers!

uint32_t get_last_error();
void set_last_error(uint32_t err);

// Installs SIGSEGV/SIGILL/SIGBUS/SIGFPE diagnostic & VEH handler so crashes inside
// guest PE code print exact module + RVA + register dump instead of silent "Segmentation fault".
void install_exception_handlers();

} // namespace urn::cpu
