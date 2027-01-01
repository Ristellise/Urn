#include "cpu/exec_backend.hpp"
#include "cpu/win32_thunk.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "runtime/lowmem32.hpp"
#include "common/log.hpp"
#include "common/perf_stats.hpp"

#include <cstring>
#include <mutex>
#include <sys/mman.h>

namespace urn::cpu {

namespace {

constexpr size_t kBridgeArenaSize = 512 * 1024; // 512 KB (0x300..0x38000 thunks, 0x38000..0x40000 fast-stub export wrappers, upper 256 KB PE32 export dir)
constexpr size_t kThunkLimitOff   = 224 * 1024;
constexpr size_t kThunkStartOff   = 0x300;
constexpr size_t kThunkStride     = 32;

std::mutex g_thunk_mtx;
uint8_t* g_bridge = nullptr;
size_t g_thunk_used = kThunkStartOff;
[[maybe_unused]] uint32_t g_ret_stub32 = 0;
uint32_t g_thunk_stub32 = 0;
Thunk32HandlerFn g_handler = nullptr;

} // namespace

extern "C" void urn_win32_thunk_dispatch_c(Guest32Regs* regs) {
  uint32_t esp = regs->esp;
  uint32_t thunk_id = *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(esp));
  uint32_t ret_eip  = *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(esp + 4));
  // Default: pop thunk_id + ret_eip (handler adjusts regs->esp further for __stdcall args!)
  regs->eip = ret_eip;
  if (g_handler) {
    g_handler(thunk_id, regs);
  } else {
    regs->esp = esp + 8;
    regs->eax = 0;
  }
}

#if defined(URN_HOST_X86_64)

extern "C" uint32_t urn_enter_guest32_asm(uint32_t fn32, uint32_t esp32, uint32_t* out_edx, uint32_t expected_esp32);
extern "C" void urn_guest32_return_epilog();
extern "C" void urn_thunk32_common_64();

__asm__(
  ".text\n"
  ".global urn_enter_guest32_asm\n"
  ".type urn_enter_guest32_asm, @function\n"
  "urn_enter_guest32_asm:\n"
  // SysV args: edi = fn32, esi = esp32, rdx = out_edx, ecx = expected_esp32
  "  pushq %rbx\n"
  "  pushq %rbp\n"
  "  pushq %r12\n"
  "  pushq %r13\n"
  "  pushq %r14\n"
  "  pushq %r15\n"
  // Push 32-byte Call32Node (total 10 pushes = even -> keeps 16n+8 alignment):
  //   [rsp+0x18] = out_edx
  //   [rsp+0x10] = prev Wow32SavedRsp64
  //   [rsp+0x08] = expected_esp32 (32-bit ESP right after guest ret pops return stub)
  //   [rsp+0x00] = prev Wow32CallChain
  "  pushq %rdx\n"
  "  pushq %gs:0x1680\n"
  "  movl  %ecx, %ecx\n"
  "  pushq %rcx\n"
  "  pushq %gs:0x16b0\n"
  "  movq  %rsp, %gs:0x16b0\n"
  "  movq  %rsp, %gs:0x1680\n"
  // Build 6-byte m16:32 far pointer { fn32, 0x0023 } in Win64TEB::Wow32FarJump (%gs:0x1690)
  "  movl %edi, %gs:0x1690\n"
  "  movw $0x0023, %gs:0x1694\n"
  "  movq %gs:0x30, %r11\n"         // r11 = Win64TEB*
  "  leaq 0x1690(%r11), %r11\n"     // r11 = &teb64->Wow32FarJump
  // Load flat 32-bit DS/ES (0x2B = __USER_DS) and LDT FS selector (TEB32), then switch ESP!
  "  movw $0x002b, %ax\n"
  "  movw %ax, %ds\n"
  "  movw %ax, %es\n"
  "  movl %gs:0x168c, %eax\n"
  "  movw %ax, %fs\n"
  "  movl %esi, %esp\n"             // zero-extended 32-bit guest stack pointer
  "  xorl %eax, %eax\n"
  "  xorl %ebp, %ebp\n"
  "  ljmp *(%r11)\n"                // far jump to CS=0x23, EIP=fn32!

  ".global urn_guest32_return_epilog\n"
  ".type urn_guest32_return_epilog, @function\n"
  "urn_guest32_return_epilog:\n"
  // Entered in 64-bit mode with EAX/EDX = guest32 return value, %gs:0x1688 = actual guest32 ESP!
  // Match actual_esp32 against Wow32CallChain to automatically skip any inner call_guest32
  // frames that were non-locally unwound by 32-bit SEH RtlUnwind / longjmp!
  "  movl %eax, %r8d\n"
  "  movl %edx, %r9d\n"
  "  movq %gs:0x16b0, %rcx\n"
  "  movl %gs:0x1688, %r10d\n"
  ".Lret_match_node:\n"
  "  cmpq $0, 0x00(%rcx)\n"
  "  je   .Lret_found_node\n"
  "  cmpl 0x08(%rcx), %r10d\n"
  "  jbe  .Lret_found_node\n"
  "  movq 0x00(%rcx), %rcx\n"
  "  jmp  .Lret_match_node\n"
  ".Lret_found_node:\n"
  "  movq %rcx, %rsp\n"
  "  xorl %eax, %eax\n"
  "  movw %ax, %fs\n"
  "  cmpl $0, %gs:0x16a8\n"
  "  je .Lret_sys\n"
  "  movq %gs:0x16a0, %rax\n"
  "  wrfsbase %rax\n"
  "  jmp .Lret_fs_done\n"
  ".Lret_sys:\n"
  "  movl $158, %eax\n"
  "  movl $0x1002, %edi\n"
  "  movq %gs:0x16a0, %rsi\n"
  "  syscall\n"
  ".Lret_fs_done:\n"
  "  popq %rax\n"                   // prev Wow32CallChain
  "  movq %rax, %gs:0x16b0\n"
  "  addq $8, %rsp\n"               // discard expected_esp32
  "  popq %rax\n"                   // prev Wow32SavedRsp64
  "  movq %rax, %gs:0x1680\n"
  "  popq %rdx\n"                   // out_edx
  "  testq %rdx, %rdx\n"
  "  jz .Lret_no_edx\n"
  "  movl %r9d, (%rdx)\n"
  ".Lret_no_edx:\n"
  "  movl %r8d, %eax\n"
  "  popq %r15\n"
  "  popq %r14\n"
  "  popq %r13\n"
  "  popq %r12\n"
  "  popq %rbp\n"
  "  popq %rbx\n"
  "  ret\n"

  ".global urn_thunk32_common_64\n"
  ".type urn_thunk32_common_64, @function\n"
  "urn_thunk32_common_64:\n"
  // Entered in 64-bit mode with RSP = host 64-bit RSP (16n+8 from urn_enter_guest32_asm),
  // %gs:0x1688 = guest32 ESP, and ALL 32-bit GPRs (eax..ebp) intact!
  // Prune any inner Wow32CallChain frames abandoned by in-frame 32-bit SEH `jmp catch`!
  "  movq %gs:0x16b0, %r11\n"
  "  testq %r11, %r11\n"
  "  jz .Lthk_chain_ok\n"
  "  movl %gs:0x1688, %r10d\n"
  ".Lthk_prune_chain:\n"
  "  cmpq $0, 0x00(%r11)\n"
  "  je .Lthk_set_chain\n"
  "  cmpl 0x08(%r11), %r10d\n"
  "  jbe .Lthk_set_chain\n"
  "  subl 0x08(%r11), %r10d\n"
  "  cmpl $0x400000, %r10d\n"
  "  jae .Lthk_set_chain\n"
  "  addl 0x08(%r11), %r10d\n"
  "  movq 0x00(%r11), %r11\n"
  "  movq %r11, %rsp\n"
  "  movq %r11, %gs:0x1680\n"
  "  jmp .Lthk_prune_chain\n"
  ".Lthk_set_chain:\n"
  "  movq %r11, %gs:0x16b0\n"
  ".Lthk_chain_ok:\n"
  "  movq %rsp, %r11\n"
  "  andq $-16, %rsp\n"             // guarantee 16-byte stack alignment before calling C++!
  "  subq $0x40, %rsp\n"            // 64 bytes: Guest32Regs[0..0x28] + saved_rsp64[0x30] + unaligned_rsp[0x38]
  "  movq %r11, 0x38(%rsp)\n"
  "  movl %eax, 0x00(%rsp)\n"
  "  movl %ebx, 0x04(%rsp)\n"
  "  movl %ecx, 0x08(%rsp)\n"
  "  movl %edx, 0x0c(%rsp)\n"
  "  movl %esi, 0x10(%rsp)\n"
  "  movl %edi, 0x14(%rsp)\n"
  "  movl %ebp, 0x18(%rsp)\n"
  "  movl %gs:0x1688, %eax\n"
  "  movl %eax, 0x1c(%rsp)\n"       // regs.esp
  "  movl $0, 0x20(%rsp)\n"         // regs.eip (filled by C++)
  "  movl $0, 0x24(%rsp)\n"
  "  movq %gs:0x1680, %rax\n"
  "  movq %rax, 0x30(%rsp)\n"       // save outer Wow32SavedRsp64
  "  movq %rsp, %gs:0x1680\n"       // allow nested 64->32 callbacks below this frame!
  // Restore glibc 64-bit FS_BASE before entering C++!
  "  xorl %eax, %eax\n"
  "  movw %ax, %fs\n"
  "  cmpl $0, %gs:0x16a8\n"
  "  je .Lthk_sys\n"
  "  movq %gs:0x16a0, %rax\n"
  "  wrfsbase %rax\n"
  "  jmp .Lthk_fs_done\n"
  ".Lthk_sys:\n"
  "  movl $158, %eax\n"
  "  movl $0x1002, %edi\n"
  "  movq %gs:0x16a0, %rsi\n"
  "  syscall\n"
  ".Lthk_fs_done:\n"
  "  movq %rsp, %rdi\n"
  "  call urn_win32_thunk_dispatch_c\n"
  // Restore outer Wow32SavedRsp64
  "  movq 0x30(%rsp), %rax\n"
  "  movq %rax, %gs:0x1680\n"
  // Prepare far jump back to 32-bit guest { regs.eip, 0x0023 }
  "  movl 0x20(%rsp), %eax\n"
  "  movl %eax, %gs:0x1690\n"
  "  movw $0x0023, %gs:0x1694\n"
  "  movq %gs:0x30, %r11\n"
  "  leaq 0x1690(%r11), %r11\n"
  // Reload flat 32-bit DS/ES (0x2B) and LDT FS = TEB32 selector
  "  movw $0x002b, %ax\n"
  "  movw %ax, %ds\n"
  "  movw %ax, %es\n"
  "  movl %gs:0x168c, %eax\n"
  "  movw %ax, %fs\n"
  // Restore guest 32-bit GPRs + updated ESP, then far jump to CS=0x23!
  "  movl 0x00(%rsp), %eax\n"
  "  movl 0x04(%rsp), %ebx\n"
  "  movl 0x08(%rsp), %ecx\n"
  "  movl 0x0c(%rsp), %edx\n"
  "  movl 0x10(%rsp), %esi\n"
  "  movl 0x14(%rsp), %edi\n"
  "  movl 0x18(%rsp), %ebp\n"
  "  movl 0x1c(%rsp), %esp\n"
  "  ljmp *(%r11)\n"
);

#endif

void init_win32_thunk_bridge(Thunk32HandlerFn handler) {
  std::lock_guard<std::mutex> lock(g_thunk_mtx);
  g_handler = handler;
  if (g_bridge) return;

#if defined(URN_HOST_X86_64)
  g_bridge = static_cast<uint8_t*>(
      win32::alloc_low32_aligned_64k(kBridgeArenaSize, 0x77000000ULL, PROT_READ | PROT_WRITE | PROT_EXEC));
  if (!g_bridge) {
    URN_ERROR("win32", "Failed to allocate low-4GB RWX bridge arena!");
    std::abort();
  }

  // +0x000..+0x1FF is reserved for synthetic kernel32.dll PE32 ('MZ' + 'PE\0\0' + section) headers!
  // 1. Return-from-32-bit stub at +0x200 (32-bit code): ljmp $0x0033, $ret_landing64
  uint32_t ret_land64 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bridge + 0x210));
  g_ret_stub32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bridge + 0x200));
  g_bridge[0x200] = 0xEA; // FAR JMP ptr16:32 (32-bit mode)
  std::memcpy(g_bridge + 0x201, &ret_land64, 4);
  g_bridge[0x205] = 0x33;
  g_bridge[0x206] = 0x00;
  g_bridge[0x207] = 0xC3;

  // 2. 64-bit return landing at +0x210:
  {
    uint8_t* p = g_bridge + 0x210;
    uint8_t code[] = {
      0x65, 0x89, 0x24, 0x25, 0x88, 0x16, 0x00, 0x00,
      0x65, 0x48, 0x8B, 0x24, 0x25, 0x80, 0x16, 0x00, 0x00,
      0x48, 0xB9, 0, 0, 0, 0, 0, 0, 0, 0,
      0xFF, 0xE1
    };
    uint64_t ep = reinterpret_cast<uint64_t>(&urn_guest32_return_epilog);
    std::memcpy(code + 19, &ep, 8);
    std::memcpy(p, code, sizeof(code));
  }

  // 3. Common 32->64 thunk stub at +0x240 (32-bit code): ljmp $0x0033, $thunk_landing64
  uint32_t thk_land64 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bridge + 0x250));
  g_thunk_stub32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bridge + 0x240));
  g_bridge[0x240] = 0xEA;
  std::memcpy(g_bridge + 0x241, &thk_land64, 4);
  g_bridge[0x245] = 0x33;
  g_bridge[0x246] = 0x00;
  g_bridge[0x247] = 0xC3;

  // 4. 64-bit thunk landing at +0x250:
  {
    uint8_t* p = g_bridge + 0x250;
    uint8_t code[] = {
      0x65, 0x89, 0x24, 0x25, 0x88, 0x16, 0x00, 0x00,
      0x65, 0x48, 0x8B, 0x24, 0x25, 0x80, 0x16, 0x00, 0x00,
      0x49, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,
      0x41, 0xFF, 0xE2
    };
    uint64_t tc = reinterpret_cast<uint64_t>(&urn_thunk32_common_64);
    std::memcpy(code + 19, &tc, 8);
    std::memcpy(p, code, sizeof(code));
  }

  URN_INFO("win32", "Initialized 32<->64 compat bridge @ 0x%08x (ret=0x%08x, thunk=0x%08x)",
           static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bridge)),
           g_ret_stub32, g_thunk_stub32);
#endif
}

uint8_t* win32_thunk_arena_base() { return g_bridge; }
size_t   win32_thunk_arena_size() { return g_bridge ? kBridgeArenaSize : 0; }

uint32_t alloc_win32_thunk_trampoline(uint32_t thunk_id) {
  std::lock_guard<std::mutex> lock(g_thunk_mtx);
  if (!g_bridge || g_thunk_used + kThunkStride > kThunkLimitOff) {
    URN_ERROR("win32", "32-bit thunk arena exhausted or uninitialized!");
    std::abort();
  }
  uint8_t* slot = g_bridge + g_thunk_used;
  g_thunk_used += kThunkStride;

  // Standard Microsoft hot-patchable 32-bit Win32 prologue (5-byte NOP pad before entry,
  // followed by `mov edi, edi; push ebp; mov ebp, esp; pop ebp`) so Detours/MinHook/EVB
  // inline API hooks can safely detour any Win32 API entry point.
  std::memset(slot, 0x90, 8);
  uint8_t* entry = slot + 8;
  uint32_t entry_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(entry));
  entry[0] = 0x8B; entry[1] = 0xFF; // mov edi, edi
  entry[2] = 0x55;                  // push ebp
  entry[3] = 0x8B; entry[4] = 0xEC; // mov ebp, esp
  entry[5] = 0x5D;                  // pop ebp
  entry[6] = 0xB8;                  // mov eax, g_thunk_stub32
  std::memcpy(entry + 7, &g_thunk_stub32, 4);
  entry[11] = 0x68;                 // push thunk_id
  std::memcpy(entry + 12, &thunk_id, 4);
  entry[16] = 0xFF; entry[17] = 0xE0; // jmp eax
  entry[18] = 0xC3;                   // ret

  return entry_addr;
}

uint32_t call_guest32(uint32_t fn32,
                      const uint32_t* args,
                      int nargs,
                      bool is_cdecl,
                      uint32_t* out_edx) {
#if defined(URN_HOST_X86_64)
  auto* teb64 = current_teb();
  if (!teb64->Wow32Teb32Ptr) {
    init_current_thread_teb32();
  }

  // Reserve a small redzone below current 32-bit ESP for nested calls
  uint32_t orig_esp = teb64->Wow32SavedEsp32;
  uint32_t esp = (orig_esp - 16u) & ~0xFu;

  // Push args right-to-left (standard x86 __stdcall / __cdecl)
  for (int i = nargs - 1; i >= 0; --i) {
    esp -= 4;
    *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(esp)) = args[i];
  }
  // Push return stub address
  esp -= 4;
  *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(esp)) = g_ret_stub32;

  // Expected ESP right after guest executes `ret` (cdecl) or `ret N` (stdcall)
  uint32_t expected_esp = esp + 4u + (is_cdecl ? 0u : static_cast<uint32_t>(nargs * 4));
  teb64->Wow32SavedEsp32 = esp;
  uint32_t ret = urn_enter_guest32_asm(fn32, esp, out_edx, expected_esp);

  if (is_cdecl && nargs > 0) {
    teb64->Wow32SavedEsp32 += static_cast<uint32_t>(nargs * 4);
  }
  teb64->Wow32SavedEsp32 = orig_esp;
  return ret;
#else
  return backend().call_guest32(fn32, args, nargs, is_cdecl, out_edx);
#endif
}

} // namespace urn::cpu
