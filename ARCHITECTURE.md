# Urn Architecture

**Urn** is a Wine-free, zero-container Windows game runner targeting **Linux (`x86_64`)** and **Android (`arm64-v8a`, `moe.shinon71.urn`)** with a **JoiPlay-style** UX (point at an unmodified Windows game folder, auto-detect metadata/icon, and play). Urn runs both **64-bit Windows Unity (IL2CPP & Mono)** games and **32-bit x86 Visual Novel (VN)** engines (KirikiriZ/KAG, EAGLS, Artemis, CatSystem2, etc.) inside a single 64-bit host process.

---

## 1. Core Philosophy (Why Not Wine?)

General-purpose Windows compatibility layers emulate an entire multi-process NT operating system: `wineserver`, system prefixes, `explorer.exe`, `services.exe`, WoW64 IPC, and decades of desktop shell plumbing.

Game engines—especially **Unity** (`UnityPlayer.dll` + `GameAssembly.dll` / `mono-2.0-bdwgc.dll`) and **VN engines** (`*.xp3`, `*.pfs`, `*.int`, `*.pak` + native plugin DLLs)—need a much smaller, deterministic surface forwarded directly to native Linux/Android libraries:
1. **One Host Core, Thin 64/32 ABI Adapters (`src/ashes/`):** All Windows OS subsystems and thin 64/32 DLL adapters live together by domain under `src/ashes/<domain>/`, keeping the Urn engine lean at top-level `src/` (`pe/`, `cpu/`, `runtime/`, `common/`, `scanner/`, `redist/`, `tools/`, `android/`). Compile-time type-safe `Runtime::register_api_both` keeps 64-bit and 32-bit exports in lockstep by default.
2. **Real OS forwarding:** Win32, COM, DirectX, OpenGL, GDI/GDI+, Audio, Input, Networking, and Crypto forward directly to **POSIX**, **SDL3**, **DXVK-Native (Vulkan)**, **FAudio**, **FFmpeg**, **OpenSSL (`libcrypto`)**, **FreeType2**, and **Cairo**.
3. **Zero prefixes / zero containers:** Read-only game folders stay untouched; writes under `C:\Game\` route through a copy-on-write overlay (`<save_root>/_game_overlay/`), and `AppData` / `Documents` / `registry.bin` / `urn_latest.log` live under `<save_root>`.
4. **Deterministic diagnostics:** Every crash emits a self-contained report (`<save_root>/crashes/crash_*.txt`) with guest registers, opcode bytes, `.pdata` / `FS:[0]` unwind, host PIE symbols, and module maps; `tools/pe_probe.py` and `urn-inspect` audit binaries, packers/protectors, and static/delay-load/dynamic imports offline.
5. **100% Native Host GPU & OS Speed on Android:** DXVK-Native, SDL3, Vulkan drivers (Turnip/Adreno/Mali), FFmpeg, OpenSSL, FreeType2, Cairo, and POSIX I/O run as **native ARM64** code. Only guest x86_64/x86 PE instructions execute inside the embedded **FEX-Core** JIT, crossing into native ARM64 at the Win32/COM thunk boundary.

---

## 2. Three-Layer System Architecture

Urn enforces a strict top-down dependency flow (**Frontends $\rightarrow$ Thin 64/32 DLL Adapters $\rightarrow$ ABI-Neutral Host Core $\rightarrow$ Native Libraries**):

```text
┌───────────────────────────────────────────────────────────────────────────┐
│                 Unmodified Windows Game Folder (Read-Only)                │
│  PE64 Unity: Game.exe | UnityPlayer.dll | GameAssembly.dll | Plugins/     │
│  PE32 VN:    Game.exe | *.xp3 / *.pfs / *.int / *.pak | plugin/*.dll      │
└─────────────────────────────────────┬─────────────────────────────────────┘
                                      │
┌─────────────────────────────────────▼─────────────────────────────────────┐
│  LAYER 3 — Pluggable CPU Execution Backend (src/cpu/ExecutionBackend)     │
│  • NativeX86_64Backend: ARCH_SET_GS Win64 TEB, SYS_modify_ldt FS: TEB32,  │
│    CS=0x23 <-> CS=0x33 hardware thunks, .pdata & FS:[0] SEH, BoehmGC      │
│  • FexArm64Backend: Embedded FEX-Core x86_64/x86 JIT on Android arm64,    │
│    compile-time C++20 Win64/Win32 syscall marshalers, TSO atomics         │
├─────────────────────────────────────┬─────────────────────────────────────┤
│  LAYER 2 — Thin PE64 & PE32 Windows DLL / COM Surface (src/ashes/)        │
│  • Hot-patchable RWX Win64 & Win32 API trampolines + synthetic PE exports │
│  • `register_api_both` (Win64 + Win32 auto-bridge) & `reg32_custom`       │
│  • Outer `*A` CP932/UTF-8 string conversion (`utf::ansi_to_utf8/utf16`)   │
│  • Guest-hooked `ntdll!ZwOpenFile` VFS bridge & `ShellExecute` chaining   │
├─────────────────────────────────────┬─────────────────────────────────────┤
│  LAYER 1 — ABI-Neutral Host OS & Media Core (src/ashes/<domain>/)         │
│  • kernel/: ObjectTable, ThreadMgr, threadpool, VM/heap, TLS/FLS, CS/SRW  │
│  • vfs/:    RAM-cached COW VFS, file/NT handles, _game_overlay, registry  │
│  • wm/:     WindowMgr, geometry, phase-locked MsgQueue, SDL3 pump, user32 │
│  • gpu/:    DXVK D3D11/D3D9, GLES3 D3D9, WGL/GL 4.6, D2D1, DWrite, WIC,   │
│             DDraw7, GDI32 (FT2), GDI+ (Cairo), DXBC reflection            │
│  • audio/:  FAudio XAudio2/X3DAudio/XAPO, WASAPI, DSound, WinMM, ACM      │
│  • video/:  FFmpeg demux/decode/convert (Media Foundation, DShow)         │
│  • crypto/, net/, shell/, script/, steam/, sys/: OpenSSL, POSIX, Steam    │
└──────────────┬──────────────────────┬───────────────────────┬─────────────┘
               │                      │                       │
      ┌────────▼────────┐    ┌────────▼────────┐     ┌────────▼────────┐
      │   DXVK-Native   │    │ FAudio / SDL3   │     │ FFmpeg / OpenSSL│
      │ (d3d11/d3d9/vk) │    │ Cairo / FT2 /GL │     │   POSIX / Net   │
      └────────┬────────┘    └────────┬────────┘     └────────┬────────┘
               └──────────────────────┼───────────────────────┘
                                      ▼
         Linux Host:   Wayland / X11 + Vulkan (RADV / ANV / NVIDIA)
         Android Host: Kotlin Launcher + SurfaceView + Touch Overlay + Turnip
```

---

## 3. Core Design Pattern: Unified Host Core + Thin 64/32 Adapters

To support both 64-bit Unity games and 32-bit x86 VN engines without duplicating OS logic or drifting between bitnesses, every subsystem follows three rules:

1. **Single Source of Truth in Host Core:**
   - Kernel synchronization (`Event`, `Mutex`, `Semaphore`, `WaitableTimer`, `Thread` in `src/kernel/`), window/message queues (`HWND`, `ThreadMsgQueue`, `SendMessage`, `MsgWaitForMultipleObjects` in `src/wm/`), VFS/registry (`src/vfs/`), input state, audio streams, and media decoders are implemented **once** using ABI-neutral C++20 types.
   - All kernel handles (`ObjectTable`) and `HWND`s are allocated as compact 32-bit values (`< 2 GB`) so they pass lossless through both 64-bit `HANDLE`s and 32-bit `DWORD`s.
2. **Thin Side-by-Side 64-bit & 32-bit Marshaling:**
   - **PE64 (`URN_MS_ABI`):** Unpacks Win64 arguments/structs and calls the host core directly.
   - **PE32 (`wow32`):** Uses zero-boilerplate `reg32_fwd` whenever arguments are 32-bit scalars/handles, and uses `reg32_custom` **only** where pointer-width struct layouts (`MSG`, `WNDCLASSEX`, `SHELLEXECUTEINFO`) or `< 2 GB` `lowmem32` COM vtables require translation—calling the exact same host core function underneath.
3. **Boundary-Only ANSI (`*A`) Conversion:**
   - `*A` entry points convert CP932 (Shift-JIS) / UTF-8 strings once via `utf::ansi_to_utf8` or `utf::ansi_to_utf16` and immediately forward to the shared implementation.

---

## 4. Implemented Technical Subsystems

### 4.1 CPU Execution Backends, Hot-Patchable Thunks & SEH (`src/cpu/`)
- **`ExecutionBackend` Abstraction (`exec_backend.hpp`):** Isolates all CPU/ABI mechanics behind `NativeX86_64Backend` (Linux `x86_64`) and `FexArm64Backend` (Android `arm64-v8a` via `FEX-Core` with compile-time C++20 Win64/Win32 marshalers and TSO atomics).
- **Hot-Patchable Win64 & Win32 Stubs:** Both backends emit RWX guest-callable trampolines with clean detour boundaries (`lea rsp, [rsp+0]` on Win64; `5x NOP` + `mov edi, edi; push ebp; mov ebp, esp; pop ebp` on Win32) plus synthetic PE export directories so inline API hookers (MinHook, Detours, VFS bundlers) detour OS exports cleanly.
- **Win64 SEH & BoehmGC (`win64_ctx.cpp`, `win64_seh.cpp`):** `ARCH_SET_GS` TEB/PEB, `.pdata`/`.xdata` `RtlVirtualUnwind` / `RtlUnwindEx` / `STATUS_UNWIND_CONSOLIDATE`, `SIGRTMIN+5` thread suspension for Unity Mono BoehmGC, and 1 GHz `CLOCK_MONOTONIC` QPC.
- **Win32 `< 2 GB` Execution & SEH (`win32_ctx.cpp`, `win32_thunk.cpp`, `win32_seh.cpp`, `lowmem32.*`):** 64 KB-aligned `< 2 GB` `lowmem32` virtual memory/heaps, `SYS_modify_ldt` `FS:` `TEB32`, `CS=0x23 <-> CS=0x33` far transitions, async-signal-safe hardware fault $\rightarrow$ `KiUserExceptionDispatcher` `FS:[0]` SEH dispatch, and O(1) host-stack reclamation on non-local unwinds.

### 4.2 Unified Kernel, Window Manager & Guest-Hooked VFS (`src/ashes/{kernel,wm,vfs}/`)
- **Kernel (`src/ashes/kernel/`):** Ref-counted `ObjectTable`, condition-variable + SDL wake-hook wait bus (`WaitForSingleObject`, `WaitForMultipleObjects`, `MsgWaitForMultipleObjects[Ex]`), Vista Threadpool/IOCP, and `ThreadMgr` (with warm 32-bit thread pooling and explicit 4 MB host stacks for Android Bionic).
- **Window & Message Manager (`src/ashes/wm/`):** Per-thread `HWND` message queues, phase-locked `WM_TIMER` cadence, synchronous cross-thread `SendMessage`, real `CREATESTRUCT` on `WM_NCCREATE`/`WM_CREATE`, `PM_NOREMOVE`/`PM_REMOVE` `WM_PAINT` synthesis, Wayland focused-monitor borderless fullscreen, and primary-thread presentation marshaling.
- **VFS, Guest-Hooked `ZwOpenFile` Bridge & Child-Exe Chaining (`src/ashes/vfs/`, `src/ashes/shell/`):** Case-insensitive RAM-cached directory resolution (`game_root` + `_game_overlay/`), copy-on-write redirection, persistent `registry.bin`, `memfd_create` anonymous file mappings, transparent extraction of virtualized DLLs/files when in-process VFS bundlers detour `ntdll!ZwOpenFile`, and launcher $\rightarrow$ child `.exe` chaining via `ShellExecute*`.

### 4.3 Graphics & 2D Presentation (`src/ashes/gpu/`, `src/ashes/generated/`)
- **DXGI / D3D11 (`dxvk_bridge.cpp`, `d3dcompiler_reflect.cpp`):** Generated 89-interface `URN_MS_ABI` $\leftrightarrow$ SysV COM bridge over `libdxvk_dxgi.so` + `libdxvk_d3d11.so` (SDL3 WSI), DXBC shader reflection, backbuffer PNG capture (`--tas shot`), and FFmpeg MP4 recording (`--record`).
- **Direct3D 9 (`dxvk_d3d9_bridge.cpp`, `d3d9_gles3*.cpp`):** Bridges 32-bit and 64-bit `d3d9.dll` to `libdxvk_d3d9.so` with `lowmem32` `LockRect` staging bounce buffers, plus a state-cached native GLES 3.0 backend.
- **OpenGL 1.1–4.6 & WGL (`wgl_opengl.cpp`, `opengl_bridge_gen.cpp`):** Header-free generated 2,776-entry `URN_MS_ABI` bridge over `SDL_GL_*` with `wglCreateContextAttribsARB`, `wglChoosePixelFormatARB`, and `SwapBuffers` TAS capture.
- **Direct2D, DirectWrite, WIC, DirectDraw 7, GDI32 & GDI+:** SDL3-accelerated `ID2D1DeviceContext` + `StreamingSurface2D` SIMD swizzle, FreeType2 DirectWrite & GDI32 (`OS/2` metrics, `FT_Face` & glyph-advance caches), FFmpeg-backed 64/32-bit WIC, Cairo 1.18 `gdiplus.dll`, `IDirectDraw7`, and `msvfw32.dll` `DrawDibDraw`.

### 4.4 Audio, Video, Input, Networking & Crypto (`src/ashes/{audio,video,input,net,crypto,steam,sys}/`)
- **Audio (`src/ashes/audio/`):** **`third_party/FAudio`** (SDL3 platform) powering 64-bit and 32-bit XAudio2 (`2.7`–`2.9`), X3DAudio, and XAPO/XAPOFX; plus SDL3 WASAPI (`IMMDeviceEnumerator`/`IAudioClient`), persistent DirectSound (`IDirectSound8`), WinMM (`waveOut*` / `mmio*` / multimedia timers), and FFmpeg-backed `msacm32.dll`.
- **Video (`src/ashes/video/`):** FFmpeg-backed Media Foundation (`IMFSourceReader` for 64-bit & 32-bit) and 32-bit DirectShow (`IGraphBuilder` / `IMediaControl` / `IVideoWindow`).
- **Input (`src/ashes/input/`):** SDL3 keyboard/mouse `WM_*` + RawInput (`WM_INPUT`), `XInput` $\rightarrow$ `SDL_Gamepad` (inspired by [InputFusion](https://github.com/xan105/InputFusion)), 64/32-bit `dinput8.dll`, `winmm` `joyGetPos[Ex]`, and Android virtual touch controls.
- **Networking, Crypto, OpenMP & Steam (`src/ashes/{net,crypto,sys,steam}/`):** POSIX BSD sockets (`ws2_32.dll`, `wsock32.dll`), `getifaddrs` (`iphlpapi.dll`), OpenSSL `libcrypto` X.509 & CNG `BCrypt*`, OpenMP 2.0 (`vcomp140.dll`), and offline Steam Condenser (`steam_api*.dll` vtable + flat C API).

---

## 5. Repository Layout

```text
Urn/
├── README.md                # Support matrix, build instructions & CLI usage
├── ARCHITECTURE.md          # 3-layer architecture & unified 64/32 design (this file)
├── AGENTS.md                # Engineering principles & positive 64/32 workflow
├── docs/                    # Deep-dive specs (ABI/runtime, subsystems, FEX/Android)
├── tools/                   # Standalone Python utilities (pe_probe.py packer/PE triage)
├── scripts/                 # Build scripts (DXVK, FEX-Android, Android deps & APK, codegen)
├── android/                 # Android Studio / Gradle app (moe.shinon71.urn, Kotlin UI + touch)
├── third_party/             # Git submodules (dxvk, FAudio, SDL, FEX, box64)
└── src/
    ├── common/              # Logging, UTF-8/UTF-16/CP932 conversion, crash reports, perf/ADPF
    ├── cpu/                 # ExecutionBackend (native x86_64 & FEX arm64), SEH64/32, VEH, thunks
    ├── pe/                  # PE32/PE64 parser, 64KB-aligned mapper, relocations, .tls, .pdata
    ├── runtime/             # Runtime module loader, register_api_both, lowmem32, wow32_bridge
    ├── scanner/             # JoiPlay-style engine/metadata/icon auto-detector
    ├── redist/              # On-demand redistributable auto-bootstrapper
    ├── android/             # JNI bridge (liburn_android.so) + debug.urn.* ADB overrides
    ├── tools/               # urn-run, urn-inspect, tas_driver, 12-suite --self-test
    └── ashes/               # All Windows OS subsystems & 64/32 DLL implementations by domain:
        ├── kernel/          #   ntdll, kernel32/kernelbase, ObjectTable, threadpool, VM, powrprof
        ├── vfs/             #   RAM-cached COW VFS, file/NT I/O, _game_overlay, registry, fonts
        ├── wm/              #   WindowMgr, phase-locked MsgQueue, SDL3 pump, user32 (64/32/ANSI)
        ├── input/           #   Unified input core, dinput8 (64/32), xinput (64/32), hid, touch
        ├── gpu/             #   DXVK D3D11/D3D9, GLES3 D3D9, WGL/GL 4.6, D2D1, DWrite, WIC, GDI/GDI+
        ├── audio/           #   FAudio XAudio2/X3DAudio/XAPO, WASAPI, DirectSound, WinMM, ACM
        ├── video/           #   FFmpeg Media Foundation (64/32) & DirectShow
        ├── crypto/          #   OpenSSL crypt32, bcrypt (CNG), advapi32 crypto/reg (32-bit)
        ├── net/             #   POSIX ws2_32/wsock32 (64/32), iphlpapi, winhttp/wininet
        ├── shell/           #   shell32, shlwapi, shcore, comctl32, ole32, oleaut32, comdlg32, propsys
        ├── script/          #   QuickJS-NG JScript & MSFT TypeLib
        ├── steam/           #   Offline Steam Condenser (vtable + flat C API)
        ├── sys/             #   vcomp140 (OpenMP), version, dbghelp, msvcrt (32-bit), avrt
        └── generated/       #   Auto-generated DXVK (89 COM ifaces) & OpenGL (2,776 fns) bridges
```

---

## 6. Roadmap

- [x] **Milestone 1 — Scanner, PE Probe & PE64/PE32 Loader:** Folder auto-detection, PE `.rsrc` icon extraction, `tools/pe_probe.py` packer/protector detector, PE32+/PE32 mapper, relocations, `.tls`, `.pdata`.
- [x] **Milestone 2 — Native Linux `x86_64` Unity Runtime:** Win64 TEB/PEB, BoehmGC suspension, Win64 SEH, 89-interface DXVK-Native D3D11/DXGI bridge, WASAPI/XAudio2, FFmpeg Media Foundation, OpenSSL crypto, POSIX sockets, RawInput + XInput, TAS + PNG/MP4 capture.
- [x] **Milestone 3 — Hybrid PE32 (`x86`) VN Runtime:** `< 2 GB` `lowmem32`, `CS=0x23 <-> CS=0x33` compat thunks, `FS:[0]` hardware SEH, Direct3D 9, Direct2D, DirectDraw 7, DrawDib, FreeType2 GDI32, Cairo GDI+, pooled DirectSound, ACM/WinMM, DirectInput8, DirectShow, CP932 Shift-JIS, and guest-hooked `ZwOpenFile` VFS bridge.
- [x] **Milestone 4 — Unified Host Kernel & Window Manager:** Consolidated PE64 and PE32 synchronization, threads, `HWND`s, and per-thread message queues onto `src/kernel/` and `src/wm/` verified by 12 automated torture suites (`--self-test`).
- [x] **Milestone 5 — Pluggable `FEX-Core` ARM64 Backend:** `urn::cpu::ExecutionBackend` (`NativeX86_64Backend` + `FexArm64Backend`) with compile-time C++20 Win64/Win32 marshalers and TSO atomics.
- [x] **Milestone 6 — Android (`arm64-v8a`) APK (`△` Experimental):** NDK cross-build + Gradle APK (`moe.shinon71.urn`) with `/sdcard/UrnGames/` scanner, landscape `UrnGameActivity`, Turnip/Adreno Vulkan WSI, and virtual touch controls.
- [x] **Milestone 7 — `src/ashes/` Domain Unification, `register_api_both`, FAudio, OpenGL 4.6, CoreCLR/VEH & ADPF:** Consolidated all Windows OS/DLL code under `src/ashes/<domain>/` with compile-time `register_api_both` verified against MIT `Win32Metadata` (`tools/verify_abi_winmd.py`), forwarded 64/32-bit XAudio2/X3DAudio/XAPO to `third_party/FAudio`, added a 2,776-entry OpenGL 1.1–4.6 WGL bridge, Win64 VEH + JIT unwind tables, CoreCLR/.NET 8 VM/XState/CNG support, RAM-cached VFS, and Android ADPF + Deep Wait/Frame-Strip telemetry.
- [ ] **Milestone 8 — Broader Engine & Android Device Hardening:** Promote Android device compatibility (`△` $\rightarrow$ `◯`), resolve mobile GPU HDR shader quirks, and continue expanding modern 64-bit (.NET/DX11/OpenGL) and 32-bit coverage.
