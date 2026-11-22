<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Notice

TTT-Native is a native port of Tekken Tag Tournament (PS2): a runtime (`runtime/`), a static
translator (`recomp/`) and tools (`tools/`, `scripts/`), published with the release binaries.

- **Licence:** GPL-3.0-or-later; the full text is in `LICENSE`.
- **Copyright:** 2026 the project's contributors. The code in this repository is the project's
  own, written for it; hardware behaviour was taken from documentation, standards (ISO/IEC
  13818-2, IEEE Std 1180-1990, ECMA-119, ECMA-130) and public descriptions, never by copying an
  emulator's code.
- **Third-party components in the release archives:** SDL 2 (zlib), Zstandard (BSD-3-Clause),
  the LLVM clang and lld binaries with clang's headers (Apache-2.0 WITH LLVM-exception) and the
  interface font atlas made from Source Han Sans / Noto Sans CJK glyphs (SIL Open Font License
  1.1); each archive carries their licence texts. None of them is part of this repository.
- **Not included:** no game code or data and no BIOS. The game module is translated on the
  player's machine from the player's own disc image. Test data derived from third-party sources
  is not part of this repository; the tests that need it are left out or report "skipped".
- **Trademarks:** Tekken Tag Tournament is a trademark of Bandai Namco Entertainment Inc. This
  project is not affiliated with or endorsed by Bandai Namco. "PlayStation" and "PS2" are
  trademarks of Sony Interactive Entertainment Inc. These names are used only to describe what the
  software works with.
