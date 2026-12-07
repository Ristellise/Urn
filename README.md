# ⚱️ Urn

**Urn** is a Wine-free, zero-container Windows game runner targeting **Linux (`x86_64`)** for rapid development and **Android (`arm64-v8a`)** for JoiPlay-style "point at a game folder and play" execution—starting with **Unity (IL2CPP & Mono)** and designed to expand cleanly to **Visual Novel (VN) engines**.

Instead of emulating a full Windows NT operating system (`wineserver`, registry hives, prefixes, WoW64, and undocumented flags), Urn loads Windows PE64 images directly into user space, maps virtual paths in memory to the game directory and an isolated save folder, and bridges Win32/COM calls straight to **DXVK-Native (Vulkan)** and **SDL3**.

---

## General Support

| Target / Engine | Status | Notes |
|---|:---:|---|
| **Unity (64-bit IL2CPP & Mono)** | **◯** | Generally works — D3D11/DXGI via DXVK-Native, WASAPI audio, Media Foundation video, XInput + RawInput gamepads, keyboard/mouse, native plugins (Live2D, Obi, BepInEx Doorstop), persistent saves & `PlayerPrefs`. |
| **Visual Novels (32-bit KirikiriZ / KAG)** | **△** | Support varies wildly depending on engine version and third-party plugins — includes hybrid PE32 execution, Direct2D (SDL3), Direct3D 9 (DXVK-Native) + D3DX9, FreeType2 GDI32, Cairo GDI+, DirectSound, DirectShow/FFmpeg, and copy-on-write save overlay. |
| **Other 32-bit Engines / Custom DRM** | **△** | Experimental — generic PE32 loader, DirectDraw 7, WinMM (`mmio*` + `joy*`), `msacm32` (FFmpeg), OpenGL WGL, and OpenSSL crypto are in place, but engine-specific quirks or custom packers may still hit missing APIs. |
| **RPG Maker XP / VX / VX Ace (RGSS)** | **✕** | Detected by scanner (`Game.ini` + `RGSS*.dll`), but stock `RGSS` runtimes are wrapped in Enigma Protector and are out of scope in favor of native RGSS runners. |
| **Android (`arm64-v8a`)** | **△** | Support varies wildly depending on engine, plugins, and mobile Vulkan driver behavior — includes FEX-Core ARM64 JIT, native ARM64 DXVK-Native Vulkan, SDL3 AAudio, touch presets, and a Jetpack Compose JoiPlay-style launcher (`android/`). |

*Legend: **◯** Generally works · **△** Partial / varies wildly · **✕** Not yet supported*

---

## Current Status (Linux `x86_64`)

- **PE64 & Hybrid PE32 Loaders:** Maps PE32+ (64-bit) and PE32 (32-bit x86 via `CS=0x23 <-> CS=0x33` compat thunks, `SYS_modify_ldt` `FS:` TEB32, and `< 2 GB` `lowmem32` allocator) executables and DLLs in one 64-bit process, with base relocations, static `.tls`, TLS callbacks, `DllMain`, and dynamic `LoadLibrary` routing.
- **Win64 & Win32 SEH + BoehmGC:** Native `.pdata`/`.xdata` table-based unwinding (`RtlVirtualUnwind`, `RtlUnwindEx`, `STATUS_UNWIND_CONSOLIDATE`) for 64-bit MSVC/IL2CPP, `FS:[0]` SEH chains for 32-bit x86, and `pthread_sigqueue` thread suspension + `CONTEXT` snapshots for BoehmGC.
- **Graphics & 2D (DXVK-Native, SDL3, Cairo, FreeType2, WGL):**
  - **D3D11 / DXGI:** Auto-generated 89-interface `ms_abi` $\leftrightarrow$ SysV COM bridge to `libdxvk_d3d11.so` / `libdxvk_dxgi.so` with SDL3 Vulkan WSI and configurable frame pacing (`URN_FPS`, default 60).
  - **D3D9 & D3DX9:** 32-bit & 64-bit `d3d9.dll` bridge to `libdxvk_d3d9.so` plus `d3dx9_{43,42,36}.dll` math.
  - **Direct2D, GDI32 & GDI+:** SDL3 hardware-accelerated 2D `d2d1.dll`, FreeType2 GDI32 with Win32 `OS/2` metrics & localized SFNT font matching, full Cairo `gdiplus.dll`, and `SDL_GL` WGL.
- **Audio & Video (SDL3 + FFmpeg):** WASAPI (`IAudioClient`), DirectSound DMA ring buffer, WinMM `waveOut`/`timeSetEvent`, 64-bit & 32-bit Media Foundation (`IMFSourceReader`), and 32-bit DirectShow (`CLSID_FilterGraph` + `quartz.dll`) powered by FFmpeg.
- **Display, Windowing & Input (SDL3):** Live SDL3 display metrics (`GetSystemMetrics`, `GetMonitorInfo`, `EnumDisplaySettings`), real borderless-fullscreen transitions, `WS_THICKFRAME` resize locking, clipboard & native file dialogs, mouse/keyboard (`WM_INPUT` `RAWKEYBOARD` + full PS/2 Set-1 `GetKeyNameTextW`), and XInput + RawInput HID (`IG_00..03`) gamepad hotplug via `SDL_Gamepad` (inspired by [InputFusion](https://github.com/xan105/InputFusion)).
- **Virtual Filesystem, Registry, Networking & Crypto:** Read-only game folders with copy-on-write `_game_overlay/`, persistent `HKCU` virtual registry (`registry.bin`), `ws2_32` POSIX sockets, `iphlpapi`, OpenSSL `libcrypto` (`crypt32` / `bcrypt`), and zero-copyright SFNT TrueType font aliasing.
- **Diagnostics, Capture & TAS Automation:** Detailed crash reports (`<save_root>/crashes/crash_*.txt`), built-in `--record <out.mp4>` capture, backbuffer PNG screenshots, `--tas` input scripting, and `urn-inspect` PE64/PE32 import auditing.

---

## Building on Linux

### Prerequisites
- `clang` / `clang++` (C++20), `meson`, `ninja`, `python3`, `pkg-config`
- `sdl3`, `vulkan`, `ffmpeg` (`libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`), `openssl` (`libcrypto`), `freetype2`, and `cairo` development headers & libraries

### 1. Initialize Submodules & Build DXVK-Native
```bash
git submodule update --init --recursive --depth 1
./scripts/build-dxvk.sh
```

### 2. Configure & Compile Urn
```bash
CC=clang CXX=clang++ meson setup build
meson compile -C build
```

---

## Usage

### Inspect a Windows Game Folder
Detects the engine (Unity IL2CPP/Mono, Kirikiri, Artemis, CatSystem2, or generic PE), Unity version, save-folder mapping, executable icon, and external Win32 import surface:
```bash
./build/urn-inspect /path/to/game_folder [--extract-icon out.ico] [--list-imports] [--check-missing] [--scan-dynamic]
```

### Run a Game
```bash
./build/urn-run /path/to/game_folder
```

### Environment Variables & Debug Options
- `URN_FPS=60` — Target FPS cap (default `60`; set `0` for uncapped).
- `URN_CRASH_DIR=/path/to/dir` — Override crash report output directory (defaults to `<save_root>/crashes/`).
- `--trace` — Enable verbose VFS / SEH / loader tracing.
- `--tas "<commands>"` or `--tas script.tas` — Automate virtual mouse/keyboard input and backbuffer PNG screenshots:
  ```bash
  ./build/urn-run /path/to/game --tas "wait 120; shot frame.png; move 960 540; click left; wait 60; shot after.png; quit"
  ```

---

## Documentation
- **`ARCHITECTURE.md`** — Full technical architecture, ABI boundaries, and Android ARM64 / VN roadmap.
- **`AGENTS.md`** — Development conventions and test-driven iteration workflow.

---

## License
Urn is licensed under the **MIT License** — see [`LICENSE`](LICENSE) for details. Third-party submodules under `third_party/` retain their respective upstream licenses.
