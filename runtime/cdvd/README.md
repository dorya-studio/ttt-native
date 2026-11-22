<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_cdvd: the disc side for the EE

`rt_cdvd` reads the player's own disc image and answers the EE's libcdvd calls without a BIOS
or an IOP (an emulated device for now, behind a C++ API the kernel host binds; no SIF
yet). Written for this project from ECMA-119 (ISO 9660), ECMA-130 (CD-ROM sectors), the cue
and cdrdao toc sheet formats and public libcdvd knowledge; no emulator source.

Evidence tags: [V] verified (file:line, command run), [I] inference, [T] background knowledge,
[?] unknown.

Header: `include/rt_cdvd/cdvd.h`. Tests: `tests/test_cdvd.cpp` (9 ctest cases, `rt_cdvd.*`).

## Image reader (`Image`)

- Formats are detected from the content, not the name: the primary volume descriptor
  (`CD001` at byte 1) at LSN 16 as 2048-byte sectors, inside a raw 2352-byte sector after the
  12-byte sync (Mode 1 user data at +16, Mode 2 Form 1 at +24, chosen by the mode byte at +15),
  or in a 2336-byte Mode 2 sector after the 8-byte subheader (whose two copies must match).
  The same probes as `tools/census/rccensus/disc.py` `_probe`/`_detect` [V]. 2448-byte RAWQ
  images and Nero's 150*2048 offset are not supported ([?] whether any player needs them).
- The data track may start after a lead: the `.cue` sheet's `INDEX 01 mm:ss:ff` of the first
  `MODE*` track (75 sectors per second), else 0, else the 150-sector pregap
  (`rccensus/disc.py` `parse_sheet`, `_detect` [V]). A cdrdao `.toc` names its `DATAFILE`;
  `//` comments are dropped. `.iso`, `.cdr` and `.bin` open directly.
- `read_user(lsn)` returns the 2048 user bytes; `read_raw_tail(lsn, 12 | 24)` the 2340 or 2328
  bytes behind the header or subheader of a raw sector (sceCdRead's data patterns 2 and 1 [T]).

## Path lookup (`search_file`, sceCdSearchFile)

- `"\\DIR\\SUB\\FILE;1"`: either slash, leading slashes skipped, the `;n` version stripped on both
  sides, names compared case-insensitively, a file in the middle of a path fails, `.` and `..`
  skipped, a trailing `.` of an extension-less name ignored (ECMA-119 7.5.1). Whether the real CDVDMAN
  compares case-insensitively and ignores the version is [?] (to check against Play!'s
  `Source/iop/Iop_Cdvdman.cpp` and a hardware run); games pass upper-case `;1` names [I].
- Directory records never cross a sector; a length byte below 33 ends that sector (ECMA-119
  6.8.1.1, 9.1 [T]). Depth is capped at 32. Reads are safe from several threads (one lock).
- `CdlFile` is sceCdlFILE's 32-byte layout (lsn, size, name[16], date[8]) [T]; the name is the
  record's name with its version, the date is second, minute, hour, day, month, year (u16 at
  +6) from the record's date [T]. `Drive::sceCdSearchFile` returns 0 for directories [I].

## HLE drive (`Drive`)

| Call | Behaviour | Evidence |
|---|---|---|
| `sceCdInit(mode)` | 0 INIT, 1 NOINIT: ready, error cleared; 5 EXIT: drops any read. Returns 1 | [T] |
| `sceCdMmode(media)` | 1 CD, 2 DVD; anything else returns 0 | [T] |
| `sceCdDiskReady(mode)` | 2 Complete when a disc is in and the tray is shut; mode 0 drains a read first, mode 1 returns 6 NotReady while one runs | [T] |
| `sceCdGetDiskType()` | 0x12 PS2 CD (raw images, or up to 360000 sectors), 0x14 PS2 DVD, 0 no disc | [T] |
| `sceCdRead(lsn, n, buf, mode)` | queues one read, returns 1; 0 while busy or for a bad data pattern (error 0x23). Data pattern 0: 2048 bytes per sector; 1: 2328; 2: 2340 (raw images only) | [T]/[I] |
| `service()` | the host's event loop moves `set_sectors_per_service` sectors per call into EE memory through the `MemSink` | [I] (no timing model yet) |
| `sceCdSync(mode)`, `sceCdSyncS` | 0 waits (drains) and returns 0; 1 returns 1 while busy, else 0 | [T] |
| `sceCdGetError()` | 0 none, 0x12 no disc, 0x23 parameter, 0x30 read (sink refused), 0x31 tray open, 0x32 end of media | [T] numbers |
| `sceCdStatus()` | 0 stop (no disc), 1 shell open, 6 read, 0x0A pause (idle) | [T] |
| `sceCdTrayReq(p, &chk)` | 0 open (aborts a read with 0x31), 1 close, 2 check: `chk` = 1 once after the tray moved | [T] |
| `sceCdCallback(cb)` | called with 1 (SCECdFuncRead) when a read ends; returns the old one | [T] |

The constants are typed from public libcdvd knowledge [T], never copied from ps2sdk.

## Left (planned)

- A read-time model on `rt_time` (seek and per-sector cost, CD vs DVD speed) instead of
  `sectors_per_service`; sceCdReadClock, sceCdStream*, sceCdStStart/Read (streaming), DVD dual
  layer (sceCdReadDvdDualInfo), sceCdLayerSearchFile; the IOP-side SIF RPC binding.
- Compare each row above with Play! `Source/iop/Iop_Cdvdman.cpp` (BSD-2) and record file:line [V].
- 2448-byte RAWQ and Nero images; CHD/CSO/gz containers (new code paths, written from their
  format descriptions).
