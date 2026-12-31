<p align="center">
  <img src="docs/urn-logo.png" alt="Urn logo" width="128" />
</p>

<h1 align="center">Urn</h1>

<p align="center">
  Run Windows games directly on <strong>Linux (x86_64)</strong> and <strong>Android (arm64)</strong> without Wine, Proton, or containers!
</p>

## Features

- Download & Run: No need to drink `wine`, finding / buying the right `bottle` or setting up one full windows environment!
- Read-only Game folders: Saves, settings, and logs live in a separate folder.
- Native-backed: Graphics, audio, video, fonts, and controllers are forwarded directly to native Linux and Android libraries.
- Desktop & mobile friendly: Keyboard, mouse, Japanese text, plug-and-play gamepads (inspired by [InputFusion](https://github.com/xan105/InputFusion)), and a Jetpack Compose launcher with touch controls on Android.

## Compatibility / "Does `<X>` Game work???"

Compatibility is hard. Knowing if a game will launch or not depends on a variety of factors:

- Are there any unimplemented functions that the game uses?
- Does it require a 3rd-party dependency that is not included?
- (Android Specific) does x86-to-ARM64 translation run without hitting some weird quirk?

As much as I would like to leave a: "Unity works!", I dislike writing a blanket statement.

That being said:

- I've personally tested on a small handful of games and generally it works.
- The more "self-contained" the game's engine is, the higher likelihood of the game working:
  - Unity for example is reasonably self-contained **on its own.** Though from personal experience, playing Unity games through android might not be a very fun experience.
  - Don't expect MMO, MOBA, or popular AAA games to work out of the box. Due to Anti-cheat being used as well as... well I don't think it will run very well on android!

### Tested Engines

- RPG Maker VX Ace (linux; Requires `urn-bootstrap` to be ran first)
- KiriKiri, NekoSDK, System4, Nitrosystem

### Untested Engines

- BGI / Ethornell, Artemis Engine, SiglusEngine / RealLive, CatSystem2, AdvHD / WillPlus, QLIE, YU-RIS, Softpal / Pal, Majiro, NScripter / ONScripter
- Godot, Ren'py or RPG Maker MV/MZ
  - For Ren'py and RPG Maker MV/MZ use Joiplay
- Unreal Engine

### Android Support

- GPU Issues: At the moment I'm only testing Adreno (Because I only have a Adreno GPU device). Mali-GPUs are not tested. PR's are welcome if there's anything Mali specific.
- Engine Issues: Some games might experience longer loading times if they do not use Asset Streaming.
- Performance Issues: Because of the translation of x86 to FEX as well as Android being a funny beast of a OS, expect performance issues.
- Memory Issues: A game *might* load in all the assets at once, fill up OS memory and cause a crash. This cannot be fixed (generally)

## Quick Start

Prebuilt Linux tarballs and Android APKs are published on the **[Releases](https://github.com/Ristellise/Urn/releases)** page.

### Building on Linux

Install `clang`, `meson`, `ninja`, `python3`, `pkg-config`, and dev packages for `sdl3`, `vulkan`, `ffmpeg`, `openssl`, `freetype2`, and `cairo` (plus optional `libcurl` and `libzip`).

```bash
git submodule update --init --recursive --depth 1
./scripts/build-dxvk.sh

CC=clang CXX=clang++ meson setup build
ninja -C build
```

### RPG Maker VX / VX Ace RTP Setup

RPG Maker VX and VX Ace games rely on Enterbrain's Runtime Package (RTP). Install `innoextract`, then fetch the RTP(s) once via `urn-bootstrap` (they are cached under `~/.local/share/urn/rtp/` and mounted automatically):

```bash
# Install RPG Maker VX Ace RTP
./build/urn-bootstrap install rpgvxace-rtp

# Install RPG Maker VX RTP (or install both with `rtp`)
./build/urn-bootstrap install rpgvx-rtp
./build/urn-bootstrap install rtp

# Check installed bootstrap packages & cache paths
./build/urn-bootstrap status
```

### Running a Game

```bash
./build/urn-run /path/to/your/game
```

Saves and logs go to `/tmp/urn_saves/<GameName>/` by default.

```bash
# Pick a custom saves folder
./build/urn-run /path/to/game --save-dir ~/Games/Saves/MyGame

# Change the refresh/FPS cap (default 60; 0 = uncapped)
URN_FPS=120 ./build/urn-run /path/to/game

# Record gameplay to MP4
./build/urn-run /path/to/game --record gameplay.mp4

# Inspect a game folder (engine detection, icon extraction, API coverage)
./build/urn-inspect /path/to/game
```

---

## More Docs

- **[`tech-mumbo.md`](tech-mumbo.md)** — Low-level details (PE64/PE32 loader, SEH, DirectX/SDL3/FFmpeg/OpenSSL forwarding, FEX-Core ARM64).
- **[`ARCHITECTURE.md`](ARCHITECTURE.md)** — Architecture overview and roadmap.
- **[`AGENTS.md`](AGENTS.md)** — Contributor and coding guidelines.

## License

Released under the **[MIT License](LICENSE)**. Third-party submodules under `third_party/` keep their upstream licenses.
