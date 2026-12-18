# Technical Mumbo-Jumbo (`tech-mumbo.md`)

This document holds the low-level implementation specifics kept out of [`README.md`](README.md) so the main readme stays human-friendly. For the high-level 3-layer architecture and directory map, see [`ARCHITECTURE.md`](ARCHITECTURE.md).

---

## 1. PE64 & Hybrid PE32 Execution in One 64-Bit Process

- **User-Space PE32+ (64-bit) & PE32 (32-bit x86) Loader (`src/pe/`, `src/runtime/`):**
  - Maps unmodified 64-bit and 32-bit Windows `.exe` and `.dll` images directly into a single 64-bit host address space with 64 KB image alignment (for CoreCLR `PEDecoder`), AnyCPU PE32 managed-assembly passthrough, base relocations, section page protections (`OptIn` DEP-aware), static `.tls` directories, TLS callbacks, `DllMain` lifecycle dispatch, `SetDllDirectoryW`/`AddDllDirectory`, API-set routing (`api-ms-win-*`), and `LoadLibraryExW` / delay-load (`ResolveDelayLoadedAPI`) resolution.
  - Emits synthetic in-memory PE export directories (`IMAGE_EXPORT_DIRECTORY`) and **hot-patchable RWX API trampolines** on both Win64 (`lea rsp, [rsp+0]` 5B/14B boundaries) and Win32 (`5x NOP` + `mov edi, edi; push ebp; mov ebp, esp; pop ebp`) so guest inline hookers (MinHook, Detours, commercial VFS bundlers) detour OS exports cleanly without touching host `.text`.
- **Compile-Time 64/32 API Bridging (`Runtime::register_api_both`, `src/runtime/runtime.hpp`):**
  - Automatically wires both Win64 (`URN_MS_ABI` + zero-libffi ARM64 FEX marshaler) and Win32 (`reg32_fwd` stdcall thunk with deduced stack slot count & `ret64`) in a single call, rejecting unsafe double-pointers (`T**`), 64-bit integers, and floating-point parameters at compile time.
- **Linux `x86_64` Hardware Backend (`src/cpu/native_x86_64_backend.cpp`):**
  - **PE64:** Binds a Win64 `TEB`/`PEB` via `arch_prctl(ARCH_SET_GS)` and calls `URN_MS_ABI` (`__attribute__((ms_abi))`) host shims at zero marshaling cost.
  - **PE32:** Allocates all guest images, 64 KB-aligned `VirtualAlloc` regions, thread stacks, heaps, and COM vtables strictly below **2 GB** (`src/runtime/lowmem32.*`), binds per-thread `FS:` `TEB32` selectors via `SYS_modify_ldt`, and switches between 32-bit compatibility mode (`CS=0x23`) and 64-bit long mode (`CS=0x33`) via hardware far transitions (`src/cpu/win32_thunk.cpp`).
- **Android `arm64-v8a` FEX-Core Backend (`src/cpu/fex_arm64_backend.cpp`):**
  - Embeds **FEX-Core** to JIT only guest x86_64/x86 instructions with `TSOEnabled` + `HalfBarrierTSOEnabled` for x86 memory-model fidelity, inline pure-guest TEB stubs for hot Win64 intrinsics, and crosses into **100% native ARM64** at every Win32/COM boundary using compile-time C++20 `Win64MarshalFn` thunks (no `libffi`).

---

## 2. Exception Handling (SEH/VEH), JIT Unwind & Managed Runtimes

- **Win64 Table-Based SEH, VEH & Dynamic JIT Function Tables (`src/cpu/win64_seh.cpp`, `src/cpu/win64_ctx.cpp`):**
  - Full `.pdata` / `.xdata` unwinder (`RtlVirtualUnwind`, `RtlUnwindEx`, `RtlRestoreContext`, `RaiseException`, `STATUS_UNWIND_CONSOLIDATE`) with heap-backed `SehBridgeFrame` pruning across non-local restores, full `fxsave`/MXCSR/XState (`InitializeContext`/`CopyContext`/`LocateXStateFeature`) preservation, and hardware signal (`SIGSEGV`/`SIGBUS`/`SIGFPE`/`SIGILL`/`SIGTRAP`) dispatch through both **Vectored Exception Handlers (`Add/RemoveVectoredExceptionHandler`)** and Win64 SEH handlers on the real thread stack (keeping `StackBase` / `GC_stackbottom` valid for Mono & CoreCLR).
  - Full dynamic unwind table registration (`RtlAddFunctionTable`, `RtlDeleteFunctionTable`, `RtlInstallFunctionTableCallback`, `RtlAddGrowableFunctionTable`, `RtlGrowFunctionTable`, `RtlDeleteGrowableFunctionTable`) backing Mono JIT and CoreCLR/.NET 8 JIT frames.
- **Win32 `FS:[0]` SEH (`src/cpu/win32_seh.cpp`):**
  - Dispatches both software `RaiseException` / `RtlUnwind` and async-signal-safe hardware faults (`SIGSEGV`/`SIGBUS`/`SIGFPE`/`SIGTRAP` $\rightarrow$ `ntdll!KiUserExceptionDispatcher`) across 32-bit `FS:[0]` registration chains, with `UnhandledExceptionFilter` (`EXCEPTION_EXECUTE_HANDLER`) support and O(1) host-stack reclamation.
- **Managed Runtimes (IL2CPP, Mono BoehmGC, CoreCLR / .NET 8):**
  - `SuspendThread` / `GetThreadContext` / `ResumeThread` via `pthread_sigqueue(SIGRTMIN+5)` (`src/ashes/kernel/gc_ctx.cpp`) for BoehmGC stop-the-world root scanning; `memfd_create` + `MAP_SHARED` anonymous file mappings (`src/ashes/vfs/fs_ops.cpp`) for CoreCLR W^X dual RX/RW JIT views; `VirtualAlloc(MEM_COMMIT)` on mapped `SEC_RESERVE` views; and full `MEM_FREE` span reporting in `VirtualQuery`.
- **High-Resolution Timing & Threading:**
  - `QueryPerformanceCounter` at `1,000,000,000 Hz` (`CLOCK_MONOTONIC` ns via vDSO), matching DXVK-Native's `DXGI_FRAME_STATISTICS::SyncQPCTime`.
  - Vista Threadpool + IOCP (`src/ashes/kernel/threadpool.cpp`), in-place futex `SRWLOCK`, warm 32-bit thread pool (`src/ashes/kernel/thread_mgr.cpp`), and OpenMP 2.0 runtime (`src/ashes/sys/vcomp140.cpp`).

---

## 3. Unified Kernel, Windowing, VFS & Bundler Support (`src/ashes/`)

- **Unified Host Kernel (`src/ashes/kernel/`):**
  - Single 32-bit-safe ref-counted `ObjectTable` (`Event`, `Mutex`, `Semaphore`, `WaitableTimer`, `Thread` with post-close handle duplication) and zero-polling condition-variable + SDL wake-hook wait bus (`WaitForSingleObject`, `WaitForMultipleObjects`, `MsgWaitForMultipleObjects[Ex]`) shared by PE64 and PE32.
- **Unified Window & Message Manager (`src/ashes/wm/`):**
  - Per-thread `HWND` queues, phase-locked `WM_TIMER` cadence, synchronous cross-thread `SendMessage`, real 64-bit/32-bit `CREATESTRUCT` on `WM_NCCREATE`/`WM_CREATE`, `PM_NOREMOVE`/`PM_REMOVE` `WM_PAINT` synthesis, Wayland focused-monitor borderless fullscreen, PE `.rsrc` icons, and primary-thread presentation marshaling.
- **RAM-Cached Copy-on-Write VFS & Guest-Hooked `ZwOpenFile` Bridge (`src/ashes/vfs/`, `src/ashes/shell/`):**
  - Caches both read-only `game_root` and `_game_overlay/` directory trees in RAM (invalidated on overlay create/delete) to eliminate Android FUSE `GetFileAttributesW` stat storms; persists `HKCU` and non-Microsoft `HKLM\Software\*` keys to `<save_root>/registry.bin`; aliases host SFNT TrueType/OpenType fonts into `_windows/Fonts/`; extracts virtualized DLLs/assets (`memfd_create`) when VFS bundlers detour `ntdll!ZwOpenFile`; and chains multi-exe launchers via `ShellExecute*`.
- **Japanese CP932 (Shift-JIS) Support (`src/common/utf.*`):**
  - Transparent UTF-8 passthrough + CP932 $\rightarrow$ UTF-8/UTF-16 conversion across `*A` window titles, file paths, dialogs, and GDI glyph rendering.

---

## 4. Graphics, Audio, Video, Input, Scripting, Networking & Crypto Forwarding

| Windows Surface | Native Backend in Urn (`src/ashes/`) |
|---|---|
| **Direct3D 11 & DXGI** (`d3d11.dll`, `dxgi.dll`, `d3dcompiler_*.dll`) | Auto-generated 89-interface `URN_MS_ABI` $\leftrightarrow$ SysV COM bridge (`ashes/generated/dxvk_vtables_gen.cpp`) over **DXVK-Native** (`libdxvk_d3d11.so`, `libdxvk_dxgi.so`, SDL3 Vulkan WSI) + DXBC shader reflection (`ashes/gpu/d3dcompiler_reflect.cpp`) |
| **Direct3D 9 & D3DX9** (`d3d9.dll`, `d3dx9_*.dll`) | **DXVK-Native** (`libdxvk_d3d9.so`) with `< 2 GB` `LockRect` bounce buffers + native **GLES 3.0** D3D9 backend with state caching (`ashes/gpu/d3d9_gles3*.cpp`) + `d3dx9` math |
| **OpenGL 1.1–4.6 & WGL** (`opengl32.dll`) | Header-free auto-generated 2,776-entry portable `URN_MS_ABI` bridge (`ashes/generated/opengl_bridge_gen.cpp`, 453 static exports + `wglGetProcAddress` thunks, `wglCreateContextAttribsARB`, `wglChoosePixelFormatARB`, `wglSwapIntervalEXT`) over `SDL_GL_*` (`ashes/gpu/wgl_opengl.cpp`) |
| **Direct2D, DirectWrite, WIC, DDraw7 & DrawDib** (`d2d1.dll`, `dwrite.dll`, `windowscodecs.dll`, `ddraw.dll`, `msvfw32.dll`) | Hardware-accelerated **SDL3** `SDL_Renderer` + `StreamingSurface2D` SIMD swizzle (`ashes/gpu/surface_upload.hpp`), **Cairo** D2D1 1.0/1.1, **FreeType2** DirectWrite, and **FFmpeg**-backed 64/32-bit WIC (`ashes/gpu/wow32_wic.cpp`) |
| **GDI32 & GDI+** (`gdi32.dll`, `gdiplus.dll`) | **FreeType2** (`OS/2` metrics, localized SFNT matching, `FT_Face` & glyph-advance cache, multi-bpp DIBs) and **Cairo 1.18** (`ashes/gpu/gdiplus_*.cpp`) |
| **XAudio2, X3DAudio & XAPO/XAPOFX** (`xaudio2_*.dll`, `x3daudio*.dll`, `xapofx*.dll`) | Forwarded directly to **`third_party/FAudio`** (SDL3 platform) for both 64-bit (`2.8`/`2.9`) and 32-bit (`2.7`) with guest `IXAPO`/`IXAPOParameters` COM bridges, TEB-bound audio-thread callbacks, reverb, and 3D spatialization (`ashes/audio/xaudio2_sdl.cpp`) |
| **WASAPI, DirectSound, WinMM & ACM** (`mmdevapi`, `dsound.dll`, `winmm.dll`, `msacm32.dll`) | **SDL3** `SDL_AudioStream` (WASAPI COM, persistent DirectSound DMA mixer, WinMM `waveOut`/`mmio`/multimedia timers) + **FFmpeg** `libavcodec`/`libswresample` ACM decoding (`ashes/audio/`) |
| **Video** (`mfplat`/`mfreadwrite`, `quartz.dll` DirectShow) | **FFmpeg** (`libavformat`/`libavcodec`/`libswscale`/`libswresample`) powering 64/32-bit `IMFSourceReader` and 32-bit `CLSID_FilterGraph` (`ashes/video/`) |
| **Input** (`user32` RawInput, `xinput*.dll`, `dinput8.dll`, `winmm` `joy*`, `hid.dll`) | Unified **SDL3** keyboard/mouse/gamepad core (`ashes/input/`), 64/32-bit DirectInput8 enumeration, PS/2 Set-1 scancode mapping, `IG_00..03` HID gamepad binding (inspired by [InputFusion](https://github.com/xan105/InputFusion)), and Android touch controls |
| **Scripting, Steam & Shell/OLE** (`jscript.dll`, `steam_api*.dll`, `ole32`/`oleaut32`/`shell32`/`shcore`/`comctl32`) | Optional QuickJS-NG JScript + MSFT TypeLib (`ashes/script/`), offline **Steam Condenser** with vtable + flat C API (`ashes/steam/`), COM `IContextCallback`/`IErrorInfo`, `shcore`/`comctl32` (`ashes/shell/`) |
| **Networking & Crypto** (`ws2_32.dll`, `iphlpapi.dll`, `crypt32.dll`, `bcrypt.dll`) | **POSIX** BSD sockets + `getifaddrs` (`ashes/net/`) and **OpenSSL `libcrypto`** X.509 certificate verification + CNG `BCrypt*` hashing (`ashes/crypto/`) |

---

## 5. Performance Telemetry, Android ADPF, ABI Verification & Self-Tests

- **Android ADPF & Deep Wait / Frame-Strip Profiler (`src/common/perf_stats.cpp`, `src/android/urn_android_jni.cpp`):**
  - Integrates Android Dynamic Performance Framework (**ADPF**, `APerformanceHintManager` / `APerformanceHintSession` via `libandroid.so` on API 31+) to report active frame `work + gpu` durations against the target frame budget so PowerHAL/EAS avoids oscillating on downclocked efficiency cores without hard-pinning prime cores.
  - Lock-free 64-frame timeline ring buffer (`[total=w<cpu>+wt<wait>+g<gpu>+p<pace>@c<core>]`), main-thread `MainWaits:` tracking, per-thread `/proc/self/task/<tid>/wchan`, microsecond stall ring dumper (`src/common/stall_trace.hpp`), unified desktop/logcat/file logger (`src/common/log.cpp`), and zero-rebuild `adb shell setprop debug.urn.*` overrides (`debug.urn.prof`, `debug.urn.fps`, `debug.urn.trace_stall`, `debug.urn.dxvk_log`, `debug.urn.dxvk_cfg`/`dxvk_cfg2`, `debug.urn.d3d11_diag`).
- **Automated MIT `Win32Metadata` ABI Verification (`tools/verify_abi_winmd.py`, `tools/winmd_parity.py`):**
  - Parses Microsoft's MIT-licensed `Windows.Win32.winmd` directly in pure Python to verify every `reg32_fwd`, `reg32_custom`, `register_api_both`, and 32-bit COM vtable slot count across `src/` (1,546+ exports and 38 COM interfaces / 478 slots, 0 mismatches).
- **Crash Reports & Offline Auditing:**
  - Faults write `<save_root>/crashes/crash_*.txt` with guest registers, opcode bytes, `.pdata`/`FS:[0]` unwind, host PIE `dladdr` symbols, module map, and log tail.
  - `python3 tools/pe_probe.py -s -r <dir>` detects packers/protectors and section entropy; `./build/urn-inspect <dir> [--check-missing] [--scan-dynamic] [--extract-icon out.ico]` audits static, delay-load, and dynamic imports.
- **Runtime Torture Suite & TAS Capture:**
  - `DXVK_LOG_LEVEL=none ./build/urn-run --self-test` runs 12 automated PE64 + PE32 ABI, stack-guard, SMC, SEH unwind, BoehmGC, Vulkan readback, and per-thread message-queue torture suites.
  - `./build/urn-run <dir> [--trace] [--record out.mp4] [--tas "wait 120; shot frame.png; quit"]` supports deterministic input scripting, PNG backbuffer capture (DXVK/OpenGL/D2D1/GDI), and FFmpeg MP4 recording.
