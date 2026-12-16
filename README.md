# ⚱️ Urn

**Urn** runs Windows games directly on **Linux (`x86_64`)** and **Android (`arm64-v8a`)** without Wine, Proton, or containers.

Give it an unmodified Windows game folder and play—similar to JoiPlay, focused on **64-bit Windows games** (Unity IL2CPP/Mono, DirectX 11, OpenGL) and **32-bit Visual Novels**.

---

## Why Urn?

- **Zero setup, no Wine prefixes:** No `wineserver`, bottle setup, or gigabytes of system files. Point Urn at a game folder and launch.
- **Your game folder stays untouched:** Game files are treated as read-only. Saves, settings, and logs are stored separately so your original folder stays clean.
- **Native speed:** Graphics, audio, video, fonts, and input go straight to native Linux/Android libraries (**Vulkan / DXVK-Native**, **OpenGL**, **FAudio**, **SDL3**, **FFmpeg**, **FreeType2**, **Cairo**, and **OpenSSL**).
- **Built-in gamepad, keyboard, mouse & touch support:** Plug-and-play controllers (inspired by [InputFusion](https://github.com/xan105/InputFusion)), Japanese text/titlebar support, and customizable on-screen controls on Android.

---

## Compatibility

| Target / Engine | Status | Notes |
|---|:---:|---|
| **Unity (64-bit IL2CPP & Mono)** | **◯** | Generally works — DirectX 11 & OpenGL Core graphics, audio, video playback, controllers, keyboard/mouse, saves, and common native plugins (Live2D, CriWare, BepInEx, etc.). |
| **64-bit DirectX 11 / Native PC Games** | **△** | Growing — DXVK-Native D3D11, FAudio XAudio2/XAPO, DirectInput8/XInput, OpenMP, and offline Steamworks support work across several modern native titles. |
| **Visual Novels (32-bit KirikiriZ / EAGLS / etc.)** | **△** | Partial — many titles boot and play with audio, Japanese text, and saves, though plugin-heavy games or custom native UI dialogs may hit rough edges. |
| **Other 32-bit Windows Games** | **△** | Experimental — DirectX 9 (DXVK & GLES 3.0), Direct2D/DirectWrite/WIC, DirectDraw, GDI/GDI+, OpenGL, and bundled single-file executables work in several engines, but mileage varies. |
| **RPG Maker XP / VX / VX Ace (RGSS)** | **✕** | Out of scope — stock `RGSS` games are better served by dedicated native RPG Maker runners. |
| **Android (`arm64-v8a`)** | **△** | Experimental — includes a JoiPlay-style Jetpack Compose launcher, touch overlay, dynamic refresh rate, ADPF performance hints, and FEX-Core ARM64 translation; compatibility varies by game and mobile GPU driver. |

*Legend: **◯** Generally works · **△** Partial / varies wildly · **✕** Not supported*

---

## Quick Start (Linux)

### 1. Install Dependencies
You need `clang` (C++20), `meson`, `ninja`, `python3`, `pkg-config`, and development packages for:
`sdl3`, `vulkan`, `ffmpeg`, `openssl`, `freetype2`, and `cairo` (plus optional `libcurl` and `libzip`).

### 2. Build
```bash
git submodule update --init --recursive --depth 1
./scripts/build-dxvk.sh

CC=clang CXX=clang++ meson setup build
ninja -C build
```

### 3. Play a Game
```bash
./build/urn-run /path/to/your/game
```

By default, saves, configs, and logs are kept under `/tmp/urn_saves/<GameName>/` (override anytime with `--save-dir /path/to/saves`).

---

## Useful Options

```bash
# Override where saves & settings are stored
./build/urn-run /path/to/game --save-dir ~/Games/Saves/MyGame

# Cap frame rate (default is 60; use 0 for uncapped)
URN_FPS=120 ./build/urn-run /path/to/game

# Skip the automatic pre-launch urn-inspect summary in urn_latest.log
./build/urn-run /path/to/game --skip-inspect

# Record gameplay video to MP4
./build/urn-run /path/to/game --record gameplay.mp4

# Inspect a game folder (detect engine, extract icon, or check API coverage)
./build/urn-inspect /path/to/game
python3 tools/pe_probe.py -s /path/to/game
```

---

## Documentation

- **[`tech-mumbo.md`](tech-mumbo.md)** — All the low-level Windows PE, ABI, SEH, DirectX/SDL3/FFmpeg forwarding, and FEX-Core ARM64 details.
- **[`ARCHITECTURE.md`](ARCHITECTURE.md)** — System design, directory layout, and project roadmap.
- **[`AGENTS.md`](AGENTS.md)** — Contributor & coding guidelines.

---

## License

Urn is released under the **[MIT License](LICENSE)**. Third-party submodules under `third_party/` retain their upstream licenses.
