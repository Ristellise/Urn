# Milestone 5 & 6: FEX-Core & Android (`arm64-v8a`) Architecture

This document defines the architecture for porting Urn from native `x86_64` Linux to **`arm64-v8a` Android** (and `aarch64` Linux) while keeping **100% of Win32, COM, DXVK-Native, SDL3, FreeType2, Cairo, FFmpeg, and OpenSSL running natively on ARM64**.

---

## 1. Core Architectural Idea

On Linux `x86_64`, guest x86_64 / x86 instructions run natively on the CPU and jump straight into `URN_MS_ABI` / `wow32` host functions.

On `arm64-v8a`, **only the guest Windows PE code** (game `.exe` + game DLLs like `UnityPlayer.dll`, `GameAssembly.dll`, native plugins) is x86_64 / x86. Every OS shim, Vulkan/DXVK-Native call, SDL3 window/audio/input call, FFmpeg decoder, FreeType2/Cairo rasterizer, and OpenSSL routine is compiled natively for `arm64-v8a`.

```
+-------------------------------------------------------------------+
|  Guest Windows PE64 / PE32 (x86_64 / x86 machine code)            |
|  - UnityPlayer.dll / GameAssembly.dll / VN .exe + plugins         |
+---------------------------+---------------------------------------+
                            |  x86_64 / x86 JIT (FEX-Core)
                            v  + Host-Call Thunk Boundary
+-------------------------------------------------------------------+
|  urn::cpu::ExecutionBackend  (src/cpu/exec_backend.hpp)           |
|  - NativeX86_64Backend  (Linux x86_64 — zero-overhead native)     |
|  - FexArm64Backend      (Android arm64-v8a / Linux aarch64)       |
+---------------------------+---------------------------------------+
                            |  Native ARM64 C++20 calls
                            v
+-------------------------------------------------------------------+
|  Urn Native Runtime (100% ARM64 on Android, x86_64 on Linux)      |
|  - src/ashes/kernel, vfs, wm, shell, net, crypto, steam, sys      |
|  - src/ashes/gpu   (DXVK-Native Vulkan, GLES3 D3D9, WGL, D2D1)    |
|  - src/ashes/audio (FAudio XAudio2/XAPO, WASAPI, DSound -> SDL3)  |
|  - src/ashes/video (Media Foundation, DirectShow -> FFmpeg)       |
|  - src/common/perf_stats.cpp (ADPF PerformanceHint + Deep Profile)|
+-------------------------------------------------------------------+
```

---

## 2. `urn::cpu::ExecutionBackend` Interface (`src/cpu/exec_backend.hpp`)

All host-CPU-specific code lives strictly behind `urn::cpu::ExecutionBackend`:

1. **Lifecycle & Thread Binding:**
   - `init_process(bool is_32bit, uint64_t image_base)`
   - `init_thread()` / `cleanup_thread()` (allocates/binds TEB64 / TEB32 and per-thread FEX `Core::InternalThreadState`)
2. **Host-to-Guest Execution:**
   - `call_guest64(uint64_t entry_va, const uint64_t args[4]) -> uint64_t` (for `DllMain`, TLS callbacks, `WinMain`, `WNDPROC`, `ThreadProc`, `Enum*`, COM callbacks)
   - `call_guest32(uint32_t entry_va, const uint32_t* args, int nargs, bool is_cdecl, uint32_t* out_edx) -> uint32_t`
3. **Guest-to-Host Thunk Allocation:**
   - `alloc_host64_thunk(void* host_fn, const ThunkSig64& sig) -> uint64_t`
     - On `x86_64`: returns `host_fn` directly (already `URN_MS_ABI`!).
     - On `arm64`: emits a tiny x86_64 FEX host-call stub (`FEXCore` thunk / `0x0F 0x3F` custom guest-to-host opcode) that reads guest `RCX/RDX/R8/R9/XMM0..3/stack`, invokes the native ARM64 C++ function, and writes `RAX/XMM0` back to the guest CPU state.
   - `alloc_host32_thunk(uint32_t thunk_id) -> uint32_t`
     - On `x86_64`: emits `push thunk_id; jmp g_thunk_stub32` into the `< 2 GB` compat bridge.
     - On `arm64`: emits an x86 FEX host-call stub invoking `wow32_thunk_dispatch(thunk_id, &regs)` directly on ARM64 — **note that every `wow32` custom handler already takes `(const uint32_t* args, Guest32Regs*)`, which is 100% architecture-independent!**
4. **Thread Context & GC Suspension:**
   - `suspend_thread_and_capture_context(tid, Win64Context* out)`
   - `resume_thread(tid)`
   - On `x86_64`: `pthread_sigqueue(SIGRTMIN+5)` + `ucontext_t`.
   - On `arm64`: FEX-Core thread pause + direct `FEXCore::Core::CPUState` $\rightarrow$ `Win64Context` copy.
5. **Memory Protection & Code-Cache Invalidation:**
   - `flush_code_range(uintptr_t addr, size_t len)` (no-op on `x86_64`; calls `FEXCore::Context::InvalidateGuestCodeRange` on `arm64` whenever `VirtualProtect`, PE mapping, or JIT/unpackers modify executable pages).

---

## 3. Why PE32 & COM Thunks Port Cleanly to ARM64

- **PE32 (`wow32`):** All 1,500+ 32-bit API handlers accept `(const uint32_t* args, cpu::Guest32Regs* regs)` or forward via compile-time `Runtime::register_api_both` (verified against MIT `Win32Metadata`). Only the 10-byte stub generator (`alloc_host32_thunk`) and `call_guest32` change between `NativeX86_64Backend` and `FexArm64Backend`.
- **PE64 (`src/ashes/` & DXVK/OpenGL bridges):** On `arm64`, each registered 64-bit Win32 API and auto-generated DXGI/D3D11/OpenGL slot uses compile-time C++20 `Win64MarshalFn` templates (`Runtime::register_api`, `wrap_com64_slot`, `scripts/gen_dxvk_bridge.py`, `scripts/gen_opengl_bridge.py`) so `FexArm64Backend` marshals `RCX/RDX/R8/R9/XMM0..3/stack` automatically with zero `libffi`.

---

## 4. Android NDK Build, ADPF & Wireless ADB Diagnostics

- **Implemented & Active:**
  1. `src/cpu/exec_backend.hpp` + `NativeX86_64Backend` + `FexArm64Backend` (`third_party/FEX` static core with TSO atomics + inline pure-guest Win64 TEB stubs).
  2. Full NDK r29 `arm64-v8a` cross-build (`scripts/build-android-deps.sh`, `scripts/build-fex-android.sh`, `scripts/build-android-apk.sh`) + automated CI release builds (`.github/workflows/release.yml`).
  3. Jetpack Compose launcher (`android/`, `moe.shinon71.urn`) with dynamic `Surface.setFrameRate` / display refresh rate, `.ico` cover grid, per-game settings/saves, and customizable touch/gamepad overlay.
  4. **Android ADPF (`APerformanceHintSession`)** in `src/common/perf_stats.cpp` reporting active frame work durations to PowerHAL/EAS, unified multi-line/stderr logger (`src/common/log.cpp`), and zero-rebuild `adb shell setprop debug.urn.*` overrides (`debug.urn.prof`, `debug.urn.fps`, `debug.urn.trace_stall`, `debug.urn.dxvk_log`, `debug.urn.dxvk_cfg`/`dxvk_cfg2`, `debug.urn.d3d11_diag`) logging to `UrnPerf`, `UrnDxvk`, and `Urn`.
