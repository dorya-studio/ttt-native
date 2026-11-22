<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# rt_iop_hle: a fake, booted IOP behind rt_sif (first slice)

`include/rt_iop/iop_hle.h`, `src/iop_hle.cpp`, `tests/test_iop_hle.cpp` (10 ctest entries
`rt_iop_hle.<name>`). `IopHle` registers the RPC servers the EE libraries bind to on an
`rt::sif::IopSifCmd` and answers them with the runtime's device models (devices emulated
for now). `rt_host` owns one, booted at construction (`Host::sif()`, `iop()`, `iop_hle()`,
`cdvd()`, `pad()`, `mc()`); the DMAC channel-end hook goes to both the kernel and the SIF
transport. Written for this runtime; nothing copied from Play!, ps2sdk or gsKit. Evidence tags:
[V] verified, [I] inference, [T] background knowledge, [?] unknown.

"Play!" below is `jpd002/Play-` `master` read on 2026-10-31 through a web fetch of
`Source/iop/*` [V]; the line numbers came back approximate, so each is "about" that line and
should be re-read against a pinned checkout (planned).

## Servers

| Server | Id | Functions (fno) | Model | Evidence |
|---|---|---|---|---|
| cdvdfsv init | `0x80000592` | 0 Init(mode at +0) | `Drive::sceCdInit` | ids: Play! `Iop_Cdvdfsv.h` about :32-39 [V] |
| cdvdfsv S | `0x80000593` | 3 GetDiskType, 4 GetError, 5 TrayReq, 0x0C Status, 0x22 Mmode (mode at +0) | `Drive` | Play! `Iop_Cdvdfsv.cpp` Invoke593 [V]; TrayReq answer word 1 = traychk [I] |
| cdvdfsv N | `0x80000595` | 1 Read (lsn, count, EE address, mode at +0/+4/+8/+12), 0x0E NDiskReady | `Drive::sceCdRead` then `sceCdSync(0)` | Play! Invoke595 Read [V]; mode bytes trycount, spindlctrl, datapattern [T] |
| cdvdfsv search | `0x80000597` | 0 SearchFile: path at 0x24 (0x128/0x12C bytes) or 0x20 (0x124) | `Drive::sceCdSearchFile` | Play! Invoke597 [V]; the EE `sceCdlFILE` address at 0x20 [I] |
| cdvdfsv ready | `0x8000059C` | 0 DiskReady(mode) | `Drive::sceCdDiskReady` | Play! Invoke59C [V] |
| loadfile | `0x80000006` | 0 LoadModule (name at +8, 252 bytes), 6 LoadModuleBuffer (IOP address at +0), 9 SearchModuleByName, 0xFF Initialize (`"2020"`) | accepted-name list | Play! `Iop_Loadcore.cpp` about :106-128, :211-251, :318 [V]; the id `0x80000006` and 252 [T] |
| padman | `0x80000100`, `0x80000101` | 1/`0x80000100` Open (port +4, slot +8, EE buffer +16), `0x8000010D` Close, `0x80000105` SetMainMode, 8 SetActAlign, 0x10 Init, 0x12 version; result in word 3 | `rt::pad::Pad` on the EE buffer's host page | Play! `Iop_PadMan.h` about :35-38, `Iop_PadMan.cpp` about :52-68, :121-140 [V]; SetMainMode/SetActAlign offsets [I] |
| mcserv | `0x80000400` | the libmc command id: 1 GetInfo, 2 Open, 3 Close, 11 Mkdir, 13 GetDir, 15 Delete, 16 Format | `rt::mc::Mc`, synced at once | Play! `Iop_McServ.h` about :24-37 (CMD ids), :80-89 (CMD: port, slot, flags, maxEntries, tableAddress, name[0x400], 0x414 bytes), :167 (id) [V]; GetInfo's three words to tableAddress and Close's handle at +0 [I] |

- **Answers**: every server answers from its own 256-byte area in IOP RAM (`0x60000 +
  slot * 0x100`); receive buffers are at `0x40000 + slot * 0x1000` [I, our layout].
- **Data to the EE** (sceCdRead sectors, the `sceCdlFILE`, card tables) is written straight into
  EE memory through `rt_mem`, not through SIF0 DMA as the real IOP would [I]. The pad buffer is
  the host page of the EE address (`rt_mem_page`); a buffer crossing a 4 KiB page is refused.
- **Reads are synchronous inside the server**: the read is queued and drained before the reply,
  so an EE `NOWAIT` call (libcdvd's sceCdRead, polled by sceCdSync(1)) stays busy exactly until
  the IOP's thread (`IopSifCmd::run`) runs. Play! defers the reply by a read delay
  (`COMMAND_READ_BASE_DELAY + count * COMMAND_READ_SECTOR_DELAY`) [V]; a timed model is planned.
- **Modules**: names are compared by basename without device, path, `;1` and `.IRX`,
  case-insensitively. Accepted by default: SIO2MAN, PADMAN, MCMAN, MCSERV and their X variants,
  LIBSD, CDVDMAN, CDVDFSV [T]; `accept_module()` adds more. Unknown names answer -203 (KE_NOFILE
  [T]); every accepted name is recorded as the EE sent it (`loaded_modules()`); buffers are
  recorded as `iop:0x<address>`.

## What TTT's libraries need (first boot) [V the game's code]

- **loadfile version.** Initialize (0xFF) answers four characters that the EE library compares
  with its own SDK version (`0x40adf0`); after a reboot with `IOPRPnnn.IMG` the answer is
  `"nnn0"` (`IOPRP234` -> `"2340"`), after a bare reset `"2020"` (`set_loadfile_version`) [I].
- **mtapman.** Five servers `0x80000901`-`0x80000905`, each called with function 1 and a 0x80-byte
  buffer (`0x40e1b0`, `0x40e430`, `0x40e510`, `0x40e5f0`): PortOpen and PortClose answer 1 in
  word 1, GetConnection 0 (no multitap), `0x904` the slot count, `0x905` version `0x0300` in word
  0 (the library accepts only major 3).
- **padman.** libpad always calls RPC function 1 and puts the command in word 0 of its 0x80-byte
  buffer (`0x40d170` Open, `0x40e0b8` version 0x12); the server dispatches on that word (on the
  RPC number when it is 0). The DMA buffer is EE RAM at its physical address, so it may cross a
  4 KiB page (the game's do).
- **mcserv, SCE layout** (`McAbi::Sce`, set by rt-boot). Init (0xFE) answers `{0, 0x20A, 0x20E}`,
  the minimum mcserv and mcman versions the library accepts (`0x40e658`); GetInfo reads port and
  slot at +4/+8 and writes type, free clusters and format at +0, +4 and +0x90 of the EE buffer
  named at +0x1C (`0x40f190`, `0x40f138`). Open (2), GetDir (0xD) and Delete (0xF) use the
  0x414-byte CMD above (`0x40e9b8`, `0x40f318`, `0x40f710`); Mkdir is Open with mode 0x40
  (`0x40eaf0`); ChDir (0xC) is the CMD with the EE address for the old directory at +0x10
  (`0x40f4f8`, end function `0x40f470`). Close (3), Seek (4), Read (5), Write (6) and Format
  (0x10) send a 0x30-byte FILECMD: +0 fd, +0xC size, +0x10 offset, +0x14 origin, +0x18 the EE
  buffer, +0x1C Read's alignment block, +0x20 16 inline bytes; Write sends the 0-16 bytes before
  the buffer's first 16-byte boundary inline (count at +0x14) and the rest from +0x18
  (`0x40ee68`); Read's data goes straight to the buffer and the block's size1/size2 are cleared,
  so the EE's fix-up `0x40ecb8` copies nothing; Format takes port and slot at +4/+8 (`0x40f648`)
  [V the game's code]. With these TTT creates its save from the options menu (directory
  `BISCPS-56002TekkenTT` with `icon.sys`, three icons and the 0x480-byte save file) and finds
  and checks it at the next boot [V, a game run].

Tests: `mtap_servers`, `mc_sce_init_getinfo`, `mc_sce_save_sequence`; `reboot_and_sync` and
`pad_open_dma` extended.

## Reset and sync

`ee_reboot_iop()` (the EE side of sceSifRebootIop) clears SMFLG.BOOTEND (`0x40000` [T]) and sends
RESET (`0x80000003`) with the payload arg size, mode, `arg[80]` = `"rom0:UDNL <image>"` [T].
The IOP side records the image name (`reboot_images()`; empty for a bare reset), forgets the
loaded modules and sets BOOTEND again at once; `ee_sync_iop()` (sceSifSyncIop) polls it. The
servers stay registered (a booted IOP with its modules re-registers them) [I]. For this,
`rt_sif`'s IOP side now also runs an added handler for RESET after counting it
(`runtime/sif/src/sif.cpp`).

## Tests (synthetic only)

A 24-sector ISO 9660 image built in the test, made-up module names, a card in a fresh
`mkdtemp` folder. `bind_every_server`; `cdvd_read_file` (init, media mode, disk ready, type,
SearchFile in both layouts and a miss, a NOWAIT read of a 3-sector file compared byte by byte,
status, a refused read and its error); `loadfile_names`; `pad_open_dma` (Init, Open, the DMA
buffer's state and buttons, SetMainMode to analog, Close, a page-crossing buffer);
`mc_list_directory` (GetInfo -1 then 0, GetDir `/BXSAVE-*`, Open/Close, a missing file);
`reboot_and_sync`; `module_base`. `rt_host.iop_hle_wired` binds loadfile and padman on the
host's own memory and DMAC, loads a module, opens a pad, reboots and syncs.

## Left (planned)

- The EE-side stubs: translated libcdvd/libpad/libmc/loadfile calls reach these servers through
  the game's own sifrpc code (guest `SifRpcClientData`, SIF interrupts through `rt_kernel`).
- Re-read every Play! line against a pinned checkout; SIF0 DMA for data instead of direct
  writes; read timing; mcserv Read/Write/Seek in Play!'s FILECMD layout, Unformat, GetEntSpace;
  padman's remaining functions; cdvdfsv's streaming and ReadIopMem; libsd and the other modules.
