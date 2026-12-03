# Urn Architecture

**Urn** is a Wine-free, zero-container Windows game runner developed on **Linux Desktop (`x86_64`)** and targeting **Android (`arm64-v8a`)** with a **JoiPlay-style** UX (point at an unmodified game folder, auto-detect metadata/icon, and play). Urn runs both **64-bit Windows Unity (IL2CPP & Mono)** games and **32-bit x86 Visual Novel (VN)** engines (KirikiriZ/KAG, Artemis, CatSystem2, etc.) inside a single 64-bit host process.

---

## 1. Core Philosophy (Why Not Wine?)

General-purpose Windows compatibility layers emulate an entire multi-process NT operating system: `wineserver`, registry hives, `explorer.exe`, `services.exe`, WoW64, and decades of desktop shell plumbing.

Game engines—especially **Unity** (`UnityPlayer.dll` + `GameAssembly.dll` / `mono-2.0-bdwgc.dll`) and **VN engines** (`*.xp3`, `*.pfs`, `*.int` + native plugin DLLs)—need a much smaller, deterministic surface forwarded directly to native Linux/Android libraries:
1. A user-space **PE32+ (64-bit) & PE32 (32-bit x86) loader** (sections, base relocations, static `.tls`, `.pdata`/`.xdata` or `FS:[0]` SEH, IAT/delay-load/export binding).
2. **Real OS forwarding** across modular Win32/COM/Media subsystems backed by **POSIX**, **SDL3**, **DXVK-Native (Vulkan)**, **FFmpeg**, **OpenSSL (`libcrypto`)**, **FreeType2**, and **Cairo**.
3. **Zero prefixes / zero containers:** Read-only game folders stay untouched; all writes under `C:\Game\` route through a copy-on-write overlay (`<save_root>/_game_overlay/`), and `AppData` / `Documents` / `HKCU` registry / `urn_latest.log` live under `<save_root>`.
4. **Deterministic diagnostics:** Every crash or unimplemented call emits a self-contained report (`<save_root>/crashes/crash_*.txt`) with registers, opcode bytes, `.pdata` stack unwind, host PIE `dladdr` symbols, loaded module map, and log tail; `urn-inspect --check-missing --scan-dynamic` audits the complete static + delay-load + dynamic import surface of both PE64 and PE32 games without booting them.
5. **Native host GPU & OS speed on Android:** DXVK-Native, SDL3, Vulkan drivers (Turnip/Adreno/Mali), FFmpeg, OpenSSL, FreeType2, Cairo, and POSIX I/O compile to **100% native ARM64**. Only guest x86_64/x86 PE instructions execute inside the embedded CPU JIT (**FEX-Core**), crossing immediately into native ARM64 at the Win32/COM thunk boundary.

---

## 2. High-Level System Diagram

```
┌───────────────────────────────────────────────────────────────────────────┐
│                 Unmodified Windows Game Folder (JoiPlay UX)               │
│  PE64 Unity: Game.exe | UnityPlayer.dll | GameAssembly.dll | Plugins/     │
│  PE32 VN:    Game.exe | *.xp3 / *.pfs / *.int | plugin/*.dll              │
└─────────────────────────────────────┬─────────────────────────────────────┘
                                      │
┌─────────────────────────────────────▼─────────────────────────────────────┐
│                          URN RUNTIME (C++20 / Meson)                      │
│                                                                           │
│  ┌──────────────────────────┐    ┌─────────────────────────────────────┐  │
│  │ 1. Game Scanner & Audit  │    │ 2. VFS, Copy-on-Write Overlay, Reg  │  │
│  │ • Unity & VN detector    │    │ • C:\Game\ (RO) + _game_overlay/    │  │
│  │ • PE .rsrc Icon extractor│    │ • AppData\*  -> <save_root>/*       │  │
│  │ • Static + Delay-Load +  │    │ • HKCU\*     -> <save_root>/reg.bin │  │
│  │   Dynamic import auditor │    │ • C:\Windows\Fonts -> SFNT-aliased  │  │
│  │   (PE64 & PE32 WoW32)    │    │   host TTFs + embedded memory fonts │  │
│  └──────────────────────────┘    └─────────────────────────────────────┘  │
│                                                                           │
│  ┌─────────────────────────────────────────────────────────────────────┐  │
│  │ 3. Hybrid PE64 / PE32 Loader, Contexts, SEH & Crash Reporter        │  │
│  │ • PE64: ARCH_SET_GS TEB/PEB, .pdata/.xdata SEH, BoehmGC SIGRTMIN+5  │  │
│  │ • PE32: <2GB lowmem32 heap/pages, SYS_modify_ldt FS: TEB32,         │  │
│  │         hardware CS=0x23 <-> CS=0x33 thunks, FS:[0] SEH + RtlUnwind │  │
│  └──────────────────────────────────┬──────────────────────────────────┘  │
│                                     │                                     │
│  ┌──────────────────────────────────▼──────────────────────────────────┐  │
│  │ 4. Modular Win32, COM, Graphics, Audio, Video, Crypto & Net Layer   │  │
│  │ • Core: kernel32 / ntdll / advapi32 / shell32 / ole32 / oleaut32    │  │
│  │ • UI/Input: user32 / imm32 / dwmapi / xinput / dinput8 -> SDL3      │  │
│  │ • 2D/Fonts: gdi32 (FreeType2 OS/2 metrics) / gdiplus (Cairo 1.18)   │  │
│  │ • GPU: DXGI/D3D11 (89 COM ifaces) & D3D9 -> DXVK-Native; D2D1->SDL3 │  │
│  │ • Audio: WASAPI & DirectSound (DMA pull-ring) & WinMM -> SDL3       │  │
│  │ • Video: Media Foundation & DirectShow FilterGraph -> FFmpeg        │  │
│  │ • Net/Crypto: ws2_32 & iphlpapi -> POSIX; crypt32 -> OpenSSL        │  │
│  └───────────┬──────────────────────┬───────────────────────┬──────────┘  │
└──────────────┼──────────────────────┼───────────────────────┼─────────────┘
               │                      │                       │
      ┌────────▼────────┐    ┌────────▼────────┐     ┌────────▼────────┐
      │   DXVK-Native   │    │  SDL3 / Cairo   │     │ FFmpeg / OpenSSL│
      │ (d3d11/d3d9/vk) │    │  FreeType2 / GL │     │   POSIX / Net   │
      └────────┬────────┘    └────────┬────────┘     └────────┬────────┘
               └──────────────────────┼───────────────────────┘
                                      ▼
         Linux Host:   Wayland / X11 + Vulkan (RADV / ANV / NVIDIA)
         Android Host: Kotlin Compose Launcher + SurfaceView + Turnip/Vulkan
```

---

## 3. Implemented Technical Subsystems

### 3.1 PE64 Execution, Win64 SEH & BoehmGC (`src/cpu/win64_*`, `src/win32/k32_gc_ctx.cpp`)
- **TEB/PEB & TLS/FLS:** Every guest thread receives a Win64 `TEB` bound via `arch_prctl(ARCH_SET_GS)` with real `pthread_getattr_np` stack bounds, static `.tls` slots, `DLL_THREAD_ATTACH`/`DETACH` dispatch (respecting `DisableThreadLibraryCalls`), and idempotent `on_current_thread_exit(DWORD)` running FLS destructors and handle signaling.
- **Win64 `.pdata`/`.xdata` SEH:** Full `RtlVirtualUnwind`, `RtlUnwindEx`, `RtlRestoreContext`, `RaiseException`, `STATUS_UNWIND_CONSOLIDATE`, and `SehBridgeFrame` linking across nested host calls so MSVC `__CxxFrameHandler3/4` handles C++ and IL2CPP C# `try`/`catch`/`throw;` natively.
- **BoehmGC Stop-the-World:** `SuspendThread`/`GetThreadContext`/`ResumeThread` via `pthread_sigqueue(SIGRTMIN+5)` + `.pdata` `RtlCaptureStackBackTrace`.
- **Clock Sync:** `QueryPerformanceFrequency`/`QueryPerformanceCounter` use `1,000,000,000 Hz` (`CLOCK_MONOTONIC` ns), matching DXVK-Native's `DXGI_FRAME_STATISTICS::SyncQPCTime` directly via vDSO.

### 3.2 Hybrid PE32 (32-bit x86) Execution inside 64-bit Host (`src/cpu/win32_*`, `src/win32/lowmem32.*`, `src/win32/wow32_*`)
- **Low-4GB Memory & Handles:** `lowmem32` keeps all PE32 images, stacks, heap allocations (`HeapAlloc`/`LocalAlloc`/`GlobalAlloc`/`CoTaskMemAlloc`), strings, and COM proxies strictly `< 2 GB`; 64-bit host handles map through `wrap_h32` / `unwrap_h32`.
- **Hardware Compatibility Mode (`CS=0x23 <-> CS=0x33`):** `win32_thunk.cpp` switches cleanly between 64-bit host and 32-bit guest via `lretq`/`lcall`, preserving callee-saved registers, restoring `FS_BASE` (`wrfsbase` / `arch_prctl`), and tracking nested guest$\rightarrow$host$\rightarrow$guest call chains (`Wow32CallChain`) across non-local SEH unwinds.
- **32-bit `FS:[0]` SEH (`src/cpu/win32_seh.cpp`):** Allocates LDT selectors via `SYS_modify_ldt` for per-thread `Win32TEB`, dispatches `RaiseException` / `RtlUnwind` across `FS:[0]` exception chains with `ExceptionFlags` preservation and `NestedHandler` sentinels.

### 3.3 Graphics (`src/gpu/`)
- **DXGI / D3D11 (`dxvk_bridge.cpp`, `dxvk_vtables_gen.cpp`):** `scripts/gen_dxvk_bridge.py` generates an 89-interface `ms_abi` $\leftrightarrow$ SysV COM bridge over `libdxvk_dxgi.so` + `libdxvk_d3d11.so` (SDL3 WSI), upgrading generic `ID3D11Resource` proxies via `GetType()`, translating `HWND` $\leftrightarrow$ `SDL_Window*` and `wchar_t` $\leftrightarrow$ `char16_t`, with staging-texture PNG screenshots, FFmpeg MP4 recording (`--record`), and `--tas` input scripting.
- **Direct3D 9 (`dxvk_d3d9_bridge.cpp`):** Bridges 32-bit and 64-bit `d3d9.dll` directly to `libdxvk_d3d9.so` (SDL3 WSI), translating 56-byte `D3DPRESENT_PARAMETERS32` $\leftrightarrow$ 64-byte DXVK structs and bouncing `> 4 GB` `LockRect`/`UnlockRect` staging pointers into `lowmem32` for 32-bit guests.
- **Direct2D / DXGI 32-bit (`wow32_d2d1.cpp`):** Hardware-accelerated SDL3 2D renderer with offscreen `ID2D1Bitmap` compositing, clip stacks, `SDL_LOGICAL_PRESENTATION_LETTERBOX`, fullscreen toggles, and 32-bit `--tas` screenshot capture.

### 3.4 Typography, 2D Drawing, Audio, Video, Networking & Crypto
- **Fonts & GDI32 (`src/vfs/font_alias.cpp`, `src/win32/wow32_gdi32.cpp`):** SFNT host font aliasing into `_windows/Fonts/`, `AddFontMemResourceEx`/`AddFontResourceExW` loading embedded game fonts via FreeType2, localized UTF-16BE SFNT `name`-table + `OS/2.usWeightClass` font matching, and true Win32 GDI vertical metrics (`OS/2.usWinAscent`/`usWinDescent`, signed `lfHeight` semantics, and exact 216-byte `OUTLINETEXTMETRICW`).
- **GDI+ (`src/win32/wow32_gdiplus.cpp`):** Backed by Cairo 1.18.6 surfaces, contexts, transforms, pens, brushes, paths, regions, and text.
- **Audio (`src/audio/wasapi_sdl.cpp`, `src/audio/dsound_sdl.cpp`):** WASAPI COM (`IMMDeviceEnumerator`/`IAudioClient`/`IAudioRenderClient`) and DirectSound (SDL3 pull-callback DMA ring buffer with stereo pan & dB attenuation) feeding `SDL_AudioStream`.
- **Video (`src/video/mf_*`, `src/video/dshow_ffmpeg.cpp`):** In-process FFmpeg (`libavformat`/`libavcodec`/`libswscale`/`libswresample`) powering both Media Foundation (`IMFSourceReader`) and 32-bit DirectShow (`CLSID_FilterGraph`).
- **Networking & Crypto (`src/win32/ws2_net.cpp`, `src/win32/iphlpapi_posix.cpp`, `src/win32/crypt32_openssl.cpp`):** Real POSIX BSD sockets (`AF_INET6` translation, `URN_OFFLINE=1` opt-out), POSIX `getifaddrs` (`GetAdaptersAddresses`, `if_nametoindex`), and OpenSSL `libcrypto` X.509 certificate verification + `EVP_MD_CTX` hashing.
- **Windowing & Input (`src/win32/user32_*`, `wow32_user32.cpp`, `sdl_icon_cursor.*`, `xinput_sdl.cpp`, `wow32_dinput.cpp`):** Real `SDL_WaitEventTimeout` message loop, `WM_INPUT` RawInput, `SDL_StartTextInput` + `WM_CHAR` + `ToUnicodeEx`, PE `.rsrc` icons (`SDL_SetWindowIcon`), focus-scoped system cursors, and XInput $\rightarrow$ `SDL_Gamepad` (inspired by [InputFusion](https://github.com/xan105/InputFusion)).

---

## 4. Repository Layout

```text
Urn/
├── README.md                # Quick start & CLI usage
├── ARCHITECTURE.md          # This document
├── TODO.md                  # Exhaustive PE64 & PE32 Win32 API completion checklist
├── AGENTS.md                # Engineering & iteration guidelines
├── meson.build              # Root Meson C++20 build definition
├── meson_options.txt        # Build options
├── scripts/
│   ├── build-dxvk.sh        # Builds third_party/dxvk as host DXVK-Native .so
│   └── gen_dxvk_bridge.py   # Generates 89-interface DXGI/D3D11 COM bridge
├── third_party/             # Git submodules (dxvk, SDL, FEX, box64)
└── src/
    ├── common/              # log, utf (UTF-8 <-> UTF-16), crash_report
    ├── scanner/             # JoiPlay-style folder detector, GGM parser, PE icon extractor
    ├── vfs/                 # Case-insensitive VFS, _game_overlay COW, SFNT font aliaser
    ├── pe/                  # PE32/PE32+ parser, mmap mapper, relocator, .tls, .pdata
    ├── cpu/                 # Win64 TEB/SEH (gs:) + Win32 compat thunks/LDT/FS:[0] SEH
    ├── win32/               # Modular Win32 shims (k32_*, ntdll_fs, advapi32_reg,
    │                        #   crypt32_openssl, ws2_net, iphlpapi_posix, shell_ole,
    │                        #   user32_*, sdl_icon_cursor, xinput_sdl, lowmem32,
    │                        #   wow32_{bridge,k32,user32,gdi32,gdiplus,dinput,ole})
    ├── gpu/                 # DXVK-Native D3D11/D3D9 bridges, wow32_d2d1, PNG/MP4 capture
    ├── audio/               # WASAPI & DirectSound -> SDL3 AudioStream
    ├── video/               # Media Foundation & DirectShow -> FFmpeg
    └── tools/               # urn-inspect (PE64/PE32 import auditor), urn-run, tas_driver
```

---

## 5. Roadmap

- [x] **Milestone 1 — Scanner & PE64 Loader:** Folder auto-detection, PE `.rsrc` icon extraction, PE32+ mapper, relocations, `.tls`, `.pdata`, delay-load + dynamic import auditing.
- [x] **Milestone 2 — Native Linux x86_64 Unity Runtime:** Win64 TEB/PEB (`ARCH_SET_GS`), BoehmGC `SIGRTMIN+5` suspension, Win64 SEH (`STATUS_UNWIND_CONSOLIDATE`), 89-interface DXVK-Native D3D11/DXGI bridge, WASAPI audio, FFmpeg Media Foundation, OpenSSL crypto, POSIX sockets, RawInput + XInput, SFNT font aliasing, TAS + PNG/MP4 capture.
- [x] **Milestone 3 — Hybrid PE32 (32-bit x86) & VN Engine Runtime:** Low-4GB allocator (`lowmem32`), `CS=0x23 <-> CS=0x33` hardware compat thunks, `SYS_modify_ldt` `FS:` TEB32, 32-bit `FS:[0]` SEH, copy-on-write `_game_overlay/`, FreeType2 OS/2 GDI32, Cairo GDI+, DirectSound SDL3 DMA, Direct2D $\rightarrow$ SDL3, DXVK-Native D3D9, DirectShow FFmpeg, PE32 `urn-inspect` auditing.
- [ ] **Milestone 4 — 100% Static Win32 Surface Sweep (see `TODO.md`):** Implement every remaining PE64 (174) and PE32 (302) imported API faithfully against POSIX/SDL3/Cairo/FFmpeg/OpenSSL before branching onto Android, achieving `0 MISSING` in `urn-inspect --check-missing` across both 64-bit Unity and 32-bit VN reference suites.
- [ ] **Milestone 5 — Pluggable CPU Execution Backend (`FEX-Core`):** Abstract PE64/PE32 guest execution behind `urn::cpu::ExecutionBackend` (`NativeX86_64Backend` vs `FexArm64Backend`) so guest x86_64/x86 instructions run under `FEX-Core` while all Win32/COM/DXVK/SDL3/Cairo/FFmpeg calls stay 100% native ARM64.
- [ ] **Milestone 6 — Android APK (`arm64-v8a`, JoiPlay-Style Launcher):** Cross-compile Urn + DXVK-Native + SDL3 + FFmpeg + OpenSSL + FreeType2 + Cairo + FEXCore via Android NDK and wrap in a Kotlin Jetpack Compose launcher with folder picker, icon grid, save manager, and customizable touch controls.
