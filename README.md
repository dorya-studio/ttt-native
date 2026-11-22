<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# TTT-Native

**Tekken Tag Tournament, translated to native code on your own machine: rollback netplay,
high-resolution rendering, no emulator, no game data included.**

A native port of Tekken Tag Tournament (PlayStation 2) for macOS (Apple silicon) and Windows (x64).
Bring your own disc: only the Korean release, **SCPS-56002 version 1.01**, is supported for now.

<p align="center"><img src="docs/media/upscale-1x-vs-3x.jpg" width="820" alt="The same frame at the PS2's 640x448 and at 3x, 1920x1344"></p>
<p align="center"><sub>The same frame at the console's resolution (left) and at 3x (right).</sub></p>

## Highlights

| | |
|---|---|
| **Native, not emulated** | The game's code is translated ahead of time into C and compiled on your computer, from your disc. No CPU emulator runs. A thin-and-light laptop with integrated graphics holds 60 fps at 3x. |
| **Rollback netplay** | Online versus with rollback. Home routers connect directly (UDP hole punching), otherwise the broker relays. One player hosts the broker; there is no central server. |
| **Both players on the left** | In online versus, the second player's camera turns 180 degrees and left/right follow, so both play from the left side. |
| **High resolution** | Whole-number upscaling chosen from your display; characters and stages drawn natively on the GPU (Metal, Direct3D 11). An optional [HD pack](https://archive.org/details/ttt-native-hd-pack) adds upscaled textures and a sharper HUD font. |
| **No game data shipped** | No game code, data or BIOS in this repository or the releases. The first run builds the game from your disc in about a minute, with the bundled compiler. |
| **Exact** | The game's arithmetic matches the PS2 bit for bit (checked against real-hardware measurements); Mac and Windows players play each other. |
| **Compatible updates** | Builds carry a simulation number ("sim N"); the same number means online-compatible. |
| **Comfort** | All characters unlocked, a short chord window for frame-tight inputs, keyboard and gamepads together, Controls page, pause menu, full-screen toggle. |
| **Original work** | GPL-3.0-or-later, written from hardware documentation and clean-room specifications, not from an emulator's code. |

## How it works

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/how-it-works-dark.svg">
  <img src="docs/media/how-it-works-light.svg" width="800" alt="Your disc image, rt-boot --setup, the native game module, the native runtime, a 60 fps window">
</picture>

## Online versus

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/online-dark.svg">
  <img src="docs/media/online-light.svg" width="800" alt="Two players behind home routers, a self-hosted broker, a direct link or the relay, rollback">
</picture>

<table><tr>
<td><img src="docs/media/online-rooms.jpg" alt="The rooms on a broker"></td>
<td><img src="docs/media/online-room.jpg" alt="A room: direct link, ping, input delay, side"></td>
</tr></table>

**Both players on the left.** Each player picks the side they see themselves on. Player 2's
camera is turned 180 degrees and their left/right inputs are swapped before they are exchanged,
so the match itself is unchanged:

<p align="center"><img src="docs/media/turned-camera.jpg" width="820" alt="The same moment from player 1's screen and from player 2's turned camera"></p>

## Getting it

Download the archive for your system from the Releases page, extract it and follow its
`README-en.txt`. On the first run the setup screen asks for your disc image (.iso, or .bin/.cue),
translates and compiles the game on your computer (about a minute) and starts it. The archives
carry their own compiler (clang and lld from LLVM), so nothing else needs to be installed.

<table><tr>
<td><img src="docs/media/setup-building.jpg" alt="Setup: building the game from your disc"></td>
<td><img src="docs/media/launcher.jpg" alt="The launcher"></td>
<td><img src="docs/media/controls.jpg" alt="The Controls page"></td>
</tr></table>

## What works

- Offline play: the opening movie, the menus, character select and the fights, with
  memory-card saves.
- Online versus with rollback through a self-hosted broker (`README-en.txt`, "Playing online").
- Keyboard and gamepads, window or full screen.
- Platforms: macOS 14 or later on Apple silicon (M1 or later); Windows 10/11 64-bit with a
  Direct3D 11 GPU.

## Building from source

Most players only need a release archive. To build `rt-boot` and `ttt-broker` yourself (macOS
and Windows), build the game module, run the tests, or find your way around the folders, see
[BUILDING.md](BUILDING.md).

## Licence

TTT-Native is free software under the **GNU General Public License v3.0 or later**
(`LICENSE`). It is an original work: the code in this repository was written for this
project. Hardware behaviour was taken from documentation, standards and public descriptions,
never by copying an emulator's code. See `NOTICE.md`.

The release archives also contain third-party components, each with its licence text:

- SDL 2 (zlib licence)
- Zstandard (BSD-3-Clause)
- LLVM clang and lld with clang's headers (Apache-2.0 WITH LLVM-exception)
- the interface font atlas, made from Source Han Sans / Noto Sans CJK glyphs (SIL Open Font
  License 1.1)

## Trademarks

Tekken Tag Tournament is a trademark of Bandai Namco Entertainment Inc. "PlayStation" and "PS2"
are trademarks of Sony Interactive Entertainment Inc. This project is not affiliated with or
endorsed by Bandai Namco or Sony. These names are used only to say what the software works with.
You need your own copy of the game.

The two pictures of the game in this README (`docs/media/upscale-1x-vs-3x.jpg`,
`docs/media/turned-camera.jpg`) show Tekken Tag Tournament (© Bandai Namco Entertainment Inc.)
as TTT-Native draws it; they are not covered by this project's licence. The diagrams and the
pictures of TTT-Native's own screens are GPL-3.0-or-later like the rest of the project.
