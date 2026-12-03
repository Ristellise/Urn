#include "win32/wow32_bridge.hpp"
#include "win32/lowmem32.hpp"
#include "win32/runtime.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win32_thunk.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"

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

uint32_t w32_RtlUnwind(const uint32_t* a, cpu::Guest32Regs* regs) {
  uint32_t target_frame = a[0];
  uint32_t target_ip    = a[1];
  uint32_t exc_rec32    = a[2];
  uint32_t ret_val      = a[3];

  auto* teb32 = cpu::current_teb32();
  if (!teb32) return 0;

  EXCEPTION_RECORD32* local_rec = nullptr;
  if (!exc_rec32) {
    local_rec = static_cast<EXCEPTION_RECORD32*>(low32_calloc(1, sizeof(EXCEPTION_RECORD32)));
    local_rec->ExceptionCode = 0xC0000027u; // STATUS_UNWIND
    local_rec->ExceptionAddress = regs->eip;
    exc_rec32 = to32(local_rec);
  }
  auto* rec = static_cast<EXCEPTION_RECORD32*>(p32(exc_rec32));
  rec->ExceptionFlags |= 0x02u; // EXCEPTION_UNWINDING
  if (!target_frame) rec->ExceptionFlags |= 0x04u; // EXCEPTION_EXIT_UNWIND

  auto* ctx = static_cast<CONTEXT32*>(low32_calloc(1, sizeof(CONTEXT32)));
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

  auto* disp = static_cast<uint32_t*>(low32_calloc(1, 16));

  for (int guard = 0; guard < 256; ++guard) {
    uint32_t cur = teb32->ExceptionList;
    if (cur == 0xFFFFFFFFu || cur == 0 || cur == target_frame) break;
    auto* reg = static_cast<EXCEPTION_REGISTRATION_RECORD32*>(p32(cur));
    uint32_t next = reg->Next;
    uint32_t handler = reg->Handler;
    teb32->ExceptionList = next;
    if (handler && handler != 0xFFFFFFFFu) {
      uint32_t hargs[4] = {exc_rec32, cur, to32(ctx), to32(disp)};
      cpu::call_guest32(handler, hargs, 4, /*is_cdecl=*/true);
    }
  }

  low32_free(disp);
  low32_free(ctx);
  if (local_rec) low32_free(local_rec);
  return ret_val;
}

uint32_t w32_RaiseException(const uint32_t* a, cpu::Guest32Regs* regs) {
  uint32_t code  = a[0];
  uint32_t flags = a[1];
  uint32_t argc  = std::min<uint32_t>(a[2], 15u);
  uint32_t argv  = a[3];

  auto* teb32 = cpu::current_teb32();
  if (!teb32) std::_Exit(44);

  auto* rec = static_cast<EXCEPTION_RECORD32*>(low32_calloc(1, sizeof(EXCEPTION_RECORD32)));
  rec->ExceptionCode = code;
  rec->ExceptionFlags = flags;
  rec->ExceptionAddress = regs->eip;
  rec->NumberParameters = argc;
  if (argv && argc > 0) {
    std::memcpy(rec->ExceptionInformation, p32(argv), argc * sizeof(uint32_t));
  }

  auto* ctx = static_cast<CONTEXT32*>(low32_calloc(1, sizeof(CONTEXT32)));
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

  auto* disp = static_cast<uint32_t*>(low32_calloc(1, 16));

  URN_TRACE("seh32", "RaiseException(0x%08x, flags=0x%x, argc=%u) at %s (FS:[0]=0x%08x)",
            code, flags, argc,
            Runtime::instance().format_guest_address(regs->eip).c_str(),
            teb32->ExceptionList);

  uint32_t frame = teb32->ExceptionList;
  for (int depth = 0; depth < 256 && frame != 0xFFFFFFFFu && frame != 0; ++depth) {
    auto* reg = static_cast<EXCEPTION_REGISTRATION_RECORD32*>(p32(frame));
    uint32_t next = reg->Next;
    uint32_t handler = reg->Handler;
    if (handler && handler != 0xFFFFFFFFu) {
      uint32_t hargs[4] = {to32(rec), frame, to32(ctx), to32(disp)};
      uint32_t res = cpu::call_guest32(handler, hargs, 4, /*is_cdecl=*/true);
      if (res == 0 /*ExceptionContinueExecution*/) {
        regs->eax = ctx->Eax; regs->ebx = ctx->Ebx; regs->ecx = ctx->Ecx; regs->edx = ctx->Edx;
        regs->esi = ctx->Esi; regs->edi = ctx->Edi; regs->ebp = ctx->Ebp;
        regs->esp = ctx->Esp; regs->eip = ctx->Eip;
        low32_free(disp); low32_free(ctx); low32_free(rec);
        return 0;
      }
    }
    frame = next;
  }

  URN_ERROR("seh32", "Unhandled 32-bit exception 0x%08x at %s",
            code, Runtime::instance().format_guest_address(regs->eip).c_str());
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
  reg32_custom("kernel32.dll", "RaiseException", 4, w32_RaiseException);
  reg32_custom("kernel32.dll", "RtlUnwind",      4, w32_RtlUnwind);
  reg32_custom("ntdll.dll",    "RtlUnwind",      4, w32_RtlUnwind);
}

} // namespace urn::win32
