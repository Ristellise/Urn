# AGENTS.md

> **Documentation map:**
> - **`README.md`** — project overview, support matrix (`◯`/`△`/`✕`), build instructions, and CLI usage
> - **`ARCHITECTURE.md`** — Urn architecture, PE64/PE32/Win32/DXVK design, and milestone roadmap
> - **`docs/abi-and-runtime.md`** — PE64/PE32 memory layout, TEB/PEB, SEH, `< 2 GB` `lowmem32`, lock hierarchy, and VFS
> - **`docs/subsystems.md`** — real OS forwarding map (DXVK-Native, SDL3, FreeType2, Cairo, FFmpeg, OpenSSL)
> - **`docs/fex-android-design.md`** — `urn::cpu::ExecutionBackend`, FEX-Core ARM64 bridge, and Android NDK architecture
> - **`AGENTS.md`** (this file) — engineering & iteration guidelines

## Engineering Principles
- **Real OS forwarding everywhere:** Forward Win32, COM, DirectX, GDI/GDI+, Audio, Input, Networking, and Crypto APIs directly to their real Linux/Android counterparts (POSIX, SDL3, DXVK-Native, FreeType2, Cairo, FFmpeg, OpenSSL `libcrypto`) with faithful Win32 semantics, real state tracking, and accurate `GetLastError` / `SetLastError` / `HRESULT` behavior.
- **Small, modular files:** Organize shims cleanly by domain (`k32_mem.cpp`, `k32_sync.cpp`, `k32_tls.cpp`, `k32_proc.cpp`, `k32_file.cpp`, `k32_fs_extra.cpp`, `k32_gc_ctx.cpp`, `k32_str.cpp`, `ntdll_fs.cpp`, `crypt32_openssl.cpp`, `wow32_k32.cpp`, `wow32_user32.cpp`, `wow32_gdi32.cpp`, `wow32_gdiplus.cpp`, `dsound_sdl.cpp`, etc.), keeping each file concise (~200–350 lines).
- **Evidence-driven iteration:** Run `./build/urn-run <game_dir>`, read the exact session log (`<save_root>/urn_latest.log`) and crash report (`<save_root>/crashes/crash_*.txt`), implement the true Win32 behavior, rebuild (`meson compile -C build`), and verify live output visually via `--tas` backbuffer PNG captures (`read` the PNG).
- **Clean Guest ABI & Memory Boundaries:**
  - Mark every 64-bit guest-callable function `URN_MS_ABI` (`__attribute__((ms_abi))` on `x86_64`, empty on `arm64` where FEX host thunks marshal Win64 registers).
  - Use `char16_t*` (`LPCWSTR` / `LPWSTR`) for all guest UTF-16 strings (distinct from 4-byte host `wchar_t*`).
  - Keep every 32-bit PE32 image, stack, heap allocation, handle, and COM proxy strictly below 2 GB via `lowmem32` / `wrap_h32`.
  - Verify new 32-bit `stdcall` argument counts and struct layouts against `/usr/include/wine/windows` (`clang -target i686-pc-windows-gnu`), and preserve real `/proc/self/maps` page protections + x86 `OptIn` DEP in `VirtualProtect` and PE32 section mapping.
- **Concurrency & Lock Ordering:**
  - Preserve strict lock hierarchy (`Runtime::mtx_` -> `g_w32_mtx`).
  - Release loader/runtime mutexes before invoking guest code (`DllMain`, TLS callbacks, `WNDPROC`, `Enum*` callbacks) or waiting on newly spawned guest threads.
- **Host-Architecture Portability (Linux `x86_64` & Android `arm64-v8a`):**
  - Keep all x86/x86_64 host-CPU mechanics (`ARCH_SET_GS`, `SYS_modify_ldt`, `CS=0x23 <-> CS=0x33`, inline x86 assembly, `ucontext_t` register decoding) strictly inside `src/cpu/` behind `urn::cpu::ExecutionBackend`.
  - Keep `src/win32/`, `src/gpu/`, `src/audio/`, `src/video/`, and `src/vfs/` portable C++20 across both `x86_64` Linux and `arm64-v8a` Android.
  - Query live monitor bounds, usable work area, and display modes from SDL3 (`SDL_GetPrimaryDisplay`, `SDL_GetCurrentDisplayMode`, `SDL_GetDisplayUsableBounds`) rather than hardcoding desktop dimensions.
- **Read-Only Game Directories & Privacy:**
  - Keep `.tmp/` game directories strictly read-only by routing all saves, configs, registry, and game-folder writes to `<save_root>` (`_game_overlay/`).
  - Keep commits, docs, and `src/` free of local test-game names.
  - Use `SDL_AUDIODRIVER=dummy` during automated CLI/TAS runs.

## Build & Verification Commands
```bash
# Build DXVK-Native (one-time)
./scripts/build-dxvk.sh

# Configure & build Urn (Clang C++20 + Meson)
CC=clang CXX=clang++ meson setup build
meson compile -C build

# Regenerate DXGI/D3D11 COM bridge after editing scripts/gen_dxvk_bridge.py
python3 scripts/gen_dxvk_bridge.py

# Inspect any Windows Unity / VN game folder (static, delay-load, and dynamic imports)
./build/urn-inspect <game_dir> [--check-missing] [--scan-dynamic] [--extract-icon out.ico]

# Run a game (with optional trace, MP4 capture, or TAS script)
./build/urn-run <game_dir> [--trace] [--record /tmp/out.mp4] [--tas "wait 120; shot /tmp/out.png; quit"]
```
