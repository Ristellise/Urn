#include "cpu/x86_fast_stubs.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "runtime/lowmem32.hpp"

#include <cstring>
#include <mutex>
#include <sys/mman.h>

namespace urn::cpu {

namespace {

static_assert(offsetof(Win32TEB, ClientIdUniqueProcess) == 0x20);
static_assert(offsetof(Win32TEB, ClientIdUniqueThread) == 0x24);
static_assert(offsetof(Win32TEB, LastErrorValue) == 0x34);
static_assert(offsetof(Win32TEB, TlsSlots) == 0x0E10);
static_assert(offsetof(Win32TEB, UrnFlsSlots) == 0x1010);
static_assert(offsetof(Win32TEB, UrnSlabHeads) == 0x1210);
static_assert(offsetof(Win32TEB, UrnSlabCounts) == 0x1220);

std::mutex g_stub32_mtx;
uint8_t*   g_stub32_cur = nullptr;
uint8_t*   g_stub32_end = nullptr;

inline void patch_rel32_tail(uint32_t stub_va, size_t stub_len, uint32_t target_va) {
  if (!stub_va || !target_va) return;
  int32_t rel = static_cast<int32_t>(target_va - (stub_va + static_cast<uint32_t>(stub_len)));
  auto* dst = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(stub_va)) + stub_len - 4;
  std::memcpy(dst, &rel, 4);
  backend().flush_code_range(stub_va, stub_len);
}

} // namespace

uint32_t emit_x86_32_stub(const uint8_t* code, size_t len) {
  if (!code || len == 0) return 0;
  std::lock_guard<std::mutex> lock(g_stub32_mtx);
  const size_t need = (8 + len + 15) & ~size_t{15};
  if (!g_stub32_cur || static_cast<size_t>(g_stub32_end - g_stub32_cur) < need) {
    auto* page = static_cast<uint8_t*>(
        win32::alloc_low32_pages(65536, 0x71F00000ULL, PROT_READ | PROT_WRITE | PROT_EXEC));
    if (!page) return 0;
    g_stub32_cur = page;
    g_stub32_end = page + 65536;
  }
  uint8_t* slot = g_stub32_cur;
  g_stub32_cur += need;
  std::memset(slot, 0x90, need); // 8-byte NOP hot-patch padding + tail alignment
  std::memcpy(slot + 8, code, len);
  backend().flush_code_range(reinterpret_cast<uintptr_t>(slot), need);
  return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot + 8));
}

uint32_t emit_x86_32_stdcall_ret_const(uint32_t ret_val, uint16_t nargs) {
  uint8_t code[16]{};
  size_t n = 0;
  code[n++] = 0x89; code[n++] = 0xFF; // mov edi, edi
  if (ret_val == 0) {
    code[n++] = 0x31; code[n++] = 0xC0; // xor eax, eax
  } else {
    code[n++] = 0xB8; // mov eax, imm32
    std::memcpy(code + n, &ret_val, 4);
    n += 4;
  }
  if (nargs == 0) {
    code[n++] = 0xC3; // ret
  } else {
    uint16_t pop = static_cast<uint16_t>(nargs * 4u);
    code[n++] = 0xC2; // ret imm16
    std::memcpy(code + n, &pop, 2);
    n += 2;
  }
  return emit_x86_32_stub(code, n);
}

uint32_t emit_x86_32_fast_api(std::string_view key, uint32_t slow_thunk_va) {
  // CRITICAL_SECTION32 layout (24 bytes):
  //   +0x00 DebugInfo
  //   +0x04 LockCount      (3-state futex: 0 = free, 1 = locked, 2 = contended)
  //   +0x08 RecursionCount (recursive acquire depth held by OwningThread)
  //   +0x0C OwningThread   (TEB32->ClientIdUniqueThread = fs:[0x24])
  if (key == "kernel32.dll!EnterCriticalSection" || key == "ntdll.dll!RtlEnterCriticalSection") {
    static const uint8_t code[] = {
      0x89, 0xFF,                               // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,                   // mov ecx, [esp+4]
      0x85, 0xC9,                               // test ecx, ecx
      0x74, 0x2F,                               // jz .done
      0x64, 0xA1, 0x24, 0x00, 0x00, 0x00,       // mov eax, fs:[0x24]
      0x39, 0x41, 0x0C,                         // cmp [ecx+12], eax
      0x74, 0x21,                               // je .rec
      0x31, 0xC0,                               // xor eax, eax
      0xBA, 0x01, 0x00, 0x00, 0x00,             // mov edx, 1
      0xF0, 0x0F, 0xB1, 0x51, 0x04,             // lock cmpxchg [ecx+4], edx
      0x75, 0x19,                               // jne .slow
      0x64, 0xA1, 0x24, 0x00, 0x00, 0x00,       // mov eax, fs:[0x24]
      0x89, 0x41, 0x0C,                         // mov [ecx+12], eax
      0xC7, 0x41, 0x08, 0x01, 0x00, 0x00, 0x00, // mov dword [ecx+8], 1
      0xC2, 0x04, 0x00,                         // ret 4
      0xFF, 0x41, 0x08,                         // .rec:  inc dword [ecx+8]
      0xC2, 0x04, 0x00,                         // .done: ret 4
      0xE9, 0x00, 0x00, 0x00, 0x00,             // .slow: jmp rel32 slow_thunk_va
    };
    uint32_t va = emit_x86_32_stub(code, sizeof(code));
    patch_rel32_tail(va, sizeof(code), slow_thunk_va);
    return va;
  }

  if (key == "kernel32.dll!TryEnterCriticalSection" || key == "ntdll.dll!RtlTryEnterCriticalSection") {
    static const uint8_t code[] = {
      0x89, 0xFF,                               // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,                   // mov ecx, [esp+4]
      0x85, 0xC9,                               // test ecx, ecx
      0x74, 0x3C,                               // jz .fail
      0x64, 0xA1, 0x24, 0x00, 0x00, 0x00,       // mov eax, fs:[0x24]
      0x39, 0x41, 0x0C,                         // cmp [ecx+12], eax
      0x74, 0x26,                               // je .rec
      0x31, 0xC0,                               // xor eax, eax
      0xBA, 0x01, 0x00, 0x00, 0x00,             // mov edx, 1
      0xF0, 0x0F, 0xB1, 0x51, 0x04,             // lock cmpxchg [ecx+4], edx
      0x75, 0x23,                               // jne .fail
      0x64, 0xA1, 0x24, 0x00, 0x00, 0x00,       // mov eax, fs:[0x24]
      0x89, 0x41, 0x0C,                         // mov [ecx+12], eax
      0xC7, 0x41, 0x08, 0x01, 0x00, 0x00, 0x00, // mov dword [ecx+8], 1
      0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
      0xC2, 0x04, 0x00,                         // ret 4
      0xFF, 0x41, 0x08,                         // .rec:  inc dword [ecx+8]
      0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
      0xC2, 0x04, 0x00,                         // ret 4
      0x31, 0xC0,                               // .fail: xor eax, eax
      0xC2, 0x04, 0x00,                         // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!LeaveCriticalSection" || key == "ntdll.dll!RtlLeaveCriticalSection") {
    static const uint8_t code[] = {
      0x89, 0xFF,                               // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,                   // mov ecx, [esp+4]
      0x85, 0xC9,                               // test ecx, ecx
      0x74, 0x24,                               // jz .done
      0x83, 0x79, 0x08, 0x01,                   // cmp dword [ecx+8], 1
      0x77, 0x21,                               // ja .rec
      0x72, 0x1C,                               // jb .done
      0xC7, 0x41, 0x08, 0x00, 0x00, 0x00, 0x00, // mov dword [ecx+8], 0
      0xC7, 0x41, 0x0C, 0x00, 0x00, 0x00, 0x00, // mov dword [ecx+12], 0
      0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
      0x31, 0xD2,                               // xor edx, edx
      0xF0, 0x0F, 0xB1, 0x51, 0x04,             // lock cmpxchg [ecx+4], edx
      0x75, 0x09,                               // jne .slow
      0xC2, 0x04, 0x00,                         // .done: ret 4
      0xFF, 0x49, 0x08,                         // .rec:  dec dword [ecx+8]
      0xC2, 0x04, 0x00,                         // ret 4
      0xE9, 0x00, 0x00, 0x00, 0x00,             // .slow: jmp rel32 slow_thunk_va
    };
    uint32_t va = emit_x86_32_stub(code, sizeof(code));
    patch_rel32_tail(va, sizeof(code), slow_thunk_va);
    return va;
  }

  if (key == "kernel32.dll!GetCurrentThreadId") {
    static const uint8_t code[] = {
      0x89, 0xFF,                         // mov edi, edi
      0x64, 0xA1, 0x24, 0x00, 0x00, 0x00, // mov eax, fs:[0x24]
      0xC3,                               // ret
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!GetCurrentProcessId") {
    static const uint8_t code[] = {
      0x89, 0xFF,                         // mov edi, edi
      0x64, 0xA1, 0x20, 0x00, 0x00, 0x00, // mov eax, fs:[0x20]
      0xC3,                               // ret
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!GetLastError" || key == "ntdll.dll!RtlGetLastWin32Error") {
    static const uint8_t code[] = {
      0x89, 0xFF,                         // mov edi, edi
      0x64, 0xA1, 0x34, 0x00, 0x00, 0x00, // mov eax, fs:[0x34]
      0xC3,                               // ret
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!SetLastError" || key == "ntdll.dll!RtlSetLastWin32Error") {
    static const uint8_t code[] = {
      0x89, 0xFF,                         // mov edi, edi
      0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp+4]
      0x64, 0xA3, 0x34, 0x00, 0x00, 0x00, // mov fs:[0x34], eax
      0xC2, 0x04, 0x00,                   // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!TlsGetValue") {
    static const uint8_t code[] = {
      0x89, 0xFF,                                                 // mov edi, edi
      0x64, 0xC7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // mov dword fs:[0x34], 0
      0x8B, 0x4C, 0x24, 0x04,                                     // mov ecx, [esp+4]
      0x83, 0xF9, 0x40,                                           // cmp ecx, 64
      0x73, 0x0B,                                                 // jae .oob
      0x64, 0x8B, 0x04, 0x8D, 0x10, 0x0E, 0x00, 0x00,             // mov eax, fs:[ecx*4 + 0x0E10]
      0xC2, 0x04, 0x00,                                           // ret 4
      0x31, 0xC0,                                                 // .oob: xor eax, eax
      0xC2, 0x04, 0x00,                                           // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!TlsSetValue") {
    static const uint8_t code[] = {
      0x89, 0xFF,                                     // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,                         // mov ecx, [esp+4]
      0x83, 0xF9, 0x40,                               // cmp ecx, 64
      0x73, 0x14,                                     // jae .oob
      0x8B, 0x44, 0x24, 0x08,                         // mov eax, [esp+8]
      0x64, 0x89, 0x04, 0x8D, 0x10, 0x0E, 0x00, 0x00, // mov fs:[ecx*4 + 0x0E10], eax
      0xB8, 0x01, 0x00, 0x00, 0x00,                   // mov eax, 1
      0xC2, 0x08, 0x00,                               // ret 8
      0x31, 0xC0,                                     // .oob: xor eax, eax
      0xC2, 0x08, 0x00,                               // ret 8
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!FlsGetValue") {
    static const uint8_t code[] = {
      0x89, 0xFF,                                                 // mov edi, edi
      0x64, 0xC7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // mov dword fs:[0x34], 0
      0x8B, 0x4C, 0x24, 0x04,                                     // mov ecx, [esp+4]
      0x81, 0xF9, 0x80, 0x00, 0x00, 0x00,                         // cmp ecx, 128
      0x73, 0x0B,                                                 // jae .oob
      0x64, 0x8B, 0x04, 0x8D, 0x10, 0x10, 0x00, 0x00,             // mov eax, fs:[ecx*4 + 0x1010]
      0xC2, 0x04, 0x00,                                           // ret 4
      0x64, 0xC7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x57, 0x00, 0x00, 0x00, // .oob: mov dword fs:[0x34], 87
      0x31, 0xC0,                                                 // xor eax, eax
      0xC2, 0x04, 0x00,                                           // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!FlsGetValue2") {
    static const uint8_t code[] = {
      0x89, 0xFF,                                     // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,                         // mov ecx, [esp+4]
      0x81, 0xF9, 0x80, 0x00, 0x00, 0x00,             // cmp ecx, 128
      0x73, 0x0B,                                     // jae .oob
      0x64, 0x8B, 0x04, 0x8D, 0x10, 0x10, 0x00, 0x00, // mov eax, fs:[ecx*4 + 0x1010]
      0xC2, 0x04, 0x00,                               // ret 4
      0x31, 0xC0,                                     // .oob: xor eax, eax
      0xC2, 0x04, 0x00,                               // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!FlsSetValue") {
    static const uint8_t code[] = {
      0x89, 0xFF,                                                 // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,                                     // mov ecx, [esp+4]
      0x81, 0xF9, 0x80, 0x00, 0x00, 0x00,                         // cmp ecx, 128
      0x73, 0x14,                                                 // jae .oob
      0x8B, 0x44, 0x24, 0x08,                                     // mov eax, [esp+8]
      0x64, 0x89, 0x04, 0x8D, 0x10, 0x10, 0x00, 0x00,             // mov fs:[ecx*4 + 0x1010], eax
      0xB8, 0x01, 0x00, 0x00, 0x00,                               // mov eax, 1
      0xC2, 0x08, 0x00,                                           // ret 8
      0x64, 0xC7, 0x05, 0x34, 0x00, 0x00, 0x00, 0x57, 0x00, 0x00, 0x00, // .oob: mov dword fs:[0x34], 87
      0x31, 0xC0,                                                 // xor eax, eax
      0xC2, 0x08, 0x00,                                           // ret 8
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!IsDBCSLeadByte") {
    // CP932 Shift-JIS lead-byte ranges: 0x81..0x9F and 0xE0..0xFC
    static const uint8_t code[] = {
      0x89, 0xFF,                         // mov edi, edi
      0x0F, 0xB6, 0x44, 0x24, 0x04,       // movzx eax, byte [esp+4]
      0x8D, 0x88, 0x7F, 0xFF, 0xFF, 0xFF, // lea ecx, [eax - 0x81]
      0x83, 0xF9, 0x1E,                   // cmp ecx, 0x1E
      0x76, 0x10,                         // jbe .yes
      0x8D, 0x88, 0x20, 0xFF, 0xFF, 0xFF, // lea ecx, [eax - 0xE0]
      0x83, 0xF9, 0x1C,                   // cmp ecx, 0x1C
      0x76, 0x05,                         // jbe .yes
      0x31, 0xC0,                         // xor eax, eax
      0xC2, 0x04, 0x00,                   // ret 4
      0xB8, 0x01, 0x00, 0x00, 0x00,       // .yes: mov eax, 1
      0xC2, 0x04, 0x00,                   // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!HeapAlloc" || key == "ntdll.dll!RtlAllocateHeap") {
    uint32_t slab_base = 0, slab_size = 0;
    if (slow_thunk_va && win32::low32_fast_slab_range(&slab_base, &slab_size)) {
      static const uint8_t code[] = {
        0x89, 0xFF,                                     // 0x00: mov edi, edi
        0x83, 0x7C, 0x24, 0x08, 0x00,                   // 0x02: cmp dword [esp+8], 0 (dwFlags == 0)
        0x75, 0x1E,                                     // 0x07: jne .slow (0x27)
        0x8B, 0x54, 0x24, 0x0C,                         // 0x09: mov edx, [esp+12] (dwBytes)
        0x83, 0xFA, 0x20,                               // 0x0D: cmp edx, 32
        0x76, 0x1A,                                     // 0x10: jbe .c0 (0x2C)
        0x83, 0xFA, 0x40,                               // 0x12: cmp edx, 64
        0x76, 0x19,                                     // 0x15: jbe .c1 (0x30)
        0x81, 0xFA, 0x80, 0x00, 0x00, 0x00,             // 0x17: cmp edx, 128
        0x76, 0x18,                                     // 0x1D: jbe .c2 (0x37)
        0x81, 0xFA, 0x00, 0x01, 0x00, 0x00,             // 0x1F: cmp edx, 256
        0x76, 0x17,                                     // 0x25: jbe .c3 (0x3E)
        0xE9, 0x00, 0x00, 0x00, 0x00,                   // 0x27: .slow: jmp rel32 slow_thunk_va
        0x31, 0xC9,                                     // 0x2C: .c0: xor ecx, ecx
        0xEB, 0x13,                                     // 0x2E: jmp .pop (0x43)
        0xB9, 0x01, 0x00, 0x00, 0x00,                   // 0x30: .c1: mov ecx, 1
        0xEB, 0x0C,                                     // 0x35: jmp .pop (0x43)
        0xB9, 0x02, 0x00, 0x00, 0x00,                   // 0x37: .c2: mov ecx, 2
        0xEB, 0x05,                                     // 0x3C: jmp .pop (0x43)
        0xB9, 0x03, 0x00, 0x00, 0x00,                   // 0x3E: .c3: mov ecx, 3
        0x64, 0x8B, 0x04, 0x8D, 0x10, 0x12, 0x00, 0x00, // 0x43: .pop: mov eax, fs:[ecx*4 + 0x1210]
        0x85, 0xC0,                                     // 0x4B: test eax, eax
        0x74, 0xD8,                                     // 0x4D: jz .slow (0x27)
        0x89, 0x50, 0xE4,                               // 0x4F: mov [eax - 28], edx (hdr->size = dwBytes!)
        0x8B, 0x10,                                     // 0x52: mov edx, [eax]
        0x64, 0x89, 0x14, 0x8D, 0x10, 0x12, 0x00, 0x00, // 0x54: mov fs:[ecx*4 + 0x1210], edx
        0x64, 0xFF, 0x0C, 0x8D, 0x20, 0x12, 0x00, 0x00, // 0x5C: dec dword fs:[ecx*4 + 0x1220]
        0xC2, 0x0C, 0x00,                               // 0x64: ret 12
      };
      uint32_t va = emit_x86_32_stub(code, sizeof(code));
      if (va) {
        int32_t rel = static_cast<int32_t>(slow_thunk_va - (va + 0x2Cu));
        std::memcpy(reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va)) + 0x28u, &rel, 4);
        backend().flush_code_range(va, sizeof(code));
      }
      return va;
    }
  }

  if (key == "kernel32.dll!HeapFree" || key == "ntdll.dll!RtlFreeHeap") {
    uint32_t slab_base = 0, slab_size = 0;
    if (slow_thunk_va && win32::low32_fast_slab_range(&slab_base, &slab_size)) {
      uint8_t code[] = {
        0x89, 0xFF,                                           // 0x00: mov edi, edi
        0x8B, 0x44, 0x24, 0x0C,                               // 0x02: mov eax, [esp+12] (lpMem)
        0x85, 0xC0,                                           // 0x06: test eax, eax
        0x74, 0x3D,                                           // 0x08: jz .ok (0x47)
        0x89, 0xC2,                                           // 0x0A: mov edx, eax
        0x81, 0xEA, 0x00, 0x00, 0x00, 0x00,                   // 0x0C: sub edx, slab_base
        0x81, 0xFA, 0x00, 0x00, 0x00, 0x00,                   // 0x12: cmp edx, slab_size
        0x73, 0x35,                                           // 0x18: jae .slow (0x4F)
        0x8B, 0x48, 0xF0,                                     // 0x1A: mov ecx, [eax - 16] (hdr->bin_idx)
        0x83, 0xF9, 0x04,                                     // 0x1D: cmp ecx, 4
        0x73, 0x2D,                                           // 0x20: jae .slow (0x4F)
        0x64, 0x83, 0x3C, 0x8D, 0x20, 0x12, 0x00, 0x00, 0x40, // 0x22: cmp dword fs:[ecx*4 + 0x1220], 64
        0x73, 0x22,                                           // 0x2B: jae .slow (0x4F)
        0x64, 0x8B, 0x14, 0x8D, 0x10, 0x12, 0x00, 0x00,       // 0x2D: mov edx, fs:[ecx*4 + 0x1210]
        0x89, 0x10,                                           // 0x35: mov [eax], edx
        0x64, 0x89, 0x04, 0x8D, 0x10, 0x12, 0x00, 0x00,       // 0x37: mov fs:[ecx*4 + 0x1210], eax
        0x64, 0xFF, 0x04, 0x8D, 0x20, 0x12, 0x00, 0x00,       // 0x3F: inc dword fs:[ecx*4 + 0x1220]
        0xB8, 0x01, 0x00, 0x00, 0x00,                         // 0x47: .ok: mov eax, 1
        0xC2, 0x0C, 0x00,                                     // 0x4C: ret 12
        0xE9, 0x00, 0x00, 0x00, 0x00,                         // 0x4F: .slow: jmp rel32 slow_thunk_va
      };
      std::memcpy(code + 0x0Eu, &slab_base, 4);
      std::memcpy(code + 0x14u, &slab_size, 4);
      uint32_t va = emit_x86_32_stub(code, sizeof(code));
      patch_rel32_tail(va, sizeof(code), slow_thunk_va);
      return va;
    }
  }

  if (key == "kernel32.dll!InterlockedIncrement") {
    static const uint8_t code[] = {
      0x89, 0xFF,                   // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,       // mov ecx, [esp+4]
      0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
      0xF0, 0x0F, 0xC1, 0x01,       // lock xadd [ecx], eax
      0x40,                         // inc eax
      0xC2, 0x04, 0x00,             // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!InterlockedDecrement") {
    static const uint8_t code[] = {
      0x89, 0xFF,                   // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04,       // mov ecx, [esp+4]
      0xB8, 0xFF, 0xFF, 0xFF, 0xFF, // mov eax, -1
      0xF0, 0x0F, 0xC1, 0x01,       // lock xadd [ecx], eax
      0x48,                         // dec eax
      0xC2, 0x04, 0x00,             // ret 4
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!InterlockedExchange") {
    static const uint8_t code[] = {
      0x89, 0xFF,             // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04, // mov ecx, [esp+4]
      0x8B, 0x44, 0x24, 0x08, // mov eax, [esp+8]
      0x87, 0x01,             // xchg [ecx], eax
      0xC2, 0x08, 0x00,       // ret 8
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  if (key == "kernel32.dll!InterlockedCompareExchange") {
    static const uint8_t code[] = {
      0x89, 0xFF,             // mov edi, edi
      0x8B, 0x4C, 0x24, 0x04, // mov ecx, [esp+4]
      0x8B, 0x54, 0x24, 0x08, // mov edx, [esp+8]
      0x8B, 0x44, 0x24, 0x0C, // mov eax, [esp+12]
      0xF0, 0x0F, 0xB1, 0x11, // lock cmpxchg [ecx], edx
      0xC2, 0x0C, 0x00,       // ret 12
    };
    return emit_x86_32_stub(code, sizeof(code));
  }

  return 0;
}

uint32_t emit_x86_32_thiscall1_trampoline() {
  static uint32_t s_va = 0;
  if (s_va) return s_va;
  static const uint8_t code[] = {
    0x8B, 0x44, 0x24, 0x04, // mov eax, [esp+4]  (fn_va)
    0x8B, 0x4C, 0x24, 0x08, // mov ecx, [esp+8]  (this_ptr -> ECX)
    0xFF, 0x74, 0x24, 0x0C, // push dword [esp+12] (arg1)
    0xFF, 0xD0,             // call eax          (__thiscall pops arg1)
    0xC2, 0x0C, 0x00,       // ret 12
  };
  s_va = emit_x86_32_stub(code, sizeof(code));
  return s_va;
}

uint32_t emit_x86_32_eh_prolog() {
  static uint32_t s_va = 0;
  if (s_va) return s_va;
  static const uint8_t code[] = {
    0x6A, 0xFF,                         // push -1
    0x50,                               // push eax (handler)
    0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, // mov eax, fs:[0]
    0x50,                               // push eax
    0x8B, 0x44, 0x24, 0x0C,             // mov eax, [esp+12]
    0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00, // mov fs:[0], esp
    0x89, 0x6C, 0x24, 0x0C,             // mov [esp+12], ebp
    0x8D, 0x6C, 0x24, 0x0C,             // lea ebp, [esp+12]
    0x50,                               // push eax
    0xC3,                               // ret
  };
  s_va = emit_x86_32_stub(code, sizeof(code));
  return s_va;
}

uint32_t emit_x86_32_ftol() {
  static uint32_t s_va = 0;
  if (s_va) return s_va;
  static const uint8_t code[] = {
    0x83, 0xEC, 0x0C,                   // sub esp, 12
    0xD9, 0x3C, 0x24,                   // fnstcw [esp]
    0x66, 0x8B, 0x04, 0x24,             // mov ax, [esp]
    0x66, 0x0D, 0x00, 0x0C,             // or ax, 0x0C00 (RC=truncate)
    0x66, 0x89, 0x44, 0x24, 0x02,       // mov [esp+2], ax
    0xD9, 0x6C, 0x24, 0x02,             // fldcw [esp+2]
    0xDF, 0x7C, 0x24, 0x04,             // fistp qword [esp+4]
    0xD9, 0x2C, 0x24,                   // fldcw [esp]
    0x8B, 0x44, 0x24, 0x04,             // mov eax, [esp+4]
    0x8B, 0x54, 0x24, 0x08,             // mov edx, [esp+8]
    0x83, 0xC4, 0x0C,                   // add esp, 12
    0xC3,                               // ret
  };
  s_va = emit_x86_32_stub(code, sizeof(code));
  return s_va;
}

uint32_t emit_x86_32_fpu_round(bool is_ceil) {
  const uint8_t rc_hi = is_ceil ? 0x08u : 0x04u;
  const uint8_t code[] = {
    0x83, 0xEC, 0x04,                   // sub esp, 4
    0xDD, 0x44, 0x24, 0x08,             // fld qword [esp+8]
    0xD9, 0x3C, 0x24,                   // fnstcw [esp]
    0x66, 0x8B, 0x04, 0x24,             // mov ax, [esp]
    0x66, 0x25, 0xFF, 0xF3,             // and ax, 0xF3FF
    0x66, 0x0D, 0x00, rc_hi,            // or ax, 0x0400 (floor) / 0x0800 (ceil)
    0x66, 0x89, 0x44, 0x24, 0x02,       // mov [esp+2], ax
    0xD9, 0x6C, 0x24, 0x02,             // fldcw [esp+2]
    0xD9, 0xFC,                         // frndint
    0xD9, 0x2C, 0x24,                   // fldcw [esp]
    0x83, 0xC4, 0x04,                   // add esp, 4
    0xC3,                               // ret
  };
  return emit_x86_32_stub(code, sizeof(code));
}

uint32_t emit_x86_32_ci_unary(uint32_t host_thunk_va) {
  uint8_t code[19] = {
    0x83, 0xEC, 0x08,                   // sub esp, 8
    0xDD, 0x1C, 0x24,                   // fstp qword [esp]
    0xB8, 0, 0, 0, 0,                   // mov eax, host_thunk_va
    0xFF, 0xD0,                         // call eax
    0x83, 0xC4, 0x08,                   // add esp, 8
    0xDD, 0x00,                         // fld qword [eax]
    0xC3,                               // ret
  };
  std::memcpy(code + 7, &host_thunk_va, 4);
  return emit_x86_32_stub(code, sizeof(code));
}

uint32_t emit_x86_32_ci_binary(uint32_t host_thunk_va) {
  uint8_t code[23] = {
    0x83, 0xEC, 0x10,                   // sub esp, 16
    0xDD, 0x5C, 0x24, 0x08,             // fstp qword [esp+8] (exp)
    0xDD, 0x1C, 0x24,                   // fstp qword [esp]   (base)
    0xB8, 0, 0, 0, 0,                   // mov eax, host_thunk_va
    0xFF, 0xD0,                         // call eax
    0x83, 0xC4, 0x10,                   // add esp, 16
    0xDD, 0x00,                         // fld qword [eax]
    0xC3,                               // ret
  };
  std::memcpy(code + 11, &host_thunk_va, 4);
  return emit_x86_32_stub(code, sizeof(code));
}

uint32_t emit_x86_32_cdecl_ret_double(uint32_t host_thunk_va, uint32_t ndwords) {
  uint8_t code[64]{};
  size_t p = 0;
  uint8_t disp = static_cast<uint8_t>(ndwords * 4u);
  for (uint32_t i = 0; i < ndwords; ++i) {
    code[p++] = 0xFF; code[p++] = 0x74; code[p++] = 0x24; code[p++] = disp; // push dword [esp+disp]
  }
  code[p++] = 0xB8; std::memcpy(code + p, &host_thunk_va, 4); p += 4;       // mov eax, host_thunk_va
  code[p++] = 0xFF; code[p++] = 0xD0;                                       // call eax
  code[p++] = 0x83; code[p++] = 0xC4; code[p++] = disp;                     // add esp, ndwords*4
  code[p++] = 0xDD; code[p++] = 0x00;                                       // fld qword [eax]
  code[p++] = 0xC3;                                                         // ret
  return emit_x86_32_stub(code, p);
}

} // namespace urn::cpu
