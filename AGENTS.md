# AGENTS.md

> **Documentation map:**
> - **`README.md`** — project overview, build instructions, and CLI usage
> - **`ARCHITECTURE.md`** — Urn architecture, PE64/Win32/DXVK design, Android & VN roadmap
> - **`AGENTS.md`** (this file) — engineering & iteration guidelines

## Core Practices
- **Small, modular files:** Split Win32 shims by domain (`k32_mem.cpp`, `k32_sync.cpp`, `k32_tls.cpp`, `k32_proc.cpp`, `k32_file.cpp`, `k32_fs_extra.cpp`, `k32_gc_ctx.cpp`, `k32_str.cpp`, `ntdll_fs.cpp`, `crypt32_openssl.cpp`, etc.) — keep individual files concise (~200–300 lines).
- **No silent stubbing:** Writing trivial `return 0;` / `return 1;` / `return S_OK;` or unconditionally passing security/crypto/OS checks **is still stubbing**. Always forward functional Win32 APIs to real Linux/Android libraries or syscalls (POSIX, SDL3, DXVK-Native, FFmpeg, OpenSSL `libcrypto`, etc.). Only truly inapplicable desktop-only/ETW APIs may be no-ops, and they must be explicitly labeled as stubs — never reported as "implemented".
- **Test-driven execution loop:** Never guess what Windows APIs a game needs next. Run `./build/urn-run <game_dir>`, inspect the crash report (`<save_root>/crashes/crash_*.txt`) or `[UNIMPL]` log, implement real Win32 semantics, rebuild (`meson compile -C build`), and verify visually via `--tas` backbuffer PNG captures (`read` the PNG).
- **Guest ABI hygiene:**
  - Every function exposed to guest PE64 code **must** carry `URN_MS_ABI` (`__attribute__((ms_abi))` on `x86_64`).
  - Guest UTF-16 strings (`LPCWSTR` / `LPWSTR`) **must** use `char16_t*`, never host `wchar_t*`.
  - Keep `.tmp/` game directories strictly read-only; route all game writes/saves/registry/fonts to `vfs.save_root`.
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

# Inspect any Windows Unity / VN game folder
./build/urn-inspect <game_dir>

# Run a game (with optional TAS + screenshot capture)
./build/urn-run <game_dir> [--trace] [--tas "wait 120; shot /tmp/out.png; quit"]
```
