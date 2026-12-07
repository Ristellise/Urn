#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>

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
      uint32_t hargs[4] = {exc_rec32, cur, to32(ctx), to32(disp)};
      uint32_t ures = cpu::call_guest32(handler, hargs, 4, /*is_cdecl=*/true);
      if (ures == 3 /*ExceptionCollidedUnwind*/ && disp[0] && disp[0] != 0xFFFFFFFFu) {
        teb32->ExceptionList = disp[0];
      }
    }
  }

  // Restore original ExceptionFlags so _getptd()->_curexception stays valid for C++ re-throws (`throw;`)!
  rec->ExceptionFlags = saved_flags;
  return ret_val;
}

uint32_t w32_RaiseException(const uint32_t* a, cpu::Guest32Regs* regs) {
  uint32_t code  = a[0];
  uint32_t flags = a[1];
  uint32_t argc  = std::min<uint32_t>(a[2], 15u);
  uint32_t argv  = a[3];

  auto* teb32 = cpu::current_teb32();
  if (!teb32) std::_Exit(44);

  auto* rec = next_raise_rec32();
  auto* scratch = next_unwind_scratch32();
  rec->ExceptionCode = code;
  rec->ExceptionFlags = flags;
  rec->ExceptionAddress = regs->eip;
  rec->NumberParameters = argc;
  if (argv && argc > 0) {
    std::memcpy(rec->ExceptionInformation, p32(argv), argc * sizeof(uint32_t));
  }

  auto* ctx = &scratch->ctx;
  ctx->ContextFlags = 0x00010007u;
  ctx->Eax = regs->eax;
  ctx->Ebx = regs->ebx;
  ctx->Ecx = regs->ecx;
  ctx->Edx = regs->edx;
  ctx->Esi = regs->esi;
  ctx->Edi = regs->edi;
  ctx->Ebp = regs->ebp;
  ctx->Esp = regs->esp;
  ctx->Eip = regs->eip;
  ctx->SegCs = 0x23;
  ctx->SegDs = ctx->SegEs = ctx->SegSs = 0x2B;

  uint32_t* disp = scratch->disp;

  URN_TRACE("seh32", "RaiseException(0x%08x, flags=0x%x, argc=%u) at %s (FS:[0]=0x%08x)",
            code, flags, argc,
            Runtime::instance().format_guest_address(regs->eip).c_str(),
            teb32->ExceptionList);

  uint32_t frame = teb32->ExceptionList;
  uint32_t nested_frame = 0;
  for (int depth = 0; depth < 256 && frame != 0xFFFFFFFFu && frame != 0; ++depth) {
    auto* reg = static_cast<EXCEPTION_REGISTRATION_RECORD32*>(p32(frame));
    uint32_t next = reg->Next;
    uint32_t handler = reg->Handler;
    if (handler && handler != 0xFFFFFFFFu) {
      // Push ntdll's NestedHandler sentinel onto the 32-bit guest stack (inside [StackLimit, StackBase])
      // and link it at FS:[0] before calling the frame handler!
      auto* teb64 = cpu::current_teb();
      uint32_t saved_esp32 = teb64->Wow32SavedEsp32 ? teb64->Wow32SavedEsp32 : regs->esp;
      uint32_t nreg_addr = (saved_esp32 - 32u) & ~0xFu;
      teb64->Wow32SavedEsp32 = nreg_addr;

      auto* nreg = static_cast<NestedRegistration32*>(p32(nreg_addr));
      nreg->Next = teb32->ExceptionList;
      nreg->Handler = get_nested_handler32();
      nreg->EstablisherFrame = frame;
      teb32->ExceptionList = nreg_addr;

      uint32_t hargs[4] = {to32(rec), frame, to32(ctx), to32(disp)};
      uint32_t res = cpu::call_guest32(handler, hargs, 4, /*is_cdecl=*/true);

      if (teb32->ExceptionList == nreg_addr) {
        teb32->ExceptionList = nreg->Next;
      }
      teb64->Wow32SavedEsp32 = saved_esp32;

      if (frame == nested_frame) {
        rec->ExceptionFlags &= ~0x10u; // clear EXCEPTION_NESTED_EXCEPTION
        nested_frame = 0;
      }
      if (res == 0 /*ExceptionContinueExecution*/) {
        regs->eax = ctx->Eax; regs->ebx = ctx->Ebx; regs->ecx = ctx->Ecx; regs->edx = ctx->Edx;
        regs->esi = ctx->Esi; regs->edi = ctx->Edi; regs->ebp = ctx->Ebp;
        regs->esp = ctx->Esp; regs->eip = ctx->Eip;
        return 0;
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
  cctx.regs.rip = regs->eip; cctx.regs.rsp = regs->esp; cctx.regs.rbp = regs->ebp;
  crash::write_crash_report(cctx);
  std::_Exit(44);
}

} // namespace

void register_wow32_seh() {
  reg32_custom("kernel32.dll", "RaiseException",     4, w32_RaiseException);
  reg32_custom("kernel32.dll", "RtlUnwind",          4, w32_RtlUnwind);
  reg32_custom("ntdll.dll",    "RtlUnwind",          4, w32_RtlUnwind);
  reg32_custom("ntdll.dll",    "__urn_seh32_nested", 0, w32_NestedHandler); // __cdecl!
}

} // namespace urn::win32
