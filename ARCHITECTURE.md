# Urn Architecture

**Urn** is a Wine-free, zero-container Windows game runner targeting **Linux (`x86_64`)** and **Android (`arm64-v8a`, `moe.shinon71.urn`)** with a **JoiPlay-style** UX (point at an unmodified Windows game folder, auto-detect metadata/icon, and play). Urn runs both **64-bit Windows Unity (IL2CPP & Mono)** games and **32-bit x86 Visual Novel (VN)** engines (KirikiriZ/KAG, EAGLS, Artemis, CatSystem2, etc.) inside a single 64-bit host process.

---

## 1. Core Philosophy (Why Not Wine?)

General-purpose Windows compatibility layers emulate an entire multi-process NT operating system: `wineserver`, system prefixes, `explorer.exe`, `services.exe`, WoW64 IPC, and decades of desktop shell plumbing.

Game engines—especially **Unity** (`UnityPlayer.dll` + `GameAssembly.dll` / `mono-2.0-bdwgc.dll`) and **VN engines** (`*.xp3`, `*.pfs`, `*.int`, `*.pak` + native plugin DLLs)—need a much smaller, deterministic surface forwarded directly to native Linux/Android libraries:
1. **One Host Core, Thin 64/32 ABI Adapters:** A single ABI-neutral 64-bit C++20 kernel, window/message manager, VFS, audio mixer, and media pipeline serves both PE64 and PE32 guests through thin boundary adapters.
2. **Real OS forwarding:** Win32, COM, DirectX, GDI/GDI+, Audio, Input, Networking, and Crypto forward directly to **POSIX**, **SDL3**, **DXVK-Native (Vulkan)**, **FFmpeg**, **OpenSSL (`libcrypto`)**, **FreeType2**, and **Cairo**.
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
│  LAYER 2 — Thin PE64 & PE32 Windows DLL / COM Surface                     │
│  • Hot-patchable RWX Win64 & Win32 API trampolines + synthetic PE exports │
│  • PE64 (`URN_MS_ABI`) & PE32 (`reg32_fwd` / `reg32_custom` + `lowmem32`) │
│  • Outer `*A` CP932/UTF-8 string conversion (`utf::ansi_to_utf8/utf16`)   │
│  • Guest-hooked `ntdll!ZwOpenFile` VFS bridge & `ShellExecute` chaining   │
├─────────────────────────────────────┬─────────────────────────────────────┤
│  LAYER 1 — ABI-Neutral Host OS & Media Core (Portable C++20)              │
│  • kernel/: ObjectTable, ThreadMgr, VM/heap, TLS/FLS, CS/SRW, NLS, timers │
│  • vfs/:    Case-insensitive VFS, file/NT handles, _game_overlay, registry│
│  • wm/:     WindowMgr, geometry/overlays, per-thread MsgQueue, SDL3 pump  │
│  • gpu/:    DXVK D3D11/DXGI & D3D9, D2D1, DDraw7, GDI32 (FT2), GDI+(Cairo)│
│  • audio/:  Pooled SDL3 AudioStream mixer (WASAPI, DSound, XAudio2, WinMM)│
│  • video/:  FFmpeg demux/decode/convert (Media Foundation, DShow, ACM)    │
│  • crypto/, net/, shell/: OpenSSL, POSIX Winsock/WinHTTP, Shell/OLE core  │
└──────────────┬──────────────────────┬───────────────────────┬─────────────┘
               │                      │                       │
      ┌────────▼────────┐    ┌────────▼────────┐     ┌────────▼────────┐
      │   DXVK-Native   │    │  SDL3 / Cairo   │     │ FFmpeg / OpenSSL│
      │ (d3d11/d3d9/vk) │    │  FreeType2 / GL │     │   POSIX / Net   │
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

### 4.2 Unified Kernel, Window Manager & Guest-Hooked VFS (`src/kernel/`, `src/wm/`, `src/vfs/`)
- **Kernel (`src/kernel/`):** Ref-counted `ObjectTable`, condition-variable wait bus (`WaitForSingleObject`, `WaitForMultipleObjects`, `MsgWaitForMultipleObjects[Ex]`), and `ThreadMgr` (with explicit 4 MB host stacks for Android Bionic).
- **Window & Message Manager (`src/wm/`):** Per-thread `HWND` message queues, synchronous cross-thread `SendMessage`, `PM_NOREMOVE`/`PM_REMOVE` `WM_PAINT` synthesis, `WS_OVERLAPPED` vs. `WS_POPUP` border/fullscreen management (`WM_SYSCOMMAND` `SC_MAXIMIZE`/`SC_RESTORE`), and thread-safe primary-thread presentation marshaling.
- **VFS, Guest-Hooked `ZwOpenFile` Bridge & Child-Exe Chaining (`src/vfs/`, `ntdll_fs.cpp`, `shell_ole.cpp`):** Case-insensitive path resolution, `_game_overlay/` copy-on-write redirection, persistent `registry.bin`, transparent extraction of virtualized DLLs/files (`memfd_create`) when in-process VFS bundlers detour `ntdll!ZwOpenFile`, and launcher $\rightarrow$ child `.exe` chaining via `ShellExecute*`.

### 4.3 Graphics & 2D Presentation (`src/gpu/`, `wow32_gdi32*.cpp`, `wow32_gdiplus*.cpp`)
- **DXGI / D3D11 (`dxvk_bridge.cpp`):** Generated 89-interface `URN_MS_ABI` $\leftrightarrow$ SysV COM bridge over `libdxvk_dxgi.so` + `libdxvk_d3d11.so` (SDL3 WSI), with backbuffer PNG capture (`--tas shot`) and FFmpeg MP4 recording (`--record`).
- **Direct3D 9 (`dxvk_d3d9_bridge.cpp`, `dxvk_d3d9_resources.cpp`):** Bridges 32-bit and 64-bit `d3d9.dll` to `libdxvk_d3d9.so` with `lowmem32` `LockRect` staging bounce buffers.
- **Direct2D, DirectDraw 7 & DrawDib (`wow32_d2d1*.cpp`, `wow32_ddraw7.cpp`, `wow32_gdi32_draw.cpp`):** SDL3-accelerated 32-bit `ID2D1RenderTarget`, `IDirectDraw7` / `IDirectDrawSurface7` primary/backbuffer blitting, and `msvfw32.dll` `DrawDibDraw` (16/24/32-bpp DIB presentation).
- **GDI32 & GDI+:** FreeType2 SFNT font aliasing, `OS/2` metrics, multi-bpp `BitBlt`/`StretchDIBits`/`GetGlyphOutline`, and Cairo 1.18-backed `gdiplus.dll`.

### 4.4 Audio, Video, Input, Networking & Crypto (`src/audio/`, `src/video/`, `src/win32/`)
- **Audio (`src/audio/`):** WASAPI (`IMMDeviceEnumerator`/`IAudioClient`), pooled single-device DirectSound (`IDirectSound8`), XAudio2 (`2.7`–`2.9`), WinMM (`waveOut*` / `mmio*`), and FFmpeg-backed `msacm32.dll` (`acmStreamConvert`).
- **Video (`src/video/`):** FFmpeg-backed Media Foundation (`IMFSourceReader` for 64-bit & 32-bit) and 32-bit DirectShow (`IGraphBuilder` / `IMediaControl` / `IVideoWindow`).
- **Input:** SDL3 keyboard/mouse `WM_*` + RawInput (`WM_INPUT`), `XInput` $\rightarrow$ `SDL_Gamepad` (inspired by [InputFusion](https://github.com/xan105/InputFusion)), `dinput8.dll` (`GUID_SysKeyboard` & `GUID_SysMouse`), `winmm` `joyGetPos[Ex]`, and decoupled Android virtual touch controls + PC mini-keyboard.
- **Networking & Crypto:** POSIX BSD sockets (`ws2_32.dll`, `wsock32.dll`), `getifaddrs` (`iphlpapi.dll`), and OpenSSL `libcrypto` X.509 & `BCrypt`/`Crypt*` (`crypt32.dll`, `bcrypt.dll`).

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
├── third_party/             # Git submodules (dxvk, SDL, FEX, box64)
└── src/
    ├── common/              # Logging, UTF-8/UTF-16/CP932 conversion, crash reports, perf
    ├── cpu/                 # ExecutionBackend (native x86_64 & FEX arm64), SEH64/32, thunks
    ├── pe/                  # PE32/PE64 parser, section mapper, relocations, .tls, .pdata
    ├── runtime/             # Runtime module loader, lowmem32, wow32_bridge, win32_types
    ├── kernel/              # Unified 32-bit-safe ObjectTable, wait bus, ThreadMgr
    ├── wm/                  # Unified WindowMgr, per-thread MsgQueue, SDL3 pump, icons/cursors
    ├── input/               # Unified live_input, scancode/VK/RawInput ring & touch injection
    ├── vfs/                 # Case-insensitive VFS, _game_overlay COW, SFNT font aliasing
    ├── audio/               # WASAPI, pooled DirectSound, XAudio2, WinMM & FFmpeg ACM -> SDL3
    ├── video/               # Media Foundation (64/32) & DirectShow -> FFmpeg
    ├── gpu/                 # DXVK-Native D3D11/DXGI/D3D9, D2D1, DDraw7, PNG/MP4 capture
    ├── generated/           # Auto-generated 89-interface DXVK COM vtables (dxvk_vtables_gen.cpp)
    ├── dlls/                # Thin PE64 + PE32 Windows DLL surfaces grouped by domain:
    │   ├── ntdll/           #   ntdll.dll (64/32) + guest-hooked ZwOpenFile VFS bridge
    │   ├── kernel32/        #   kernel32.dll / kernelbase.dll (64/32)
    │   ├── advapi_crypt/    #   advapi32.dll (64/32), crypt32.dll, bcrypt.dll (OpenSSL)
    │   ├── user32/          #   user32.dll (64/32/ANSI), imm32.dll, dwmapi.dll
    │   ├── gdi32/           #   gdi32.dll, msvfw32.dll DrawDib, opengl32.dll WGL
    │   ├── gdiplus/         #   gdiplus.dll (Cairo 1.18)
    │   ├── input/           #   dinput8.dll (unified 64/32), xinput (64/32), hid/setupapi
    │   ├── shell_ole/       #   shell32, shlwapi, ole32, oleaut32, comdlg32, comctl32
    │   ├── net/             #   ws2_32/wsock32 (64/32), iphlpapi, winhttp/wininet/secur32
    │   ├── sys/             #   version.dll, dbghelp.dll, imagehlp.dll (64/32)
    │   └── steam/           #   steam_api / SteamCondenser
    ├── scanner/             # JoiPlay-style engine/metadata/icon auto-detector
    ├── redist/              # On-demand redistributable helper
    ├── android/             # JNI bridge (liburn_android.so)
    └── tools/               # urn-run, urn-inspect, tas_driver, 12-suite --self-test
```

---

## 6. Roadmap

- [x] **Milestone 1 — Scanner, PE Probe & PE64/PE32 Loader:** Folder auto-detection, PE `.rsrc` icon extraction, `tools/pe_probe.py` packer/protector detector, PE32+/PE32 mapper, relocations, `.tls`, `.pdata`.
- [x] **Milestone 2 — Native Linux `x86_64` Unity Runtime:** Win64 TEB/PEB, BoehmGC suspension, Win64 SEH, 89-interface DXVK-Native D3D11/DXGI bridge, WASAPI/XAudio2, FFmpeg Media Foundation, OpenSSL crypto, POSIX sockets, RawInput + XInput, TAS + PNG/MP4 capture.
- [x] **Milestone 3 — Hybrid PE32 (`x86`) VN Runtime:** `< 2 GB` `lowmem32`, `CS=0x23 <-> CS=0x33` compat thunks, `FS:[0]` hardware SEH, Direct3D 9, Direct2D, DirectDraw 7, DrawDib, FreeType2 GDI32, Cairo GDI+, pooled DirectSound, ACM/WinMM, DirectInput8, DirectShow, CP932 Shift-JIS, and guest-hooked `ZwOpenFile` VFS bridge.
- [x] **Milestone 4 — Unified Host Kernel & Window Manager:** Consolidated PE64 and PE32 synchronization, threads, `HWND`s, and per-thread message queues onto `src/kernel/` and `src/wm/` verified by 12 automated torture suites (`--self-test`).
- [x] **Milestone 5 — Pluggable `FEX-Core` ARM64 Backend:** `urn::cpu::ExecutionBackend` (`NativeX86_64Backend` + `FexArm64Backend`) with compile-time C++20 Win64/Win32 marshalers and TSO atomics.
- [x] **Milestone 6 — Android (`arm64-v8a`) APK (`△` Experimental):** NDK cross-build + Gradle APK (`moe.shinon71.urn`) with `/sdcard/UrnGames/` scanner, landscape `UrnGameActivity`, Turnip/Adreno Vulkan WSI, and virtual touch controls.
- [x] **Milestone 7 — Domain-Grouped `src/dlls/` Layout & Core Unification:** Reorganized `src/win32/` into `src/runtime/`, `src/input/`, `src/generated/`, and per-DLL `src/dlls/<domain>/` folders with unified 64/32 `dinput8`, `advapi32`, `ntdll`, and `input_core` layers.
- [ ] **Milestone 8 — Broader Engine & Android Device Hardening:** Promote Android device compatibility (`△` $\rightarrow$ `◯`) and continue expanding VN/Unity plugin coverage.
