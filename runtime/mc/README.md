<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_mc: libmc HLE over a host directory per card

`include/rt_mc/mc.h`, `src/mc.cpp`, `tests/test_mc.cpp` (6 ctest entries `rt_mc.<name>`).
The translated game's `sceMc*` calls go to an `rt::mc::Mc` instead of libmc's SIF RPC to
mcserv/mcman. Each card is a host directory set with `SetCardDir(port, dir)`; the player's
saves live there (never in this repository). Tests create cards only in a fresh `mkdtemp`
folder and remove it again.

## Behaviour and evidence

Play! below is `Source/iop/Iop_McServ.{h,cpp}`, read 2026-10-31 at commit 1f272327.

- **Async model**: every call issues a command and returns 0; the command runs at once and
  `Sync(mode, &cmd, &result)` returns 1 with the command id and result, or -1 when nothing is
  pending [T libmc.h sceMcSync]. A new command replaces an unread result [I: real libmc would
  still be busy; games sync after every command].
- **GetInfo**: type 2 (PS2 card), free clusters of 1 KiB out of 8192, format 1
  [V Play! `Iop_McServ.cpp:397-405`]; result 0 for the same card, -1 the first time, -2 when
  the card directory does not exist (unformatted), below -2 (-10) for no card and for slots
  1-3 [V Play! `Iop_McServ.cpp:416-423`, the return value comment]. Free space counts one
  cluster per directory plus each file rounded up to 1 KiB [I].
- **Names**: `/`-separated, absolute or relative to the card's `ChDir` directory (the root
  at first and after Format; `ChDir` returns the old directory and -4 for a missing one); `.` and `..` resolve
  inside the card and never leave its directory; components of 1-31 characters without
  `\ : * ?` or control characters, else -4 [I].
- **Open** flags RDONLY 1, WRONLY 2, RDWR 3, CREAT 0x200, TRUNC 0x400 [V Play! `Iop_McServ.h`
  OPEN_FLAGS]; a missing file without CREAT, or a missing parent, is -4 [V Play!
  `Iop_McServ.cpp:480-492`]; a directory is -5 [?]; at most 16 handles, then -7 [?: the real
  mcman limit is unverified; Play! uses 5].
- **Read/Write/Seek**: byte counts; -5 when the handle lacks the access [V Play!
  `Iop_McServ.cpp:602,632`, RET_PERMISSION_DENIED]; writes past the card's 8192 clusters are
  -3 [T]. Seek origins 0/1/2 return the new position [V Play! `Iop_McServ.cpp:580`].
- **Mkdir**: 0, or -4 when it exists or its parent is missing [T]. `Open` with mode 0x40 is
  Mkdir (the SCE libmc's sceMcMkdir, the game's code at `0x40eaf0`), reported as an Open. **Delete**: 0, -4 when
  missing, -6 for a non-empty directory [V Play! `Iop_McServ.cpp:870-900`]. **Format**
  empties or creates the card directory.
- **GetDir(name, mode, maxent, table)**: `name` is a directory plus a `*`/`?` pattern
  (`/BXSAVE-*`, `/DIR/*`); mode 0 starts a listing, 1 continues it; entries are 64-byte
  sceMcTblGetDir records [V Play! `Iop_McServ.h` struct ENTRY], sorted by name; a
  subdirectory listing starts with `.` and `..` [V Play! `Iop_McServ.cpp:1233-1255`]; file
  attributes as Play! sets them [V Play! `Iop_McServ.cpp:1306`]; a subdirectory's size is its
  entry count including `.` and `..` [T]. Timestamps are zero for now.

## Planned

- The `sceMc*` stubs over rc_abi, `SetFileInfo`, `GetEntSpace`, timestamps, and the
  icon.sys checks a save browser makes.
- **Option, documented only**: a PCSX2-compatible 8 MiB `.ps2` card image (raw 8,650,752
  bytes: 16384 pages of 512 data + 16 ECC bytes [T]; PCSX2 handles it in
  `pcsx2/SIO/Memcard/MemoryCardFile.cpp` and maps folders in
  `MemoryCardFolder.cpp` [V file names in ARMSX2 2.8.4]). It would be a second backend behind the
  same `Mc` interface; no image is read or written now, and none may enter the repository or
  the tests.
