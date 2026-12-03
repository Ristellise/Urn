# ⚱️ Urn

**Urn** is a Wine-free, zero-container Windows game runner targeting **Linux (`x86_64`)** for rapid development and **Android (`arm64-v8a`)** for JoiPlay-style "point at a game folder and play" execution—starting with **Unity (IL2CPP & Mono)** and designed to expand cleanly to **Visual Novel (VN) engines**.

Instead of emulating a full Windows NT operating system (`wineserver`, registry hives, prefixes, WoW64, and undocumented flags), Urn loads Windows PE64 images directly into user space, maps virtual paths in memory to the game directory and an isolated save folder, and bridges Win32/COM calls straight to **DXVK-Native (Vulkan)** and **SDL3**.

---

## Current Status (Linux `x86_64`)

- **PE64 Loader & Win64 Process Environment:** Maps PE32+ executables and DLLs (`UnityPlayer.dll`, `GameAssembly.dll`, `baselib.dll`, `lib_burst_generated.dll`, native plugins like Live2D / Obi), applies base relocations, initializes static `.tls` + `ARCH_SET_GS` TEB/PEB, and runs TLS callbacks and `DllMain`.
- **Win64 SEH Exception Handling:** Native `.pdata`/`.xdata` table-based unwinding (`RtlVirtualUnwind`, `RtlUnwindEx`, `RaiseException`, `STATUS_UNWIND_CONSOLIDATE`) supporting MSVC C++ and IL2CPP C# `try`/`catch`/`finally` blocks.
- **BoehmGC Support:** Real `pthread_sigqueue(SIGRTMIN+5)` thread suspension + `ucontext_t` $\rightarrow$ Win64 `CONTEXT` snapshots for IL2CPP/Mono garbage collection.
- **Graphics (DXVK-Native):** Auto-generated **89-interface DXGI & D3D11 COM ABI bridge** (`scripts/gen_dxvk_bridge.py`) translating Win64 `ms_abi` COM calls straight into native `libdxvk_d3d11.so` / `libdxvk_dxgi.so` with SDL3 Vulkan WSI and configurable frame pacing (`URN_FPS`, default 60).
- **Audio (WASAPI $\rightarrow$ SDL3):** In-process `IMMDeviceEnumerator` / `IAudioClient` / `IAudioRenderClient` COM implementation piping FMOD/Unity PCM/Float audio streams directly to `SDL_AudioStream`.
- **Input (User32 + RawInput + XInput $\rightarrow$ SDL3):** Mouse (with automatic swapchain-viewport scaling on window resize and `SDL_SetWindowRelativeMouseMode` cursor lock), keyboard (`WM_KEYDOWN` + `WM_INPUT` `RAWKEYBOARD` with PS/2 Set-1 `MapVirtualKey`), and `xinput1_4`/`1_3`/`9_1_0` gamepads via `SDL_Gamepad` (inspired by [InputFusion](https://github.com/xan105/InputFusion)).
- **Virtual Filesystem, Persistent Registry & OS Fonts:** Case-insensitive VFS keeping game folders read-only, persistent `HKCU` virtual registry (`registry.bin`) for Unity `PlayerPrefs`, `ntdll!NtCreateFile` / `NtQueryDirectoryFile`, and zero-copyright SFNT TrueType font aliasing (`Arial`, `Segoe UI`, `Meiryo`, `MS Gothic`, etc. backed by host Linux/Android fonts).
- **Diagnostics, Crash Reporting & TAS Automation:** Full crash reports (`<save_root>/crashes/crash_*.txt`) with registers, opcode bytes, 32-frame `.pdata` unwound call stacks, `dladdr` host symbols, module map, and log ring buffer — plus built-in D3D11 backbuffer PNG capture and `--tas` virtual input scripting.

---

## Building on Linux

### Prerequisites
- `clang` / `clang++` (C++20), `meson`, `ninja`, `python3`, `pkg-config`
- `sdl3`, `vulkan`, `ffmpeg` (`libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`), and OpenSSL (`libcrypto`) development headers & libraries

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
