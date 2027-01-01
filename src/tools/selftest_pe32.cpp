#include "cpu/exec_backend.hpp"
#include "cpu/win32_ctx.hpp"
#include "cpu/win64_ctx.hpp"
#include "ashes/kernel/object_table.hpp"
#include "ashes/wm/wm_core.hpp"
#include "runtime/lowmem32.hpp"
#include "runtime/runtime.hpp"
#include "runtime/wow32_bridge.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace urn::tools {

bool run_pe32_mem_torture(int report_fd);

namespace {

std::filesystem::path pick_temp_root32(const char* leaf) {
  std::error_code ec;
  if (const char* t = std::getenv("TMPDIR"); t && *t) {
    return std::filesystem::path(t) / leaf;
  }
  auto p = std::filesystem::temp_directory_path(ec);
  if (ec || p.empty()) p = "/data/local/tmp";
  return p / leaf;
}

} // namespace

bool run_selftest_pe32_child(int report_fd) {
  auto report = [&](const char* msg) {
    if (report_fd >= 0) {
      ssize_t r = ::write(report_fd, msg, std::strlen(msg));
      (void)r;
    }
  };

  std::filesystem::path tmp_dir = pick_temp_root32("urn_selftest32");
  std::error_code ec;
  std::filesystem::create_directories(tmp_dir, ec);

  cpu::install_exception_handlers();
  auto& be = cpu::backend();
  be.init_process(/*is_32bit=*/true, 0x00400000ULL);
  be.init_thread_teb64();
  auto* teb32 = be.init_thread_teb32();
  auto& rt = win32::Runtime::instance();
  rt.init(tmp_dir, tmp_dir / "_save", "Urn", "SelfTest32", tmp_dir / "dummy32.exe", /*is_32bit=*/true);

  auto* page = static_cast<uint8_t*>(win32::alloc_low32_pages(65536, 0, PROT_READ | PROT_WRITE | PROT_EXEC));
  if (!page || reinterpret_cast<uintptr_t>(page) >= 0x7FFF0000ULL) {
    report("[FAIL] PE32: alloc_low32_pages RWX arena failed\n");
    return false;
  }
  uint32_t base32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(page));

  // [8] PE32 FS:[0x18] TEB32 + 50k stdcall thunk loop
  {
    uint32_t set_err32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "SetLastError", 0, false, false)));
    uint32_t get_err32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "GetLastError", 0, false, false)));

    uint8_t c6[64]{};
    size_t o = 0;
    c6[o++] = 0x56; c6[o++] = 0x53;
    c6[o++] = 0x8B; c6[o++] = 0x74; c6[o++] = 0x24; c6[o++] = 0x0C;
    c6[o++] = 0x31; c6[o++] = 0xDB;
    size_t loop_off = o;
    c6[o++] = 0x56;
    c6[o++] = 0xB8; std::memcpy(c6 + o, &set_err32, 4); o += 4;
    c6[o++] = 0xFF; c6[o++] = 0xD0;
    c6[o++] = 0xB8; std::memcpy(c6 + o, &get_err32, 4); o += 4;
    c6[o++] = 0xFF; c6[o++] = 0xD0;
    c6[o++] = 0x01; c6[o++] = 0xC3;
    c6[o++] = 0x4E;
    c6[o++] = 0x75; c6[o] = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(loop_off) - static_cast<int>(o + 1))); ++o;
    c6[o++] = 0x64; c6[o++] = 0xA1; uint32_t fs18 = 0x18; std::memcpy(c6 + o, &fs18, 4); o += 4;
    c6[o++] = 0x01; c6[o++] = 0xD8;
    c6[o++] = 0x5B; c6[o++] = 0x5E; c6[o++] = 0xC3;

    std::memcpy(page, c6, o);
    be.flush_code_range(base32, 128);
    uint32_t iters = 50000u;
    uint32_t sum_expected = static_cast<uint32_t>((50000ULL * 50001ULL) / 2ULL) + teb32->Self;
    if (be.call_guest32(base32, &iters, 1, /*is_cdecl=*/true) != sum_expected) {
      report("[FAIL] PE32 [8] 50k stdcall thunk loop + FS:[0x18] TEB32\n");
      return false;
    }
    report("[PASS] PE32 [8] 50k stdcall thunk loop + FS:[0x18] TEB32\n");
  }

  // [9] PE32 300k `push imm32; ret` CallRetStack guard-page torture
  {
    uint32_t pr32 = base32 + 0x200u;
    uint32_t loop_va = pr32 + 6u;
    uint8_t c7[32]{};
    size_t o = 0;
    c7[o++] = 0x8B; c7[o++] = 0x4C; c7[o++] = 0x24; c7[o++] = 0x04;
    c7[o++] = 0x31; c7[o++] = 0xC0;
    c7[o++] = 0x85; c7[o++] = 0xC9;
    c7[o++] = 0x74; c7[o++] = 0x08;
    c7[o++] = 0x49; c7[o++] = 0x40;
    c7[o++] = 0x68; std::memcpy(c7 + o, &loop_va, 4); o += 4;
    c7[o++] = 0xC3; c7[o++] = 0xC3;
    std::memcpy(page + 0x200, c7, o);
    be.flush_code_range(pr32, 64);
    uint32_t arg = 300000u;
    if (be.call_guest32(pr32, &arg, 1, /*is_cdecl=*/true) != 300000u) {
      report("[FAIL] PE32 [9] CallRetStack 300k `push; ret` guard-page recovery\n");
      return false;
    }
    report("[PASS] PE32 [9] CallRetStack 300k `push; ret` guard-page recovery\n");
  }

  // [10] PE32 1,500x in-frame non-local SEH unwinds (O(1) host stack)
  {
    uint32_t raise32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "RaiseException", 0, false, false)));
    uint32_t unwind32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "RtlUnwind", 0, false, false)));

    uint32_t handler32_va = base32 + 0x400u;
    uint8_t hcode[64]{};
    size_t ho = 0;
    hcode[ho++] = 0x8B; hcode[ho++] = 0x44; hcode[ho++] = 0x24; hcode[ho++] = 0x04;
    hcode[ho++] = 0xF6; hcode[ho++] = 0x40; hcode[ho++] = 0x04; hcode[ho++] = 0x06;
    hcode[ho++] = 0x74; hcode[ho++] = 0x06;
    hcode[ho++] = 0xB8; uint32_t one = 1; std::memcpy(hcode + ho, &one, 4); ho += 4;
    hcode[ho++] = 0xC3;
    hcode[ho++] = 0x56;
    hcode[ho++] = 0x8B; hcode[ho++] = 0x74; hcode[ho++] = 0x24; hcode[ho++] = 0x0C;
    hcode[ho++] = 0x6A; hcode[ho++] = 0x00;
    hcode[ho++] = 0x50;
    hcode[ho++] = 0x6A; hcode[ho++] = 0x00;
    hcode[ho++] = 0x56;
    hcode[ho++] = 0xB8; std::memcpy(hcode + ho, &unwind32, 4); ho += 4;
    hcode[ho++] = 0xFF; hcode[ho++] = 0xD0;
    hcode[ho++] = 0x8B; hcode[ho++] = 0x66; hcode[ho++] = 0x08;
    hcode[ho++] = 0x8B; hcode[ho++] = 0x6E; hcode[ho++] = 0x0C;
    hcode[ho++] = 0xFF; hcode[ho++] = 0x66; hcode[ho++] = 0x10;
    std::memcpy(page + 0x400, hcode, ho);

    uint32_t outer32_va = base32 + 0x500u;
    uint8_t ocode[128]{};
    size_t oo = 0;
    uint32_t zero = 0, bmagic = 0x13572468u, cxx_exc = 0xE06D7363u, tag = 0x77770000u;
    ocode[oo++] = 0x55; ocode[oo++] = 0x89; ocode[oo++] = 0xE5;
    ocode[oo++] = 0x53; ocode[oo++] = 0x56;
    ocode[oo++] = 0xBB; std::memcpy(ocode + oo, &bmagic, 4); oo += 4;
    ocode[oo++] = 0x83; ocode[oo++] = 0xEC; ocode[oo++] = 0x14;
    ocode[oo++] = 0x64; ocode[oo++] = 0xA1; std::memcpy(ocode + oo, &zero, 4); oo += 4;
    ocode[oo++] = 0x89; ocode[oo++] = 0x04; ocode[oo++] = 0x24;
    ocode[oo++] = 0xC7; ocode[oo++] = 0x44; ocode[oo++] = 0x24; ocode[oo++] = 0x04;
    std::memcpy(ocode + oo, &handler32_va, 4); oo += 4;
    ocode[oo++] = 0x89; ocode[oo++] = 0x64; ocode[oo++] = 0x24; ocode[oo++] = 0x08;
    ocode[oo++] = 0x89; ocode[oo++] = 0x6C; ocode[oo++] = 0x24; ocode[oo++] = 0x0C;
    size_t catch_imm_pos = oo + 4;
    ocode[oo++] = 0xC7; ocode[oo++] = 0x44; ocode[oo++] = 0x24; ocode[oo++] = 0x10; oo += 4;
    ocode[oo++] = 0x64; ocode[oo++] = 0x89; ocode[oo++] = 0x25; std::memcpy(ocode + oo, &zero, 4); oo += 4;
    ocode[oo++] = 0x6A; ocode[oo++] = 0x00; ocode[oo++] = 0x6A; ocode[oo++] = 0x00; ocode[oo++] = 0x6A; ocode[oo++] = 0x01;
    ocode[oo++] = 0x68; std::memcpy(ocode + oo, &cxx_exc, 4); oo += 4;
    ocode[oo++] = 0xB8; std::memcpy(ocode + oo, &raise32, 4); oo += 4;
    ocode[oo++] = 0xFF; ocode[oo++] = 0xD0;
    ocode[oo++] = 0x31; ocode[oo++] = 0xC0; ocode[oo++] = 0xC9; ocode[oo++] = 0xC3;

    uint32_t catch_va = outer32_va + static_cast<uint32_t>(oo);
    std::memcpy(ocode + catch_imm_pos, &catch_va, 4);
    ocode[oo++] = 0x8B; ocode[oo++] = 0x04; ocode[oo++] = 0x24;
    ocode[oo++] = 0x64; ocode[oo++] = 0xA3; std::memcpy(ocode + oo, &zero, 4); oo += 4;
    ocode[oo++] = 0x31; ocode[oo++] = 0xC0;
    ocode[oo++] = 0x81; ocode[oo++] = 0xFB; std::memcpy(ocode + oo, &bmagic, 4); oo += 4;
    ocode[oo++] = 0x75; ocode[oo++] = 0x08;
    ocode[oo++] = 0x8B; ocode[oo++] = 0x45; ocode[oo++] = 0x08;
    ocode[oo++] = 0x05; std::memcpy(ocode + oo, &tag, 4); oo += 4;
    ocode[oo++] = 0x8B; ocode[oo++] = 0x75; ocode[oo++] = 0xF8;
    ocode[oo++] = 0x8B; ocode[oo++] = 0x5D; ocode[oo++] = 0xFC;
    ocode[oo++] = 0x89; ocode[oo++] = 0xEC; ocode[oo++] = 0x5D; ocode[oo++] = 0xC3;
    std::memcpy(page + 0x500, ocode, oo);

    uint32_t loop32_va = base32 + 0x600u;
    uint8_t lcode[64]{};
    size_t lo = 0;
    lcode[lo++] = 0x56;
    lcode[lo++] = 0x8B; lcode[lo++] = 0x74; lcode[lo++] = 0x24; lcode[lo++] = 0x08;
    size_t ltop = lo;
    lcode[lo++] = 0x56;
    lcode[lo++] = 0xB8; std::memcpy(lcode + lo, &outer32_va, 4); lo += 4;
    lcode[lo++] = 0xFF; lcode[lo++] = 0xD0;
    lcode[lo++] = 0x83; lcode[lo++] = 0xC4; lcode[lo++] = 0x04;
    lcode[lo++] = 0x29; lcode[lo++] = 0xF0;
    lcode[lo++] = 0x3D; std::memcpy(lcode + lo, &tag, 4); lo += 4;
    lcode[lo++] = 0x75; lcode[lo++] = 0x05;
    lcode[lo++] = 0x4E;
    lcode[lo++] = 0x75; lcode[lo] = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(ltop) - static_cast<int>(lo + 1))); ++lo;
    lcode[lo++] = 0x5E; lcode[lo++] = 0xC3;
    lcode[lo++] = 0x31; lcode[lo++] = 0xC0; lcode[lo++] = 0x5E; lcode[lo++] = 0xC3;
    std::memcpy(page + 0x600, lcode, lo);
    be.flush_code_range(base32 + 0x400u, 0x300u);

    uint32_t in_frame_iters = 1500u;
    if (be.call_guest32(loop32_va, &in_frame_iters, 1, /*is_cdecl=*/true) != 0x77770000u) {
      report("[FAIL] PE32 [10] 1500x in-frame non-local 32-bit SEH unwinds failed\n");
      return false;
    }
    report("[PASS] PE32 [10] 1500x in-frame non-local 32-bit SEH C++ catch unwinds (O(1) stack)\n");
  }

  // [11] PE32 VirtualAlloc + SMC FlushInstructionCache + VirtualFree(0, MEM_RELEASE)
  {
    uint32_t va_alloc = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "VirtualAlloc", 0, false, false)));
    uint32_t va_flush = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "FlushInstructionCache", 0, false, false)));
    uint32_t va_free = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
        win32::resolve_wow32_import("kernel32.dll", "VirtualFree", 0, false, false)));

    uint32_t alloc_args[4] = {0, 4096, 0x3000u, 0x40u};
    uint32_t dyn32 = be.call_guest32(va_alloc, alloc_args, 4, /*is_cdecl=*/false);
    if (!dyn32 || dyn32 >= 0x7E000000u) return false;
    auto* dynp = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(dyn32));
    const uint8_t v1[] = {0xB8, 11, 0, 0, 0, 0xC3};
    std::memcpy(dynp, v1, sizeof(v1));
    uint32_t flush_args[3] = {0xFFFFFFFFu, dyn32, 64};
    be.call_guest32(va_flush, flush_args, 3, /*is_cdecl=*/false);
    uint32_t r1 = be.call_guest32(dyn32, nullptr, 0, /*is_cdecl=*/true);

    const uint8_t v2[] = {0xB8, 88, 0, 0, 0, 0xC3};
    std::memcpy(dynp, v2, sizeof(v2));
    be.call_guest32(va_flush, flush_args, 3, /*is_cdecl=*/false);
    uint32_t r2 = be.call_guest32(dyn32, nullptr, 0, /*is_cdecl=*/true);

    uint32_t free_args[3] = {dyn32, 0, 0x8000u};
    uint32_t freed = be.call_guest32(va_free, free_args, 3, /*is_cdecl=*/false);
    if (r1 != 11u || r2 != 88u || !freed) {
      report("[FAIL] PE32 [11] SMC FlushInstructionCache + VirtualFree(0, MEM_RELEASE)\n");
      return false;
    }
    report("[PASS] PE32 [11] SMC FlushInstructionCache + VirtualFree(0, MEM_RELEASE)\n");
  }

  // [12] Unified Kernel + Per-Thread HWND Queues + Cross-Thread SendMessageW + MsgWait(INFINITE)
  {
    auto imp32 = [&](const char* dll, const char* fn) -> uint32_t {
      return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
          win32::resolve_wow32_import(dll, fn, 0, false, false)));
    };
    uint32_t fn_regcls   = imp32("user32.dll",   "RegisterClassW");
    uint32_t fn_cwnd     = imp32("user32.dll",   "CreateWindowExW");
    uint32_t fn_getmsg   = imp32("user32.dll",   "GetMessageW");
    uint32_t fn_peekmsg  = imp32("user32.dll",   "PeekMessageW");
    uint32_t fn_dispmsg  = imp32("user32.dll",   "DispatchMessageW");
    uint32_t fn_sendmsg  = imp32("user32.dll",   "SendMessageW");
    uint32_t fn_postmsg  = imp32("user32.dll",   "PostMessageW");
    uint32_t fn_postquit = imp32("user32.dll",   "PostQuitMessage");
    uint32_t fn_getwtid  = imp32("user32.dll",   "GetWindowThreadProcessId");
    uint32_t fn_msgwait  = imp32("user32.dll",   "MsgWaitForMultipleObjects");
    uint32_t fn_cthread  = imp32("kernel32.dll", "CreateThread");
    uint32_t fn_cevent   = imp32("kernel32.dll", "CreateEventW");
    uint32_t fn_setevent = imp32("kernel32.dll", "SetEvent");
    uint32_t fn_wait1    = imp32("kernel32.dll", "WaitForSingleObject");
    uint32_t fn_close    = imp32("kernel32.dll", "CloseHandle");

    uint32_t wndproc32_va = base32 + 0x800u;
    uint8_t wp_code[64]{};
    size_t wo = 0;
    uint32_t m_8007 = 0x8007u, m_8099 = 0x8099u, fs24 = 0x24u, one = 1u;
    wp_code[wo++] = 0x8B; wp_code[wo++] = 0x44; wp_code[wo++] = 0x24; wp_code[wo++] = 0x08;
    wp_code[wo++] = 0x3D; std::memcpy(wp_code + wo, &m_8007, 4); wo += 4;
    wp_code[wo++] = 0x75; wp_code[wo++] = 0x11;
    wp_code[wo++] = 0x64; wp_code[wo++] = 0xA1; std::memcpy(wp_code + wo, &fs24, 4); wo += 4;
    wp_code[wo++] = 0x03; wp_code[wo++] = 0x44; wp_code[wo++] = 0x24; wp_code[wo++] = 0x0C;
    wp_code[wo++] = 0x03; wp_code[wo++] = 0x44; wp_code[wo++] = 0x24; wp_code[wo++] = 0x10;
    wp_code[wo++] = 0xC2; wp_code[wo++] = 0x10; wp_code[wo++] = 0x00;
    wp_code[wo++] = 0x3D; std::memcpy(wp_code + wo, &m_8099, 4); wo += 4;
    wp_code[wo++] = 0x75; wp_code[wo++] = 0x0B;
    wp_code[wo++] = 0x6A; wp_code[wo++] = 0x00;
    wp_code[wo++] = 0xB8; std::memcpy(wp_code + wo, &fn_postquit, 4); wo += 4;
    wp_code[wo++] = 0xFF; wp_code[wo++] = 0xD0;
    wp_code[wo++] = 0x31; wp_code[wo++] = 0xC0;
    wp_code[wo++] = 0xC2; wp_code[wo++] = 0x10; wp_code[wo++] = 0x00;
    wp_code[wo++] = 0xB8; std::memcpy(wp_code + wo, &one, 4); wo += 4;
    wp_code[wo++] = 0xC2; wp_code[wo++] = 0x10; wp_code[wo++] = 0x00;
    std::memcpy(page + 0x800, wp_code, wo);

    uint32_t data32 = base32 + 0xA00u;
    uint8_t* dp = page + 0xA00;
    std::memset(dp, 0, 0x200);
    const char16_t cls_name[] = u"tvpqueuewindow";
    std::memcpy(dp + 0x30, cls_name, sizeof(cls_name));
    auto* wc32 = reinterpret_cast<uint32_t*>(dp);
    wc32[1] = wndproc32_va;
    wc32[9] = data32 + 0x30u;
    uint32_t reg_arg = data32;
    be.call_guest32(fn_regcls, &reg_arg, 1, /*is_cdecl=*/false);

    uint32_t cev_args[4] = {0, 1, 0, 0};
    uint32_t ready_ev32 = be.call_guest32(fn_cevent, cev_args, 4, /*is_cdecl=*/false);
    *reinterpret_cast<uint32_t*>(dp + 0x64) = ready_ev32;

    uint32_t cw_args[12] = {0, data32 + 0x30u, 0, 0, 0, 0, 10, 10, 0, 0, 0, 0};
    uint32_t main_hwnd = be.call_guest32(fn_cwnd, cw_args, 12, /*is_cdecl=*/false);

    uint32_t worker32_va = base32 + 0x900u;
    uint8_t wk[128]{};
    size_t ko = 0;
    wk[ko++] = 0x55; wk[ko++] = 0x89; wk[ko++] = 0xE5; wk[ko++] = 0x56;
    wk[ko++] = 0x83; wk[ko++] = 0xEC; wk[ko++] = 0x24;
    wk[ko++] = 0x8B; wk[ko++] = 0x75; wk[ko++] = 0x08;
    for (int i = 0; i < 4; ++i) { wk[ko++] = 0x6A; wk[ko++] = 0x00; }
    wk[ko++] = 0x6A; wk[ko++] = 0x0A; wk[ko++] = 0x6A; wk[ko++] = 0x0A;
    for (int i = 0; i < 4; ++i) { wk[ko++] = 0x6A; wk[ko++] = 0x00; }
    wk[ko++] = 0x8D; wk[ko++] = 0x46; wk[ko++] = 0x30; wk[ko++] = 0x50;
    wk[ko++] = 0x6A; wk[ko++] = 0x00;
    wk[ko++] = 0xB8; std::memcpy(wk + ko, &fn_cwnd, 4); ko += 4;
    wk[ko++] = 0xFF; wk[ko++] = 0xD0;
    wk[ko++] = 0x89; wk[ko++] = 0x46; wk[ko++] = 0x60;
    wk[ko++] = 0xFF; wk[ko++] = 0x76; wk[ko++] = 0x64;
    wk[ko++] = 0xB8; std::memcpy(wk + ko, &fn_setevent, 4); ko += 4;
    wk[ko++] = 0xFF; wk[ko++] = 0xD0;
    size_t mloop = ko;
    wk[ko++] = 0x6A; wk[ko++] = 0x00; wk[ko++] = 0x6A; wk[ko++] = 0x00; wk[ko++] = 0x6A; wk[ko++] = 0x00;
    wk[ko++] = 0x8D; wk[ko++] = 0x45; wk[ko++] = 0xDC; wk[ko++] = 0x50;
    wk[ko++] = 0xB8; std::memcpy(wk + ko, &fn_getmsg, 4); ko += 4;
    wk[ko++] = 0xFF; wk[ko++] = 0xD0;
    wk[ko++] = 0x85; wk[ko++] = 0xC0;
    wk[ko++] = 0x74; wk[ko++] = 0x0D;
    wk[ko++] = 0x8D; wk[ko++] = 0x45; wk[ko++] = 0xDC; wk[ko++] = 0x50;
    wk[ko++] = 0xB8; std::memcpy(wk + ko, &fn_dispmsg, 4); ko += 4;
    wk[ko++] = 0xFF; wk[ko++] = 0xD0;
    wk[ko++] = 0xEB; wk[ko] = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(mloop) - static_cast<int>(ko + 1))); ++ko;
    wk[ko++] = 0x8D; wk[ko++] = 0x65; wk[ko++] = 0xFC;
    wk[ko++] = 0x5E; wk[ko++] = 0x5D;
    wk[ko++] = 0xC2; wk[ko++] = 0x04; wk[ko++] = 0x00;
    std::memcpy(page + 0x900, wk, ko);
    be.flush_code_range(base32 + 0x800u, 0x400u);

    uint32_t cth_args[6] = {0, 0, worker32_va, data32, 0, data32 + 0x68u};
    uint32_t worker_h32 = be.call_guest32(fn_cthread, cth_args, 6, /*is_cdecl=*/false);
    uint32_t w1_args[2] = {ready_ev32, 3000u};
    be.call_guest32(fn_wait1, w1_args, 2, /*is_cdecl=*/false);

    uint32_t worker_hwnd = *reinterpret_cast<uint32_t*>(dp + 0x60);
    uint32_t worker_tid  = *reinterpret_cast<uint32_t*>(dp + 0x68);
    uint32_t wt_args[2]  = {worker_hwnd, 0};
    uint32_t got_wtid    = be.call_guest32(fn_getwtid, wt_args, 2, /*is_cdecl=*/false);

    // Post to main_hwnd while worker is blocked in GetMessageW -> worker MUST NOT steal it!
    uint32_t pm_args[4] = {main_hwnd, 0x8055u, 77u, 88u};
    be.call_guest32(fn_postmsg, pm_args, 4, /*is_cdecl=*/false);
    usleep(5000);
    uint32_t pk_args[5] = {data32 + 0x80u, main_hwnd, 0, 0, 1u};
    uint32_t got_main_msg = be.call_guest32(fn_peekmsg, pk_args, 5, /*is_cdecl=*/false);

    // Cross-thread SendMessageW -> MUST execute on worker_tid (`FS:[0x24] == worker_tid`)!
    uint32_t sm_args[4] = {worker_hwnd, 0x8007u, 123u, 456u};
    uint32_t sm_res = be.call_guest32(fn_sendmsg, sm_args, 4, /*is_cdecl=*/false);

    // MsgWaitForMultipleObjects(..., INFINITE) -> MUST wake immediately on SetEvent!
    uint32_t cev2_args[4] = {0, 1, 0, 0};
    uint32_t ev2_h32 = be.call_guest32(fn_cevent, cev2_args, 4, /*is_cdecl=*/false);
    *reinterpret_cast<uint32_t*>(dp + 0x70) = ev2_h32;
    std::thread sig_th([ev2_h32]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      kernel::set_event(win32::unwrap_h32(ev2_h32));
    });
    uint32_t mw_args[5] = {1u, data32 + 0x70u, 0u, 0xFFFFFFFFu /*INFINITE*/, 0x1CFFu};
    uint32_t mw_res = be.call_guest32(fn_msgwait, mw_args, 5, /*is_cdecl=*/false);
    sig_th.join();

    // Verify WM_PAINT synthesis on BOTH PM_NOREMOVE (0) and PM_REMOVE (1), plus WM_SYSCOMMAND(SC_MAXIMIZE/SC_RESTORE)!
    wm::show_window(main_hwnd, 5 /*SW_SHOW*/);
    wm::invalidate_window(main_hwnd);
    wm::UnifiedMsg pmsg_nr{}, pmsg_rm{};
    bool paint_nr = wm::peek_message(&pmsg_nr, main_hwnd, 0x000Fu, 0x000Fu, 0u /*PM_NOREMOVE*/);
    bool paint_rm = wm::peek_message(&pmsg_rm, main_hwnd, 0x000Fu, 0x000Fu, 1u /*PM_REMOVE*/);
    wm::def_window_proc(main_hwnd, 0x0112u /*WM_SYSCOMMAND*/, 0xF030u /*SC_MAXIMIZE*/, 0);
    bool zoomed_ok = wm::is_window_zoomed(main_hwnd);
    wm::def_window_proc(main_hwnd, 0x0112u /*WM_SYSCOMMAND*/, 0xF120u /*SC_RESTORE*/, 0);
    bool restored_ok = !wm::is_window_zoomed(main_hwnd);

    // Shut down worker thread & wait on unified 32-bit thread handle!
    uint32_t quit_args[4] = {worker_hwnd, 0x8099u, 0, 0};
    be.call_guest32(fn_postmsg, quit_args, 4, /*is_cdecl=*/false);
    uint32_t wth_args[2] = {worker_h32, 3000u};
    uint32_t wth_res = be.call_guest32(fn_wait1, wth_args, 2, /*is_cdecl=*/false);
    be.call_guest32(fn_close, &worker_h32, 1, /*is_cdecl=*/false);
    wm::destroy_window(main_hwnd);

    if (got_wtid != worker_tid || !got_main_msg ||
        !paint_nr || !paint_rm || pmsg_nr.message != 0x000Fu || pmsg_rm.message != 0x000Fu ||
        !zoomed_ok || !restored_ok ||
        sm_res != (123u + 456u + worker_tid) || mw_res != 0u || wth_res != 0u) {
      report("[FAIL] PE32 [12] Unified Kernel + Per-thread HWND queues + MsgWait(INFINITE)\n");
      return false;
    }
    report("[PASS] PE32 [12] Unified Kernel + Per-thread HWND queues + MsgWait(INFINITE)\n");
  }

  // [13] Fast-Slab HeapAlloc/HeapReAlloc/HeapFree/HeapSize Fuzz & Corruption Torture:
  // Exercises the exact guest x86-32 fast-path HeapAlloc/HeapFree stubs + HeapReAlloc/HeapSize
  // against shrink-free-reuse-grow, HEAP_ZERO_MEMORY tail-zeroing, size==0 realloc, and 2000+
  // randomized cross-class allocation/reallocation/free cycles with full byte-level canary checks!
  {
    auto res32 = [](const char* fn) -> uint32_t {
      return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
          win32::resolve_wow32_import("kernel32.dll", fn, 0, false, false)));
    };
    uint32_t fn_halloc   = res32("HeapAlloc");
    uint32_t fn_hrealloc = res32("HeapReAlloc");
    uint32_t fn_hfree    = res32("HeapFree");
    uint32_t fn_hsize    = res32("HeapSize");
    auto g_alloc = [&](uint32_t flags, uint32_t sz) -> uint32_t {
      uint32_t args[3] = {0x10000u, flags, sz};
      return be.call_guest32(fn_halloc, args, 3, /*is_cdecl=*/false);
    };
    auto g_realloc = [&](uint32_t flags, uint32_t p, uint32_t sz) -> uint32_t {
      uint32_t args[4] = {0x10000u, flags, p, sz};
      return be.call_guest32(fn_hrealloc, args, 4, /*is_cdecl=*/false);
    };
    auto g_free = [&](uint32_t p) -> uint32_t {
      uint32_t args[3] = {0x10000u, 0u, p};
      return be.call_guest32(fn_hfree, args, 3, /*is_cdecl=*/false);
    };
    auto g_size = [&](uint32_t p) -> uint32_t {
      uint32_t args[3] = {0x10000u, 0u, p};
      return be.call_guest32(fn_hsize, args, 3, /*is_cdecl=*/false);
    };

    bool fuzz_ok = (fn_halloc && fn_hrealloc && fn_hfree && fn_hsize);
    const char* fail_why = "resolve";
    // 13a. Deterministic shrink -> free (TEB32 slab) -> reuse -> grow + Win32 flags & edge sizes:
    if (fuzz_ok) {
      // Unique non-null zero-byte allocations
      uint32_t z1 = g_alloc(0, 0), z2 = g_alloc(0, 0);
      if (!z1 || !z2 || z1 == z2) { fuzz_ok = false; fail_why = "13a-zero-alloc"; }
      if (z1) g_free(z1);
      if (z2) g_free(z2);

      // Edge sizes (1, 4095, 4096, 4097, 300000 large mmap): write up to exact HeapSize!
      const uint32_t edge_sizes[] = {1u, 31u, 32u, 33u, 255u, 256u, 257u, 4095u, 4096u, 4097u, 300000u};
      for (uint32_t esz : edge_sizes) {
        if (!fuzz_ok) break;
        uint32_t ep = g_alloc(0x08u, esz);
        uint32_t hs = ep ? g_size(ep) : 0;
        if (!ep || hs < esz) { fuzz_ok = false; fail_why = "13a-edge-alloc"; break; }
        auto* eb = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(ep));
        for (uint32_t i = 0; i < esz; ++i) if (eb[i] != 0) { fuzz_ok = false; fail_why = "13a-edge-zero"; break; }
        std::memset(eb, 0x5Au, hs); // poison up to full reported HeapSize!
        // HEAP_REALLOC_IN_PLACE_ONLY (0x10): shrink must succeed in-place; over-cap grow must return NULL & preserve data!
        if (esz >= 32u) {
          uint32_t ip_fail = g_realloc(0x10u, ep, esz + 65536u);
          if (ip_fail != 0 || eb[0] != 0x5Au || eb[esz - 1] != 0x5Au) { fuzz_ok = false; fail_why = "13a-inplace-fail"; }
          uint32_t ip_ok = g_realloc(0x10u, ep, esz - 8u);
          if (ip_ok != ep || g_size(ep) != esz - 8u) { fuzz_ok = false; fail_why = "13a-inplace-shrink"; }
        }
        g_free(ep);
      }

      uint32_t p1 = fuzz_ok ? g_alloc(0, 28) : 0;
      if (fuzz_ok && (!p1 || g_size(p1) != 28)) { fuzz_ok = false; fail_why = "13a-p1"; }
      uint32_t p2 = fuzz_ok ? g_realloc(0, p1, 8) : 0; // shrinks hdr->size to 8 in-place!
      if (fuzz_ok && (!p2 || g_size(p2) != 8)) { fuzz_ok = false; fail_why = "13a-p2"; }
      if (fuzz_ok) g_free(p2); // returns to TEB32 fast slab head!
      uint32_t p3 = fuzz_ok ? g_alloc(0, 28) : 0; // pops from TEB32 fast slab!
      if (fuzz_ok && (!p3 || g_size(p3) != 28)) { fuzz_ok = false; fail_why = "13a-p3"; }
      if (fuzz_ok) {
        auto* b = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p3));
        for (uint32_t i = 0; i < 28; ++i) b[i] = static_cast<uint8_t>(0xA0u + i);
        // HEAP_REALLOC_IN_PLACE_ONLY within 32B class succeeds; beyond 32B returns NULL without moving/corrupting!
        if (g_realloc(0x10u, p3, 48) != 0) { fuzz_ok = false; fail_why = "13a-slab-inplace-oob"; }
        uint32_t p4 = g_realloc(0x08u /*HEAP_ZERO_MEMORY*/, p3, 48);
        if (!p4 || g_size(p4) != 48) { fuzz_ok = false; fail_why = "13a-p4"; }
        if (fuzz_ok) {
          auto* b4 = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p4));
          for (uint32_t i = 0; i < 28; ++i) {
            if (b4[i] != static_cast<uint8_t>(0xA0u + i)) { fuzz_ok = false; fail_why = "13a-data"; }
          }
          for (uint32_t i = 28; i < 48; ++i) {
            if (b4[i] != 0) { fuzz_ok = false; fail_why = "13a-zero"; }
          }
          // Win32 HeapReAlloc(ptr, 0) must return non-NULL valid allocation with size 0
          uint32_t p5 = g_realloc(0, p4, 0);
          if (!p5 || g_size(p5) != 0) { fuzz_ok = false; fail_why = "13a-p5"; }
          if (p5) g_free(p5);
        }
      }
    }

    // 13b. 2,500-iteration deterministic PRNG fuzz across sizes 0..1024 with byte-for-byte canaries
    if (fuzz_ok) {
      struct LiveSlot { uint32_t ptr = 0; uint32_t sz = 0; uint8_t seed = 0; };
      constexpr size_t kSlots = 96;
      LiveSlot slots[kSlots]{};
      uint32_t rng = 0x13579BDFu;
      auto next_rng = [&]() -> uint32_t {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return rng;
      };
      auto fill_pat = [](uint32_t p, uint32_t sz, uint8_t seed) {
        auto* b = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p));
        for (uint32_t i = 0; i < sz; ++i) b[i] = static_cast<uint8_t>(seed ^ (i * 37u + 13u));
      };
      auto check_pat = [](uint32_t p, uint32_t sz, uint8_t seed) -> bool {
        auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(p));
        for (uint32_t i = 0; i < sz; ++i) {
          if (b[i] != static_cast<uint8_t>(seed ^ (i * 37u + 13u))) return false;
        }
        return true;
      };

      for (uint32_t step = 0; step < 2500 && fuzz_ok; ++step) {
        size_t idx = next_rng() % kSlots;
        auto& sl = slots[idx];
        uint32_t op = next_rng() % 10;
        // Bias toward fast-slab sizes (0..256) plus larger bins (257..1024)
        uint32_t sz = (next_rng() % 4 < 3) ? (next_rng() % 257u) : (257u + (next_rng() % 768u));
        uint32_t flags = (next_rng() & 1u) ? 0x08u : 0u;

        if (!sl.ptr) {
          uint32_t p = g_alloc(flags, sz);
          if (!p || p >= 0x80000000u) { fuzz_ok = false; fail_why = "13b-alloc"; break; }
          if (sz > 0 && g_size(p) < sz) { fuzz_ok = false; fail_why = "13b-alloc-sz"; break; }
          if ((flags & 0x08u) && sz > 0) {
            auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(p));
            for (uint32_t i = 0; i < sz; ++i) if (b[i] != 0) { fuzz_ok = false; fail_why = "13b-alloc-zero"; }
          }
          uint8_t seed = static_cast<uint8_t>(next_rng() & 0xFFu);
          fill_pat(p, sz, seed);
          sl = LiveSlot{p, sz, seed};
        } else if (op < 4) {
          // Verify intact & free
          if (!check_pat(sl.ptr, sl.sz, sl.seed)) { fuzz_ok = false; fail_why = "13b-free-pat"; break; }
          g_free(sl.ptr);
          sl = LiveSlot{};
        } else {
          // Verify intact & realloc (shrink, in-place grow, or cross-class grow!)
          if (!check_pat(sl.ptr, sl.sz, sl.seed)) { fuzz_ok = false; fail_why = "13b-realloc-pre"; break; }
          uint32_t old_sz = sl.sz;
          uint32_t np = g_realloc(flags, sl.ptr, sz);
          if (!np || np >= 0x80000000u) { fuzz_ok = false; fail_why = "13b-realloc-null"; break; }
          uint32_t keep = std::min(old_sz, sz);
          if (!check_pat(np, keep, sl.seed)) { fuzz_ok = false; fail_why = "13b-realloc-data"; break; }
          if ((flags & 0x08u) && sz > old_sz) {
            auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(np));
            for (uint32_t i = old_sz; i < sz; ++i) if (b[i] != 0) { fuzz_ok = false; fail_why = "13b-realloc-zero"; }
          }
          uint8_t new_seed = static_cast<uint8_t>(next_rng() & 0xFFu);
          fill_pat(np, sz, new_seed);
          sl = LiveSlot{np, sz, new_seed};
        }
      }
      for (size_t i = 0; i < kSlots; ++i) {
        if (slots[i].ptr) {
          if (!check_pat(slots[i].ptr, slots[i].sz, slots[i].seed)) { fuzz_ok = false; fail_why = "13b-final-pat"; }
          g_free(slots[i].ptr);
        }
      }
    }

    // 13c. Cross-Thread Producer-Consumer Ring + ABA Race Stress:
    // Producer allocates 4,000 blocks via real guest x86-32 HeapAlloc fast-stub; consumer on a
    // second OS thread with its own TEB32 verifies every canary byte & frees via guest HeapFree!
    if (fuzz_ok) {
      constexpr uint32_t kRingN = 256;
      constexpr uint32_t kTotalItems = 4000;
      struct RingItem { uint32_t ptr; uint32_t sz; uint32_t seq; };
      RingItem ring[kRingN]{};
      std::atomic<uint32_t> head{0}, tail{0};
      std::atomic<bool> consumer_ok{true};

      std::thread consumer([&]() {
        be.init_thread_teb64();
        be.init_thread_teb32();
        for (uint32_t got = 0; got < kTotalItems; ++got) {
          uint32_t t = tail.load(std::memory_order_relaxed);
          while (t == head.load(std::memory_order_acquire)) std::this_thread::yield();
          RingItem it = ring[t & (kRingN - 1)];
          tail.store(t + 1, std::memory_order_release);
          auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(it.ptr));
          uint8_t expect = static_cast<uint8_t>((it.seq * 53u + 7u) & 0xFFu);
          for (uint32_t i = 0; i < it.sz; ++i) {
            if (b[i] != static_cast<uint8_t>(expect ^ i)) {
              consumer_ok.store(false, std::memory_order_relaxed);
              break;
            }
          }
          uint32_t fa[3] = {0x10000u, 0u, it.ptr};
          be.call_guest32(fn_hfree, fa, 3, /*is_cdecl=*/false);
        }
        be.cleanup_thread_teb32();
      });

      for (uint32_t seq = 0; seq < kTotalItems && fuzz_ok; ++seq) {
        uint32_t sz = 8u + ((seq * 29u) % 248u); // hits all 4 fast-slab classes!
        uint32_t p = g_alloc(0, sz);
        if (!p || p >= 0x80000000u) { fuzz_ok = false; fail_why = "13c-prod-alloc"; break; }
        auto* b = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(p));
        uint8_t expect = static_cast<uint8_t>((seq * 53u + 7u) & 0xFFu);
        for (uint32_t i = 0; i < sz; ++i) b[i] = static_cast<uint8_t>(expect ^ i);
        uint32_t h = head.load(std::memory_order_relaxed);
        while (h - tail.load(std::memory_order_acquire) >= kRingN) std::this_thread::yield();
        ring[h & (kRingN - 1)] = RingItem{p, sz, seq};
        head.store(h + 1, std::memory_order_release);
      }
      consumer.join();
      if (fuzz_ok && !consumer_ok.load()) { fuzz_ok = false; fail_why = "13c-consumer-canary"; }
    }

    // 13d. Thread Churn (mleak pattern): 12 short-lived 32-bit threads each alloc 80 slab blocks,
    // free half into TEB32 cache, hand half to global vector, and exit -> verify drain & survival!
    if (fuzz_ok) {
      constexpr int kChurnThreads = 12;
      constexpr int kKeepPerThr = 40;
      struct Kept { uint32_t ptr; uint32_t sz; uint8_t tag; };
      std::vector<Kept> kept(kChurnThreads * kKeepPerThr);
      std::atomic<bool> churn_ok{true};
      for (int t = 0; t < kChurnThreads; ++t) {
        std::thread th([&, t]() {
          be.init_thread_teb64();
          be.init_thread_teb32();
          std::vector<uint32_t> tmp_free;
          tmp_free.reserve(kKeepPerThr);
          for (int i = 0; i < kKeepPerThr; ++i) {
            uint32_t sz = 16u + static_cast<uint32_t>((i * 19) % 240);
            uint32_t aa[3] = {0x10000u, 0u, sz};
            uint32_t p1 = be.call_guest32(fn_halloc, aa, 3, false);
            uint32_t p2 = be.call_guest32(fn_halloc, aa, 3, false);
            if (!p1 || !p2) { churn_ok.store(false); break; }
            uint8_t tag = static_cast<uint8_t>((t * 31 + i) & 0xFF);
            std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(p1)), tag, sz);
            kept[static_cast<size_t>(t * kKeepPerThr + i)] = Kept{p1, sz, tag};
            tmp_free.push_back(p2);
          }
          for (uint32_t fp : tmp_free) {
            uint32_t fa[3] = {0x10000u, 0u, fp};
            be.call_guest32(fn_hfree, fa, 3, false);
          }
          be.cleanup_thread_teb32();
        });
        th.join();
      }
      if (!churn_ok.load()) { fuzz_ok = false; fail_why = "13d-churn-alloc"; }
      for (const auto& k : kept) {
        if (!k.ptr) continue;
        auto* b = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(k.ptr));
        for (uint32_t i = 0; i < k.sz; ++i) {
          if (b[i] != k.tag) { fuzz_ok = false; fail_why = "13d-churn-canary"; break; }
        }
        g_free(k.ptr);
      }
    }

    // 13e. Swiss-Cheese Deallocation + Size-Class Oscillation + 64KB VirtualAlloc/VirtualFree Thrashing:
    if (fuzz_ok) {
      constexpr size_t kSwissN = 8192;
      std::vector<uint32_t> smalls(kSwissN, 0);
      for (size_t i = 0; i < kSwissN; ++i) {
        smalls[i] = g_alloc(0, 32);
        if (!smalls[i]) { fuzz_ok = false; fail_why = "13e-swiss-alloc"; break; }
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(smalls[i])) = static_cast<uint32_t>(0xC0DE0000u ^ i);
      }
      // Free 99% (leaving 1 out of every 100 live!)
      for (size_t i = 0; i < kSwissN && fuzz_ok; ++i) {
        if ((i % 100) != 0) { g_free(smalls[i]); smalls[i] = 0; }
      }
      // Oscillate into 4 KB blocks (2 MB total) and back
      std::vector<uint32_t> bigs(512, 0);
      for (size_t i = 0; i < bigs.size() && fuzz_ok; ++i) {
        bigs[i] = g_alloc(0x08u, 4096);
        if (!bigs[i]) { fuzz_ok = false; fail_why = "13e-osc-4k"; break; }
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(bigs[i])) = static_cast<uint32_t>(i);
      }
      for (uint32_t bp : bigs) if (bp) g_free(bp);
      for (size_t i = 0; i < kSwissN && fuzz_ok; ++i) {
        if (smalls[i]) {
          if (*reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(smalls[i])) != static_cast<uint32_t>(0xC0DE0000u ^ i)) {
            fuzz_ok = false; fail_why = "13e-swiss-canary";
          }
          g_free(smalls[i]);
        }
      }
      // 64 KB Reserve/Commit/Decommit(0)/Release boundary thrash via guest VirtualAlloc/VirtualFree
      uint32_t fn_va = res32("VirtualAlloc");
      uint32_t fn_vf = res32("VirtualFree");
      for (int iter = 0; iter < 16 && fuzz_ok; ++iter) {
        uint32_t va_res[4] = {0u, 0x20000u, 0x2000u /*MEM_RESERVE*/, 0x04u};
        uint32_t base_v = be.call_guest32(fn_va, va_res, 4, false);
        if (!base_v || (base_v & 0xFFFFu) != 0 || base_v >= 0x80000000u) { fuzz_ok = false; fail_why = "13e-va-reserve"; break; }
        uint32_t va_com[4] = {base_v + 0x1000u, 0x3000u, 0x1000u /*MEM_COMMIT*/, 0x04u};
        uint32_t c_v = be.call_guest32(fn_va, va_com, 4, false);
        if (c_v != base_v + 0x1000u) { fuzz_ok = false; fail_why = "13e-va-commit"; }
        if (fuzz_ok) std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(c_v)), 0x77, 0x3000u);
        uint32_t vf_dec[3] = {c_v, 0x3000u, 0x4000u /*MEM_DECOMMIT*/};
        be.call_guest32(fn_vf, vf_dec, 3, false);
        uint32_t vf_rel[3] = {base_v, 0u, 0x8000u /*MEM_RELEASE*/};
        be.call_guest32(fn_vf, vf_rel, 3, false);
      }
    }

    if (!fuzz_ok) {
      std::string msg = std::string("[FAIL] PE32 [13] Fast-Slab HeapAlloc/HeapReAlloc/HeapFree/HeapSize Fuzz (") + fail_why + ")\n";
      report(msg.c_str());
      return false;
    }
    report("[PASS] PE32 [13] Heap/VM Torture (Flags + 2500x Fuzz + Cross-Thread Ring + Churn + Swiss-Cheese)\n");
  }

  if (!run_pe32_mem_torture(report_fd)) {
    munmap(page, 65536);
    std::filesystem::remove_all(tmp_dir, ec);
    return false;
  }

  // [15] PE32 Regressions: kernel32 export arena non-overlap, 1500x mmioOpenW(adwInfo[0])/mmioClose FD-leak torture,
  //      WriteConsoleW disk rejection & PulseEvent
  {
    auto count_open_fds = []() -> size_t {
      std::error_code fec;
      size_t n = 0;
      for (auto it = std::filesystem::directory_iterator("/proc/self/fd", fec);
           !fec && it != std::filesystem::directory_iterator(); ++it) {
        ++n;
      }
      return n;
    };
    auto res32_dll = [](const char* dll, const char* fn) -> uint32_t {
      return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
          win32::resolve_wow32_import(dll, fn, 0, false, true)));
    };

    // 15a. kernel32.dll PE32 export table integrity: AreFileApisANSI, HeapAlloc, PulseEvent must be distinct & uncorrupted!
    uint32_t fn_afa   = res32_dll("kernel32.dll", "AreFileApisANSI");
    uint32_t fn_ha    = res32_dll("kernel32.dll", "HeapAlloc");
    uint32_t fn_pulse = res32_dll("kernel32.dll", "PulseEvent");
    uint32_t fn_wcw   = res32_dll("kernel32.dll", "WriteConsoleW");
    uint32_t fn_cfw   = res32_dll("kernel32.dll", "CreateFileW");
    uint32_t fn_wf    = res32_dll("kernel32.dll", "WriteFile");
    uint32_t fn_cls   = res32_dll("kernel32.dll", "CloseHandle");
    uint32_t fn_mmop  = res32_dll("winmm.dll",    "mmioOpenW");
    uint32_t fn_mmrd  = res32_dll("winmm.dll",    "mmioRead");
    uint32_t fn_mmcl  = res32_dll("winmm.dll",    "mmioClose");

    if (!fn_afa || !fn_ha || !fn_pulse || fn_afa == fn_ha || fn_afa == fn_pulse ||
        be.call_guest32(fn_afa, nullptr, 0, false) != 1u) {
      report("[FAIL] PE32 [15a] kernel32 export arena / AreFileApisANSI / PulseEvent integrity check failed\n");
      munmap(page, 65536);
      std::filesystem::remove_all(tmp_dir, ec);
      return false;
    }

    // 15b. WriteConsoleW must reject 32-bit disk file handle, then seed a 16-byte probe file for mmioOpenW torture
    auto* scratch32 = static_cast<uint8_t*>(win32::low32_calloc(1, 512));
    uint32_t sc_va = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(scratch32));
    const char16_t probe_w[] = u"C:\\Game\\mmio_fd_torture.bin";
    std::memcpy(scratch32, probe_w, sizeof(probe_w));
    uint32_t cf_args[7] = {sc_va, 0xC0000000u, 3u, 0u, 2u /*CREATE_ALWAYS*/, 0x80u, 0u};
    uint32_t hfile = be.call_guest32(fn_cfw, cf_args, 7, false);
    if (!hfile || hfile == 0xFFFFFFFFu) {
      report("[FAIL] PE32 [15b] CreateFileW failed\n");
      win32::low32_free(scratch32);
      munmap(page, 65536);
      std::filesystem::remove_all(tmp_dir, ec);
      return false;
    }
    uint32_t wc_args[5] = {hfile, sc_va, 0u, sc_va + 256u, 0u};
    if (be.call_guest32(fn_wcw, wc_args, 5, false) != 0u) {
      report("[FAIL] PE32 [15b] WriteConsoleW accepted disk file handle\n");
      win32::low32_free(scratch32);
      munmap(page, 65536);
      std::filesystem::remove_all(tmp_dir, ec);
      return false;
    }
    std::memcpy(scratch32 + 128, "URN_MMIO_FD_TEST", 16);
    uint32_t wf_args[5] = {hfile, sc_va + 128u, 16u, sc_va + 256u, 0u};
    be.call_guest32(fn_wf, wf_args, 5, false);
    uint32_t cl_args[1] = {hfile};
    be.call_guest32(fn_cls, cl_args, 1, false);

    // 15c. 1,500x CreateFileW -> mmioOpenW(adwInfo[0]=hFile) -> mmioRead -> mmioClose(0) FD-leak torture
    size_t fds_before = count_open_fds();
    bool mmio_ok = true;
    for (int i = 0; i < 1500; ++i) {
      uint32_t cf_r[7] = {sc_va, 0x80000000u, 3u, 0u, 3u /*OPEN_EXISTING*/, 0x80u, 0u};
      uint32_t hf = be.call_guest32(fn_cfw, cf_r, 7, false);
      if (!hf || hf == 0xFFFFFFFFu) { mmio_ok = false; break; }
      std::memset(scratch32 + 256, 0, 72);
      std::memcpy(scratch32 + 256 + 48, &hf, 4); // MMIOINFO.adwInfo[0] = hFile
      uint32_t mo_args[3] = {0u, sc_va + 256u, 0u};
      uint32_t hmmio = be.call_guest32(fn_mmop, mo_args, 3, false);
      if (!hmmio) { mmio_ok = false; break; }
      if (i == 0) {
        std::memset(scratch32 + 384, 0, 16);
        uint32_t mr_args[3] = {hmmio, sc_va + 384u, 16u};
        uint32_t nr = be.call_guest32(fn_mmrd, mr_args, 3, false);
        if (nr != 16u || std::memcmp(scratch32 + 384, "URN_MMIO_FD_TEST", 16) != 0) { mmio_ok = false; }
      }
      uint32_t mc_args[2] = {hmmio, 0u}; // no MMIO_FHOPEN -> MUST close hf!
      be.call_guest32(fn_mmcl, mc_args, 2, false);
      if (!mmio_ok) break;
    }
    size_t fds_after = count_open_fds();
    win32::low32_free(scratch32);
    if (!mmio_ok || fds_after > fds_before + 70) {
      report("[FAIL] PE32 [15c] 1500x mmioOpenW(adwInfo[0])/mmioClose leaked FDs or failed read\n");
      munmap(page, 65536);
      std::filesystem::remove_all(tmp_dir, ec);
      return false;
    }
    report("[PASS] PE32 [15] Regressions (kernel32 Export Arena + WriteConsoleW + 1500x mmioClose FD-Leak Torture)\n");
  }

  munmap(page, 65536);
  std::filesystem::remove_all(tmp_dir, ec);
  return true;
}

} // namespace urn::tools
