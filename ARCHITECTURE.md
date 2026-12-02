# Urn Architecture

**Urn** is a Wine-free, zero-container Windows game runner targeting **Linux Desktop (`x86_64`)** for rapid development and **Android (`arm64-v8a`)** for JoiPlay-style "point at a game folder and play" execution—starting with **Unity (IL2CPP & Mono)** and designed to expand cleanly to **Visual Novel (VN) engines** (Kirikiri Z/2, Artemis, CatSystem2, Siglus, BGI, LucaSystem, etc.).

---

## 1. Core Philosophy (Why Not Wine?)

General-purpose Windows compatibility layers emulate an entire multi-process NT operating system: `wineserver`, registry hives, `explorer.exe`, `services.exe`, WoW64, and decades of undocumented Win32/GDI quirks. Debugging game failures often devolves into swapping Wine builds and toggling opaque environment flags.

Game engines—especially **Unity** (`UnityPlayer.dll` + `GameAssembly.dll` / `mono-2.0-bdwgc.dll`) and **VN engines**—need a much smaller, deterministic surface:
1. A user-space **PE/COFF image loader** (sections, base relocations, static `.tls`, `.pdata`/`.xdata` SEH unwind tables, IAT/export binding).
2. Modular **Win32 user-space primitives** (virtual memory, threads, futex-backed `SRWLock`/`CriticalSection`/`WaitOnAddress`, UTF-16 case-insensitive VFS, persistent virtual registry, timers, FLS/TLS, SEH).
3. **Window & input** (`HWND` message loop, `WM_INPUT` RawInput keyboard & relative mouse, `XInput` gamepad, cursor lock, touch overlay).
4. **Direct3D 11 / Direct3D 9 / DXGI** $\rightarrow$ bridged directly to **DXVK-Native** over Vulkan.
5. **Audio** (`WASAPI` / `WinMM`) $\rightarrow$ piped straight into **SDL3 Audio**.

By implementing a single-process Micro-PE runtime:
- **Zero prefixes / zero containers:** No multi-gigabyte `C:\windows` directory per game. Virtual paths map in memory to the read-only game folder and an isolated per-game save folder.
- **Deterministic debugging:** Every unimplemented Win32 call, fatal signal, or unhandled Win64 exception generates a self-contained crash report (`crash_*.txt`) with registers, opcode bytes, a 32-frame `.pdata` unwound guest stack trace, host `dladdr` symbols, module map, and log ring buffer.
- **Native host GPU & OS speed on Android:** DXVK-Native, SDL3, Vulkan drivers (Turnip/Adreno/Mali), audio mixing, and file I/O compile to **100% native ARM64**. Only guest x86_64/x86 PE instructions execute inside the embedded CPU JIT (**FEX-Core**), crossing into native ARM64 immediately at the Win32/COM thunk boundary.

---

## 2. Typical Unity Windows Binary Layout

Empirically, modern 64-bit Unity IL2CPP & Mono builds share a compact, uniform binary footprint (~550 unique static OS imports across ~20 standard DLLs):

| Binary | Role | OS Surface | Notes |
| :--- | :--- | :--- | :--- |
| `<Game>.exe` | Thin bootstrapper | `kernel32.dll`, `UnityPlayer.dll` | ~70 CRT imports + calls `UnityMain`/`UnityMain2`. |
| `UnityPlayer.dll` | C++ Engine (~30 MB) | ~19 static DLLs (~500 funcs) + dynamic `LoadLibrary` (`d3d11`, `dxgi`, `vulkan-1`, `xinput1_4`, `mmdevapi`, `ntdll`) | Core engine, Job System, PhysX, Burst loader, graphics/audio/input backends. |
| `baselib.dll` | Unity low-level sync/IO | `kernel32.dll`, `ws2_32.dll` | Futex/atomic waits (`WaitOnAddress`), LLIO, sockets. |
| `GameAssembly.dll` / `mono-2.0-bdwgc.dll` | IL2CPP C++ or Mono VM | `baselib`, `kernel32`, `user32`, `advapi32`, `ws2_32`, `ole32`, `shell32` | Uses BoehmGC (stack scanning + `SuspendThread`/`GetThreadContext`) and Win64 SEH for C# `try`/`catch`. |
| `lib_burst_generated.dll` | Burst SIMD kernels | **0 OS imports** | Pure SIMD compute code. |
| `Plugins/x86_64/*.dll` | Middleware (Live2D, Obi, etc.) | `kernel32.dll` | Runs unmodified through the same PE loader. |

---

## 3. High-Level System Diagram

```
┌───────────────────────────────────────────────────────────────────────────┐
│                 Unmodified Windows Game Folder (JoiPlay UX)               │
│   Game.exe | UnityPlayer.dll | GameAssembly.dll / Mono | *_Data/ | *.dll  │
└─────────────────────────────────────┬─────────────────────────────────────┘
                                      │
┌─────────────────────────────────────▼─────────────────────────────────────┐
│                          URN RUNTIME (C++20 / Meson)                      │
│                                                                           │
│  ┌──────────────────────────┐    ┌─────────────────────────────────────┐  │
│  │ 1. Game Scanner / Meta   │    │ 2. VFS, Persistent Registry & Fonts │  │
│  │ • Engine detector        │    │ • C:\Game\   -> <game_root> (RO)    │  │
│  │   (Unity IL2CPP/Mono,    │    │ • AppData\*  -> <save_root>/*       │  │
│  │    Kirikiri, Artemis...) │    │ • HKCU\*     -> <save_root>/reg.bin │  │
│  │ • PE .rsrc Icon extractor│    │ • C:\Windows\Fonts -> SFNT-aliased  │  │
│  │ • app.info / GGM parser  │    │   host TTFs ("Arial", "Meiryo", ...)│  │
│  └──────────────────────────┘    └─────────────────────────────────────┘  │
│                                                                           │
│  ┌─────────────────────────────────────────────────────────────────────┐  │
│  │ 3. PE32+ Loader, Win64 Context, SEH & Crash Reporter                │  │
│  │ • Section mmap, relocations, static .tls, FLS destructors           │  │
│  │ • Win64 TEB (gs:[0x30]) & PEB (gs:[0x60]) + BoehmGC SIGRTMIN+5 ctx  │  │
│  │ • .pdata/.xdata RtlVirtualUnwind, RtlUnwindEx, STATUS_UNWIND_CONSOL │  │
│  │ • Full crash dump writer (registers, 32-frame unwind, log ring)     │  │
│  └──────────────────────────────────┬──────────────────────────────────┘  │
│                                     │                                     │
│  ┌──────────────────────────────────▼──────────────────────────────────┐  │
│  │ 4. CPU Execution & ABI Thunk Layer (`src/cpu/`)                     │  │
│  │ • Linux x86_64: Direct native CPU (`ARCH_SET_GS` + `ms_abi` thunks) │  │
│  │ • Android ARM64 (Planned): Embedded FEX-Core JIT with native ARM64  │  │
│  │   host-thunks at the Win32 & COM ABI boundary                       │  │
│  └──────────────────────────────────┬──────────────────────────────────┘  │
│                                     │                                     │
│  ┌──────────────────────────────────▼──────────────────────────────────┐  │
│  │ 5. Modular Win32, COM & Media Subsystems                            │  │
│  │ • kernel32 / ntdll (mem, futex sync, OVERLAPPED IO, NtQueryDirFile) │  │
│  │ • user32 / imm32 / dwmapi / xinput (SDL3 window, RawInput, gamepad) │  │
│  │ • Auto-generated 89-interface DXGI/D3D11 COM bridge -> DXVK-Native  │  │
│  │ • WASAPI COM (IMMDeviceEnumerator/IAudioClient) -> SDL3 AudioStream │  │
│  │ • Built-in D3D11 staging PNG capture & `--tas` virtual input driver │  │
│  └───────────┬──────────────────────┬───────────────────────┬──────────┘  │
└──────────────┼──────────────────────┼───────────────────────┼─────────────┘
               │                      │                       │
      ┌────────▼────────┐    ┌────────▼────────┐     ┌────────▼────────┐
      │   DXVK-Native   │    │   SDL3 Audio    │     │   SDL3 Window   │
      │ (d3d11/d3d9/vk) │    │  (S16/F32 PCM)  │     │ + Input/Capture │
      └────────┬────────┘    └────────┬────────┘     └────────┬────────┘
               └──────────────────────┼───────────────────────┘
                                      ▼
         Linux Host:   Wayland / X11 + Vulkan (RADV / ANV / NVIDIA)
         Android Host: Kotlin Compose Library UI + SurfaceView + Turnip/Vulkan
```

---

## 4. Implemented Technical Solutions

### 4.1 Calling Convention & Auto-Generated 89-Interface DXVK COM Bridge
- Guest PE64 code uses Win64 `ms_abi` and 2-byte UTF-16 `char16_t` (`WCHAR`), while Linux/Android host libraries (`libdxvk_d3d11.so`, `libdxvk_dxgi.so`, `libSDL3.so`) use System V / AAPCS64 and 4-byte `wchar_t`.
- `scripts/gen_dxvk_bridge.py` parses DXVK-Native's widl COM headers (`dxgi1_6.h`, `d3d11_4.h`) and generates `src/gpu/dxvk_vtables_gen.cpp` covering **89 DXGI & D3D11 COM interfaces**:
  - Wraps/unwraps single COM pointers and COM pointer arrays (`OMSetRenderTargets`, `IASetVertexBuffers`, `PSSetShaderResources`, `VSSetConstantBuffers1`, etc.) via `GuestComProxy` (`0x434F4D50` magic).
  - Translates Win32 `HWND` $\leftrightarrow$ `SDL_Window*` for DXVK-Native's SDL3 WSI (`CreateSwapChain`, `CreateSwapChainForHwnd`, `MakeWindowAssociation`).
  - Converts 4-byte host `wchar_t` $\rightarrow$ 2-byte guest `char16_t` for the 6 DXGI descriptor structs (`DXGI_ADAPTER_DESC*`, `DXGI_OUTPUT_DESC*`).
  - Supplies a real pre-signaled Win32 event for `IDXGISwapChain2::GetFrameLatencyWaitableObject`, tracks live swapchain dimensions for resolution-independent mouse scaling, and provides frame pacing (`URN_FPS`, default 60) plus D3D11 staging-texture PNG screenshots.

### 4.2 Win64 TEB/PEB, Static TLS, FLS Destructors & BoehmGC Suspension
- On Linux `x86_64`, every guest thread gets a Win64 `TEB` bound via `arch_prctl(ARCH_SET_GS)` with accurate `pthread_getattr_np` stack bounds (`StackBase` / `StackLimit`) and per-module `.tls` blocks (`gs:[0x58]`).
- All guest threads are created `PTHREAD_CREATE_DETACHED` and wrapped in an RAII `ExitGuard` that invokes registered `FlsAlloc` thread-exit callbacks (IL2CPP thread detach) and signals the thread handle even when exiting via `ExitThread` / `FreeLibraryAndExitThread`.
- BoehmGC `SuspendThread` / `GetThreadContext` / `ResumeThread` uses `pthread_sigqueue(SIGRTMIN+5)` with an async-signal-safe `sival_ptr` payload to snapshot `ucontext_t` into a Win64 `CONTEXT` without colliding with driver/SDL signals.

### 4.3 Win64 `.pdata`/`.xdata` SEH Exception Handling
- `src/cpu/win64_seh.cpp` implements `RtlVirtualUnwind`, `RtlUnwindEx`, `RtlRestoreContext`, and `RaiseException` with full `UWOP_*` prolog reversal, `UNW_FLAG_CHAININFO` chaining, `EstablisherFrame` calculation, and MSVC's **`STATUS_UNWIND_CONSOLIDATE` (`0x80000029`)** catch-block consolidation callback protocol—allowing `GameAssembly.dll`'s own `__CxxFrameHandler3/4` to handle all C++ and IL2CPP C# `try`/`catch`/`finally` blocks natively.

### 4.4 SFNT TrueType Font Aliasing (Zero Copyrighted Fonts)
- Unity's built-in default font (`Library/unity default resources` `Arial.ttf`) scans `C:\Windows\Fonts\*` and matches fonts by their internal **TrueType `name` table (`family_name`)** rather than filename.
- `src/vfs/font_alias.cpp` clones host system TTFs (e.g. `LiberationSans-Regular.ttf` / `Roboto-Regular.ttf` + host CJK fonts) into `<save_root>/_windows/Fonts/` and rewrites their SFNT `name` table (`NameID 1/2/3/4/6/16`) + recomputes the big-endian table checksum so Unity/FreeType natively resolves `"Arial"`, `"Segoe UI"`, `"Tahoma"`, `"Meiryo"`, `"MS Gothic"`, `"Yu Gothic"`, `"Microsoft YaHei"`, and `"Malgun Gothic"`.

### 4.5 Input, Audio & Automation
- **Audio (`src/audio/wasapi_sdl.cpp`):** In-process WASAPI COM implementation (`CLSID_MMDeviceEnumerator` $\rightarrow$ `IAudioClient` $\rightarrow$ `IAudioRenderClient`) decoding `WAVE_FORMAT_EXTENSIBLE::SubFormat` (`S16`/`S32`/`F32`) straight into an `SDL_AudioStream`.
- **Input (`src/win32/user32_win.cpp`, `user32_input.cpp`, `xinput_sdl.cpp`):** Full Win32 message queue (`WM_ACTIVATE`, `WM_SETFOCUS`, `WM_MOUSEMOVE`, `WM_KEYDOWN`) + real Win32 **RawInput** (`GetRawInputDeviceList`, `GetRawInputDeviceInfoW`, `GetRawInputData`, `WM_INPUT` with PS/2 Set-1 `MakeCode` and bidirectional `MapVirtualKeyW`), `SDL_SetWindowRelativeMouseMode` on `ClipCursor`/`ShowCursor`, swapchain-scaled mouse coordinates on window resize, and `XInput` $\rightarrow$ `SDL_Gamepad`.
- **TAS & Capture (`src/tools/tas_driver.cpp`, `src/gpu/dxvk_capture.cpp`):** Frame-accurate virtual input scripting and backbuffer PNG capture for automated visual regression testing.

---

## 5. Repository Layout

```text
Urn/
├── README.md                # Quick start & CLI usage
├── ARCHITECTURE.md          # This document
├── AGENTS.md                # Engineering & iteration practices
├── meson.build              # Root Meson C++20 build definition
├── meson_options.txt        # Build options
├── scripts/
│   ├── build-dxvk.sh        # Builds third_party/dxvk as host DXVK-Native .so
│   └── gen_dxvk_bridge.py   # Generates 89-interface DXGI/D3D11 COM bridge
├── third_party/             # Git submodules (dxvk, SDL, FEX, box64)
└── src/
    ├── common/              # log, utf (UTF-8 <-> UTF-16), crash_report
    ├── scanner/             # JoiPlay-style folder detector, GGM parser, PE icon extractor
    ├── vfs/                 # Case-insensitive VFS, SFNT TrueType font aliaser
    ├── pe/                  # PE32/PE32+ parser, mmap mapper, relocator, .tls, .pdata
    ├── cpu/                 # Win64 TEB/PEB (gs:), signal handlers, .pdata SEH unwinder
    ├── win32/               # Modular Win32 shims (k32_*, ntdll_fs, advapi32_reg, shell_ole,
    │                        #   ws2_net, user32_win, user32_input, xinput_sdl, runtime)
    ├── gpu/                 # DXVK-Native COM bridge, generated vtables, PNG capture
    ├── audio/               # WASAPI COM -> SDL3 AudioStream
    └── tools/               # urn-inspect, urn-run, tas_driver
```

---

## 6. Roadmap

- [x] **Milestone 1 — Scanner & PE Loader:** Folder auto-detection, PE `.rsrc` icon extraction, PE32+ mapper, relocations, `.tls`, `.pdata`, auto-tracing stub trampolines.
- [x] **Milestone 2 — Native Linux x86_64 Boot:** Win64 TEB/PEB (`ARCH_SET_GS`), BoehmGC `SIGRTMIN+5` suspension, Win64 SEH (`STATUS_UNWIND_CONSOLIDATE`), `baselib`/`GameAssembly`/Unity Job System & PhysX startup.
- [x] **Milestone 3 — Full Playable Linux Runtime:** 89-interface DXVK-Native D3D11/DXGI bridge, WASAPI $\rightarrow$ SDL3 audio, RawInput + XInput + cursor lock, SFNT OS font aliasing, persistent `HKCU` registry, `.pdata` crash reporting, TAS + PNG capture.
- [ ] **Milestone 4 — Pluggable CPU JIT Backend (`FEX-Core`):** Abstract the `ms_abi` thunk boundary behind `urn::cpu::ExecutionBackend` so guest x86_64 PE code executes under `FEX-Core` while all Win32/COM/DXVK/SDL3 calls remain 100% native ARM64.
- [ ] **Milestone 5 — Android APK ("JoiPlay for Unity & VNs"):** Cross-compile `liburn.so`, `libdxvk_*.so`, `libSDL3.so`, and `FEXCore` via Android NDK (`arm64-v8a`), wrapped by a Kotlin Jetpack Compose launcher with folder picker, icon grid, save backup, and customizable touch overlay.
- [ ] **Milestone 6 — Visual Novel Engine Expansion:** Add PE32 (32-bit x86) loader support, `gdi32` DIB/font basics, and D3D9 DXVK-Native bridge for Windows VN engines (Kirikiri, Artemis, CatSystem2, Siglus, BGI).
