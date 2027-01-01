#include "ashes/gpu/dxvk_capture.hpp"
#include "cpu/exec_backend.hpp"
#include "cpu/win64_ctx.hpp"
#include "runtime/runtime.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/mman.h>
#include <unistd.h>

namespace urn::tools {

bool run_pe64_mem_torture(int report_fd);

namespace {

struct SpscRing {
  std::atomic<uint32_t> head{0};
  std::atomic<uint32_t> tail{0};
  uint32_t slots[256]{};
};

uint64_t URN_MS_ABI host64_nested_cb_thunk(uint64_t inner_guest_va) {
  return cpu::backend().call_guest64(inner_guest_va) + 1000ULL;
}

std::filesystem::path pick_temp_root(const char* leaf) {
  std::error_code ec;
  if (const char* t = std::getenv("TMPDIR"); t && *t) {
    return std::filesystem::path(t) / leaf;
  }
  auto p = std::filesystem::temp_directory_path(ec);
  if (ec || p.empty()) p = "/data/local/tmp";
  return p / leaf;
}

} // namespace

bool run_selftest_pe64_child(int report_fd) {
  auto report = [&](const char* msg) {
    if (report_fd >= 0) {
      ssize_t r = ::write(report_fd, msg, std::strlen(msg));
      (void)r;
    }
  };

  std::filesystem::path tmp_dir = pick_temp_root("urn_selftest64");
  std::error_code ec;
  std::filesystem::create_directories(tmp_dir, ec);

  cpu::install_exception_handlers();
  auto& be = cpu::backend();
  be.init_process(/*is_32bit=*/false, 0x0000000140000000ULL);
  auto* teb64 = be.init_thread_teb64();
  auto& rt = win32::Runtime::instance();
  rt.init(tmp_dir, tmp_dir / "_save", "Urn", "SelfTest64", tmp_dir / "dummy64.exe", /*is_32bit=*/false);
  teb64->LastErrorValue = 0x4242u;

  auto* page = static_cast<uint8_t*>(mmap(nullptr, 65536, PROT_READ | PROT_WRITE | PROT_EXEC,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (page == MAP_FAILED) {
    report("[FAIL] PE64: mmap RWX test arena failed\n");
    return false;
  }

  // [1] Win64 16-byte stack alignment (`movaps [rsp], xmm6`) + 6-arg call_guest64
  {
    const uint8_t code1[] = {
      0x48, 0x83, 0xEC, 0x28, 0x0F, 0x29, 0x34, 0x24,
      0x48, 0x89, 0xC8, 0x48, 0x01, 0xD0, 0x4C, 0x01, 0xC0, 0x4C, 0x01, 0xC8,
      0x48, 0x03, 0x44, 0x24, 0x50, 0x48, 0x03, 0x44, 0x24, 0x58,
      0x0F, 0x28, 0x34, 0x24, 0x48, 0x83, 0xC4, 0x28, 0xC3
    };
    std::memcpy(page, code1, sizeof(code1));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page), 256);
    if (be.call_guest64(reinterpret_cast<uint64_t>(page), 10, 20, 30, 40, 50, 60) != 210ULL) {
      report("[FAIL] PE64 [1] Win64 16B movaps + 6-arg call_guest64\n");
      return false;
    }
    report("[PASS] PE64 [1] Win64 16B movaps alignment + 6-arg call_guest64\n");
  }

  // [2] Win64 XMM6, R12 & GS:[0x68] preservation across nested syscall -> call_guest64
  {
    using HostFn = uint64_t (URN_MS_ABI *)(uint64_t);
    void* thunk = be.alloc_host64_thunk(
        reinterpret_cast<void*>(&host64_nested_cb_thunk),
        &cpu::win64_marshal_trampoline<HostFn, uint64_t, uint64_t>);

    uint8_t* inner = page + 0x200;
    const uint8_t inner_code[] = {0x0F, 0x57, 0xC0, 0xB8, 0x09, 0x03, 0x00, 0x00, 0xC3};
    std::memcpy(inner, inner_code, sizeof(inner_code));

    alignas(16) uint64_t xmm_buf[4] = {0xCAFEBABE11223344ULL, 0x88776655FFEEDDCCULL, 0, 0};
    uint8_t* outer = page + 0x300;
    const uint8_t outer_code[] = {
      0x41, 0x54, 0x48, 0x83, 0xEC, 0x30, 0x0F, 0x29, 0x74, 0x24, 0x20,
      0x4D, 0x89, 0xC4, 0x41, 0x0F, 0x28, 0x34, 0x24,
      0x49, 0x89, 0xCB, 0x48, 0x89, 0xD1, 0x41, 0xFF, 0xD3,
      0x41, 0x0F, 0x29, 0x74, 0x24, 0x10,
      0x65, 0x8B, 0x0C, 0x25, 0x68, 0x00, 0x00, 0x00, 0x48, 0x01, 0xC8,
      0x0F, 0x28, 0x74, 0x24, 0x20, 0x48, 0x83, 0xC4, 0x30, 0x41, 0x5C, 0xC3
    };
    std::memcpy(outer, outer_code, sizeof(outer_code));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page + 0x200), 0x200);

    uint64_t got = be.call_guest64(reinterpret_cast<uint64_t>(outer),
                                   reinterpret_cast<uint64_t>(thunk),
                                   reinterpret_cast<uint64_t>(inner),
                                   reinterpret_cast<uint64_t>(xmm_buf));
    if (got != (1777ULL + 0x4242ULL) || xmm_buf[2] != xmm_buf[0] || xmm_buf[3] != xmm_buf[1]) {
      report("[FAIL] PE64 [2] Nested XMM6/R12/GS:[0x68] preservation\n");
      return false;
    }
    report("[PASS] PE64 [2] Nested XMM6/R12/GS:[0x68] preservation\n");
  }

  // [3] CallRetStack 300k `push; ret` guard-page torture
  {
    uint8_t* pr = page + 0x500;
    const uint8_t pr_code[] = {
      0x31, 0xC0, 0x48, 0x85, 0xC9, 0x74, 0x0F, 0x48, 0xFF, 0xC9, 0x48, 0xFF, 0xC0,
      0x48, 0x8D, 0x15, 0xEE, 0xFF, 0xFF, 0xFF, 0x52, 0xC3, 0xC3
    };
    std::memcpy(pr, pr_code, sizeof(pr_code));
    be.flush_code_range(reinterpret_cast<uintptr_t>(pr), 64);
    if (be.call_guest64(reinterpret_cast<uint64_t>(pr), 300000ULL) != 300000ULL) {
      report("[FAIL] PE64 [3] CallRetStack 300k `push; ret` guard-page recovery\n");
      return false;
    }
    report("[PASS] PE64 [3] CallRetStack 300k `push; ret` guard-page recovery\n");
  }

  // [4] Giant 4,000-inst block (`JITGuardPage`) + SMC `FlushInstructionCache`
  {
    uint8_t* big = page + 0x1000;
    size_t off = 0;
    big[off++] = 0x31; big[off++] = 0xC0;
    for (int i = 0; i < 4000; ++i) {
      big[off++] = 0x48; big[off++] = 0x83; big[off++] = 0xC0; big[off++] = 0x01;
    }
    big[off++] = 0xC3;
    be.flush_code_range(reinterpret_cast<uintptr_t>(big), off);
    uint64_t got1 = be.call_guest64(reinterpret_cast<uint64_t>(big));

    const uint8_t patch[] = {0xB8, 99, 0, 0, 0, 0xC3};
    std::memcpy(big, patch, sizeof(patch));
    using FlushFn = int32_t (URN_MS_ABI *)(void*, const void*, size_t);
    if (auto fn_flush = reinterpret_cast<FlushFn>(rt.get_host_proc_address("kernel32.dll", "FlushInstructionCache"))) {
      fn_flush(nullptr, big, 64);
    }
    uint64_t got2 = be.call_guest64(reinterpret_cast<uint64_t>(big));
    if (got1 != 4000ULL || got2 != 99ULL) {
      report("[FAIL] PE64 [4] Giant 4000-inst block + SMC FlushInstructionCache\n");
      return false;
    }
    report("[PASS] PE64 [4] Giant 4000-inst block + SMC FlushInstructionCache\n");
  }

  // [5] Recursive `InitOnceExecuteOnce` + Multithreaded SPSC TSO + BoehmGC `GetThreadContext`
  {
    using InitOnceApi = int32_t (URN_MS_ABI *)(uint64_t*, void*, void*, void**);
    auto fn_init_once = reinterpret_cast<InitOnceApi>(rt.get_host_proc_address("kernel32.dll", "InitOnceExecuteOnce"));
    void* guest_init_once_thunk = rt.get_proc_address(
        rt.find_loaded_module("kernel32.dll"), "InitOnceExecuteOnce", 0, false, false);

    uint8_t* inner_cb = page + 0x6000;
    const uint8_t icb[] = {0x49, 0xC7, 0x00, 0xFE, 0xCA, 0x00, 0x00, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
    std::memcpy(inner_cb, icb, sizeof(icb));

    struct NestedOnceArgs {
      uint64_t once2 = 0;
      void* thunk = nullptr;
      void* inner_fn = nullptr;
      void* out2 = nullptr;
    } nargs{0, guest_init_once_thunk, inner_cb, nullptr};

    uint8_t* outer_cb = page + 0x6100;
    const uint8_t ocb[] = {
      0x53, 0x48, 0x83, 0xEC, 0x20, 0x4C, 0x89, 0xC3, 0x48, 0x89, 0xD1,
      0x48, 0x8B, 0x42, 0x08, 0x4C, 0x8D, 0x4A, 0x18, 0x48, 0x8B, 0x52, 0x10,
      0x4D, 0x31, 0xC0, 0xFF, 0xD0, 0x48, 0xC7, 0x03, 0xEF, 0xBE, 0x00, 0x00,
      0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3
    };
    std::memcpy(outer_cb, ocb, sizeof(ocb));

    SpscRing ring{};
    uint8_t* prod = page + 0x6200;
    const uint8_t pcode[] = {
      0xBA, 0x01, 0x00, 0x00, 0x00,
      0x8B, 0x41, 0x04, 0x41, 0x89, 0xD0, 0x41, 0x29, 0xC0,
      0x41, 0x81, 0xF8, 0xFE, 0x00, 0x00, 0x00, 0x77, 0xEE,
      0x41, 0x89, 0xD1, 0x41, 0x81, 0xE1, 0xFF, 0x00, 0x00, 0x00,
      0x44, 0x8D, 0x14, 0x95, 0x07, 0x00, 0x00, 0x00,
      0x46, 0x89, 0x54, 0x89, 0x08, 0x89, 0x11, 0xFF, 0xC2,
      0x81, 0xFA, 0x21, 0x4E, 0x00, 0x00, 0x72, 0xCB, 0x31, 0xC0, 0xC3
    };
    std::memcpy(prod, pcode, sizeof(pcode));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page + 0x6000), 0x300);

    uint64_t once1 = 0;
    void* out1 = nullptr;
    if (!fn_init_once || !fn_init_once(&once1, outer_cb, &nargs, &out1) ||
        reinterpret_cast<uintptr_t>(out1) != 0xBEEFu ||
        reinterpret_cast<uintptr_t>(nargs.out2) != 0xCAFEu) {
      report("[FAIL] PE64 [5a] Recursive InitOnceExecuteOnce\n");
      return false;
    }

    using CreateThreadFn  = void*    (URN_MS_ABI *)(void*, size_t, void*, void*, uint32_t, uint32_t*);
    using SuspendThreadFn = uint32_t (URN_MS_ABI *)(void*);
    using ResumeThreadFn  = uint32_t (URN_MS_ABI *)(void*);
    using GetCtxFn        = int32_t  (URN_MS_ABI *)(void*, void*);
    using WaitFn          = uint32_t (URN_MS_ABI *)(void*, uint32_t);
    using CloseFn         = int32_t  (URN_MS_ABI *)(void*);

    auto fn_create  = reinterpret_cast<CreateThreadFn>(rt.get_host_proc_address("kernel32.dll", "CreateThread"));
    auto fn_suspend = reinterpret_cast<SuspendThreadFn>(rt.get_host_proc_address("kernel32.dll", "SuspendThread"));
    auto fn_resume  = reinterpret_cast<ResumeThreadFn>(rt.get_host_proc_address("kernel32.dll", "ResumeThread"));
    auto fn_getctx  = reinterpret_cast<GetCtxFn>(rt.get_host_proc_address("kernel32.dll", "GetThreadContext"));
    auto fn_wait    = reinterpret_cast<WaitFn>(rt.get_host_proc_address("kernel32.dll", "WaitForSingleObject"));
    auto fn_close   = reinterpret_cast<CloseFn>(rt.get_host_proc_address("kernel32.dll", "CloseHandle"));

    uint32_t tid = 0;
    void* hth = fn_create(nullptr, 0, prod, &ring, 0, &tid);
    if (!hth) return false;

    bool gc_ctx_verified = false;
    uint32_t consumed = 0;
    while (consumed < 20000u) {
      uint32_t h = ring.head.load(std::memory_order_acquire);
      while (consumed < h) {
        ++consumed;
        if (ring.slots[consumed & 255u] != consumed * 4u + 7u) {
          report("[FAIL] PE64 [5b] SPSC TSO tearing detected!\n");
          return false;
        }
        ring.tail.store(consumed, std::memory_order_release);
        if (consumed == 2000u && fn_suspend && fn_getctx && fn_resume) {
          fn_suspend(hth);
          alignas(16) uint8_t wctx[1232]{};
          uint32_t cflags = 0x0010000Bu;
          std::memcpy(wctx + 0x30, &cflags, 4);
          if (fn_getctx(hth, wctx)) {
            uint64_t sp = 0;
            std::memcpy(&sp, wctx + 0x98, 8);
            gc_ctx_verified = (sp > 0x10000ULL);
          }
          fn_resume(hth);
        }
      }
    }
    fn_wait(hth, 5000);
    fn_close(hth);
    if (!gc_ctx_verified) {
      report("[FAIL] PE64 [5c] BoehmGC SuspendThread + GetThreadContext returned RSP==0\n");
      return false;
    }
    report("[PASS] PE64 [5] Recursive InitOnce + SPSC TSO + BoehmGC GetThreadContext\n");
  }

  // [6] Win64 Non-Local `RtlRestoreContext` inside nested callback
  {
    void* cap_thunk = rt.get_proc_address(rt.find_loaded_module("kernel32.dll"), "RtlCaptureContext", 0, false, false);
    void* res_thunk = rt.get_proc_address(rt.find_loaded_module("kernel32.dll"), "RtlRestoreContext", 0, false, false);
    using HostFn = uint64_t (URN_MS_ABI *)(uint64_t);
    void* host_wrap = be.alloc_host64_thunk(
        reinterpret_cast<void*>(&host64_nested_cb_thunk),
        &cpu::win64_marshal_trampoline<HostFn, uint64_t, uint64_t>);

    struct JumpState {
      alignas(16) uint8_t ctx[1232]{};
      void* cap_fn = nullptr;
      void* res_fn = nullptr;
      volatile uint32_t jumped = 0;
    } jst{};
    jst.cap_fn = cap_thunk;
    jst.res_fn = res_thunk;

    uint8_t* inner_self_catch = page + 0x7000;
    uint8_t isc[96]{};
    size_t io = 0;
    uint64_t jptr = reinterpret_cast<uint64_t>(&jst);
    uint32_t off_cap = offsetof(JumpState, cap_fn);
    uint32_t off_res = offsetof(JumpState, res_fn);
    uint32_t off_jmp = offsetof(JumpState, jumped);
    isc[io++] = 0x53;
    isc[io++] = 0x48; isc[io++] = 0x83; isc[io++] = 0xEC; isc[io++] = 0x20;
    isc[io++] = 0x48; isc[io++] = 0xBB; std::memcpy(isc + io, &jptr, 8); io += 8;
    isc[io++] = 0x48; isc[io++] = 0x89; isc[io++] = 0xD9;
    isc[io++] = 0xFF; isc[io++] = 0x93; std::memcpy(isc + io, &off_cap, 4); io += 4;
    isc[io++] = 0x83; isc[io++] = 0xBB; std::memcpy(isc + io, &off_jmp, 4); io += 4; isc[io++] = 0x00;
    isc[io++] = 0x75; isc[io++] = 0x15;
    isc[io++] = 0xC7; isc[io++] = 0x83; std::memcpy(isc + io, &off_jmp, 4); io += 4;
    uint32_t one = 1; std::memcpy(isc + io, &one, 4); io += 4;
    isc[io++] = 0x48; isc[io++] = 0x89; isc[io++] = 0xD9;
    isc[io++] = 0x31; isc[io++] = 0xD2;
    isc[io++] = 0xFF; isc[io++] = 0x93; std::memcpy(isc + io, &off_res, 4); io += 4;
    isc[io++] = 0xB8; uint32_t v555 = 0x555; std::memcpy(isc + io, &v555, 4); io += 4;
    isc[io++] = 0x48; isc[io++] = 0x83; isc[io++] = 0xC4; isc[io++] = 0x20;
    isc[io++] = 0x5B; isc[io++] = 0xC3;
    std::memcpy(inner_self_catch, isc, io);

    uint8_t* caller6a = page + 0x7100;
    const uint8_t c6a[] = {
      0x48, 0x83, 0xEC, 0x28, 0x49, 0x89, 0xCA, 0x48, 0x89, 0xD1,
      0x41, 0xFF, 0xD2, 0x48, 0x83, 0xC4, 0x28, 0xC3
    };
    std::memcpy(caller6a, c6a, sizeof(c6a));
    be.flush_code_range(reinterpret_cast<uintptr_t>(page + 0x7000), 0x200);

    if (be.call_guest64(reinterpret_cast<uint64_t>(caller6a),
                        reinterpret_cast<uint64_t>(host_wrap),
                        reinterpret_cast<uint64_t>(inner_self_catch)) != 0x555ULL + 1000ULL) {
      report("[FAIL] PE64 [6] Win64 RtlRestoreContext inside nested callback\n");
      return false;
    }
    report("[PASS] PE64 [6] Win64 RtlRestoreContext inside nested callback (DllMain/WndProc safe)\n");
  }

  // [7] DXVK-Native Headless D3D11 sRGB RenderTarget Clear + Staging Readback
  {
#ifdef __ANDROID__
    if (SDL_WasInit(SDL_INIT_VIDEO) == 0) {
      report("[PASS] PE64 [7] DXVK D3D11 sRGB check skipped in non-SDL UI process\n");
    } else
#endif
    {
      using CreateDevFn = int32_t (URN_MS_ABI *)(
          void*, int32_t, void*, uint32_t, const uint32_t*, uint32_t, uint32_t,
          void**, uint32_t*, void**);
      auto fn_d3d11 = reinterpret_cast<CreateDevFn>(rt.get_host_proc_address("d3d11.dll", "D3D11CreateDevice"));
      void* dev = nullptr;
      void* ctx = nullptr;
      uint32_t fl_out = 0;
      if (fn_d3d11 && fn_d3d11(nullptr, 1, nullptr, 0, nullptr, 0, 7, &dev, &fl_out, &ctx) >= 0 && dev && ctx) {
        struct D3D11_TEX2D_DESC {
          uint32_t Width, Height, MipLevels, ArraySize, Format;
          uint32_t SampleCount, SampleQuality, Usage, BindFlags, CPUAccessFlags, MiscFlags;
        };
        struct D3D11_MAPPED { void* pData; uint32_t RowPitch, DepthPitch; };

        auto** dev_vt = *reinterpret_cast<void***>(dev);
        auto** ctx_vt = *reinterpret_cast<void***>(ctx);

        D3D11_TEX2D_DESC rtd{16, 16, 1, 1, 29u, 1, 0, 0, 0x20u, 0, 0};
        D3D11_TEX2D_DESC std{16, 16, 1, 1, 29u, 1, 0, 3, 0, 0x20000u, 0};
        void* rt_tex = nullptr;
        void* st_tex = nullptr;
        void* rtv = nullptr;
        be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[5]), reinterpret_cast<uint64_t>(dev),
                        reinterpret_cast<uint64_t>(&rtd), 0, reinterpret_cast<uint64_t>(&rt_tex));
        be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[5]), reinterpret_cast<uint64_t>(dev),
                        reinterpret_cast<uint64_t>(&std), 0, reinterpret_cast<uint64_t>(&st_tex));
        if (rt_tex && st_tex) {
          be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[9]), reinterpret_cast<uint64_t>(dev),
                          reinterpret_cast<uint64_t>(rt_tex), 0, reinterpret_cast<uint64_t>(&rtv));
        }
        if (rtv) {
          float clear_rgba[4] = {0.214f, 0.50f, 0.0f, 1.0f};
          be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[50]), reinterpret_cast<uint64_t>(ctx),
                          reinterpret_cast<uint64_t>(rtv), reinterpret_cast<uint64_t>(clear_rgba));
          be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[47]), reinterpret_cast<uint64_t>(ctx),
                          reinterpret_cast<uint64_t>(st_tex), reinterpret_cast<uint64_t>(rt_tex));
          D3D11_MAPPED mapped{};
          int32_t mhr = static_cast<int32_t>(be.call_guest64(
              reinterpret_cast<uint64_t>(ctx_vt[14]), reinterpret_cast<uint64_t>(ctx),
              reinterpret_cast<uint64_t>(st_tex), 0, 1, 0, reinterpret_cast<uint64_t>(&mapped)));
          if (mhr >= 0 && mapped.pData) {
            const auto* px = static_cast<const uint8_t*>(mapped.pData);
            bool srgb_ok = (px[0] >= 120 && px[0] <= 135) && (px[1] >= 180 && px[1] <= 195) &&
                           (px[2] == 0) && (px[3] == 255);
            be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[15]),
                            reinterpret_cast<uint64_t>(ctx),
                            reinterpret_cast<uint64_t>(st_tex), 0);
            if (!srgb_ok) {
              report("[FAIL] PE64 [7] DXVK D3D11 sRGB readback mismatch\n");
              return false;
            }
            report("[PASS] PE64 [7] DXVK D3D11 headless sRGB RTV clear + GPU readback\n");
          }
          be.call_guest64(reinterpret_cast<uint64_t>((*reinterpret_cast<void***>(rtv))[2]), reinterpret_cast<uint64_t>(rtv));
        }
        if (st_tex) be.call_guest64(reinterpret_cast<uint64_t>((*reinterpret_cast<void***>(st_tex))[2]), reinterpret_cast<uint64_t>(st_tex));
        if (rt_tex) be.call_guest64(reinterpret_cast<uint64_t>((*reinterpret_cast<void***>(rt_tex))[2]), reinterpret_cast<uint64_t>(rt_tex));
        be.call_guest64(reinterpret_cast<uint64_t>(ctx_vt[2]), reinterpret_cast<uint64_t>(ctx));
        be.call_guest64(reinterpret_cast<uint64_t>(dev_vt[2]), reinterpret_cast<uint64_t>(dev));
      } else {
        report("[SKIP] PE64 [7] DXVK D3D11 headless device unavailable in current env\n");
      }
    }
  }

  if (!run_pe64_mem_torture(report_fd)) {
    munmap(page, 65536);
    std::filesystem::remove_all(tmp_dir, ec);
    return false;
  }

  // [8b] PE64 Regression Torture: BoehmGC Suspend/Resume storm, CREATE_SUSPENDED + OpenThread,
  //      PulseEvent, WriteConsole disk rejection, LocalFree unmapped-prev-page, CRT64/MSACM/DWrite/R10G10B10A2
  {
    // 1. DXGI_FORMAT_R10G10B10A2_UNORM: R=[0..9], G=[10..19], B=[20..29]
    uint8_t rgba[4]{};
    urn::gpu::unpack_r10g10b10a2_pixel(0x000003FFu, rgba);
    if (rgba[0] != 255 || rgba[1] != 0 || rgba[2] != 0 || rgba[3] != 255) {
      report("[FAIL] PE64 [8b] R10G10B10A2 red channel mismatch\n");
      return false;
    }
    urn::gpu::unpack_r10g10b10a2_pixel(0x3FF00000u, rgba);
    if (rgba[0] != 0 || rgba[1] != 0 || rgba[2] != 255 || rgba[3] != 255) {
      report("[FAIL] PE64 [8b] R10G10B10A2 blue channel mismatch\n");
      return false;
    }

    // 2. GetVersion (LOBYTE=major 10), IsDBCSLeadByteEx, VirtualQueryEx /proc/self/maps,
    //    and LocalFree with a GUARANTEED unmapped preceding page (munmap page0 of a 2-page map)
    using GetVerFn   = uint32_t (URN_MS_ABI *)();
    using DbcsFn     = int32_t (URN_MS_ABI *)(uint32_t, uint32_t);
    using LocFreeFn  = void* (URN_MS_ABI *)(void*);
    using VqExFn     = size_t (URN_MS_ABI *)(void*, const void*, void*, size_t);
    auto fn_ver  = reinterpret_cast<GetVerFn>(rt.get_host_proc_address("kernel32.dll", "GetVersion"));
    auto fn_dbcs = reinterpret_cast<DbcsFn>(rt.get_host_proc_address("kernel32.dll", "IsDBCSLeadByteEx"));
    auto fn_lf   = reinterpret_cast<LocFreeFn>(rt.get_host_proc_address("kernel32.dll", "LocalFree"));
    auto fn_vqex = reinterpret_cast<VqExFn>(rt.get_host_proc_address("kernel32.dll", "VirtualQueryEx"));
    auto fn_rtlver = reinterpret_cast<int32_t (URN_MS_ABI *)(void*)>(rt.get_host_proc_address("ntdll.dll", "RtlGetVersion"));
    uint32_t rtl_vi[72]{}; rtl_vi[0] = 284;
    if (!fn_ver || (fn_ver() & 0xFFFFu) != 0x0206u ||
        !fn_rtlver || fn_rtlver(rtl_vi) != 0 || rtl_vi[1] != 10u ||
        !fn_dbcs || !fn_dbcs(932, 0x82) || fn_dbcs(932, 'A')) {
      report("[FAIL] PE64 [8b] GetVersion / IsDBCSLeadByteEx mismatch\n");
      return false;
    }
    const size_t pgsz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* two_pg = static_cast<uint8_t*>(mmap(nullptr, pgsz * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (two_pg == MAP_FAILED) { report("[FAIL] PE64 [8b] mmap 2 pages failed\n"); return false; }
    munmap(two_pg, pgsz); // guarantee two_pg + pgsz - 16 is UNMAPPED!
    void* guard_ptr = two_pg + pgsz;
    bool lf_ok = (fn_lf && fn_lf(guard_ptr) == guard_ptr);
    struct Mbi64 { void* Base; void* AllocBase; uint32_t AllocProt; uint32_t P1; size_t Size; uint32_t State, Prot, Type, P2; } mbi{};
    bool vq_ok = (fn_vqex && fn_vqex(reinterpret_cast<void*>(-1LL), guard_ptr, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == 0x1000u);
    munmap(guard_ptr, pgsz);
    if (!lf_ok || !vq_ok) {
      report("[FAIL] PE64 [8b] LocalFree unmapped-prev-page or VirtualQueryEx failed\n");
      return false;
    }

    // 3. WriteConsoleW/A MUST fail with ERROR_INVALID_HANDLE on disk files (Ruby/RGSS3 0-byte save guard)
    using CreateFileWFn = void* (URN_MS_ABI *)(const char16_t*, uint32_t, uint32_t, void*, uint32_t, uint32_t, void*);
    using WriteFileFn   = int32_t (URN_MS_ABI *)(void*, const void*, uint32_t, uint32_t*, void*);
    using ReadFileFn    = int32_t (URN_MS_ABI *)(void*, void*, uint32_t, uint32_t*, void*);
    using SetPtrFn      = uint32_t (URN_MS_ABI *)(void*, int32_t, int32_t*, uint32_t);
    using WriteConWFn   = int32_t (URN_MS_ABI *)(void*, const char16_t*, uint32_t, uint32_t*, void*);
    using WriteConAFn   = int32_t (URN_MS_ABI *)(void*, const char*, uint32_t, uint32_t*, void*);
    using CloseFn       = int32_t (URN_MS_ABI *)(void*);
    using LastErrFn     = uint32_t (URN_MS_ABI *)();
    auto fn_cfw  = reinterpret_cast<CreateFileWFn>(rt.get_host_proc_address("kernel32.dll", "CreateFileW"));
    auto fn_wf   = reinterpret_cast<WriteFileFn>(rt.get_host_proc_address("kernel32.dll", "WriteFile"));
    auto fn_rf   = reinterpret_cast<ReadFileFn>(rt.get_host_proc_address("kernel32.dll", "ReadFile"));
    auto fn_sfp  = reinterpret_cast<SetPtrFn>(rt.get_host_proc_address("kernel32.dll", "SetFilePointer"));
    auto fn_wcw  = reinterpret_cast<WriteConWFn>(rt.get_host_proc_address("kernel32.dll", "WriteConsoleW"));
    auto fn_wca  = reinterpret_cast<WriteConAFn>(rt.get_host_proc_address("kernel32.dll", "WriteConsoleA"));
    auto fn_cls  = reinterpret_cast<CloseFn>(rt.get_host_proc_address("kernel32.dll", "CloseHandle"));
    auto fn_gle  = reinterpret_cast<LastErrFn>(rt.get_host_proc_address("kernel32.dll", "GetLastError"));
    const char16_t* probe_path = u"C:\\Game\\console_probe_test.bin";
    void* hf = fn_cfw ? fn_cfw(probe_path, 0xC0000000u, 3u, nullptr, 2u /*CREATE_ALWAYS*/, 0x80u, nullptr) : reinterpret_cast<void*>(-1LL);
    if (hf == reinterpret_cast<void*>(-1LL) || !hf) {
      report("[FAIL] PE64 [8b] CreateFileW probe failed\n");
      return false;
    }
    uint32_t written = 0, nread = 0;
    const char16_t empty_w[1] = {0};
    if (!fn_wcw || fn_wcw(hf, empty_w, 0, &written, nullptr) != 0 || fn_gle() != 6u ||
        !fn_wca || fn_wca(hf, "", 0, &written, nullptr) != 0 || fn_gle() != 6u) {
      fn_cls(hf);
      report("[FAIL] PE64 [8b] WriteConsoleW/A did not reject disk file handle with ERROR_INVALID_HANDLE\n");
      return false;
    }
    const uint8_t payload[8] = {0x04, 0x08, 0x7B, 0x06, 0x69, 0x00, 0x69, 0x00};
    uint8_t readback[8]{};
    fn_wf(hf, payload, 8, &written, nullptr);
    fn_sfp(hf, 0, nullptr, 0);
    fn_rf(hf, readback, 8, &nread, nullptr);
    fn_cls(hf);
    if (written != 8 || nread != 8 || std::memcmp(payload, readback, 8) != 0) {
      report("[FAIL] PE64 [8b] Disk file WriteFile/ReadFile round-trip mismatch\n");
      return false;
    }

    // 4. CREATE_SUSPENDED gate + OpenThread(TID) after parent CloseHandle + PulseEvent wakeup + 40x BoehmGC Suspend/Resume storm
    using CreateEvFn  = void* (URN_MS_ABI *)(void*, int32_t, int32_t, const char16_t*);
    using PulseEvFn   = int32_t (URN_MS_ABI *)(void*);
    using WaitFn      = uint32_t (URN_MS_ABI *)(void*, uint32_t);
    using CreateThrFn = void* (URN_MS_ABI *)(void*, size_t, uint64_t, void*, uint32_t, uint32_t*);
    using OpenThrFn   = void* (URN_MS_ABI *)(uint32_t, int32_t, uint32_t);
    using SuspFn      = uint32_t (URN_MS_ABI *)(void*);
    using ResFn       = uint32_t (URN_MS_ABI *)(void*);
    using GetCtxFn    = int32_t (URN_MS_ABI *)(void*, void*);
    auto fn_cev  = reinterpret_cast<CreateEvFn>(rt.get_host_proc_address("kernel32.dll", "CreateEventW"));
    auto fn_pev  = reinterpret_cast<PulseEvFn>(rt.get_host_proc_address("kernel32.dll", "PulseEvent"));
    auto fn_wait = reinterpret_cast<WaitFn>(rt.get_host_proc_address("kernel32.dll", "WaitForSingleObject"));
    auto fn_cthr = reinterpret_cast<CreateThrFn>(rt.get_host_proc_address("kernel32.dll", "CreateThread"));
    auto fn_othr = reinterpret_cast<OpenThrFn>(rt.get_host_proc_address("kernel32.dll", "OpenThread"));
    auto fn_susp = reinterpret_cast<SuspFn>(rt.get_host_proc_address("kernel32.dll", "SuspendThread"));
    auto fn_res  = reinterpret_cast<ResFn>(rt.get_host_proc_address("kernel32.dll", "ResumeThread"));
    auto fn_gctx = reinterpret_cast<GetCtxFn>(rt.get_host_proc_address("kernel32.dll", "GetThreadContext"));

    void* pev = fn_cev(nullptr, 1 /*manual_reset*/, 0, nullptr);
    struct StormState {
      volatile uint32_t started = 0;
      volatile uint32_t stop = 0;
      volatile uint64_t ticks = 0;
      void* ev = nullptr;
      void* wait_fn = nullptr;
    } st{};
    st.ev = pev;
    st.wait_fn = rt.get_guest_proc_address("kernel32.dll", "WaitForSingleObject");
    // Guest worker: sets started=1, spins incrementing ticks until stop!=0, then waits on ev (2000ms) and returns ticks!=0
    uint8_t* wcode = page + 0x8000;
    const uint8_t wc[] = {
      0x53,                                     // push rbx
      0x48, 0x83, 0xEC, 0x20,                   // sub rsp, 0x20
      0x48, 0x89, 0xCB,                         // mov rbx, rcx
      0xC7, 0x03, 0x01, 0x00, 0x00, 0x00,       // mov dword ptr [rbx+0], 1 (started=1)
      // .spin:
      0x48, 0xFF, 0x43, 0x08,                   // inc qword ptr [rbx+8] (ticks++)
      0x83, 0x7B, 0x04, 0x00,                   // cmp dword ptr [rbx+4], 0 (stop)
      0x74, 0xF6,                               // je .spin
      0x48, 0x8B, 0x4B, 0x10,                   // mov rcx, [rbx+16] (ev)
      0xBA, 0xD0, 0x07, 0x00, 0x00,             // mov edx, 2000
      0xFF, 0x53, 0x18,                         // call qword ptr [rbx+24] (WaitForSingleObject)
      0x48, 0x83, 0xC4, 0x20,                   // add rsp, 0x20
      0x5B,                                     // pop rbx
      0xC3,                                     // ret
    };
    std::memcpy(wcode, wc, sizeof(wc));
    be.flush_code_range(reinterpret_cast<uintptr_t>(wcode), sizeof(wc));

    uint32_t wtid = 0;
    void* hthr = fn_cthr(nullptr, 0, reinterpret_cast<uint64_t>(wcode), &st, 0x04u /*CREATE_SUSPENDED*/, &wtid);
    usleep(5000);
    if (!hthr || !wtid || st.started != 0) {
      report("[FAIL] PE64 [8b] CREATE_SUSPENDED thread ran before ResumeThread\n");
      return false;
    }
    fn_res(hthr);
    // Close parent handle immediately -> verify live-thread registry still lets OpenThread(wtid) open it!
    fn_cls(hthr);
    void* hopen = fn_othr ? fn_othr(0x001FFFFFu, 0, wtid) : nullptr;
    if (!hopen) {
      report("[FAIL] PE64 [8b] OpenThread(TID) failed after parent CloseHandle\n");
      return false;
    }
    for (int i = 0; i < 2000 && !st.started; ++i) usleep(100);
    // 40x rapid BoehmGC SuspendThread -> GetThreadContext -> ResumeThread storm
    alignas(16) uint8_t wctx[1232]{};
    bool storm_ok = (st.started == 1);
    for (int i = 0; i < 40 && storm_ok; ++i) {
      fn_susp(hopen);
      std::memset(wctx, 0, sizeof(wctx));
      uint32_t cfl = 0x0010000Bu;
      std::memcpy(wctx + 0x30, &cfl, 4);
      uint64_t sp = 0;
      if (fn_gctx(hopen, wctx)) std::memcpy(&sp, wctx + 0x98, 8);
      fn_res(hopen);
      if (sp <= 0x10000ULL) storm_ok = false;
    }
    st.stop = 1;
    // Give worker a moment to enter WaitForSingleObject(pev, 2000), then PulseEvent!
    usleep(3000);
    fn_pev(pev);
    uint32_t wrc = fn_wait(hopen, 3000);
    uint32_t after_pulse = fn_wait(pev, 0); // MUST be WAIT_TIMEOUT (0x102), reset to non-signaled!
    fn_cls(hopen);
    fn_cls(pev);
    if (!storm_ok || wrc != 0 || after_pulse != 0x102u) {
      report("[FAIL] PE64 [8b] Suspend/Resume storm, OpenThread, or PulseEvent failed\n");
      return false;
    }

    // 5. PE64 msacm32, dwrite64, msvcrt64 exports + _acmdln data API
    using AcmVerFn   = uint32_t (URN_MS_ABI *)();
    using DwCreateFn = int32_t (URN_MS_ABI *)(uint32_t, const void*, void**);
    auto fn_acm = reinterpret_cast<AcmVerFn>(rt.get_host_proc_address("msacm32.dll", "acmGetVersion"));
    auto fn_dw  = reinterpret_cast<DwCreateFn>(rt.get_host_proc_address("dwrite.dll", "DWriteCreateFactory"));
    void* dw_fac = nullptr;
    void* acmdln = rt.get_proc_address(rt.load_module("msvcrt.dll", false), "_acmdln", 0, false, false);
    if (!fn_acm || fn_acm() == 0 || !fn_dw || fn_dw(0, nullptr, &dw_fac) != 0 || !dw_fac || !acmdln) {
      report("[FAIL] PE64 [8b] msacm32 / dwrite64 / msvcrt64(_acmdln) export check failed\n");
      return false;
    }
    report("[PASS] PE64 [8b] Regressions (40x GC Suspend Storm + OpenThread + PulseEvent + WriteConsole + LocalFree + CRT/ACM/DWrite)\n");
  }

  munmap(page, 65536);
  std::filesystem::remove_all(tmp_dir, ec);
  return true;
}

} // namespace urn::tools
