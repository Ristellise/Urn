# Technical Mumbo-Jumbo (`tech-mumbo.md`)

This document holds the low-level implementation specifics kept out of [`README.md`](README.md) so the main readme stays human-friendly. For the high-level 3-layer architecture and directory map, see [`ARCHITECTURE.md`](ARCHITECTURE.md).

---

## 1. PE64 & Hybrid PE32 Execution in One 64-Bit Process

- **User-Space PE32+ (64-bit) & PE32 (32-bit x86) Loader (`src/pe/`, `src/runtime/`):**
  - Maps unmodified 64-bit and 32-bit Windows `.exe` and `.dll` images directly into a single 64-bit host address space with base relocations, section page protections (`OptIn` DEP-aware), static `.tls` directories, TLS callbacks, `DllMain` lifecycle dispatch, and `LoadLibrary` / delay-load (`ResolveDelayLoadedAPI`) resolution.
  - Emits synthetic in-memory PE export directories (`IMAGE_EXPORT_DIRECTORY`) and **hot-patchable RWX API trampolines** on both Win64 (`lea rsp, [rsp+0]` 5B/14B boundaries) and Win32 (`5x NOP` + `mov edi, edi; push ebp; mov ebp, esp; pop ebp`) so guest inline hookers (MinHook, Detours, commercial VFS bundlers) detour OS exports cleanly without touching host `.text`.
- **Linux `x86_64` Hardware Backend (`src/cpu/native_x86_64_backend.cpp`):**
  - **PE64:** Binds a Win64 `TEB`/`PEB` via `arch_prctl(ARCH_SET_GS)` and calls `URN_MS_ABI` (`__attribute__((ms_abi))`) host shims at zero marshaling cost.
  - **PE32:** Allocates all guest images, 64 KB-aligned `VirtualAlloc` regions, thread stacks, heaps, and COM vtables strictly below **2 GB** (`src/runtime/lowmem32.*`), binds per-thread `FS:` `TEB32` selectors via `SYS_modify_ldt`, and switches between 32-bit compatibility mode (`CS=0x23`) and 64-bit long mode (`CS=0x33`) via hardware far transitions (`src/cpu/win32_thunk.cpp`).
- **Android `arm64-v8a` FEX-Core Backend (`src/cpu/fex_arm64_backend.cpp`):**
  - Embeds **FEX-Core** to JIT only guest x86_64/x86 instructions with `TSOEnabled` + `HalfBarrierTSOEnabled` for x86 memory-model fidelity, while crossing into **100% native ARM64** at every Win32/COM boundary using compile-time C++20 `Win64MarshalFn` thunks (no `libffi`).

---

## 2. Exception Handling (SEH) & Managed Runtime Support

- **Win64 Table-Based SEH (`src/cpu/win64_seh.cpp`):**
  - Full `.pdata` / `.xdata` unwinder (`RtlVirtualUnwind`, `RtlUnwindEx`, `RtlRestoreContext`, `RaiseException`, `STATUS_UNWIND_CONSOLIDATE`) with `SehBridgeFrame` linking across nested host callbacks so MSVC `__CxxFrameHandler3/4` and Unity IL2CPP C# exceptions unwind natively.
- **Win32 `FS:[0]` SEH (`src/cpu/win32_seh.cpp`):**
  - Dispatches both software `RaiseException` / `RtlUnwind` and async-signal-safe hardware faults (`SIGSEGV`/`SIGBUS`/`SIGFPE`/`SIGTRAP` $\rightarrow$ `ntdll!KiUserExceptionDispatcher`) across 32-bit `FS:[0]` registration chains, with `UnhandledExceptionFilter` (`EXCEPTION_EXECUTE_HANDLER`) support and O(1) host-stack reclamation.
- **Unity Mono BoehmGC Stop-the-World (`src/dlls/kernel32/k32_gc_ctx.cpp`):**
  - Implements real `SuspendThread` / `GetThreadContext` / `ResumeThread` via `pthread_sigqueue(SIGRTMIN+5)` so BoehmGC scans live guest register and stack roots safely.
- **High-Resolution Timing:**
  - `QueryPerformanceCounter` runs at `1,000,000,000 Hz` (`CLOCK_MONOTONIC` ns via vDSO), matching DXVK-Native's `DXGI_FRAME_STATISTICS::SyncQPCTime`.

---

## 3. Unified Kernel, Windowing, VFS & Bundler Support

- **Unified Host Kernel (`src/kernel/`):**
  - Single 32-bit-safe ref-counted `ObjectTable` (`Event`, `Mutex`, `Semaphore`, `WaitableTimer`, `Thread`) and zero-polling condition-variable wait bus (`WaitForSingleObject`, `WaitForMultipleObjects`, `MsgWaitForMultipleObjects[Ex]`) shared by PE64 and PE32.
- **Unified Window & Message Manager (`src/wm/`):**
  - Per-thread `HWND` queues, synchronous cross-thread `SendMessage`, `PM_NOREMOVE`/`PM_REMOVE` `WM_PAINT` synthesis, `WS_OVERLAPPED` vs. `WS_POPUP` border & virtual-fullscreen management, PE `.rsrc` window icons, and primary-thread presentation marshaling.
- **Copy-on-Write VFS, Guest-Hooked `ZwOpenFile` Bridge & Child-Exe Chaining (`src/vfs/`, `src/dlls/ntdll/`, `src/dlls/shell_ole/`):**
  - Routes writes under `C:\Game\` to `<save_root>/_game_overlay/`, persists `HKCU` and non-Microsoft `HKLM\Software\*` keys to `<save_root>/registry.bin`, aliases host SFNT TrueType/OpenType fonts into `_windows/Fonts/`, extracts virtualized DLLs/assets (`memfd_create`) when in-process VFS bundlers detour `ntdll!ZwOpenFile`, and chains multi-exe launchers via `ShellExecute*`.
- **Japanese CP932 (Shift-JIS) Support (`src/common/utf.*`):**
  - Transparent UTF-8 passthrough + CP932 $\rightarrow$ UTF-8/UTF-16 conversion across `*A` window titles, file paths, dialogs, and GDI glyph rendering.

---

## 4. Graphics, Audio, Video, Input, Networking & Crypto Forwarding

| Windows Surface | Native Backend in Urn |
|---|---|
| **Direct3D 11 & DXGI** (`d3d11.dll`, `dxgi.dll`) | Auto-generated 89-interface `URN_MS_ABI` $\leftrightarrow$ SysV COM bridge (`src/generated/dxvk_vtables_gen.cpp`) over **DXVK-Native** (`libdxvk_d3d11.so`, `libdxvk_dxgi.so`) with SDL3 Vulkan WSI |
| **Direct3D 9 & D3DX9** (`d3d9.dll`, `d3dx9_*.dll`) | **DXVK-Native** (`libdxvk_d3d9.so`) with `< 2 GB` `LockRect` bounce buffers (`src/gpu/dxvk_d3d9_*.cpp`) + `d3dx9` math |
| **Direct2D, DirectDraw 7 & DrawDib** (`d2d1.dll`, `ddraw.dll`, `msvfw32.dll`) | Hardware-accelerated **SDL3** `SDL_Renderer` textures with letterboxed logical presentation (`src/gpu/wow32_d2d1*.cpp`, `wow32_ddraw7.cpp`, `src/dlls/gdi32/`) |
| **GDI32, GDI+ & WGL** (`gdi32.dll`, `gdiplus.dll`, `opengl32.dll`) | **FreeType2** (`OS/2` metrics, localized SFNT matching, multi-bpp DIBs), **Cairo 1.18** (`gdiplus`), and `SDL_GL_*` (`wgl*`) |
| **Audio** (`mmdevapi`, `dsound.dll`, `xaudio2_*.dll`, `winmm.dll`, `msacm32.dll`) | **SDL3** `SDL_AudioStream` (WASAPI COM, single-device pooled DirectSound DMA ring, XAudio2 2.7–2.9, WinMM `waveOut`/`mmio`) + **FFmpeg** `libavcodec`/`libswresample` ACM decoding (`src/audio/`) |
| **Video** (`mfplat`/`mfreadwrite`, `quartz.dll` DirectShow) | **FFmpeg** (`libavformat`/`libavcodec`/`libswscale`/`libswresample`) powering 64/32-bit `IMFSourceReader` and 32-bit `CLSID_FilterGraph` (`src/video/`) |
| **Input** (`user32` RawInput, `xinput*.dll`, `dinput8.dll`, `winmm` `joy*`, `hid.dll`) | Unified **SDL3** keyboard/mouse/gamepad core (`src/input/`, `src/dlls/input/`), PS/2 Set-1 scancode mapping, `IG_00..03` HID gamepad binding (inspired by [InputFusion](https://github.com/xan105/InputFusion)), and decoupled Android virtual touch controls |
| **Networking & Crypto** (`ws2_32.dll`, `iphlpapi.dll`, `crypt32.dll`, `bcrypt.dll`) | **POSIX** BSD sockets + `getifaddrs` (`src/dlls/net/`) and **OpenSSL `libcrypto`** X.509 certificate chain verification + `EVP` hashing + `getrandom` (`src/dlls/advapi_crypt/`) |

---

## 5. Diagnostics, Automation & Self-Tests

- **Crash Reports:** Guest or host faults write `<save_root>/crashes/crash_*.txt` with guest registers, faulting opcode bytes, `.pdata` / `FS:[0]` stack unwind, host PIE `dladdr` symbols, module map, and recent log tail.
- **Offline Binary & Import Auditing:**
  - `python3 tools/pe_probe.py -s -r <dir>` — zero-dependency PE32/PE64 analyzer detecting commercial packers/protectors (Enigma Protector v1–v7+, UPX, VMProtect, Themida, ASPack, MPRESS, SteamStub) and section Shannon entropy.
  - `./build/urn-inspect <dir> [--check-missing] [--scan-dynamic] [--extract-icon out.ico]` — audits static, delay-load, and dynamic imports against Urn's registered PE64 and PE32 tables.
- **Runtime Torture Suite & TAS Capture:**
  - `DXVK_LOG_LEVEL=none ./build/urn-run --self-test` — runs 12 automated PE64 + PE32 ABI, stack-guard, SMC, SEH unwind, BoehmGC, Vulkan readback, and per-thread message-queue torture suites.
  - `./build/urn-run <dir> [--trace] [--record out.mp4] [--tas "wait 120; shot frame.png; quit"]` — deterministic input scripting, PNG backbuffer capture, and FFmpeg MP4 recording.
