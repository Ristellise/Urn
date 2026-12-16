#include "runtime/wow32_bridge.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <csignal>
#include <cstring>
#include <sys/mman.h>
#include <ucontext.h>

namespace urn::win32 {

namespace {

struct EXCEPTION_RECORD32 {
  uint32_t ExceptionCode;
  uint32_t ExceptionFlags;
  uint32_t ExceptionRecord;
  uint32_t ExceptionAddress;
  uint32_t NumberParameters;
  uint32_t ExceptionInformation[15];
};
static_assert(sizeof(EXCEPTION_RECORD32) == 80);

struct EXCEPTION_REGISTRATION_RECORD32 {
  uint32_t Next;
  uint32_t Handler;
};

struct NestedRegistration32 {
  uint32_t Next;
  uint32_t Handler;
  uint32_t EstablisherFrame;
};

// Exact Windows ntdll!ExecuteHandler2 nested-exception sentinel (__cdecl -> nargs=0 so caller cleans stack!)
uint32_t w32_NestedHandler(const uint32_t* a, cpu::Guest32Regs*) {
  auto* rec = static_cast<EXCEPTION_RECORD32*>(p32(a[0]));
  if (rec && (rec->ExceptionFlags & 0x06u /*UNWINDING | EXIT_UNWIND*/)) {
    return 1; // ExceptionContinueSearch
  }
  auto* nreg = static_cast<NestedRegistration32*>(p32(a[1]));
  if (a[3] && nreg) {
    *static_cast<uint32_t*>(p32(a[3])) = nreg->EstablisherFrame;
  }
  return 2; // ExceptionNestedException
}

uint32_t get_nested_handler32() {
  static uint32_t s_h = 0;
  if (!s_h) {
    s_h = to32(resolve_wow32_import("ntdll.dll", "__urn_seh32_nested", 0, false, true));
  }
  return s_h;
}

uint32_t get_execute_handler2_32() {
  static uint32_t s_fn = 0;
  if (s_fn) return s_fn;
  // Exact Windows x86 ntdll!ExecuteHandler2 trampoline (__stdcall, 6 args):
  //   (ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext, Handler, NestedHandler)
  // Establishes a real 32-bit stack frame (EBP) where [ebp+0x08..0x14] hold the 4 SEH arguments,
  // links NestedRegistration32 onto FS:[0] when NestedHandler != 0, calls Handler, and unlinks FS:[0].
  static const uint8_t kCode[] = {
    0x55,                                     // push ebp
    0x89, 0xE5,                               // mov  ebp, esp
    0x53,                                     // push ebx
    0x56,                                     // push esi
    0x57,                                     // push edi
    0x8B, 0x55, 0x1C,                         // mov  edx, [ebp+0x1c]      ; NestedHandler
    0x85, 0xD2,                               // test edx, edx
    0x74, 0x12,                               // jz   +18 (.Lno_nested)
    0xFF, 0x75, 0x0C,                         // push dword ptr [ebp+0x0c] ; EstablisherFrame
    0x52,                                     // push edx                  ; NestedHandler
    0x64, 0xFF, 0x35, 0x00, 0x00, 0x00, 0x00, // push dword ptr fs:[0]     ; Next
    0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00, // mov  dword ptr fs:[0], esp
    // .Lno_nested:
    0xFF, 0x75, 0x14,                         // push dword ptr [ebp+0x14] ; DispatcherContext
    0xFF, 0x75, 0x10,                         // push dword ptr [ebp+0x10] ; ContextRecord
    0xFF, 0x75, 0x0C,                         // push dword ptr [ebp+0x0c] ; EstablisherFrame
    0xFF, 0x75, 0x08,                         // push dword ptr [ebp+0x08] ; ExceptionRecord
    0xFC,                                     // cld
    // Seed callee-saved EDI/ESI/EBX from ContextRecord ([ebp+0x10]) so non-local
    // `jmp catch` exits (MSVC __CxxFrameHandler3) preserve guest registers even under -O3!
    0x8B, 0x45, 0x10,                         // mov  eax, [ebp+0x10]
    0x85, 0xC0,                               // test eax, eax
    0x74, 0x12,                               // jz   +18
    0x8B, 0xB8, 0x9C, 0x00, 0x00, 0x00,       // mov  edi, [eax+0x9c]
    0x8B, 0xB0, 0xA0, 0x00, 0x00, 0x00,       // mov  esi, [eax+0xa0]
    0x8B, 0x98, 0xA4, 0x00, 0x00, 0x00,       // mov  ebx, [eax+0xa4]
    0x8B, 0x4D, 0x18,                         // mov  ecx, [ebp+0x18]      ; Handler
    0xFF, 0xD1,                               // call ecx
    0x83, 0xC4, 0x10,                         // add  esp, 16
    0x83, 0x7D, 0x1C, 0x00,                   // cmp  dword ptr [ebp+0x1c], 0
    0x74, 0x16,                               // jz   +22 (.Ldone_unlink)
    0x64, 0x3B, 0x25, 0x00, 0x00, 0x00, 0x00, // cmp  esp, dword ptr fs:[0]
    0x75, 0x0A,                               // jne  +10 (.Lpop_nreg)
    0x8B, 0x14, 0x24,                         // mov  edx, [esp]
    0x64, 0x89, 0x15, 0x00, 0x00, 0x00, 0x00, // mov  dword ptr fs:[0], edx
    // .Lpop_nreg:
    0x83, 0xC4, 0x0C,                         // add  esp, 12
    // .Ldone_unlink:
    0x5F,                                     // pop  edi
    0x5E,                                     // pop  esi
    0x5B,                                     // pop  ebx
    0x89, 0xEC,                               // mov  esp, ebp
    0x5D,                                     // pop  ebp
    0xC2, 0x18, 0x00,                         // ret  24
  };
  void* mem = alloc_low32_pages(4096, 0, PROT_READ | PROT_WRITE | PROT_EXEC);
  if (mem) {
    std::memcpy(mem, kCode, sizeof(kCode));
    s_fn = to32(mem);
    cpu::backend().flush_code_range(s_fn, sizeof(kCode));
  }
  return s_fn;
}

struct CONTEXT32 {
  uint32_t ContextFlags;
  uint32_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
  uint8_t  FloatSave[112];
  uint32_t SegGs, SegFs, SegEs, SegDs;
  uint32_t Edi, Esi, Ebx, Edx, Ecx, Eax;
  uint32_t Ebp, Eip, SegCs, EFlags, Esp, SegSs;
  uint8_t  ExtendedRegisters[512];
};
static_assert(sizeof(CONTEXT32) == 716);

struct alignas(16) UnwindScratchSlot32 {
  EXCEPTION_RECORD32 fallback_rec;
  CONTEXT32 ctx;
  uint32_t disp[4];
};

// Dedicated 512-slot `EXCEPTION_RECORD32` ring (40 KB/thread) for `w32_RaiseException`
// so MSVC `_getptd()->_curexception` stays intact across deep C++ `throw;` rethrow chains
// without leaking `< 2 GB` heap when `__CxxFrameHandler3` jumps non-locally to `catch`!
EXCEPTION_RECORD32* next_raise_rec32() {
  constexpr size_t kRaiseSlots = 512;
  thread_local EXCEPTION_RECORD32* t_recs = nullptr;
  thread_local size_t t_idx = 0;
  if (!t_recs) {
    t_recs = static_cast<EXCEPTION_RECORD32*>(low32_calloc(kRaiseSlots, sizeof(EXCEPTION_RECORD32)));
  }
  auto* r = &t_recs[t_idx];
  t_idx = (t_idx + 1) % kRaiseSlots;
  std::memset(r, 0, sizeof(*r));
  return r;
}

UnwindScratchSlot32* next_unwind_scratch32() {
  constexpr size_t kUnwindSlots = 32;
  thread_local UnwindScratchSlot32* t_ring = nullptr;
  thread_local size_t t_idx = 0;
  if (!t_ring) {
    t_ring = static_cast<UnwindScratchSlot32*>(low32_calloc(kUnwindSlots, sizeof(UnwindScratchSlot32)));
  }
  auto* slot = &t_ring[t_idx];
  t_idx = (t_idx + 1) % kUnwindSlots;
  std::memset(slot, 0, sizeof(*slot));
  return slot;
}

uint32_t w32_RtlUnwind(const uint32_t* a, cpu::Guest32Regs* regs) {
  uint32_t target_frame = a[0];
  uint32_t target_ip    = a[1];
  uint32_t exc_rec32    = a[2];
  uint32_t ret_val      = a[3];

  auto* teb32 = cpu::current_teb32();
  if (!teb32) return 0;

  auto* scratch = next_unwind_scratch32();
  if (!exc_rec32) {
    scratch->fallback_rec.ExceptionCode = 0xC0000027u; // STATUS_UNWIND
    scratch->fallback_rec.ExceptionAddress = regs->eip;
    exc_rec32 = to32(&scratch->fallback_rec);
  }
  auto* rec = static_cast<EXCEPTION_RECORD32*>(p32(exc_rec32));
  uint32_t saved_flags = rec->ExceptionFlags;
  rec->ExceptionFlags |= 0x02u; // EXCEPTION_UNWINDING
  if (!target_frame) rec->ExceptionFlags |= 0x04u; // EXCEPTION_EXIT_UNWIND

  auto* ctx = &scratch->ctx;
  ctx->ContextFlags = 0x00010007u;
  ctx->Eax = ret_val;
  ctx->Ebx = regs->ebx;
  ctx->Ecx = regs->ecx;
  ctx->Edx = regs->edx;
  ctx->Esi = regs->esi;
  ctx->Edi = regs->edi;
  ctx->Ebp = regs->ebp;
  ctx->Esp = regs->esp;
  ctx->Eip = target_ip ? target_ip : regs->eip;
  ctx->SegCs = 0x23;
  ctx->SegDs = ctx->SegEs = ctx->SegSs = 0x2B;

  uint32_t* disp = scratch->disp;

  for (int guard = 0; guard < 256; ++guard) {
    uint32_t cur = teb32->ExceptionList;
    if (cur == 0xFFFFFFFFu || cur == 0 || cur == target_frame) break;
    auto* reg = static_cast<EXCEPTION_REGISTRATION_RECORD32*>(p32(cur));
    uint32_t next = reg->Next;
    uint32_t handler = reg->Handler;
    teb32->ExceptionList = next;
    if (handler && handler != 0xFFFFFFFFu) {
      uint32_t eh2 = get_execute_handler2_32();
      uint32_t hargs[6] = {exc_rec32, cur, to32(ctx), to32(disp), handler, 0u};
      uint32_t ures = eh2 ? cpu::call_guest32(eh2, hargs, 6, /*is_cdecl=*/false)
                          : cpu::call_guest32(handler, hargs, 4, /*is_cdecl=*/true);
      if (ures == 3 /*ExceptionCollidedUnwind*/ && disp[0] && disp[0] != 0xFFFFFFFFu) {
        teb32->ExceptionList = disp[0];
      }
    }
  }

  // Restore original ExceptionFlags so _getptd()->_curexception stays valid for C++ re-throws (`throw;`)!
  rec->ExceptionFlags = saved_flags;
  return ret_val;
}

uint32_t g_ki_disp_thunk32 = 0;

uint32_t dispatch_seh32_record(EXCEPTION_RECORD32* rec, CONTEXT32* ctx, uint32_t* disp, cpu::Guest32Regs* regs) {
  auto* teb32 = cpu::current_teb32();
  if (!teb32) std::_Exit(44);
  uint32_t code = rec->ExceptionCode;

  URN_TRACE("seh32", "DispatchSEH32(0x%08x, flags=0x%x, addr=%s, fault=0x%08x, FS:[0]=0x%08x)",
            code, rec->ExceptionFlags,
            Runtime::instance().format_guest_address(rec->ExceptionAddress).c_str(),
            rec->NumberParameters >= 2 ? rec->ExceptionInformation[1] : 0u,
            teb32->ExceptionList);

  uint32_t frame = teb32->ExceptionList;
  uint32_t nested_frame = 0;
  for (int depth = 0; depth < 256 && frame != 0xFFFFFFFFu && frame != 0; ++depth) {
    auto* reg = static_cast<EXCEPTION_REGISTRATION_RECORD32*>(p32(frame));
    uint32_t next = reg->Next;
    uint32_t handler = reg->Handler;
    if (handler && handler != 0xFFFFFFFFu) {
      uint32_t eh2 = get_execute_handler2_32();
      uint32_t hargs[6] = {to32(rec), frame, to32(ctx), to32(disp), handler, get_nested_handler32()};
      uint32_t res = eh2 ? cpu::call_guest32(eh2, hargs, 6, /*is_cdecl=*/false)
                         : cpu::call_guest32(handler, hargs, 4, /*is_cdecl=*/true);

      if (frame == nested_frame) {
        rec->ExceptionFlags &= ~0x10u; // clear EXCEPTION_NESTED_EXCEPTION
        nested_frame = 0;
      }
      if (res == 0 /*ExceptionContinueExecution*/) {
        regs->eax    = ctx->Eax; regs->ebx = ctx->Ebx; regs->ecx = ctx->Ecx; regs->edx = ctx->Edx;
        regs->esi    = ctx->Esi; regs->edi = ctx->Edi; regs->ebp = ctx->Ebp;
        regs->esp    = ctx->Esp; regs->eip = ctx->Eip;
        regs->eflags = ctx->EFlags ? ctx->EFlags : regs->eflags;
        return regs->eax;
      }
      if (res == 2 /*ExceptionNestedException*/) {
        rec->ExceptionFlags |= 0x10u; // EXCEPTION_NESTED_EXCEPTION
        if (disp[0] > nested_frame) nested_frame = disp[0];
      }
    }
    frame = next;
  }

  URN_ERROR("seh32", "Unhandled 32-bit exception 0x%08x at %s (argc=%u, info[0]=0x%x, info[1]=0x%x, info[2]=0x%x)",
            code, Runtime::instance().format_guest_address(regs->eip).c_str(),
            rec->NumberParameters, rec->ExceptionInformation[0], rec->ExceptionInformation[1], rec->ExceptionInformation[2]);
  if (code == 0xE06D7363u && rec->NumberParameters >= 2 && is_low32_ptr(p32(rec->ExceptionInformation[1]))) {
    // Dump any UTF-16 string pointer stored inside the thrown C++ exception object (e.g. eTJS / tTVPException)
    const auto* obj32 = static_cast<const uint32_t*>(p32(rec->ExceptionInformation[1]));
    for (int i = 0; i < 8; ++i) {
      uint32_t f = obj32[i];
      if (!is_low32_ptr(p32(f))) continue;
      const auto* ws = static_cast<const char16_t*>(p32(f));
      // Check both direct char16_t* and ttstr-style { refcount, ptr }
      for (int pass = 0; pass < 2; ++pass) {
        const char16_t* cand = (pass == 0) ? ws : (is_low32_ptr(p32(*reinterpret_cast<const uint32_t*>(ws + 2)))
            ? static_cast<const char16_t*>(p32(*reinterpret_cast<const uint32_t*>(ws + 2))) : nullptr);
        if (!cand) continue;
        size_t len = 0;
        while (len < 200 && cand[len] >= 0x20 && cand[len] < 0xFFFE) ++len;
        if (len >= 6) {
          std::string msg = utf::utf16_to_utf8(std::u16string_view(cand, len));
          URN_ERROR("seh32", "  Exception string [field %d.%d]: %s", i, pass, msg.c_str());
        }
      }
    }
  }
  crash::CrashContext cctx;
  cctx.kind = "UNHANDLED_WIN32_EXCEPTION";
  char sbuf[160];
  std::snprintf(sbuf, sizeof(sbuf), "ExceptionCode=0x%08x at %s",
                code, Runtime::instance().format_guest_address(regs->eip).c_str());
  cctx.summary = sbuf;
  cctx.regs.valid = true;
  cctx.regs.rip = rec->ExceptionAddress; cctx.regs.rsp = ctx->Esp; cctx.regs.rbp = ctx->Ebp;
  cctx.regs.rax = ctx->Eax; cctx.regs.rbx = ctx->Ebx; cctx.regs.rcx = ctx->Ecx; cctx.regs.rdx = ctx->Edx;
  cctx.regs.rsi = ctx->Esi; cctx.regs.rdi = ctx->Edi;
  if (code == 0xC0000005u && rec->NumberParameters >= 2) {
    cctx.regs.fault_addr = rec->ExceptionInformation[1];
  }
  crash::write_crash_report(cctx);
  std::_Exit(44);
}

uint32_t w32_RaiseException(const uint32_t* a, cpu::Guest32Regs* regs) {
  auto* rec = next_raise_rec32();
  auto* scratch = next_unwind_scratch32();
  rec->ExceptionCode    = a[0];
  rec->ExceptionFlags   = a[1];
  rec->ExceptionAddress = regs->eip;
  rec->NumberParameters = std::min<uint32_t>(a[2], 15u);
  if (a[3] && rec->NumberParameters > 0) {
    std::memcpy(rec->ExceptionInformation, p32(a[3]), rec->NumberParameters * sizeof(uint32_t));
  }
  auto* ctx = &scratch->ctx;
  ctx->ContextFlags = 0x00010007u;
  ctx->Eax = regs->eax; ctx->Ebx = regs->ebx; ctx->Ecx = regs->ecx; ctx->Edx = regs->edx;
  ctx->Esi = regs->esi; ctx->Edi = regs->edi; ctx->Ebp = regs->ebp;
  ctx->Esp = regs->esp; ctx->Eip = regs->eip; ctx->EFlags = regs->eflags;
  ctx->SegCs = 0x23; ctx->SegDs = ctx->SegEs = ctx->SegSs = 0x2B;
  return dispatch_seh32_record(rec, ctx, scratch->disp, regs);
}

uint32_t w32_KiUserExceptionDispatcher(const uint32_t* a, cpu::Guest32Regs* regs) {
  auto* rec = static_cast<EXCEPTION_RECORD32*>(p32(a[0]));
  auto* ctx = static_cast<CONTEXT32*>(p32(a[1]));
  if (!rec || !ctx) std::_Exit(44);
  thread_local uint32_t t_last_eip = 0;
  thread_local uint32_t t_last_fault = 0;
  thread_local uint32_t t_same_count = 0;
  uint32_t fault = (rec->NumberParameters >= 2) ? rec->ExceptionInformation[1] : 0;
  if (rec->ExceptionAddress == t_last_eip && fault == t_last_fault) {
    if (++t_same_count >= 16) {
      URN_ERROR("seh32", "Repeated unrecovered 32-bit fault 0x%08x at %s (FaultAddr=0x%08x)",
                rec->ExceptionCode, Runtime::instance().format_guest_address(rec->ExceptionAddress).c_str(), fault);
      crash::CrashContext cctx;
      cctx.kind = "REPEATED_WIN32_FAULT";
      char sbuf[160];
      std::snprintf(sbuf, sizeof(sbuf), "ExceptionCode=0x%08x at %s (FaultAddr=0x%08x)",
                    rec->ExceptionCode, Runtime::instance().format_guest_address(rec->ExceptionAddress).c_str(), fault);
      cctx.summary = sbuf;
      cctx.regs.valid = true;
      cctx.regs.rip = rec->ExceptionAddress; cctx.regs.rsp = ctx->Esp; cctx.regs.rbp = ctx->Ebp;
      cctx.regs.rax = ctx->Eax; cctx.regs.rbx = ctx->Ebx; cctx.regs.rcx = ctx->Ecx; cctx.regs.rdx = ctx->Edx;
      cctx.regs.rsi = ctx->Esi; cctx.regs.rdi = ctx->Edi; cctx.regs.fault_addr = fault;
      crash::write_crash_report(cctx);
      std::_Exit(44);
    }
  } else {
    t_last_eip = rec->ExceptionAddress;
    t_last_fault = fault;
    t_same_count = 1;
  }
  auto* scratch = next_unwind_scratch32();
  return dispatch_seh32_record(rec, ctx, scratch->disp, regs);
}

} // namespace

void register_wow32_seh() {
  reg32_custom("kernel32.dll", "RaiseException",            4, w32_RaiseException);
  reg32_custom("kernel32.dll", "RtlUnwind",                 4, w32_RtlUnwind);
  reg32_custom("ntdll.dll",    "RtlUnwind",                 4, w32_RtlUnwind);
  reg32_custom("ntdll.dll",    "KiUserExceptionDispatcher", 2, w32_KiUserExceptionDispatcher);
  reg32_custom("ntdll.dll",    "__urn_seh32_nested",        0, w32_NestedHandler); // __cdecl!
}

void bind_wow32_ki_dispatcher_thunk() {
  g_ki_disp_thunk32 = to32(resolve_wow32_import("ntdll.dll", "KiUserExceptionDispatcher", 0, false, true));
}

} // namespace urn::win32

namespace urn::cpu {

bool try_dispatch_win32_seh_signal(int sig, void* siginfo_raw, void* uctx_raw) {
  if (!uctx_raw || win32::g_ki_disp_thunk32 == 0) return false;
  if (sig != SIGSEGV && sig != SIGILL && sig != SIGFPE && sig != SIGTRAP && sig != SIGBUS) {
    return false;
  }
#if defined(URN_HOST_X86_64)
  auto* uc = static_cast<ucontext_t*>(uctx_raw);
  auto& g  = uc->uc_mcontext.gregs;
  uint16_t cs = static_cast<uint16_t>(g[REG_CSGSFS] & 0xFFFF);
  if (cs != 0x0023) return false;

  Win32TEB* teb32 = nullptr;
  __asm__ volatile("movq %%gs:0x1698, %0" : "=r"(teb32));
  if (!teb32 || teb32->ExceptionList == 0 || teb32->ExceptionList == 0xFFFFFFFFu) {
    return false;
  }

  uint32_t esp32 = static_cast<uint32_t>(g[REG_RSP]);
  if (esp32 < teb32->StackLimit + 0x500u || esp32 > teb32->StackBase) {
    return false;
  }

  uint32_t eip32  = static_cast<uint32_t>(g[REG_RIP]);
  uint32_t ctx_va = (esp32 - sizeof(win32::CONTEXT32)) & ~0xFu;
  uint32_t rec_va = (ctx_va - sizeof(win32::EXCEPTION_RECORD32)) & ~0xFu;
  uint32_t new_sp = rec_va - 12u;

  auto* ctx = reinterpret_cast<win32::CONTEXT32*>(static_cast<uintptr_t>(ctx_va));
  auto* rec = reinterpret_cast<win32::EXCEPTION_RECORD32*>(static_cast<uintptr_t>(rec_va));
  std::memset(ctx, 0, sizeof(*ctx));
  std::memset(rec, 0, sizeof(*rec));

  ctx->ContextFlags = 0x00010007u;
  ctx->Edi    = static_cast<uint32_t>(g[REG_RDI]);
  ctx->Esi    = static_cast<uint32_t>(g[REG_RSI]);
  ctx->Ebx    = static_cast<uint32_t>(g[REG_RBX]);
  ctx->Edx    = static_cast<uint32_t>(g[REG_RDX]);
  ctx->Ecx    = static_cast<uint32_t>(g[REG_RCX]);
  ctx->Eax    = static_cast<uint32_t>(g[REG_RAX]);
  ctx->Ebp    = static_cast<uint32_t>(g[REG_RBP]);
  ctx->Eip    = eip32;
  ctx->SegCs  = 0x23;
  ctx->EFlags = static_cast<uint32_t>(g[REG_EFL]);
  ctx->Esp    = esp32;
  ctx->SegDs  = ctx->SegEs = ctx->SegSs = 0x2B;

  auto* info = static_cast<siginfo_t*>(siginfo_raw);
  if (sig == SIGSEGV || sig == SIGBUS) {
    rec->ExceptionCode = 0xC0000005u; // STATUS_ACCESS_VIOLATION
    rec->NumberParameters = 2;
    rec->ExceptionInformation[0] = (g[REG_ERR] & 0x2) ? 1u : 0u;
    rec->ExceptionInformation[1] = info ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(info->si_addr)) : 0u;
  } else if (sig == SIGILL) {
    rec->ExceptionCode = 0xC000001Du; // STATUS_ILLEGAL_INSTRUCTION
  } else if (sig == SIGFPE) {
    rec->ExceptionCode = 0xC0000094u; // STATUS_INTEGER_DIVIDE_BY_ZERO
  } else {
    rec->ExceptionCode = 0x80000003u; // STATUS_BREAKPOINT
  }
  rec->ExceptionAddress = eip32;

  auto* stk = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(new_sp));
  stk[0] = eip32;  // synthetic ret_eip so regs->eip inside KiUserExceptionDispatcher == faulting EIP
  stk[1] = rec_va; // arg0: EXCEPTION_RECORD32*
  stk[2] = ctx_va; // arg1: CONTEXT32*

  g[REG_RSP] = new_sp;
  g[REG_RIP] = win32::g_ki_disp_thunk32;
  return true;
#else
  (void)siginfo_raw;
  return false;
#endif
}

} // namespace urn::cpu
