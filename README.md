# Fable (1996) — native port

A native port of the 1996 Windows adventure game **Fable**, built with
[Flatlift](https://github.com/mitigd/flatlift). Flatlift recompiles the game's
original `FABLE.EXE` into native code on your machine. The game then runs
without Windows, Wine, or an emulator.

This is *Fable* (1996) by Telstar Electronic Studios, not Lionhead's *Fable* (2004).

> **You need your own copy of Fable.** This release contains no game files: no
> code, data, audio or video. The port is built from the files you supply, on your
> computer, and is never distributed.

![Fable running natively, 4:3 with bar fill](assets/screenshots/gameplay.png)

## Status

In development. Runs natively on **Windows** and **Linux** (x86_64) from the
same port and the same launcher.

## Requirements

- Fable (1996), English CD release, installed or copied to a folder, with the CD
  as a disc image (`FABLE_ENGLISH.cue` + `.bin`, or an ISO).
- Linux x86_64 or Windows 10/11 x86_64, with a Vulkan-capable GPU.
- A one-time build-tools download: about 1.9 GiB on Linux, 180 MiB on Windows.
  The tools are shared with other Flatlift ports.

## Getting started

1. Download the release for your system from Releases:
   `Fable-x86_64.AppImage` on Linux (mark it executable), or
   `Fable-windows-x86_64.zip` on Windows (extract it anywhere).
2. Open the **Fable** launcher. On Windows, SmartScreen may say "Windows
   protected your PC" because the launcher isn't code-signed: click
   **More info → Run anyway**.
3. **Setup:** choose your Fable folder. The disc image there is picked up
   automatically. Use **Add disc** to add it if it's somewhere else.
4. Let the launcher download the pinned build tools when it asks.
5. **Build**, then **Play game**.

Your game files are never modified. Builds, logs and saves go to the data
folder chosen in Setup (beside the AppImage or launcher by default). A failed rebuild keeps your previous working build.

## In game

| Action | Keys |
| --- | --- |
| Enhancement menu | Shift + `` ` `` (`~`) |
| Next disc | Ctrl + Shift + D |

![Enhancement menu](assets/screenshots/enhancements.png)

## How it works

| Component | Implementation |
| --- | --- |
| `FABLE.EXE` | Recompiled to native code |
| `kernel32`, `kernelbase`, `advapi32`, `winmm` | Wine DLLs, recompiled with the game |
| `user32`, `gdi32`, `ddraw` | Flatlift host implementations (SDL3) |
| Video | Native presenter on Vulkan (`overrides/fable/presenter`) |
| Audio (`SOS9503.DLL`) | Replaced natively on SDL3 audio (`overrides/sos9503/audio`) |
| CD drive | Disc image mounted read-only as `D:` |
| Registry, Windows version | Compiled in (`config/registry.c`, `config/winver.c`) |

## Repository layout

```text
port-build.ini   guest EXE, output name, Wine DLLs to recompile
config/          game name, default disc, registry, Windows version
overrides/       native replacements, by image and concern
assets/launcher/ launcher theme
assets/screenshots/ README screenshots
RE/              maintainer notes
third_party/flatlift/  pinned Flatlift (launcher, recompiler, runtime)
```

## Building from source (developers)

Contributors use the same launcher, built from the pinned Flatlift. You need
CMake 3.21 or newer and a C/C++20 compiler, plus the SDL3, SDL3_ttf, libcurl
and libarchive development packages (and OpenSSL on Linux).

```sh
git clone --recursive https://github.com/mitigd/fable-1996-recomp Fable
cd Fable
cmake -S third_party/flatlift/launcher -B build/launcher \
  -DPORT_GAME_CONFIG="$PWD/config/game.c" \
  -DPORT_LAUNCHER_THEME="$PWD/assets/launcher/theme.ini" \
  -DPORT_SOURCE_DIR="$PWD"
cmake --build build/launcher
build/launcher/port-launcher --port .
```

`--port .` builds from this checkout instead of a packaged `source/` folder.
The Linux release AppImage comes from
`third_party/flatlift/tools/port/linux-appimage.sh .` (see Flatlift's
`docs/port-distribution.md`).
`--flatlift DIR` (or `FLATLIFT_ROOT`) points it at another Flatlift checkout.
Edit `config/` or `overrides/`, then **Build** again.

## Legal

This is an unofficial fan project. It is not affiliated with, endorsed by, or
sponsored by Fable's developers, publishers, or current rights holders. "Fable"
is used only to identify the game the port works with; all trademarks belong
to their owners.

The port includes no game code, data, or artwork. It does not circumvent copy
protection: you mount your own disc image. Generated code and built binaries are
derived from your copy of the game. Don't share them.

The port's own source is released under the [MIT License](LICENSE).
Bundled and downloaded third-party components are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
