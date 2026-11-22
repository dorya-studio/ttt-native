<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Building TTT-Native

The runtime (`runtime/`) builds the player program `rt-boot` and the broker `ttt-broker`. The
translator's core is compiled into `rt-boot`, so `rt-boot --setup` can build the game module by
itself. The stand-alone translator tools are in `recomp/`.

Build only in the ignored `build/` folder inside the checkout (or outside it): the CMake files
refuse other folders inside the source tree.

## macOS (Apple silicon)

Requirements: the Xcode Command Line Tools (`xcode-select --install`: clang), CMake 3.20 or
later and Ninja (`brew install cmake ninja`), SDL2 for the window, keyboard, pads and sound
(`brew install sdl2`), and optionally zstd for texture packs (`brew install zstd`).

```sh
cmake -S runtime -B build/runtime -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DRT_SANITIZE=OFF
cmake --build build/runtime --target rt-boot ttt-broker
```

The programs are `build/runtime/host/tools/rt-boot` and `build/runtime/net/ttt-broker`.

## Windows (x64)

From an elevated PowerShell, install the tools and libraries once (CMake, Ninja, LLVM, the
Visual Studio 2022 Build Tools with the Windows SDK through winget; SDL2; vcpkg and its
libraries), then build:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\windows\setup.ps1
powershell -ExecutionPolicy Bypass -File scripts\windows\build.ps1
```

Both use `build\windows` in the checkout unless given `-Root <folder>` (or `TTT_ROOT`). The
programs (`rt-boot.exe`, `ttt-broker.exe`, `SDL2.dll` and the translator tools) are installed in
`build\windows\bin`.

## Building the game module and playing

The game module is built from your disc image, with the recipe in `games/ttt/module/` (found
near the program) and the system's clang (the Command Line Tools on macOS, LLVM on Windows):

```sh
build/runtime/host/tools/rt-boot --setup /path/to/your/disc.iso
```

It checks the image (Korean v1.01 only), translates the game's main program and its vector-unit
programs, compiles them and stores the module in the data folder (macOS: `~/Library/Application
Support/TTT-Native`; Windows: `%LOCALAPPDATA%\TTT-Native`; `--data-dir DIR` chooses another).
`rt-boot --help` lists every option.

To play, copy the launcher script of the release, `scripts/release/TTT.command` (macOS) or
`scripts\release\TTT.bat` (Windows), next to `rt-boot` and start it. The setup screen, the
launcher and the menus also need the interface font atlas, a folder `uifont/` next to `rt-boot`:
copy it from a release archive, or make it from a Noto Sans KR (or Noto Sans CJK) TrueType
font, SIL Open Font License 1.1, with `python3 tools/ui_font_atlas.py FONT.ttf uifont` (needs
Pillow and numpy).

## Tests

```sh
cmake -S runtime -B build/runtime-test -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build/runtime-test
ctest --test-dir build/runtime-test --output-on-failure

cmake -S recomp -B build/recomp -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build/recomp
ctest --test-dir build/recomp --output-on-failure
```

The runtime's tests build with AddressSanitizer and UBSan by default (`-DRT_SANITIZE=OFF` turns
them off). None of the tests needs the disc. A few translator checks compare against test data
that is not part of this repository (an ARMSX2 checkout, the ps2autotests captures, the F0
fixture programs); without it they are left out or report "skipped".

## Repository layout

| Folder | What it holds |
|---|---|
| `runtime/` | The native runtime: memory map, DMA controller, GIF, VIF, timers, kernel, SIF, I/O processor services, CDVD reader, vector units, IPU (movies), sound (SPU2, `rspu2/`), pads, memory cards, the graphics synthesizer in software and on the GPU (`limbs/`), the renderer (`render/`, Metal and Direct3D 11), native drawing of the characters, stage and HUD (`native/`), online play (`net/`) and `rt-boot` itself (`host/`), each with its tests |
| `recomp/` | The static translator: `rc-codegen` (EE code to C), `rc-vucodegen` (VU micro programs to C), `rc-analyze`, `rc-build-module` (local translation), the helpers the generated code includes (`include/`) and their tests |
| `games/ttt/module/` | The recipe for local translation: entry points, function overrides and build settings, as addresses and names (no game code or data) |
| `tools/` | Development tools: the lobby font atlas, the data guard (`guard.py`) and small analysis scripts |
| `scripts/` | Release packaging and launchers (`release/`), the Windows build (`windows/`), git hooks that run the data guard (`hooks/`) |
