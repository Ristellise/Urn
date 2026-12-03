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
|  - src/win32/ (Kernel32, User32, Ntdll, GDI/GDI+, Winsock, ...)   |
|  - src/gpu/   (DXVK-Native Vulkan, D3D9, Direct2D/SDL3)           |
|  - src/audio/ (WASAPI, DirectSound, WinMM -> SDL3 AAudio)         |
|  - src/video/ (Media Foundation, DirectShow -> FFmpeg)            |
|  - src/vfs/   (Read-only game dir + Android SAF / app storage)    |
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

- **PE32 (`wow32`):** All 800+ 32-bit API handlers already accept `(const uint32_t* args, cpu::Guest32Regs* regs)`. Only the 10-byte stub generator (`alloc_host32_thunk`) and `call_guest32` change between `NativeX86_64Backend` and `FexArm64Backend`.
- **PE64 (`src/win32/` & DXVK COM bridge):** On `arm64`, each registered 64-bit Win32 API and auto-generated DXGI/D3D11 COM vtable slot needs a lightweight signature descriptor (int vs float/double arg mask — trivial to infer at compile time via a C++20 `template<typename Fn>` trait in `Runtime::register_api` and `scripts/gen_dxvk_bridge.py`!) so `FexArm64Backend` marshals `RCX/RDX/R8/R9/XMM0..3/stack` automatically without hand-writing a single wrapper.

---

## 4. Android NDK Build & Wireless ADB Testing Plan

1. **Stage 1 (Desktop `x86_64` refactor — zero behavior change):** Introduce `src/cpu/exec_backend.hpp` + `NativeX86_64Backend` + compile-time C++20 signature extraction on `register_api` and `gen_dxvk_bridge.py`, verified against all existing PE64 & PE32 tests.
2. **Stage 2 (`FexArm64Backend` + `third_party/FEX` integration):** Wire `FEXCore` as a static library behind `FexArm64Backend`, implementing guest-to-host thunks (`ThunkHandler`), host-to-guest reentry, TEB `GS:`/`FS:` base mapping, `InvalidateGuestCodeRange`, and `CPUState` $\leftrightarrow$ `Win64Context` snapshots.
3. **Stage 3 (Android NDK `arm64-v8a` cross-build + CLI smoke test over wireless `adb`):** Cross-compile `urn-run` + `FEXCore` + `DXVK-Native` + `SDL3` + `FFmpeg` + `FreeType2` + `Cairo` + `OpenSSL` for `aarch64-linux-android` (API 31+), push to `/data/local/tmp/urn/` via wireless `adb`, and verify PE64/PE32 execution + Vulkan rendering on-device.
4. **Stage 4 (JoiPlay-style Android APK):** Kotlin + Jetpack Compose launcher (`android/`) hosting `liburn_android.so` via `SDLActivity`, with SAF folder picker, `.ico` auto-extracted cover grid, per-game save manager, and customizable touch/gamepad overlay.
