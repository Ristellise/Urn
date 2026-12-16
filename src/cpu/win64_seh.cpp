#include "cpu/exec_backend.hpp"
#include "cpu/win64_ctx.hpp"
#include "cpu/win64_seh.hpp"
#include "common/crash_report.hpp"
#include "common/log.hpp"
#include "common/utf.hpp"
#include "runtime/win32_types.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace urn::cpu {

using namespace urn::win32;

namespace {

constexpr uint32_t kMaxExcParams = 15;

struct EXCEPTION_RECORD {
  DWORD             ExceptionCode;
  DWORD             ExceptionFlags;
  EXCEPTION_RECORD* ExceptionRecord;
  void*             ExceptionAddress;
  DWORD             NumberParameters;
  DWORD             Pad;
  ULONG_PTR         ExceptionInformation[kMaxExcParams];
};

struct alignas(16) M128A {
  uint64_t Low;
  int64_t  High;
};

struct alignas(16) FullWin64Context {
  uint64_t P1Home, P2Home, P3Home, P4Home, P5Home, P6Home; // 0x000
  DWORD    ContextFlags;                                    // 0x030
  DWORD    MxCsr;                                           // 0x034
  WORD     SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;       // 0x038
  DWORD    EFlags;                                          // 0x044
  uint64_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;                   // 0x048
  uint64_t Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi;         // 0x078
  uint64_t R8, R9, R10, R11, R12, R13, R14, R15;           // 0x0B8
  uint64_t Rip;                                             // 0x0F8
  uint8_t  FltSaveHeader[0x100];                            // 0x100 .. 0x1FF
  M128A    Xmm[16];                                         // 0x200 .. 0x2FF
  uint8_t  Rest[0x4D0 - 0x300];
};
static_assert(offsetof(FullWin64Context, Rax) == 0x78);
static_assert(offsetof(FullWin64Context, Rip) == 0xF8);
static_assert(offsetof(FullWin64Context, Xmm) == 0x200);
static_assert(sizeof(FullWin64Context) == 0x4D0);

struct SehBridgeFrame {
  uint64_t frame_rsp = 0;
  FullWin64Context ctx;
};

// Heap-backed per-thread bridge stack so non-local guest restores (CoreCLR CLRRestoreContext)
// can never corrupt or dangle stack-allocated bridge nodes!
thread_local std::vector<SehBridgeFrame> t_bridge_stack;

static void prune_bridge_stack(uint64_t cur_rsp) {
  while (!t_bridge_stack.empty() && t_bridge_stack.back().frame_rsp < cur_rsp) {
    t_bridge_stack.pop_back();
  }
}

struct RUNTIME_FUNCTION {
  DWORD BeginAddress;
  DWORD EndAddress;
  DWORD UnwindData;
};

struct DISPATCHER_CONTEXT {
  uint64_t          ControlPc;
  uint64_t          ImageBase;
  RUNTIME_FUNCTION* FunctionEntry;
  uint64_t          EstablisherFrame;
  uint64_t          TargetIp;
  FullWin64Context* ContextRecord;
  void*             LanguageHandler;
  void*             HandlerData;
  void*             HistoryTable;
  DWORD             ScopeIndex;
  DWORD             Fill0;
};

struct KNONVOLATILE_CONTEXT_POINTERS {
  M128A*    FloatingContext[16];
  uint64_t* IntegerContext[16];
};

using LanguageHandlerFn = DWORD (URN_MS_ABI *)(EXCEPTION_RECORD*, void*, FullWin64Context*, DISPATCHER_CONTEXT*);

uint64_t* gpr_slot(FullWin64Context* ctx, uint8_t reg) {
  // Windows x64 register numbering: 0=RAX,1=RCX,2=RDX,3=RBX,4=RSP,5=RBP,6=RSI,7=RDI,8..15=R8..R15
  return (&ctx->Rax) + (reg & 0xF);
}

struct DynamicFuncTable {
  RUNTIME_FUNCTION* entries = nullptr;
  DWORD count = 0;
  DWORD max_count = 0;
  uint64_t base = 0;
  uint64_t end = 0;
  uint64_t table_id = 0;
  uint64_t callback = 0;
  void* context = nullptr;
};

std::mutex g_dyn_ft_mtx;
std::vector<DynamicFuncTable*> g_dyn_fts;

RUNTIME_FUNCTION* lookup_pdata(uint64_t pc, uint64_t* image_base_out) {
  auto* mod = win32::Runtime::instance().find_module_containing_address(pc);
  if (mod) {
    uint64_t base = reinterpret_cast<uint64_t>(mod->base);
    if (image_base_out) *image_base_out = base;
    uint32_t rva = static_cast<uint32_t>(pc - base);
    // Binary search sorted .pdata array!
    auto& pd = mod->pdata;
    size_t lo = 0, hi = pd.size();
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (rva < pd[mid].begin_rva) {
        hi = mid;
      } else if (rva >= pd[mid].end_rva) {
        lo = mid + 1;
      } else {
        return reinterpret_cast<RUNTIME_FUNCTION*>(&pd[mid]);
      }
    }
    return nullptr;
  }

  // Fallback: check dynamic / growable / callback Win64 function tables (Mono JIT, V8, .NET, etc.)
  uint64_t cb_fn = 0;
  void* cb_ctx = nullptr;
  uint64_t cb_base = 0;
  {
    std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
    for (DynamicFuncTable* t : g_dyn_fts) {
      if (pc < t->base) continue;
      if (t->end && pc >= t->end) continue;
      if (t->callback) {
        cb_fn = t->callback;
        cb_ctx = t->context;
        cb_base = t->base;
        break;
      }
      if (t->entries && t->count > 0) {
        uint64_t off = pc - t->base;
        if (off <= 0xFFFFFFFFULL) {
          uint32_t rva = static_cast<uint32_t>(off);
          for (DWORD i = 0; i < t->count; ++i) {
            if (rva >= t->entries[i].BeginAddress && rva < t->entries[i].EndAddress) {
              if (image_base_out) *image_base_out = t->base;
              return &t->entries[i];
            }
          }
        }
      }
    }
  }
  if (cb_fn) {
    uint64_t rf = backend().call_guest64(cb_fn, pc, reinterpret_cast<uint64_t>(cb_ctx));
    if (rf) {
      if (image_base_out) *image_base_out = cb_base;
      return reinterpret_cast<RUNTIME_FUNCTION*>(rf);
    }
  }
  if (image_base_out) *image_base_out = 0;
  return nullptr;
}

URN_MS_ABI RUNTIME_FUNCTION* seh_RtlLookupFunctionEntry(uint64_t pc, uint64_t* base_out, void* /*hist*/) {
  return lookup_pdata(pc, base_out);
}

URN_MS_ABI uint8_t seh_RtlAddFunctionTable(RUNTIME_FUNCTION* entries, DWORD count, uint64_t base) {
  if (!entries || count == 0) return 0;
  auto* t = new DynamicFuncTable();
  t->entries = entries;
  t->count = count;
  t->max_count = count;
  t->base = base;
  std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
  g_dyn_fts.push_back(t);
  return 1;
}

URN_MS_ABI uint8_t seh_RtlDeleteFunctionTable(RUNTIME_FUNCTION* entries_or_id) {
  std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
  uint64_t key = reinterpret_cast<uint64_t>(entries_or_id);
  for (auto it = g_dyn_fts.begin(); it != g_dyn_fts.end(); ++it) {
    if ((*it)->entries == entries_or_id || ((*it)->table_id && (*it)->table_id == key)) {
      delete *it;
      g_dyn_fts.erase(it);
      return 1;
    }
  }
  return 0;
}

URN_MS_ABI uint8_t seh_RtlInstallFunctionTableCallback(uint64_t table_id, uint64_t base, DWORD length,
                                                       void* callback, void* context, LPCWSTR /*dll*/) {
  if (!callback || !length) return 0;
  auto* t = new DynamicFuncTable();
  t->table_id = table_id;
  t->base = base;
  t->end = base + length;
  t->callback = reinterpret_cast<uint64_t>(callback);
  t->context = context;
  std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
  g_dyn_fts.push_back(t);
  return 1;
}

URN_MS_ABI LONG seh_RtlAddGrowableFunctionTable(void** dynamic_table, RUNTIME_FUNCTION* entries,
                                                DWORD count, DWORD max_count,
                                                uint64_t range_base, uint64_t range_end) {
  if (!dynamic_table || !entries) return static_cast<LONG>(0xC000000Du); // STATUS_INVALID_PARAMETER
  auto* t = new DynamicFuncTable();
  t->entries = entries;
  t->count = count;
  t->max_count = max_count;
  t->base = range_base;
  t->end = range_end;
  {
    std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
    g_dyn_fts.push_back(t);
  }
  *dynamic_table = t;
  return 0; // STATUS_SUCCESS
}

URN_MS_ABI void seh_RtlGrowFunctionTable(void* dynamic_table, DWORD new_count) {
  if (!dynamic_table) return;
  std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
  for (DynamicFuncTable* t : g_dyn_fts) {
    if (t == dynamic_table) {
      t->count = new_count;
      return;
    }
  }
}

URN_MS_ABI void seh_RtlDeleteGrowableFunctionTable(void* dynamic_table) {
  if (!dynamic_table) return;
  std::lock_guard<std::mutex> lk(g_dyn_ft_mtx);
  for (auto it = g_dyn_fts.begin(); it != g_dyn_fts.end(); ++it) {
    if (*it == dynamic_table) {
      delete *it;
      g_dyn_fts.erase(it);
      return;
    }
  }
}

#if defined(URN_HOST_X86_64)
extern "C" [[noreturn]] void urn_seh_restore_context_asm(const FullWin64Context* ctx);
__asm__(
  ".text\n"
  ".global urn_seh_restore_context_asm\n"
  ".type urn_seh_restore_context_asm, @function\n"
  "urn_seh_restore_context_asm:\n"
  // RDI = const FullWin64Context* ctx (SysV ABI!)
  "  movdqu 0x260(%rdi), %xmm6\n"
  "  movdqu 0x270(%rdi), %xmm7\n"
  "  movdqu 0x280(%rdi), %xmm8\n"
  "  movdqu 0x290(%rdi), %xmm9\n"
  "  movdqu 0x2A0(%rdi), %xmm10\n"
  "  movdqu 0x2B0(%rdi), %xmm11\n"
  "  movdqu 0x2C0(%rdi), %xmm12\n"
  "  movdqu 0x2D0(%rdi), %xmm13\n"
  "  movdqu 0x2E0(%rdi), %xmm14\n"
  "  movdqu 0x2F0(%rdi), %xmm15\n"
  "  movq   0x078(%rdi), %rax\n"
  "  movq   0x080(%rdi), %rcx\n"
  "  movq   0x088(%rdi), %rdx\n"
  "  movq   0x090(%rdi), %rbx\n"
  "  movq   0x0A0(%rdi), %rbp\n"
  "  movq   0x0A8(%rdi), %rsi\n"
  "  movq   0x0B8(%rdi), %r8\n"
  "  movq   0x0C0(%rdi), %r9\n"
  "  movq   0x0C8(%rdi), %r10\n"
  "  movq   0x0D0(%rdi), %r11\n"
  "  movq   0x0D8(%rdi), %r12\n"
  "  movq   0x0E0(%rdi), %r13\n"
  "  movq   0x0E8(%rdi), %r14\n"
  "  movq   0x0F0(%rdi), %r15\n"
  "  movq   0x098(%rdi), %rsp\n"
  "  pushq  0x0F8(%rdi)\n"      // push target RIP onto restored stack
  "  movq   0x0B0(%rdi), %rdi\n" // restore RDI last
  "  retq\n"
);

extern "C" void urn_seh_raise_exception_dispatch(DWORD code, DWORD flags, DWORD argc,
                                                 const ULONG_PTR* args, FullWin64Context* ctx);

extern "C" void urn_seh_raise_exception_asm();
__asm__(
  ".text\n"
  ".global urn_seh_raise_exception_asm\n"
  ".type urn_seh_raise_exception_asm, @function\n"
  "urn_seh_raise_exception_asm:\n"
  // Win64 ABI entry: RCX=code, RDX=flags, R8=argc, R9=args, [RSP]=return RIP
  // Allocate FullWin64Context (0x4D0 -> align 0x500) on stack and capture EXACT caller state!
  "  subq   $0x508, %rsp\n"
  "  movq   %rax, 0x078(%rsp)\n"
  "  movq   %rcx, 0x080(%rsp)\n"
  "  movq   %rdx, 0x088(%rsp)\n"
  "  movq   %rbx, 0x090(%rsp)\n"
  "  leaq   0x510(%rsp), %rax\n" // caller RSP (after ret popped return address)
  "  movq   %rax, 0x098(%rsp)\n"
  "  movq   %rbp, 0x0A0(%rsp)\n"
  "  movq   %rsi, 0x0A8(%rsp)\n"
  "  movq   %rdi, 0x0B0(%rsp)\n"
  "  movq   %r8,  0x0B8(%rsp)\n"
  "  movq   %r9,  0x0C0(%rsp)\n"
  "  movq   %r10, 0x0C8(%rsp)\n"
  "  movq   %r11, 0x0D0(%rsp)\n"
  "  movq   %r12, 0x0D8(%rsp)\n"
  "  movq   %r13, 0x0E0(%rsp)\n"
  "  movq   %r14, 0x0E8(%rsp)\n"
  "  movq   %r15, 0x0F0(%rsp)\n"
  "  movq   0x508(%rsp), %rax\n" // caller RIP
  "  movq   %rax, 0x0F8(%rsp)\n"
  "  pushfq\n"
  "  popq   %rax\n"
  "  movl   %eax, 0x044(%rsp)\n"
  "  movl   $0x0010001F, 0x030(%rsp)\n"
  "  stmxcsr 0x034(%rsp)\n"
  "  fxsave 0x100(%rsp)\n"
  "  movdqu %xmm6,  0x260(%rsp)\n"
  "  movdqu %xmm7,  0x270(%rsp)\n"
  "  movdqu %xmm8,  0x280(%rsp)\n"
  "  movdqu %xmm9,  0x290(%rsp)\n"
  "  movdqu %xmm10, 0x2A0(%rsp)\n"
  "  movdqu %xmm11, 0x2B0(%rsp)\n"
  "  movdqu %xmm12, 0x2C0(%rsp)\n"
  "  movdqu %xmm13, 0x2D0(%rsp)\n"
  "  movdqu %xmm14, 0x2E0(%rsp)\n"
  "  movdqu %xmm15, 0x2F0(%rsp)\n"
  // Call C++ SysV helper: (RDI=code, RSI=flags, RDX=argc, RCX=args, R8=ctx)
  "  movl   %ecx, %edi\n"
  "  movl   %edx, %esi\n"
  "  movl   %r8d, %edx\n"
  "  movq   %r9,  %rcx\n"
  "  movq   %rsp, %r8\n"
  "  call   urn_seh_raise_exception_dispatch\n"
  // If RaiseException returns (continuable exception), restore and return
  "  movq   %rsp, %rdi\n"
  "  jmp    urn_seh_restore_context_asm\n"
);

extern "C" [[noreturn]] void urn_seh_unwind_ex_dispatch(void* target_frame, void* target_ip,
                                                        EXCEPTION_RECORD* exc_rec, void* ret_val,
                                                        FullWin64Context* out_ctx, void* history,
                                                        FullWin64Context* start_ctx);

extern "C" void urn_seh_unwind_ex_asm();
__asm__(
  ".text\n"
  ".global urn_seh_unwind_ex_asm\n"
  ".type urn_seh_unwind_ex_asm, @function\n"
  "urn_seh_unwind_ex_asm:\n"
  // Win64 ABI args: RCX=target_frame, RDX=target_ip, R8=exc_rec, R9=ret_val
  // Stack at entry: [RSP]=ret RIP, [RSP+0x28]=out_ctx, [RSP+0x30]=history
  "  subq   $0x508, %rsp\n"
  "  movq   %rax, 0x078(%rsp)\n"
  "  movq   %rcx, 0x080(%rsp)\n"
  "  movq   %rdx, 0x088(%rsp)\n"
  "  movq   %rbx, 0x090(%rsp)\n"
  "  leaq   0x510(%rsp), %rax\n"
  "  movq   %rax, 0x098(%rsp)\n"
  "  movq   %rbp, 0x0A0(%rsp)\n"
  "  movq   %rsi, 0x0A8(%rsp)\n"
  "  movq   %rdi, 0x0B0(%rsp)\n"
  "  movq   %r8,  0x0B8(%rsp)\n"
  "  movq   %r9,  0x0C0(%rsp)\n"
  "  movq   %r10, 0x0C8(%rsp)\n"
  "  movq   %r11, 0x0D0(%rsp)\n"
  "  movq   %r12, 0x0D8(%rsp)\n"
  "  movq   %r13, 0x0E0(%rsp)\n"
  "  movq   %r14, 0x0E8(%rsp)\n"
  "  movq   %r15, 0x0F0(%rsp)\n"
  "  movq   0x508(%rsp), %rax\n"
  "  movq   %rax, 0x0F8(%rsp)\n"
  "  pushfq\n"
  "  popq   %rax\n"
  "  movl   %eax, 0x044(%rsp)\n"
  "  movl   $0x0010001F, 0x030(%rsp)\n"
  "  stmxcsr 0x034(%rsp)\n"
  "  fxsave 0x100(%rsp)\n"
  "  movdqu %xmm6,  0x260(%rsp)\n"
  "  movdqu %xmm7,  0x270(%rsp)\n"
  "  movdqu %xmm8,  0x280(%rsp)\n"
  "  movdqu %xmm9,  0x290(%rsp)\n"
  "  movdqu %xmm10, 0x2A0(%rsp)\n"
  "  movdqu %xmm11, 0x2B0(%rsp)\n"
  "  movdqu %xmm12, 0x2C0(%rsp)\n"
  "  movdqu %xmm13, 0x2D0(%rsp)\n"
  "  movdqu %xmm14, 0x2E0(%rsp)\n"
  "  movdqu %xmm15, 0x2F0(%rsp)\n"
  // Shuffle to SysV: RDI=target_frame, RSI=target_ip, RDX=exc_rec, RCX=ret_val,
  //                  R8=out_ctx ([RSP+0x508+0x28]), R9=history ([RSP+0x508+0x30]), [RSP]=start_ctx
  "  movq   %rsp, %r10\n"
  "  movq   %rcx, %rdi\n"
  "  movq   %rdx, %rsi\n"
  "  movq   %r8,  %rdx\n"
  "  movq   %r9,  %rcx\n"
  "  movq   0x530(%r10), %r8\n"
  "  movq   0x538(%r10), %r9\n"
  "  subq   $16, %rsp\n"
  "  movq   %r10, 0(%rsp)\n"
  "  call   urn_seh_unwind_ex_dispatch\n"
);
#endif

URN_MS_ABI void* seh_RtlVirtualUnwind(DWORD handler_type,
                                      uint64_t image_base,
                                      uint64_t control_pc,
                                      RUNTIME_FUNCTION* func_entry,
                                      FullWin64Context* ctx,
                                      void** handler_data_out,
                                      uint64_t* establisher_frame_out,
                                      KNONVOLATILE_CONTEXT_POINTERS* ctx_ptrs) {
  if (handler_data_out) *handler_data_out = nullptr;
  if (!func_entry || !ctx) return nullptr;

  const uint8_t* base_ptr = reinterpret_cast<const uint8_t*>(image_base);
  const uint8_t* unwind_ptr = base_ptr + func_entry->UnwindData;

  uint8_t ver_flags  = unwind_ptr[0];
  uint8_t flags      = ver_flags >> 3;
  uint8_t prolog_sz  = unwind_ptr[1];
  uint8_t code_count = unwind_ptr[2];
  uint8_t frame_byte = unwind_ptr[3];
  uint8_t frame_reg  = frame_byte & 0x0F;
  uint8_t frame_off  = (frame_byte >> 4) & 0x0F;

  uint32_t prolog_offset = static_cast<uint32_t>(control_pc - (image_base + func_entry->BeginAddress));

  // EstablisherFrame is fixed before walking chained entries
  if (establisher_frame_out) {
    if (frame_reg == 0) {
      *establisher_frame_out = ctx->Rsp;
    } else {
      *establisher_frame_out = *gpr_slot(ctx, frame_reg) - static_cast<uint64_t>(frame_off) * 16ULL;
    }
  }

  void* lang_handler = nullptr;
  size_t aligned_codes = (static_cast<size_t>(code_count) + 1) & ~static_cast<size_t>(1);
  const uint8_t* extra = unwind_ptr + 4 + aligned_codes * 2;
  if ((flags & handler_type) != 0 && !(flags & 0x04)) {
    uint32_t handler_rva = 0;
    std::memcpy(&handler_rva, extra, 4);
    lang_handler = const_cast<uint8_t*>(base_ptr + handler_rva);
    if (handler_data_out) *handler_data_out = const_cast<uint8_t*>(extra + 4);
  }

  // Walk this UNWIND_INFO and any UNW_FLAG_CHAININFO chain
  bool in_prolog = (prolog_offset < prolog_sz);
  const uint8_t* cur_info = unwind_ptr;
  bool machine_frame_popped = false;

  for (int chain_depth = 0; chain_depth < 16; ++chain_depth) {
    uint8_t c_flags = cur_info[0] >> 3;
    uint8_t c_count = cur_info[2];
    uint8_t c_freg  = cur_info[3] & 0x0F;
    uint8_t c_foff  = (cur_info[3] >> 4) & 0x0F;
    const uint16_t* codes = reinterpret_cast<const uint16_t*>(cur_info + 4);

    size_t i = 0;
    while (i < c_count) {
      uint8_t code_off = static_cast<uint8_t>(codes[i] & 0xFF);
      uint8_t op       = static_cast<uint8_t>((codes[i] >> 8) & 0x0F);
      uint8_t op_info  = static_cast<uint8_t>((codes[i] >> 12) & 0x0F);

      size_t slots = 1;
      if (op == 1) slots = (op_info == 0) ? 2 : 3;
      else if (op == 4 || op == 8) slots = 2;
      else if (op == 5 || op == 9) slots = 3;
      else if (op == 6) slots = 2; // ephemeral/unused

      bool apply = (!in_prolog) || (code_off <= prolog_offset);
      if (apply) {
        switch (op) {
          case 0: { // UWOP_PUSH_NONVOL
            if (ctx->Rsp > 0x10000) {
              uint64_t* sp = reinterpret_cast<uint64_t*>(ctx->Rsp);
              *gpr_slot(ctx, op_info) = *sp;
              if (ctx_ptrs) ctx_ptrs->IntegerContext[op_info] = sp;
            }
            ctx->Rsp += 8;
            break;
          }
          case 1: { // UWOP_ALLOC_LARGE
            uint64_t alloc_sz = 0;
            if (op_info == 0 && i + 1 < c_count) {
              alloc_sz = static_cast<uint64_t>(codes[i + 1]) * 8ULL;
            } else if (op_info == 1 && i + 2 < c_count) {
              uint32_t v = 0;
              std::memcpy(&v, &codes[i + 1], 4);
              alloc_sz = v;
            }
            ctx->Rsp += alloc_sz;
            break;
          }
          case 2: { // UWOP_ALLOC_SMALL
            ctx->Rsp += static_cast<uint64_t>(op_info) * 8ULL + 8ULL;
            break;
          }
          case 3: { // UWOP_SET_FPREG
            ctx->Rsp = *gpr_slot(ctx, c_freg) - static_cast<uint64_t>(c_foff) * 16ULL;
            break;
          }
          case 4: { // UWOP_SAVE_NONVOL
            if (i + 1 < c_count && ctx->Rsp > 0x10000) {
              uint64_t off = static_cast<uint64_t>(codes[i + 1]) * 8ULL;
              uint64_t* p = reinterpret_cast<uint64_t*>(ctx->Rsp + off);
              *gpr_slot(ctx, op_info) = *p;
              if (ctx_ptrs) ctx_ptrs->IntegerContext[op_info] = p;
            }
            break;
          }
          case 5: { // UWOP_SAVE_NONVOL_FAR
            if (i + 2 < c_count && ctx->Rsp > 0x10000) {
              uint32_t off = 0;
              std::memcpy(&off, &codes[i + 1], 4);
              uint64_t* p = reinterpret_cast<uint64_t*>(ctx->Rsp + off);
              *gpr_slot(ctx, op_info) = *p;
              if (ctx_ptrs) ctx_ptrs->IntegerContext[op_info] = p;
            }
            break;
          }
          case 8: { // UWOP_SAVE_XMM128
            if (i + 1 < c_count && ctx->Rsp > 0x10000) {
              uint64_t off = static_cast<uint64_t>(codes[i + 1]) * 16ULL;
              auto* p = reinterpret_cast<M128A*>(ctx->Rsp + off);
              ctx->Xmm[op_info] = *p;
              if (ctx_ptrs) ctx_ptrs->FloatingContext[op_info] = p;
            }
            break;
          }
          case 9: { // UWOP_SAVE_XMM128_FAR
            if (i + 2 < c_count && ctx->Rsp > 0x10000) {
              uint32_t off = 0;
              std::memcpy(&off, &codes[i + 1], 4);
              auto* p = reinterpret_cast<M128A*>(ctx->Rsp + off);
              ctx->Xmm[op_info] = *p;
              if (ctx_ptrs) ctx_ptrs->FloatingContext[op_info] = p;
            }
            break;
          }
          case 10: { // UWOP_PUSH_MACHFRAME
            if (ctx->Rsp > 0x10000) {
              uint64_t base_sp = ctx->Rsp + (op_info ? 8ULL : 0ULL);
              ctx->Rip = *reinterpret_cast<uint64_t*>(base_sp);
              ctx->Rsp = *reinterpret_cast<uint64_t*>(base_sp + 24);
            }
            machine_frame_popped = true;
            break;
          }
          default:
            break;
        }
      }
      i += slots;
    }

    if (c_flags & 0x04) { // UNW_FLAG_CHAININFO
      size_t ac = (static_cast<size_t>(c_count) + 1) & ~static_cast<size_t>(1);
      RUNTIME_FUNCTION chained{};
      std::memcpy(&chained, cur_info + 4 + ac * 2, sizeof(RUNTIME_FUNCTION));
      cur_info = base_ptr + chained.UnwindData;
      in_prolog = false;
    } else {
      break;
    }
  }

  if (!machine_frame_popped) {
    if (ctx->Rsp > 0x10000) {
      ctx->Rip = *reinterpret_cast<uint64_t*>(ctx->Rsp);
      ctx->Rsp += 8;
    } else {
      ctx->Rip = 0;
    }
  }

  return lang_handler;
}

thread_local int t_veh_depth = 0;
thread_local uint64_t t_veh_orig_stack_base = 0;
thread_local uint64_t t_veh_orig_stack_limit = 0;

URN_MS_ABI void seh_RtlRestoreContext(FullWin64Context* ctx, EXCEPTION_RECORD*) {
  t_veh_depth = 0;
  if (ctx && ctx->Rsp) {
    prune_bridge_stack(ctx->Rsp);
  }
  if (t_veh_orig_stack_base && t_veh_orig_stack_limit) {
    if (auto* teb = try_current_teb()) {
      if (ctx && ctx->Rsp >= t_veh_orig_stack_limit && ctx->Rsp <= t_veh_orig_stack_base) {
        teb->StackBase = t_veh_orig_stack_base;
        teb->StackLimit = t_veh_orig_stack_limit;
      }
    }
    t_veh_orig_stack_base = 0;
    t_veh_orig_stack_limit = 0;
  }
#if defined(URN_HOST_X86_64)
  urn_seh_restore_context_asm(ctx);
#else
  backend().restore_guest64_seh_context(ctx);
#endif
}

} // namespace

extern "C" [[noreturn]] void urn_seh_unwind_ex_dispatch(void* target_frame,
                                                        void* target_ip,
                                                        EXCEPTION_RECORD* exc_rec,
                                                        void* return_value,
                                                        FullWin64Context* out_ctx,
                                                        void* history_table,
                                                        FullWin64Context* start_ctx) {
  EXCEPTION_RECORD local_rec{};
  if (!exc_rec) {
    local_rec.ExceptionCode = 0xC0000027u;
    exc_rec = &local_rec;
  }
  exc_rec->ExceptionFlags |= 0x02u; // EXCEPTION_UNWINDING
  if (!target_frame) exc_rec->ExceptionFlags |= 0x04u;

  FullWin64Context cur_ctx = *start_ctx;
  prune_bridge_stack(cur_ctx.Rsp);
  size_t bridge_idx = t_bridge_stack.size();

  for (int depth = 0; depth < 256; ++depth) {
    uint64_t img_base = 0;
    uint64_t lookup_pc = (depth > 0 && cur_ctx.Rip > 0) ? (cur_ctx.Rip - 1) : cur_ctx.Rip;
    RUNTIME_FUNCTION* rf = lookup_pdata(lookup_pc, &img_base);
    if (!rf) {
      if (!win32::Runtime::instance().find_module_containing_address(cur_ctx.Rip)) {
        if (bridge_idx > 0) {
          cur_ctx = t_bridge_stack[--bridge_idx].ctx;
          continue;
        }
        break;
      }
      cur_ctx.Rip = *reinterpret_cast<uint64_t*>(cur_ctx.Rsp);
      cur_ctx.Rsp += 8;
      continue;
    }

    FullWin64Context next_ctx = cur_ctx;
    void* handler_data = nullptr;
    uint64_t est_frame = 0;
    void* handler = seh_RtlVirtualUnwind(2 /*UNW_FLAG_UHANDLER*/, img_base, cur_ctx.Rip, rf,
                                         &next_ctx, &handler_data, &est_frame, nullptr);

    bool at_target = (target_frame != nullptr && est_frame == reinterpret_cast<uint64_t>(target_frame));
    if (at_target) {
      exc_rec->ExceptionFlags |= 0x20u; // EXCEPTION_TARGET_UNWIND
    }

    if (handler) {
      DISPATCHER_CONTEXT dc{};
      dc.ControlPc        = cur_ctx.Rip;
      dc.ImageBase        = img_base;
      dc.FunctionEntry    = rf;
      dc.EstablisherFrame = est_frame;
      dc.TargetIp         = reinterpret_cast<uint64_t>(target_ip);
      dc.ContextRecord    = &cur_ctx;
      dc.LanguageHandler  = handler;
      dc.HandlerData      = handler_data;
      dc.HistoryTable     = history_table;

      DWORD disp = static_cast<DWORD>(backend().call_guest64(
          reinterpret_cast<uint64_t>(handler),
          reinterpret_cast<uint64_t>(exc_rec),
          est_frame,
          reinterpret_cast<uint64_t>(&cur_ctx),
          reinterpret_cast<uint64_t>(&dc)));
      if (disp == 3 /*ExceptionCollidedUnwind*/) {
        cur_ctx = *dc.ContextRecord;
        continue;
      }
      target_ip = reinterpret_cast<void*>(dc.TargetIp);
    }

    if (at_target) {
      if (exc_rec && exc_rec->ExceptionCode == 0x80000029u && exc_rec->NumberParameters >= 1) {
        t_bridge_stack.resize(bridge_idx);
        t_bridge_stack.push_back(SehBridgeFrame{cur_ctx.Rsp, cur_ctx});
        uint64_t cont_ip = backend().call_guest64(
            static_cast<uint64_t>(exc_rec->ExceptionInformation[0]),
            reinterpret_cast<uint64_t>(exc_rec));
        t_bridge_stack.resize(bridge_idx);
        cur_ctx.Rip = cont_ip;
        URN_TRACE("seh", "STATUS_UNWIND_CONSOLIDATE -> cont_ip=%s",
                  win32::Runtime::instance().format_guest_address(cont_ip).c_str());
      } else {
        cur_ctx.Rax = reinterpret_cast<uint64_t>(return_value);
        if (target_ip) cur_ctx.Rip = reinterpret_cast<uint64_t>(target_ip);
        t_bridge_stack.resize(bridge_idx);
      }
      if (out_ctx) *out_ctx = cur_ctx;
      seh_RtlRestoreContext(&cur_ctx, exc_rec);
    }

    cur_ctx = next_ctx;
  }

  URN_ERROR("seh", "RtlUnwindEx failed to locate target_frame=%p!", target_frame);
  std::_Exit(43);
}

struct VehEntry {
  uint64_t handler = 0;
};

std::mutex g_veh_mtx;
std::vector<VehEntry*> g_veh_list;

struct EXCEPTION_POINTERS {
  EXCEPTION_RECORD* ExceptionRecord;
  FullWin64Context* ContextRecord;
};

URN_MS_ABI void* seh_AddVectoredExceptionHandler(ULONG first, void* handler) {
  if (!handler) return nullptr;
  auto* e = new VehEntry{reinterpret_cast<uint64_t>(handler)};
  std::lock_guard<std::mutex> lk(g_veh_mtx);
  if (first) {
    g_veh_list.insert(g_veh_list.begin(), e);
  } else {
    g_veh_list.push_back(e);
  }
  return e;
}

URN_MS_ABI ULONG seh_RemoveVectoredExceptionHandler(void* handle) {
  if (!handle) return 0;
  std::lock_guard<std::mutex> lk(g_veh_mtx);
  for (auto it = g_veh_list.begin(); it != g_veh_list.end(); ++it) {
    if (*it == handle) {
      delete *it;
      g_veh_list.erase(it);
      return 1;
    }
  }
  return 0;
}

bool invoke_veh_handlers(EXCEPTION_RECORD* rec, FullWin64Context* ctx) {
  if (t_veh_depth >= 4) return false;
  std::vector<uint64_t> snap;
  {
    std::lock_guard<std::mutex> lk(g_veh_mtx);
    if (g_veh_list.empty()) return false;
    snap.reserve(g_veh_list.size());
    for (VehEntry* e : g_veh_list) snap.push_back(e->handler);
  }
  EXCEPTION_POINTERS ep{rec, ctx};
  ++t_veh_depth;
  bool handled = false;
  for (uint64_t fn : snap) {
    int32_t res = static_cast<int32_t>(backend().call_guest64(fn, reinterpret_cast<uint64_t>(&ep)));
    if (res == -1 /* EXCEPTION_CONTINUE_EXECUTION */) {
      handled = true;
      break;
    }
  }
  --t_veh_depth;
  return handled;
}

// Walks Win64 .pdata / dynamic function tables for __try / __except / C++ catch handlers.
// Returns true if a handler returned ExceptionContinueExecution (ctx may have been updated);
// if a handler unwinds via RtlUnwindEx + RtlRestoreContext, this function does not return.
bool dispatch_win64_seh_handlers(EXCEPTION_RECORD* rec, FullWin64Context* ctx) {
  prune_bridge_stack(ctx->Rsp);
  size_t bridge_idx = t_bridge_stack.size();
  t_bridge_stack.push_back(SehBridgeFrame{ctx->Rsp, *ctx});

  FullWin64Context walk = *ctx;
  for (int depth = 0; depth < 256; ++depth) {
    uint64_t img_base = 0;
    uint64_t lookup_pc = (depth > 0 && walk.Rip > 0) ? (walk.Rip - 1) : walk.Rip;
    RUNTIME_FUNCTION* rf = lookup_pdata(lookup_pc, &img_base);
    if (!rf) {
      if (!win32::Runtime::instance().find_module_containing_address(walk.Rip)) {
        if (bridge_idx > 0) {
          walk = t_bridge_stack[--bridge_idx].ctx;
          continue;
        }
        break;
      }
      uint64_t next_rip = *reinterpret_cast<uint64_t*>(walk.Rsp);
      if (!win32::Runtime::instance().find_module_containing_address(next_rip)) {
        if (bridge_idx > 0) {
          walk = t_bridge_stack[--bridge_idx].ctx;
          continue;
        }
        break;
      }
      walk.Rip = next_rip;
      walk.Rsp += 8;
      continue;
    }

    FullWin64Context caller = walk;
    void* handler_data = nullptr;
    uint64_t est_frame = 0;
    void* handler = seh_RtlVirtualUnwind(1 /*UNW_FLAG_EHANDLER*/, img_base, walk.Rip, rf,
                                         &caller, &handler_data, &est_frame, nullptr);
    if (handler) {
      DISPATCHER_CONTEXT dc{};
      dc.ControlPc        = walk.Rip;
      dc.ImageBase        = img_base;
      dc.FunctionEntry    = rf;
      dc.EstablisherFrame = est_frame;
      dc.ContextRecord    = &walk;
      dc.LanguageHandler  = handler;
      dc.HandlerData      = handler_data;

      DWORD disp = static_cast<DWORD>(backend().call_guest64(
          reinterpret_cast<uint64_t>(handler),
          reinterpret_cast<uint64_t>(rec),
          est_frame,
          reinterpret_cast<uint64_t>(&walk),
          reinterpret_cast<uint64_t>(&dc)));
      if (disp == 0 /*ExceptionContinueExecution*/) {
        *ctx = walk;
        if (!t_bridge_stack.empty()) t_bridge_stack.pop_back();
        return true;
      }
      // Note: MSVC __C_specific_handler / __CxxFrameHandler3/4 calls RtlUnwindEx directly when catching!
    }
    walk = caller;
  }
  if (!t_bridge_stack.empty()) t_bridge_stack.pop_back();
  return false;
}

extern "C" void urn_seh_raise_exception_dispatch(DWORD code, DWORD flags, DWORD argc,
                                                 const ULONG_PTR* args, FullWin64Context* ctx) {
  EXCEPTION_RECORD rec{};
  rec.ExceptionCode    = code;
  rec.ExceptionFlags   = flags;
  rec.ExceptionAddress = reinterpret_cast<void*>(ctx->Rip);
  rec.NumberParameters = std::min<DWORD>(argc, kMaxExcParams);
  if (args && rec.NumberParameters > 0) {
    std::memcpy(rec.ExceptionInformation, args, rec.NumberParameters * sizeof(ULONG_PTR));
  }

  URN_TRACE("seh", "RaiseException(code=0x%x, flags=0x%x, argc=%u) from %s",
            code, flags, argc, win32::Runtime::instance().format_guest_address(ctx->Rip).c_str());

  if (invoke_veh_handlers(&rec, ctx)) {
    return;
  }

  if (dispatch_win64_seh_handlers(&rec, ctx)) {
    return;
  }

  if (code == 0xE06D7363u && syscall(SYS_gettid) != getpid()) {
    URN_WARN("seh", "Unhandled C++ exception on worker thread tid=%ld at %s — exiting worker thread cleanly",
             syscall(SYS_gettid), win32::Runtime::instance().format_guest_address(ctx->Rip).c_str());
    win32::on_current_thread_exit(code);
    pthread_exit(nullptr);
  }

  URN_ERROR("seh", "Unhandled Win64 exception 0x%x at %s",
            code, win32::Runtime::instance().format_guest_address(ctx->Rip).c_str());
  crash::CrashContext cctx;
  cctx.kind = "UNHANDLED_WIN64_EXCEPTION";
  char sbuf[160];
  std::snprintf(sbuf, sizeof(sbuf), "ExceptionCode=0x%08x at %s",
                code, win32::Runtime::instance().format_guest_address(ctx->Rip).c_str());
  cctx.summary = sbuf;
  cctx.regs.valid = true;
  cctx.regs.rip = ctx->Rip; cctx.regs.rsp = ctx->Rsp; cctx.regs.rbp = ctx->Rbp;
  cctx.regs.rax = ctx->Rax; cctx.regs.rbx = ctx->Rbx; cctx.regs.rcx = ctx->Rcx; cctx.regs.rdx = ctx->Rdx;
  cctx.regs.rsi = ctx->Rsi; cctx.regs.rdi = ctx->Rdi;
  cctx.regs.r8  = ctx->R8;  cctx.regs.r9  = ctx->R9;  cctx.regs.r10 = ctx->R10; cctx.regs.r11 = ctx->R11;
  cctx.regs.r12 = ctx->R12; cctx.regs.r13 = ctx->R13; cctx.regs.r14 = ctx->R14; cctx.regs.r15 = ctx->R15;
  crash::write_crash_report(cctx);
  std::_Exit(44);
}

std::vector<uint64_t> capture_guest_stack_frames(uint64_t start_rip, uint64_t start_rsp, int max_frames) {
  std::vector<uint64_t> out;
  FullWin64Context ctx{};
  ctx.Rip = start_rip;
  ctx.Rsp = start_rsp;
  for (int i = 0; i < max_frames; ++i) {
    if (!ctx.Rip) break;
    out.push_back(ctx.Rip);
    uint64_t img_base = 0;
    uint64_t lookup_pc = (i > 0 && ctx.Rip > 0) ? (ctx.Rip - 1) : ctx.Rip;
    RUNTIME_FUNCTION* rf = lookup_pdata(lookup_pc, &img_base);
    if (!rf) {
      if (!win32::Runtime::instance().find_module_containing_address(ctx.Rip)) break;
      if (ctx.Rsp < 0x10000 || (ctx.Rsp & 7) != 0) break;
      ctx.Rip = *reinterpret_cast<uint64_t*>(ctx.Rsp);
      ctx.Rsp += 8;
      continue;
    }
    void* hd = nullptr;
    uint64_t ef = 0;
    seh_RtlVirtualUnwind(0, img_base, ctx.Rip, rf, &ctx, &hd, &ef, nullptr);
  }
  return out;
}

void dump_guest_stack_trace(const char* label, uint64_t start_rip, uint64_t start_rsp, int max_frames) {
  FullWin64Context ctx{};
  ctx.Rip = start_rip;
  ctx.Rsp = start_rsp;
  URN_INFO("stack", "=== Guest Stack Trace (%s) ===", label ? label : "trace");
  for (int i = 0; i < max_frames; ++i) {
    if (!ctx.Rip) break;
    URN_INFO("stack", "  #%02d %s (rsp=0x%llx)", i,
             win32::Runtime::instance().format_guest_address(ctx.Rip).c_str(),
             static_cast<unsigned long long>(ctx.Rsp));
    uint64_t img_base = 0;
    uint64_t lookup_pc = (i > 0 && ctx.Rip > 0) ? (ctx.Rip - 1) : ctx.Rip;
    RUNTIME_FUNCTION* rf = lookup_pdata(lookup_pc, &img_base);
    if (!rf) {
      if (!win32::Runtime::instance().find_module_containing_address(ctx.Rip)) break;
      ctx.Rip = *reinterpret_cast<uint64_t*>(ctx.Rsp);
      ctx.Rsp += 8;
      continue;
    }
    void* hd = nullptr;
    uint64_t ef = 0;
    seh_RtlVirtualUnwind(0, img_base, ctx.Rip, rf, &ctx, &hd, &ef, nullptr);
  }
}

#if !defined(URN_HOST_X86_64)
namespace {
URN_MS_ABI void seh_arm64_RaiseException(DWORD code, DWORD flags, DWORD argc, const ULONG_PTR* args) {
  FullWin64Context ctx{};
  backend().capture_guest64_seh_context(&ctx);
  urn_seh_raise_exception_dispatch(code, flags, argc, args, &ctx);
}

URN_MS_ABI void seh_arm64_RtlUnwindEx(void* target_frame, void* target_ip,
                                      EXCEPTION_RECORD* exc_rec, void* return_value,
                                      FullWin64Context* out_ctx, void* history_table) {
  FullWin64Context start_ctx{};
  backend().capture_guest64_seh_context(&start_ctx);
  urn_seh_unwind_ex_dispatch(target_frame, target_ip, exc_rec, return_value, out_ctx, history_table, &start_ctx);
}
} // namespace
#endif

bool try_dispatch_win64_veh_signal(int sig, void* siginfo_raw, void* uctx_raw) {
  if (!uctx_raw) return false;
  if (sig != SIGSEGV && sig != SIGBUS && sig != SIGFPE && sig != SIGILL && sig != SIGTRAP) {
    return false;
  }
#if defined(URN_HOST_X86_64)
  auto* uc = static_cast<ucontext_t*>(uctx_raw);
  auto& g  = uc->uc_mcontext.gregs;
  uint16_t cs = static_cast<uint16_t>(g[REG_CSGSFS] & 0xFFFF);
  if (cs == 0x0023) return false; // 32-bit mode belongs to win32_seh

  uint64_t fault_rip = static_cast<uint64_t>(g[REG_RIP]);
  bool has_veh = false;
  {
    std::lock_guard<std::mutex> lk(g_veh_mtx);
    has_veh = !g_veh_list.empty();
  }
  uint64_t dummy_base = 0;
  bool in_guest = (win32::Runtime::instance().find_module_containing_address(fault_rip) != nullptr) ||
                  (lookup_pdata(fault_rip, &dummy_base) != nullptr);
  if (!has_veh && !in_guest) return false;

  FullWin64Context ctx{};
  ctx.ContextFlags = 0x0010001Fu; // CONTEXT_AMD64 | CONTROL | INTEGER | SEGMENTS | FLOATING_POINT
  ctx.SegCs  = cs;
  ctx.EFlags = static_cast<DWORD>(g[REG_EFL]);
  ctx.Rax    = static_cast<uint64_t>(g[REG_RAX]);
  ctx.Rcx    = static_cast<uint64_t>(g[REG_RCX]);
  ctx.Rdx    = static_cast<uint64_t>(g[REG_RDX]);
  ctx.Rbx    = static_cast<uint64_t>(g[REG_RBX]);
  ctx.Rsp    = static_cast<uint64_t>(g[REG_RSP]);
  ctx.Rbp    = static_cast<uint64_t>(g[REG_RBP]);
  ctx.Rsi    = static_cast<uint64_t>(g[REG_RSI]);
  ctx.Rdi    = static_cast<uint64_t>(g[REG_RDI]);
  ctx.R8     = static_cast<uint64_t>(g[REG_R8]);
  ctx.R9     = static_cast<uint64_t>(g[REG_R9]);
  ctx.R10    = static_cast<uint64_t>(g[REG_R10]);
  ctx.R11    = static_cast<uint64_t>(g[REG_R11]);
  ctx.R12    = static_cast<uint64_t>(g[REG_R12]);
  ctx.R13    = static_cast<uint64_t>(g[REG_R13]);
  ctx.R14    = static_cast<uint64_t>(g[REG_R14]);
  ctx.R15    = static_cast<uint64_t>(g[REG_R15]);
  ctx.Rip    = static_cast<uint64_t>(g[REG_RIP]);
  if (uc->uc_mcontext.fpregs) {
    ctx.MxCsr = uc->uc_mcontext.fpregs->mxcsr;
    std::memcpy(ctx.FltSaveHeader, uc->uc_mcontext.fpregs, 512);
  }

  auto* info = static_cast<siginfo_t*>(siginfo_raw);
  EXCEPTION_RECORD rec{};
  rec.ExceptionAddress = reinterpret_cast<void*>(ctx.Rip);
  if (sig == SIGSEGV || sig == SIGBUS) {
    rec.ExceptionCode = 0xC0000005u; // STATUS_ACCESS_VIOLATION
    rec.NumberParameters = 2;
    rec.ExceptionInformation[0] = (g[REG_ERR] & 0x2) ? 1u : 0u;
    rec.ExceptionInformation[1] = info ? reinterpret_cast<ULONG_PTR>(info->si_addr) : 0u;
  } else if (sig == SIGFPE) {
    rec.ExceptionCode = (info && info->si_code == FPE_INTOVF) ? 0xC0000095u : 0xC0000094u;
  } else if (sig == SIGILL) {
    rec.ExceptionCode = 0xC000001Du; // STATUS_ILLEGAL_INSTRUCTION
  } else {
    rec.ExceptionCode = 0x80000003u; // STATUS_BREAKPOINT
  }

  // Temporarily align TEB->StackBase/StackLimit with the current signal stack (sigaltstack)
  // so MSVC `__chkstk` inside guest VEH handlers (e.g. Mono JIT) does not probe from the
  // main stack's StackLimit down into the heap-allocated altstack!
  auto* teb = try_current_teb();
  uint64_t saved_base = 0, saved_limit = 0;
  if (teb) {
    uint64_t cur_sp = reinterpret_cast<uint64_t>(&rec);
    if (cur_sp < teb->StackLimit || cur_sp > teb->StackBase) {
      saved_base = teb->StackBase;
      saved_limit = teb->StackLimit;
      if (!t_veh_orig_stack_base) {
        t_veh_orig_stack_base = saved_base;
        t_veh_orig_stack_limit = saved_limit;
      }
      teb->StackBase = (cur_sp + 0x4000ULL) & ~0xFFFULL;
      teb->StackLimit = (cur_sp > 0x30000ULL) ? ((cur_sp - 0x30000ULL) & ~0xFFFULL) : 0x1000ULL;
    }
  }

  bool handled = invoke_veh_handlers(&rec, &ctx);
  if (!handled && in_guest) {
    handled = dispatch_win64_seh_handlers(&rec, &ctx);
  }

  if (teb && saved_base) {
    teb->StackBase = saved_base;
    teb->StackLimit = saved_limit;
    if (t_veh_depth == 0) {
      t_veh_orig_stack_base = 0;
      t_veh_orig_stack_limit = 0;
    }
  }

  if (!handled) {
    return false;
  }

  // Write back any register/RIP changes made by the VEH handler (e.g. Mono throw trampoline!)
  g[REG_RAX] = static_cast<greg_t>(ctx.Rax);
  g[REG_RCX] = static_cast<greg_t>(ctx.Rcx);
  g[REG_RDX] = static_cast<greg_t>(ctx.Rdx);
  g[REG_RBX] = static_cast<greg_t>(ctx.Rbx);
  g[REG_RSP] = static_cast<greg_t>(ctx.Rsp);
  g[REG_RBP] = static_cast<greg_t>(ctx.Rbp);
  g[REG_RSI] = static_cast<greg_t>(ctx.Rsi);
  g[REG_RDI] = static_cast<greg_t>(ctx.Rdi);
  g[REG_R8]  = static_cast<greg_t>(ctx.R8);
  g[REG_R9]  = static_cast<greg_t>(ctx.R9);
  g[REG_R10] = static_cast<greg_t>(ctx.R10);
  g[REG_R11] = static_cast<greg_t>(ctx.R11);
  g[REG_R12] = static_cast<greg_t>(ctx.R12);
  g[REG_R13] = static_cast<greg_t>(ctx.R13);
  g[REG_R14] = static_cast<greg_t>(ctx.R14);
  g[REG_R15] = static_cast<greg_t>(ctx.R15);
  g[REG_RIP] = static_cast<greg_t>(ctx.Rip);
  g[REG_EFL] = static_cast<greg_t>(ctx.EFlags);
  if (uc->uc_mcontext.fpregs) {
    uc->uc_mcontext.fpregs->mxcsr = ctx.MxCsr;
    std::memcpy(uc->uc_mcontext.fpregs->_xmm, ctx.Xmm, sizeof(ctx.Xmm));
  }
  return true;
#else
  (void)siginfo_raw;
  return false;
#endif
}

void register_seh_apis(win32::Runtime& rt) {
#if defined(URN_HOST_X86_64)
  rt.register_api("kernel32.dll", "RaiseException",    reinterpret_cast<void*>(&urn_seh_raise_exception_asm));
  rt.register_api("kernel32.dll", "RtlUnwindEx",       reinterpret_cast<void*>(&urn_seh_unwind_ex_asm));
  rt.register_api("ntdll.dll",    "RtlUnwindEx",       reinterpret_cast<void*>(&urn_seh_unwind_ex_asm));
#else
  rt.register_api("kernel32.dll", "RaiseException",    &seh_arm64_RaiseException);
  rt.register_api("kernel32.dll", "RtlUnwindEx",       &seh_arm64_RtlUnwindEx);
  rt.register_api("ntdll.dll",    "RtlUnwindEx",       &seh_arm64_RtlUnwindEx);
#endif
  rt.register_api("kernel32.dll", "RtlVirtualUnwind",  &seh_RtlVirtualUnwind);
  rt.register_api("kernel32.dll", "RtlRestoreContext", &seh_RtlRestoreContext);
  rt.register_api("kernel32.dll", "RtlLookupFunctionEntry",          &seh_RtlLookupFunctionEntry);
  rt.register_api("kernel32.dll", "RtlAddFunctionTable",             &seh_RtlAddFunctionTable);
  rt.register_api("kernel32.dll", "RtlDeleteFunctionTable",          &seh_RtlDeleteFunctionTable);
  rt.register_api("kernel32.dll", "RtlInstallFunctionTableCallback", &seh_RtlInstallFunctionTableCallback);
  rt.register_api("ntdll.dll",    "RtlVirtualUnwind",                &seh_RtlVirtualUnwind);
  rt.register_api("ntdll.dll",    "RtlRestoreContext",               &seh_RtlRestoreContext);
  rt.register_api("ntdll.dll",    "RtlLookupFunctionEntry",          &seh_RtlLookupFunctionEntry);
  rt.register_api("ntdll.dll",    "RtlAddFunctionTable",             &seh_RtlAddFunctionTable);
  rt.register_api("ntdll.dll",    "RtlDeleteFunctionTable",          &seh_RtlDeleteFunctionTable);
  rt.register_api("ntdll.dll",    "RtlInstallFunctionTableCallback", &seh_RtlInstallFunctionTableCallback);
  rt.register_api("ntdll.dll",    "RtlAddGrowableFunctionTable",     &seh_RtlAddGrowableFunctionTable);
  rt.register_api("ntdll.dll",    "RtlGrowFunctionTable",            &seh_RtlGrowFunctionTable);
  rt.register_api("kernel32.dll", "AddVectoredExceptionHandler",     &seh_AddVectoredExceptionHandler);
  rt.register_api("kernel32.dll", "RemoveVectoredExceptionHandler",  &seh_RemoveVectoredExceptionHandler);
  rt.register_api("ntdll.dll",    "RtlAddVectoredExceptionHandler",  &seh_AddVectoredExceptionHandler);
  rt.register_api("ntdll.dll",    "RtlRemoveVectoredExceptionHandler", &seh_RemoveVectoredExceptionHandler);
  rt.register_api("ntdll.dll",    "RtlDeleteGrowableFunctionTable",  &seh_RtlDeleteGrowableFunctionTable);
}

} // namespace urn::cpu
